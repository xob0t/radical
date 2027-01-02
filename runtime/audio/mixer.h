// The float mixer: voices with AudioSource semantics, mixed to stereo at the output rate.
// Portable C++ (core/native_thread.h, atomics); the output backends are elsewhere.
//
// Threads. The main thread owns Source objects and calls the Mixer's source methods; they
// queue commands. render() runs on the mixer thread (or on the main thread in frame-driven
// runs) and takes the queue at each DSP block. Results flow back through atomics in
// SourceShared, which is what isPlaying reads together with the commands still queued.
//
// Clock. The DSP clock counts output frames mixed, in whole DSP blocks; AudioSettings.dspTime
// is that count over the output rate. Scheduled starts and ends are output frames on that
// clock, so PlayScheduled lands on an exact sample.
//
// Streams. Each voice reads its clip through a Stream: a decoder and a ring buffer. Streams of
// in-memory PCM clips are filled by the mixer itself; file-backed streams are filled by the streamer
// thread; and CompressedInMemory compressed streams (such as Vorbis) are decoded by a dedicated
// in-memory worker thread so they never wait behind disk I/O (in frame-driven runs the mixer fills
// every stream itself, where nothing may lag).
//
// Opening. A Play costs the main thread no file access and no decoding. In real-time runs its
// stream is made unopened, and the streamer opens it: the decoder at its start frame and the first
// part of the sound. A clip not read yet (ClipAudio::deferred) is first read by the loader thread,
// which is the only one to read a clip's bank. Until its stream is open a voice waits, silent,
// outside the voice limits, its cursor still; isPlaying is true, and its position is where it will
// start. It then starts at the first DSP block after, or at its scheduled time if that is still
// ahead, as Unity's PlayScheduled prepares a stream ahead of its time. A seek (AudioSource.time) of
// a voice that plays gives it a new stream, which it waits for the same way, and it goes on from
// exactly the frame asked for. A clip whose read fails ends its voices, as if they had ended. In
// frame-driven runs (and without a streamer thread) the main thread reads and opens at the Play,
// as before, so a WAV run stays deterministic.
//
// Who waits for whom. The streamer tops up the streams that play before it opens a new one that reads
// the file, and opens those one at a time, only while none of them is below half its ring. A stream
// whose first part is in memory (its clip's read-ahead covers it, or the clip is in memory) opens
// first, before the top-ups, from memory only: that open reads no file, and one that finds its first
// part isn't all in memory (a Vorbis clip's packets needn't be the size start_cached estimates) stops
// there and opens later as the others do. Its voice starts at the next DSP block. A new stream's
// first top-up, which may read the file, comes after the top-ups of the older streams below half,
// and before those of the older ones at half or more (a quarter second or more in their ring). The
// loader reads a bank in pieces and waits between them while a stream that plays is below half. A
// stream whose voice is gone (Stop, another Play, the source destroyed) before it opened is never
// opened. Files are shared through SharedFile, which opens a file again rather than hold one reader
// behind another. The loader and the streamer log only lines that never wait (core/log.h, NOWAIT):
// a log write must not hold a read a voice waits for.
//
// Priming (Unity's preloadAudioData; prime_clip). A clip can be read ahead of its first play, on
// the loader thread, after everything a play is waiting for: the loader primes only when no clip is
// queued for a play, no stream that plays is below half, and no read the frame waits for is in
// progress or ended in the last kPrimeQuietMs (core/foreground_io.h: a scene's first frames read
// pages in bursts), with kPrimeGapMs between two primes so other reads get the disk. It waits on its
// wake-up (load_wake_), so a play queued meanwhile wakes it and is read at once; and it never starts a
// prime while one of those conditions holds, however long it lasts.
// The queue is the shortest clips first (by their declared length): sound effects, whose delay to
// the first sample is heard, before music. A prime keeps the clip's header and, of its start, what a
// stream's first part needs (ClipAudio::read, prime_frames) within the primes' share of the
// read-ahead budget. A clip whose start doesn't fit is left unread (no_room): its first play reads it
// and keeps its start in the shared budget, as a clip without the flag. A clip a play queues while it
// is waiting to be primed is read for the play, first. Frame-driven runs don't prime: they read at
// the Play, as before.
//
// The mixer thread (render) never waits on a lock but its own queue's (taken with try_lock), never
// reads a file, never logs and never allocates or frees heap memory: voice storage and sort scratch
// are fixed-capacity arrays preallocated to virtual_voices (enforcing the limit on admission across
// all voice states); what a stream would log (a decode error, data shorter than its header says) is
// kept in the stream and logged by collect() on the main thread; applied commands and retired voices
// are handed back to collect() through intrusive lists; and CompressedInMemory Vorbis decodes on the
// dedicated in-memory worker thread.
#pragma once

#include <atomic>
#include <climits>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

#include "audio/clip.h"
#include "audio/reverb.h"
#include "audio/three_band_eq.h"
#include "core/native_thread.h"
#include "core/mutex.h"

namespace radical::audio {

// Converts AudioSource.time (seconds) to a clip sample frame. False for negative or non-finite values;
// finite values past INT64_MAX clamp to INT64_MAX without undefined behaviour.
inline bool seconds_to_sample(float seconds, int rate, int64_t& frame) {
    if (!std::isfinite(seconds) || seconds < 0.0f) return false;
    if (rate <= 0) {
        frame = 0;
        return true;
    }
    const double samples = double(seconds) * double(rate);
    // 2^63 is exact in double and one past INT64_MAX.
    constexpr double kInt64Limit = 9223372036854775808.0;
    frame = samples >= kInt64Limit ? INT64_MAX : int64_t(samples);
    return true;
}

// Where a stream's opening took its time (Mixer::set_open_hook).
struct OpenTimes {
    enum class Opener : uint8_t { Main, Streamer, MemWorker };
    const ClipAudio* clip = nullptr;
    int64_t frame = 0;            // the clip frame it starts at
    bool worker = false;          // opened on a worker thread, not the main thread
    Opener opener = Opener::Main; // which thread opened the stream
    bool clip_read = false;       // this is the loader's read of the clip, not a stream's opening
    bool prime = false;           // that read was a prime (Mixer::prime_clip), not for a play
    bool ok = true;               // the read or the opening worked
    double decoder_seconds = 0;   // the decoder made and seeked (a Vorbis setup's rebuild included); a clip read's time
    double fill_seconds = 0;      // the first part decoded into the ring
    double file_seconds = 0;      // of both, the file's open and reads
    size_t frames = 0;            // frames in that first part
};

// What the workers decoded for compressed streams (those a worker fills, not the mixer), over the process: the frames
// decoded, the time that took, and the frames decoded that no voice played (the ring's unread part when the stream
// went: its voice stopped, was stolen or ended first). Logged at shutdown (audio.cpp).
struct DecodeTally {
    std::atomic<uint64_t> frames{0}, unplayed{0};  // microseconds of audio
    std::atomic<uint64_t> streams{0};
    std::atomic<int64_t> ns{0};
};
DecodeTally& decode_tally();

struct SourceShared;

// Thread priority & PS Vita core affinity policy for the audio subsystem.
// Core 0 is dedicated to the main gameplay/render thread (hosts/vita/game_main.cpp).
// Core 1 runs the Realtime output thread (steady-state mix loop is allocation-free, isolated from Low
// malloc-calling workers), while Core 2 runs the three equal-priority Low audio workers (stream, mem,
// load) so prio-143 audio output can never preempt a prio-167 worker holding newlib's global non-PI
// __malloc_lock.
struct AudioThreadSpec {
    platform::NativeThread::Priority priority;
    platform::NativeThread::Affinity affinity;
};
inline constexpr AudioThreadSpec kAudioOutThread{platform::NativeThread::Priority::Realtime,
                                                 platform::NativeThread::Affinity::Core1};
inline constexpr AudioThreadSpec kAudioStreamThread{platform::NativeThread::Priority::Low,
                                                    platform::NativeThread::Affinity::Core2};
inline constexpr AudioThreadSpec kAudioMemThread{platform::NativeThread::Priority::Low,
                                                 platform::NativeThread::Affinity::Core2};
inline constexpr AudioThreadSpec kAudioLoadThread{platform::NativeThread::Priority::Low,
                                                  platform::NativeThread::Affinity::Core2};

// Bounded pool of reusable float ring buffers for Stream::ring_. Eliminates steady-state malloc/free
// churn (and newlib's global non-PI __malloc_lock contention on PS Vita) when opening/closing voices.
// Never allocates or frees heap memory while holding its internal mutex.
class RingBufferPool {
public:
    static constexpr size_t kDefaultMaxBuffers = 32;
    // Covers 1.5 s stereo @ 48 kHz (144k floats, ~562 KiB) and 500 ms..1 s memory rings while keeping
    // outlier multi-second buffers out of the pool.
    static constexpr size_t kDefaultMaxFloatsPerBuffer = 192 * 1024;
    static constexpr size_t kDefaultMaxTotalBytes = 8 * 1024 * 1024;

    struct Stats {
        uint64_t acquires = 0;
        uint64_t hits = 0;
        uint64_t misses = 0;
        uint64_t returns = 0;
        uint64_t dropped_full = 0;
        uint64_t dropped_oversize = 0;
        size_t pooled_count = 0;
        size_t pooled_bytes = 0;
    };

    explicit RingBufferPool(size_t max_buffers = kDefaultMaxBuffers,
                            size_t max_floats_per_buffer = kDefaultMaxFloatsPerBuffer,
                            size_t max_total_bytes = kDefaultMaxTotalBytes);
    ~RingBufferPool();
    RingBufferPool(const RingBufferPool&) = delete;
    RingBufferPool& operator=(const RingBufferPool&) = delete;

    // Acquires a buffer with capacity >= `needed_floats` and size == `needed_floats`.
    // Allocates outside mutex_ on a miss (may throw std::bad_alloc).
    std::vector<float> acquire(size_t needed_floats);
    // Returns `buf` to the pool if within slot/size/total-byte bounds; otherwise frees outside mutex_.
    void release(std::vector<float>&& buf) noexcept;
    // Frees all pooled buffers outside mutex_.
    void clear() noexcept;
    Stats stats() const;

private:
    size_t round_up_floats(size_t needed_floats) const noexcept;

    const size_t max_buffers_;
    const size_t max_floats_per_buffer_;
    const size_t max_total_bytes_;
    mutable platform::Mutex mutex_;
    std::vector<std::vector<float>> slots_;  // fixed to max_buffers_ in ctor: O(1) push/pop, never reallocs
    size_t count_ = 0;
    size_t pooled_bytes_ = 0;
    uint64_t acquires_ = 0;
    uint64_t hits_ = 0;
    uint64_t misses_ = 0;
    uint64_t returns_ = 0;
    uint64_t dropped_full_ = 0;
    uint64_t dropped_oversize_ = 0;
};

class Stream {
public:
    // Which worker owns opening/filling this stream (immutable once constructed in open_stream()).
    enum class Owner : uint8_t { Streamer, MemWorker };
    // Lifecycle of a pre-warmed stream (LoadAudioData on LoadType::Streaming):
    //   Live      — normal stream owned by a playing Voice
    //   Queued    — parked in prewarm pool, waiting for worker to open with compact prefill ring
    //   Opening   — worker is currently inside open()
    //   Ready     — worker finished compact open() and published kOpened; parked idle until Play() claims it
    //   Claiming  — Play() claimed it while Opening; worker expands ring and publishes Live + kOpened
    //   Expanding — Play() claimed it from Ready; main thread expands ring before flipping to Live
    enum class PrewarmState : uint8_t { Live = 0, Queued = 1, Opening = 2, Ready = 3, Claiming = 4, Expanding = 5 };
    struct CatchUpClock {
        int64_t now_dsp = 0;
        int mixer_rate = 0;
        int block = 0;
        uint64_t bus_pitch_gen = 0;
    };

    // A stream opened now, with its decoder (and whether that decoder's byte snapshot is mixer-decodable).
    Stream(std::shared_ptr<const ClipAudio> clip, std::unique_ptr<Decoder> decoder, size_t capacity_frames, bool loop);
    Stream(std::shared_ptr<const ClipAudio> clip, std::unique_ptr<Decoder> decoder, size_t capacity_frames, bool loop,
           bool mixer_decodable, std::weak_ptr<RingBufferPool> ring_pool = {});
    // A stream opened later by open(), at clip frame `frame` (owned by `owner` for its entire lifetime).
    Stream(std::shared_ptr<const ClipAudio> clip, int64_t frame, bool loop, Owner owner = Owner::Streamer,
           bool prewarm = false, std::weak_ptr<RingBufferPool> ring_pool = {});
    ~Stream();
    Stream(const Stream&) = delete;
    Stream& operator=(const Stream&) = delete;
    // Producer, on a stream made unopened whose clip is read: makes the decoder and a ring of
    // `capacity_frames`, decodes the first `prefill` frames, then shows the stream opened (Opened)
    // when `publish_opened` is true. Failed if the clip can't be decoded: the stream ends then (drained).
    // With `from_memory` it reads no file: if the first part isn't all in memory (a Vorbis clip's packets
    // needn't be the size start_cached estimates), it keeps what it decoded, stays unopened and returns
    // NeedsFile (needs_file() is then set); a later open() without it goes on from there.
    enum class Opening { Opened, Failed, NeedsFile };
    Opening open(size_t capacity_frames, size_t prefill, OpenTimes* times = nullptr, bool from_memory = false,
                 size_t mixer_capacity_frames = 0, bool publish_opened = true, const CatchUpClock* catch_up = nullptr);
    void publish_opened() { state_.store(kOpened, std::memory_order_release); }
    // Expands a pre-warmed stream's compact ring to full playback capacity while exclusively owned
    // (read_ == 0 and write_ <= capacity_), preserving already-decoded prefill frames in place.
    void expand_ring(size_t full_capacity);
    bool needs_file() const { return needs_file_; }
    // Ends a stream that can't be opened (its clip's read failed).
    void fail();
    bool opened() const { return state_.load(std::memory_order_acquire) == kOpened; }
    bool settled() const { return state_.load(std::memory_order_acquire) != kUnopened; }
    // Single atomic load snapshot of (opened, failed) so callers cannot observe a torn state transition.
    void state_snapshot(bool& is_opened, bool& is_failed) const {
        const int st = state_.load(std::memory_order_acquire);
        is_opened = st == kOpened;
        is_failed = st == kFailed;
    }  // opened or failed
    // Below half its ring (capped at 0.5 s), and more to come.
    bool low() const;
    // Critically low (below a quarter of its ring, capped at 0.25 s): at real risk of underrun during a disk open.
    bool critical() const;
    PrewarmState prewarm_state() const { return PrewarmState(prewarm_state_.load(std::memory_order_acquire)); }
    bool try_transition_prewarm(PrewarmState expected, PrewarmState desired) {
        uint8_t exp = uint8_t(expected);
        return prewarm_state_.compare_exchange_strong(exp, uint8_t(desired), std::memory_order_acq_rel);
    }
    void set_prewarm_state(PrewarmState s) { prewarm_state_.store(uint8_t(s), std::memory_order_release); }
    bool mixer_decodable_snapshot() const { return mixer_decodable_; }
    // True once a live compressed worker stream has seamlessly upgraded its decoder to the clip's
    // decoded-once PCM16 buffer (no longer runs Vorbis/ADPCM decoding on worker fills).
    bool decoded_upgraded() const { return decoded_upgraded_.load(std::memory_order_acquire); }
    void configure_catch_up(double due_frame, double pitch, bool scheduled, uint64_t bus_pitch_gen, bool paused,
                            std::shared_ptr<SourceShared> src = nullptr);
    void update_catch_up_due(double due_frame) {
        if (catch_up_due_.load(std::memory_order_relaxed) >= 0.0)
            catch_up_due_.store(due_frame, std::memory_order_release);
    }
    void update_catch_up_pitch(double pitch) {
        if (!std::isfinite(pitch) || pitch <= 0.0) catch_up_ever_paused_.store(true, std::memory_order_release);
        catch_up_pitch_.store(pitch, std::memory_order_release);
    }
    void mark_catch_up_paused() { catch_up_ever_paused_.store(true, std::memory_order_release); }
    int64_t catch_up_skipped() const { return catch_up_skipped_.load(std::memory_order_acquire); }
    // Mixer thread: request the owning worker to re-seek the decoder back to `target_frame` (lock-free,
    // zero allocations) if a concurrent pitch drop or pause caused the initial worker seek to overshoot
    // or a virtualized worker-backed voice is promoted back to real.
    // A promoted voice gives the worker its current source-frame consumption per DSP block.
    // A correction to an ordinary open leaves this zero.
    void request_reseek(int64_t target_frame, int64_t total_missed, uint32_t resume_block = 0);
    uint32_t resume_block() const { return resume_block_.load(std::memory_order_relaxed); }
    // Mixer thread: advance the pending reseek target while `state_ == kReseeking` so a worker that
    // has not started reseek_on_worker() yet seeks directly to the latest DSP position.
    void update_reseek_target(int64_t target_frame) { reseek_frame_.store(target_frame, std::memory_order_release); }
    bool needs_reseek() const { return state_.load(std::memory_order_acquire) == kReseeking; }
    bool reseek_on_worker(size_t prefill, size_t full_capacity = 0);
    // True when a started-silent worker stream opened with prefill=0 and a compact ring; cleared once
    // reseek_on_worker() expands the ring and decodes its first prefill.
    bool prefill_skipped() const { return prefill_skipped_.load(std::memory_order_acquire); }
    // Producer: decodes into the free space (up to max_frames when >= 0), wrapping to the start
    // while `loop` is set. Returns frames written. Only on an opened stream.
    size_t fill(int64_t max_frames = -1);
    bool wants_fill() const;  // free space is a quarter of the ring or more (an opened stream)
    // Consumer.
    size_t available() const {
        if (state_.load(std::memory_order_acquire) != kOpened) return 0;
        return write_.load(std::memory_order_acquire) - read_.load(std::memory_order_relaxed);
    }
    size_t read(float* dst, size_t frames);
    size_t skip(size_t frames);  // drops up to `frames` frames; returns how many
    // Mixer-thread seek for mixer-decodable in-memory streams resuming from O(1) virtual/silent skip.
    bool seek_mixer(int64_t frame);
    // The producer will write no more (end without loop, a decode error, or no opening) and all was read.
    bool drained() const;
    // The producer has finished writing (EOF without loop, decode error, or failed open); unread frames may remain.
    bool producer_done() const {
        const int st = state_.load(std::memory_order_acquire);
        if (st == kFailed) return true;
        if (st != kOpened) return false;
        return finished_.load(std::memory_order_acquire) || error_.load(std::memory_order_acquire);
    }

    const std::shared_ptr<const ClipAudio>& clip() const { return clip_; }
    // Once opened: the clip's channels, and the clip frame the stream starts at (atomic; requested_frame()
    // is the immutable start frame requested at construction).
    int channels() const { return channels_; }
    size_t capacity() const { return capacity_; }
    int64_t first_frame() const { return first_frame_.load(std::memory_order_acquire); }
    int64_t requested_frame() const { return requested_frame_; }
    // Filled by a worker thread (streamer or mem_worker): not opened yet, or the byte snapshot bound to
    // this stream's decoder is not safe to decode on the mixer thread (file-backed clips, compressed
    // in-memory clips, or a stream opened before ClipAudio::upgrade_read_ahead() completed).
    bool streamer_filled() const { return !opened() || !mixer_decodable_; }
    // The producer's time reading the file so far.
    double file_seconds() const { return decoder_ ? decoder_->file_seconds() : 0; }

    std::atomic<bool> loop{false};
    // The streamer's own (no other thread reads it): it was topped up since it opened. Until then it is a new
    // stream, whose refill waits for the older streams below half (Mixer::streamer_main).
    bool topped_up = false;
    std::atomic<bool> released{false};   // the mixer is done with it: the streamer neither opens nor fills it
    std::atomic<bool> cancelled{false};  // no voice will start on it (main thread): the streamer doesn't open it
    // Voice is currently virtual (past real_voices), paused, or silent-virtualized: workers skip decoding
    // while true so silent/virtual voices do not burn Vorbis CPU or trigger false underruns; flips back to
    // false if the voice becomes audible.
    std::atomic<bool> virtual_paused{false};
    // Voice started silent (mute or zero volume) in real-time mode: worker opens decoder & validates format
    // with prefill=0 and a compact ring so silent PlayOnAwake voices do not decode or allocate full rings.
    std::atomic<bool> skip_prefill{false};

    // Main thread (Mixer::collect): logs what the stream met since the last call (a decode error, data
    // shorter than the header says, a clip with too many channels). The threads that fill it don't log.
    bool has_report() const { return report_.load(std::memory_order_acquire) != 0; }
    void report();
    static uint64_t report_epoch();

    // Immutable owner worker decided at construction: each worker touches only streams it owns.
    Owner owner() const { return owner_; }
    void note_worker(Owner who) { worker_mask_.fetch_or(who == Owner::Streamer ? 1u : 2u, std::memory_order_release); }
    uint8_t worker_mask() const { return worker_mask_.load(std::memory_order_acquire); }

private:
    void try_upgrade_to_decoded(int64_t frame);
    size_t fill_frames(int64_t max_frames);
    enum { kUnopened, kOpened, kFailed, kReseeking };
    std::shared_ptr<const ClipAudio> clip_;
    std::unique_ptr<Decoder> decoder_;
    int channels_;
    const Owner owner_ = Owner::Streamer;
    // Captured from the exact byte snapshot bound to decoder_ before state_ becomes kOpened (release).
    bool mixer_decodable_ = false;
    std::atomic<bool> decoded_upgraded_{false};
    int64_t requested_frame_ = 0;       // immutable after construction
    std::atomic<int64_t> first_frame_{0};
    std::atomic<int> state_{kUnopened};
    std::atomic<uint8_t> prewarm_state_{uint8_t(PrewarmState::Live)};
    std::atomic<uint8_t> worker_mask_{0};
    std::atomic<double> catch_up_due_{-1.0};
    std::atomic<double> catch_up_pitch_{1.0};
    std::atomic<bool> catch_up_ever_paused_{false};
    uint64_t catch_up_bus_gen_ = 0;
    std::shared_ptr<SourceShared> catch_up_src_;
    uint64_t catch_up_src_gen_ = 0;
    bool catch_up_scheduled_ = false;
    std::atomic<int64_t> catch_up_skipped_{0};
    std::atomic<int64_t> reseek_frame_{-1};
    std::atomic<int64_t> reseek_skipped_{0};
    std::atomic<uint32_t> resume_block_{0};
    std::atomic<bool> prefill_skipped_{false};
    bool needs_file_ = false;  // an open from memory stopped short of the file (the producer's)
    size_t capacity_ = 0;
    std::weak_ptr<RingBufferPool> ring_pool_;
    std::vector<float> ring_;
    std::atomic<size_t> write_{0}, read_{0};  // frames, monotonic
    std::atomic<bool> finished_{false};
    std::atomic<bool> error_{false};
    int64_t position_ = 0;  // clip frame the producer decodes next
    // What report() logs: bits set by the producer, and the clip frame where it happened.
    enum : int { kReportDecodeError = 1, kReportShort = 2, kReportChannels = 4 };
    std::atomic<int> report_{0};
    std::atomic<int64_t> report_decode_at_{0}, report_short_at_{0};
    bool warned_short_ = false;
};

// Results the mixer publishes per source.
struct SourceShared {
    std::atomic<uint32_t> ended_serial{0};   // serial of the last main voice that ended by itself
    std::atomic<uint32_t> oneshot_seen{0};   // last one-shot serial the mixer received
    std::atomic<uint32_t> stop_seen{0};      // last stop serial the mixer received
    std::atomic<int32_t> oneshots_live{0};   // one-shot voices the mixer holds
    std::atomic<int64_t> position{0};        // clip frame of the main voice
    std::atomic<uint64_t> position_tag{0};   // the voice's serial and seek it is of (position_tag_of), stored after it
    std::atomic<uint64_t> catch_up_gen{0};   // bumped on pause / pitch <= 0 / pitch or bus change (covers one-shots)
    size_t first_distorted = 0;  // mixer-thread scratch only, one-based index into the current block's voice order
};

// position_tag: which voice, and which seek of it, a published position is of.
inline uint64_t position_tag_of(uint32_t serial, uint32_t seek) { return uint64_t(serial) << 32 | seek; }

// Zero cutoff or distortion means the stage is absent, disabled or bypassed.
struct SourceFilters {
    float low_hz = 0, high_hz = 0;
    float low_q = 1, high_q = 1;
    float distortion = 0;
    bool low_after = false, high_after = false;  // relative to the distortion component
    ThreeBandEqParams eq;
};

// Listener-relative lateral directions of the two input channels after spread.
// A one-shot can have a different channel count than the main voice.
struct SpatialPan {
    float blend = 0, left = 0, right = 0;
    bool spread = false;  // also selects stereo balance for the dry part of mono
};

// One AudioSource, main-thread side.
struct Source {
    Source();
    // Properties.
    std::shared_ptr<const ClipAudio> clip;
    float volume = 1, pitch = 1, pan = 0;
    // Main-thread spatial multipliers, independent of the script-visible volume and pitch.
    float attenuation = 1, doppler = 1;
    SpatialPan spatial_pan;
    float effective_pitch() const;
    bool mute = false, loop = false, ignore_listener_pause = false;
    SourceFilters filters;
    int priority = 128;
    float zone_send = 0;       // Unity listener zone return, independent of the output group
    int bus_id = 0;            // 0 = direct to master; 1..Mixer::kMaxBuses-1 = routed bus
    float bus_input_scale = 1; // unclamped non-negative scale applied before entering bus
    // Where the next Play starts, in clip frames (AudioSource.time/timeSamples while stopped).
    int64_t start_frame = 0;
    // State.
    uint32_t serial = 0;   // main voice generation; changes on every play, stop and clip change
    uint32_t seek = 0;     // seeks of the main voice (AudioSource.time while it plays)
    int64_t play_frame = 0;  // the clip frame the main voice was played or last seeked at
    bool active = false;   // the main voice was started and not stopped
    bool paused = false;
    bool decode_noted = false;    // current main play has already been counted/noted for decode_once promotion
    double scheduled_start = -1;  // DSP frame of a PlayScheduled start still ahead, else -1
    uint32_t record = 0;          // the main voice's start record (Mixer::start_records) + 1, 0 for none
    uint32_t oneshot_serial = 0, oneshot_mark = 0, stop_serial = 0;
    float last_catch_up_pitch = 1.0f;  // main-thread snapshot to detect pitch changes for pending one-shots
    std::shared_ptr<Stream> stream;  // the main voice's
    std::shared_ptr<SourceShared> shared;
};

struct MixerConfig {
    int rate = 48000;
    int block = 1024;          // DSP buffer, frames
    int real_voices = 32;      // AudioManager m_RealVoiceCount
    int virtual_voices = 512;  // AudioManager m_VirtualVoiceCount
    bool frame_driven = false; // no streamer thread; render() fills every stream itself
    int stream_buffer_ms = 500;  // ring buffer target for streamed voices (ms); real-time audio uses 3000 ms
    // Ring target for a compressed clip decoded from memory (ms; 0: stream_buffer_ms). Its decoder never waits for the
    // card, so it needs less ahead than a file's, and what a voice stopped early had decoded ahead is thrown away.
    int memory_buffer_ms = 0;
    int worker_idle_ms = 4;    // max idle sleep before streamer/mem_worker re-scan (ms)
    // Bus reverbs (reverb.h) off: their dry level only, no tail. RADICAL_AUDIO_REVERB=off; the PS Vita's default.
    bool reverbs_off = false;
    bool trace_underruns = false;  // retain bounded per-voice diagnostics until shutdown
};

class Mixer {
public:
    explicit Mixer(const MixerConfig& config);
    ~Mixer();
    Mixer(const Mixer&) = delete;
    Mixer& operator=(const Mixer&) = delete;

    const MixerConfig& config() const { return config_; }
    bool has_loader() const { return loader_running_; }
    int rate() const { return config_.rate; }

    // --- Main thread ------------------------------------------------------------------------
    // How a Play starts.
    enum class When { Now, AtDsp, AfterSeconds };
    void play(Source& s, When when = When::Now, double value = 0);
    void play_one_shot(Source& s, const std::shared_ptr<const ClipAudio>& clip, float volume_scale);
    void stop(Source& s, bool stop_one_shots = true);
    void pause(Source& s);
    void unpause(Source& s);
    void set_clip(Source& s, std::shared_ptr<const ClipAudio> clip);
    void set_loop(Source& s, bool loop);
    // volume, pitch, pan, mute, priority, ignore_listener_pause or filters changed.
    void update_params(Source& s);
    // Batch multiple main-thread commands (e.g. per-frame spatial updates) under one queue_mutex_ lock.
    void begin_batch();
    void end_batch();
    // AudioSource.time / timeSamples (clip frames).
    void set_position(Source& s, int64_t frame);
    int64_t position(const Source& s) const;
    void set_scheduled_start(Source& s, double dsp_time);
    void set_scheduled_end(Source& s, double dsp_time);
    bool is_playing(const Source& s) const;
    bool has_active_oneshots(const Source& s) const;

    void set_listener_volume(float v);
    void set_listener_pause(bool paused);
    float listener_volume() const { return listener_volume_; }
    bool listener_paused() const { return listener_paused_; }

    // Main thread. One shared listener environment, allocated only on first use.
    void set_zone(const ReverbParams* params);

    // Generic audio bus routing & dynamics (0 = direct to master; valid bus IDs: 1..kMaxBuses-1).
    static constexpr int kMaxBuses = 64;
    static constexpr int kMaxBusEffects = 4;
    static constexpr int kMaxBusSends = 8;
    struct BusEffect {
        enum class Kind : uint8_t { Compressor, Limiter, Reverb, Distortion } kind = Kind::Compressor;
        float threshold_db = 0.0f;  // Compressor: [-60, 0] dB
        float ratio = 1.0f;         // Compressor: [1, 50]
        float attack_ms = 20.0f;    // Compressor: [0.01, 500] ms
        float release_ms = 100.0f;  // Compressor: [10, 5000] ms; Limiter: [1, 1000] ms
        float makeup_db = 0.0f;     // Compressor: [-30, 30] dB; Limiter: maximizer gain [0, 12] dB
        float ceiling_db = 0.0f;    // Limiter: [-12, 0] dB
        float distortion = 0.0f;    // Distortion drive [0, 1]
        bool linked = true;         // stereo-linked detection
        bool use_sidechain = false; // Compressor: detect from sidechain_bus (or silence if <= 0)
        int sidechain_bus = 0;      // Compressor: 1..kMaxBuses-1 when use_sidechain is true
        ReverbParams reverb;        // Reverb (reverb.h): FMOD's / Unity's SFX Reverb parameters
    };
    void set_bus(int bus_id, int parent_bus_id, float gain, float post_gain);
    void clear_bus_effects(int bus_id, bool reset_state = true);
    void add_bus_effect(int bus_id, const BusEffect& fx);
    // A send: the bus's output after its effects, times `gain`, also goes into `target_bus_id` (a return bus, often
    // with a reverb). Ramped like the bus gains; a gain of 0 turns the send off and frees its slot (at once on a bus
    // that carries nothing). A bus is processed before the buses it sends to. False when a new send is refused: the
    // bus has kMaxBusSends on already, or the target feeds this bus (a cycle).
    bool set_bus_send(int bus_id, int target_bus_id, float gain);
    // clear_bus_effects and the add_bus_effect calls after it reach the mixer as one edit, so it never mixes a block
    // with half a chain; the edit goes when anything else is sent to the mixer, or here (once a frame, audio.cpp).
    void flush_staged();
    // New sends the mixer refused (cycles, no slot).
    uint64_t sends_refused() const { return sends_refused_.load(std::memory_order_relaxed); }
    void set_source_bus(Source& s, int bus_id, float input_scale = 1.0f);
    // A bus's pitch (AudioMixerGroup pitch): multiplies the pitch of every voice routed into the bus or into the
    // buses under it. 1 by default.
    void set_bus_pitch(int bus_id, float pitch);
    // Whether a bus id has been given a bus (set_bus or add_bus_effect). Main thread.
    bool bus_allocated(int bus_id) const { return bus_id > 0 && bus_id < kMaxBuses && bus_allocated_[bus_id]; }

    // Per-bus optional lock-free 512-frame taps + radix-2 FFT spectrum.
    // Tap storage is allocated lazily on first set_bus_tap(bus_id, true); the mixer thread performs
    // zero locks and zero heap allocations while writing tapped bus samples.
    static constexpr int kBusTapFrames = 512;
    static constexpr int kBusSpectrumBins = kBusTapFrames / 2;
    // Input taps see the sum before the bus gain and effects. Output taps include both gains and effects.
    void set_bus_tap(int bus_id, bool enabled, bool input = false);
    // Last 512 frames, FFT window_type 0=Rect, 1=Triangle, 2=Hamming, 3=Hanning, 4=Blackman, 5=BlackmanHarris.
    // Output taps use a symmetric window on the mono average and |X[k]| / 512. The input analyzer reads
    // channel 0 with a periodic window and reports min(1, 2.5 * |X[k]| / 512). Both return min(out_len, 256)
    // bins written (0 for an invalid or untapped bus) and clear any entries beyond bin 255.
    int get_bus_spectrum(int bus_id, float* out_magnitudes, int out_len, int window_type, bool input = false) const;

    // DSP clock, in output frames and seconds.
    int64_t dsp_frames() const { return clock_.load(std::memory_order_acquire); }
    double dsp_time() const { return double(dsp_frames()) / double(config_.rate); }

    // Frees the voices and commands the mixer is done with, and logs what streams met (Stream::report). Main
    // thread, any time (also done by the other calls). Streams nothing holds any more are freed by the worker that owns
    // them, or here in a frame-driven run (no workers).
    void collect();
    // Stops the streamer and the loader and waits for them (audio::shutdown, before the files and the trace
    // they use go away). Streams that aren't opened yet stay so. Main thread.
    void stop_workers();

    // Reads a clip that isn't read yet (ClipAudio::deferred) on the loader thread, once; in frame-driven
    // runs (or without a loader thread), now. Any thread but the mixer's.
    // Urgent loads (Play / PlayOneShot / seek) run ahead of Background preloads (creation-time /
    // loadInBackground); calling load_clip(clip, Urgent) promotes a clip queued at Background to the
    // urgent queue so a play never waits behind a burst of unplayed creations.
    enum class LoadPriority : uint8_t { Urgent, Background };
    void load_clip(const std::shared_ptr<const ClipAudio>& clip, LoadPriority priority = LoadPriority::Urgent,
                   const Stream* guard = nullptr);
    // Cancels a queued (not yet started) load for `clip` if no live uncancelled stream still needs it. Main thread.
    void cancel_load(const std::shared_ptr<const ClipAudio>& clip);
    // Queues background Vorbis setup header + shared codebook table rebuild on the loader thread (no-op if cached
    // or in frame-driven mode). Main thread.
    void prewarm_vorbis_setup(int channels, int rate, uint32_t crc);
    // Pre-warms a LoadType::Streaming clip asynchronously (AudioClip.LoadAudioData): reads its header/read-ahead
    // on the loader thread and pre-opens a compact prefilled Stream on the worker thread so Play() consumes it
    // immediately with ~0 ms latency. Bounded to kMaxPrewarmedStreams (LRU evicted). Main thread.
    static constexpr size_t kMaxPrewarmedStreams = 8;
    bool prewarm_stream(const std::shared_ptr<const ClipAudio>& clip);
    // Cancels and drops any pre-warmed stream for `clip` (AudioClip.UnloadAudioData / clip destruction). Main thread.
    void cancel_prewarm(const std::shared_ptr<const ClipAudio>& clip);
    // Stops all live/paused voices (main and one-shot) playing `clip` (AudioClip.UnloadAudioData). Main thread.
    void stop_clip_voices(const std::shared_ptr<const ClipAudio>& clip);
    // Atomic single-lock prewarm status query for `clip` (avoids torn transitions between pending/failed/ready).
    enum class PrewarmStatus : uint8_t { None, Pending, Ready, Failed };
    PrewarmStatus prewarm_status(const std::shared_ptr<const ClipAudio>& clip) const;
    bool prewarm_pending(const std::shared_ptr<const ClipAudio>& clip) const {
        return prewarm_status(clip) == PrewarmStatus::Pending;
    }
    bool prewarm_ready(const std::shared_ptr<const ClipAudio>& clip) const {
        return prewarm_status(clip) == PrewarmStatus::Ready;
    }
    bool prewarm_failed(const std::shared_ptr<const ClipAudio>& clip) const {
        return prewarm_status(clip) == PrewarmStatus::Failed;
    }
    // Primes a clip that isn't read yet: the loader reads it when nothing more urgent is waiting ("Priming"
    // above). False, and nothing done, in frame-driven runs, without a loader thread, or for a clip read (or
    // queued to be primed) already. Main thread.
    bool prime_clip(const std::shared_ptr<const ClipAudio>& clip);
    // Clips primed since the last call (main thread), and over the run with the loader's time on them.
    int take_primes() { return primes_.exchange(0); }
    struct PrimeStats {
        uint64_t queued = 0, primed = 0;  // clips queued, and read keeping their start
        // Left unread because their start doesn't fit in the primes' share (their first play reads them), and of
        // those the ones read before that was known (ClipAudio::ReadTimes::no_room).
        uint64_t no_room = 0, no_room_reads = 0;
        uint64_t played_first = 0;  // read for a play while still queued to be primed
        double seconds = 0, gave_way_seconds = 0;  // the loader's reads, and its waits before them
    };
    PrimeStats prime_stats();
    static constexpr int kPrimeGapMs = 4;
    static constexpr int kPrimeQuietMs = 50;
    // The streamer and the in-memory worker look again at least this often with nothing to do.
    static constexpr int kWorkerIdleMs = 4;
    // Frames decoded per cooperative worker fill pass:
    // - Compressed streams (Vorbis/IMA ADPCM) decode in 2048-frame chunks (~3 ms stereo Vorbis on PS Vita;
    //   VorbisDecoder already buffers 128 KiB compressed windows so disk I/O stays coalesced) so Core 2
    //   workers yield promptly and never hold Core 0 behind a __malloc_lock handoff convoy.
    // - Uncompressed PCM streams keep 8192-frame reads (32 KiB stereo PCM16, ~0.02 ms CPU) to avoid
    //   quadrupling storage read syscalls on slow media.
    static constexpr int64_t kWorkerFillFrames = 8192;
    static constexpr int64_t kCompressedWorkerFillFrames = 2048;
    // A decode-once's piece between two looks at the loader's queues: 2048 frames (~3 ms on the PS Vita).
    static constexpr int64_t kDecodePieceFrames = 2048;

    // Called after each stream is opened and each clip read by the loader, on the thread that did it
    // (tracing). Set before any play, load_clip, or prime_clip.
    void set_open_hook(std::function<void(const OpenTimes&)> hook) { open_hook_ = std::move(hook); }
    // Streams opened on the main thread since the last call, and their time (OpenTimes): main thread.
    struct MainOpens {
        int opens = 0;
        double seconds = 0, file_seconds = 0;
    };
    MainOpens take_main_opens();
    // Voices that started sounding since the last call, and the longest delay among them in output
    // frames: from the clock at their Play (or their scheduled start) to their first output sample.
    void take_starts(int& starts, int64_t& delay_max_frames);
    // Clips the loader read and streams the streamer opened since the last call, and their time.
    void take_worker(int& reads, int& opens, double& seconds);
    // Voices waiting for their stream to open, at the last DSP block.
    int waiting() const { return waiting_.load(std::memory_order_relaxed); }

    // Every voice played (the first kMaxStartRecords), and when it started sounding: what the run's start delays
    // are made of (audio::shutdown sums them up). Main thread; the delays are filled in by collect(). A record
    // whose delay is still -1 sounded if start_sounded() says so: the mixer thread hands the delays back through a
    // ring it never waits on, and drops one when the ring is full (start_delays_lost() counts those).
    struct StartRecord {
        std::weak_ptr<const ClipAudio> clip;
        std::string clip_name;
        Codec clip_codec = Codec::None;
        double due = 0;               // the DSP time it was asked to start at: the clock at its Play, or its schedule
        bool first = false;           // the clip's first play
        bool oneshot = false;
        bool scheduled = false;       // a start still ahead at its Play (PlayScheduled, PlayDelayed)
        bool clip_ready = false;      // the clip was read when it was played
        bool start_cached = false;    // and its stream's first part was in memory (read-ahead, or a clip in memory)
        double delay_seconds = -1;    // from due to the first output sample; -1 if not known (start_sounded)
    };
    static constexpr size_t kMaxStartRecords = 1 << 16;
    const std::vector<StartRecord>& start_records() const { return start_records_; }
    // Record i's voice started sounding (any thread; the mixer thread sets it as the voice starts, never dropped).
    bool start_sounded(size_t i) const {
        return i < kMaxStartRecords &&
               (start_sounded_[i / 32].load(std::memory_order_acquire) >> (i % 32) & 1u) != 0;
    }
    // Delays the ring dropped (their records sounded, delay unknown), and plays past the records' cap (none kept).
    uint64_t start_delays_lost() const { return start_lost_.load(std::memory_order_relaxed); }
    uint64_t starts_unrecorded() const { return starts_unrecorded_; }

    // Mixer thread writes only. Read after render has stopped. The start index resolves the clip
    // name on the main thread even after the voice and clip have been released.
    struct UnderrunRecord {
        int64_t dsp_frame;  // block start in mixer frames
        uint64_t voice;     // arrival sequence, distinct even for repeated plays of the same clip
        uint32_t start;     // 1-based StartRecord, zero past the start record cap
        uint32_t seek;
        int64_t last_resync_dsp;  // mixer frame of last worker promotion on this stream, -1 if none
        size_t resync_available;  // clip frames after promotion catch-up, before the first resumed pull
        int64_t stream_start, cursor;
        int64_t missing_delta, missing;  // net increase and outstanding skipped input, in clip frames
        size_t available, capacity;       // ring snapshot after mixing the voice
        int clip_rate, bus;
        float dry_gain;  // target through parent faders and listener, excluding pan, ramps, sends and DSP
        Stream::Owner owner;
        bool mixer_fills;
    };
    static constexpr size_t kMaxUnderrunRecords = 256;
    const std::vector<UnderrunRecord>& underrun_records() const { return underrun_records_; }

    // Tests: a lower cap than kMaxStartRecords.
    void set_start_record_cap(size_t n) { start_record_cap_ = std::min(n, kMaxStartRecords); }
    // Tests: hooks to deterministically exercise worker handoff and mem_worker_ start failures.
    void set_streamer_scan_hook(std::function<void(bool cached_scan)> hook) {
        std::lock_guard<platform::Mutex> lock(test_hook_mutex_);
        streamer_scan_hook_ = std::move(hook);
        has_streamer_scan_hook_.store(bool(streamer_scan_hook_), std::memory_order_release);
    }
    void set_mem_worker_open_hook(std::function<void()> hook) {
        std::lock_guard<platform::Mutex> lock(test_hook_mutex_);
        mem_worker_open_hook_ = std::move(hook);
        has_mem_worker_open_hook_.store(bool(mem_worker_open_hook_), std::memory_order_release);
    }
    void set_loader_decode_step_hook(std::function<void(bool done)> hook) {
        std::lock_guard<platform::Mutex> lock(test_hook_mutex_);
        loader_decode_step_hook_ = std::move(hook);
        has_loader_decode_step_hook_.store(bool(loader_decode_step_hook_), std::memory_order_release);
    }
    RingBufferPool::Stats ring_pool_stats() const {
        return ring_pool_ ? ring_pool_->stats() : RingBufferPool::Stats{};
    }
    void set_streams_low_for_test(bool low) { streams_low_.store(low, std::memory_order_release); }
    void set_streams_critical_for_test(bool critical) { streams_critical_.store(critical, std::memory_order_release); }
    void set_mem_low_for_test(bool low) { mem_low_.store(low, std::memory_order_release); }
    void set_mem_open_pending_for_test(bool pending) { mem_open_pending_.store(pending, std::memory_order_release); }
    void set_open_pending_for_test(bool pending) { open_pending_.store(pending, std::memory_order_release); }
    size_t urgent_load_queue_size_for_test() const {
        std::lock_guard<platform::Mutex> lock(load_mutex_);
        return load_queue_.size();
    }
    void set_fail_mem_worker_starts(int count) { fail_mem_worker_starts_.store(count); }
    // Tests: force streamer_ or loader_ thread startup to fail in Mixer constructors.
    static void set_fail_worker_starts_for_tests(bool fail_streamer, bool fail_loader);
    bool cached_pending_for_test() const { return cached_pending_.load(std::memory_order_acquire); }
    bool mem_open_pending_for_test() const { return mem_open_pending_.load(std::memory_order_acquire); }
    uint64_t streamer_idle_timeouts() const { return streamer_idle_timeouts_.load(std::memory_order_acquire); }

    // --- Mixer thread -----------------------------------------------------------------------
    // Mixes `frames` stereo frames (interleaved float) into out, in whole DSP blocks (the rest
    // of a block waits for the next call).
    void render(float* out, int frames);

    // Counters for logs and tests.
    struct Stats {
        std::atomic<uint64_t> blocks{0}, voices_started{0}, voices_ended{0}, underruns{0}, virtual_blocks{0},
            stolen{0}, peak_voices{0};
        std::atomic<int64_t> start_delay_max{0};  // the run's longest start delay, output frames
    };
    const Stats& stats() const { return stats_; }

private:
    struct Voice;
    struct BusEffectState;
    struct BusTap;
    struct Bus;
    struct Command;
    struct EffectEdit;
    struct CommandBatch;
    void push(Command&& c);
    void push_now(Command&& c);
    EffectEdit& staged(int bus_id);
    void flush_bus(int bus_id);
    bool send_reaches(int from, int to) const;   // main thread
    bool mixer_reaches(int from, int to) const;  // mixer thread
    void remove_send(Bus& b, int i);
    void flush_to_main_locked();
    void queue_decode(const std::shared_ptr<const ClipAudio>& clip);
    std::shared_ptr<Stream> open_stream(const std::shared_ptr<const ClipAudio>& clip, int64_t frame, bool loop,
                                        bool* decode_flag = nullptr, bool start_silent = false);
    void mix_block(float* out);
    void mix_voice(Voice& v, float* dst, int64_t now, int n, bool audible, bool routed);
    void note_underrun(const Voice& v, int64_t now, int64_t missing_before, float volume, bool routed);
    void mix_distorted(Voice& first, float* dst, int64_t now, int n, bool routed);
    void process_buses(float* out, int n);
    // Source pitch including Doppler, times its buses up the chain, at most kMaxVoicePitch (mixer thread).
    float voice_pitch(const Voice& v) const;
    // Main-thread mirror of the bus pitch chain (for worker catch-up initialization).
    float effective_bus_pitch_main(int bus_id) const;
    static constexpr float kMaxVoicePitch = 256.0f;
    void rebuild_bus_order();
    void ensure_bus_buf(int bus_id, std::unique_ptr<float[]>& out_buf);
    void finish_voice(Voice& v);
    void retire_to_dead(Voice* v);
    void wake_reseek(Stream::Owner owner);
    float voice_bus_gain(const Voice& v) const;
    bool voice_bus_silent(const Voice& v, bool routed) const;
    float effective_audibility(const Voice& v) const;
    bool voice_better(const Voice& a, const Voice& b) const;
    void admit_voice(Voice* v);
    void apply(Command& c);
    void take_unreferenced_locked(Stream::Owner who, std::vector<std::shared_ptr<Stream>>& dead);
    void streamer_main();
    void mem_worker_main();
    bool ensure_mem_worker();
    void loader_main();
    std::shared_ptr<Stream> claim_prewarm(const std::shared_ptr<const ClipAudio>& clip, int64_t frame, bool loop);
    // Opens a stream on the owning worker; with `from_memory` false if it stopped short of the file (Stream::open).
    bool open_on_worker(Stream& s, bool from_memory, OpenTimes::Opener opener);
    bool open_prewarm_on_worker(Stream& s, bool from_memory, OpenTimes::Opener opener);
    size_t prefill() const { return size_t(config_.block) * 4; }  // the frames an open decodes
    size_t capacity_for(const ClipAudio& clip, bool mixer_decodable) const;
    bool main_alive(const Source& s) const;  // the main voice was started and hasn't ended
    double start_time(const Voice& v, int64_t now) const;
    int64_t first_output(const Voice& v, int64_t now) const;
    uint32_t record_play(const std::shared_ptr<const ClipAudio>& clip, int64_t frame, double due, bool oneshot,
                         bool scheduled, bool play_noted = false, bool count_play = true);

    MixerConfig config_;
    std::function<void(const OpenTimes&)> open_hook_;
    // Main thread.
    MainOpens main_opens_;
    std::shared_ptr<RingBufferPool> ring_pool_;
    std::vector<std::shared_ptr<Stream>> streams_;  // every live stream (owner)
    std::vector<std::shared_ptr<Stream>> collect_reports_scratch_;
    std::vector<std::shared_ptr<Stream>> collect_dead_scratch_;
    float listener_volume_ = 1;
    bool listener_paused_ = false;
    bool bus_allocated_[kMaxBuses] = {};
    // Main thread: what each bus's effect slots hold as the mixer will see them, so a reverb re-added after a clear that
    // keeps state (a snapshot changing its levels) allocates no new delay lines when the mixer keeps the old ones.
    struct BusShadow {
        int count = 0;
        bool preserve = false;
        BusEffect::Kind kind[kMaxBusEffects] = {};
        bool used[kMaxBusEffects] = {};
        int reverb_pre[kMaxBusEffects] = {};
    };
    BusShadow bus_shadow_[kMaxBuses];
    // Main thread: each bus's parent and sends as set, for refusing sends; and the open effect edits.
    struct SendShadow {
        int count = 0;
        int to[kMaxBusSends] = {};
    };
    SendShadow send_shadow_[kMaxBuses];
    int parent_shadow_[kMaxBuses] = {};
    float bus_pitch_shadow_[kMaxBuses];
    std::atomic<uint64_t> bus_pitch_gen_{0};
    std::unique_ptr<EffectEdit> staged_[kMaxBuses];
    uint64_t staged_mask_ = 0;
    // Queue (intrusive lists so the mixer thread never allocates or drops shared_ptrs).
    platform::Mutex queue_mutex_;
    CommandBatch* pending_ = nullptr;        // guarded by queue_mutex_
    CommandBatch* retired_head_ = nullptr;   // guarded by queue_mutex_; cleared/recycled by collect()
    CommandBatch* retired_tail_ = nullptr;
    CommandBatch* free_batches_ = nullptr;   // guarded by queue_mutex_; empty spare batches for push()
    size_t free_batch_count_ = 0;            // guarded by queue_mutex_
    Voice* graveyard_head_ = nullptr;        // guarded by queue_mutex_; freed by collect()
    Voice* graveyard_tail_ = nullptr;
    std::atomic<bool> collect_pending_{false};
    uint64_t last_stream_report_epoch_ = 0;
    int batch_depth_ = 0;
    std::vector<Command> batch_cmds_;
    // Mixer thread (fixed-capacity preallocated storage: never allocates or grows on render()).
    size_t voice_cap_ = 0;
    std::unique_ptr<Voice*[]> voices_;
    size_t voice_count_ = 0;
    size_t done_in_voices_ = 0;
    size_t worst_idx_ = 0;
    bool worst_valid_ = false;
    uint64_t next_voice_seq_ = 0;
    static constexpr int kMaxConcurrentReseeks = 2;
    int in_flight_reseeks_ = 0;
    int reseeks_started_ = 0;
    std::unique_ptr<Voice*[]> order_;
    size_t order_count_ = 0;
    Voice* dead_head_ = nullptr;             // retired this block, spliced to graveyard_ next block
    Voice* dead_tail_ = nullptr;
    CommandBatch* done_head_ = nullptr;      // applied this block, spliced to retired_ next block
    CommandBatch* done_tail_ = nullptr;
    std::vector<float> block_buf_;
    std::vector<float> distortion_buf_;  // one source at a time, including its one-shots
    int block_used_ = 0;  // frames of block_buf_ already handed out
    bool zone_active_ = false;  // main thread
    std::unique_ptr<Reverb> zone_;  // mixer thread
    std::unique_ptr<float[]> zone_buf_;
    std::unique_ptr<Bus[]> buses_;  // kMaxBuses slots, allocated once in Mixer()
    int bus_order_[kMaxBuses] = {};
    int bus_order_count_ = 0;
    int configured_bus_count_ = 0;
    bool bus_order_dirty_ = false;
    bool bus_has_audio_[kMaxBuses] = {};
    uint64_t bus_sidechain_mask_ = 0;
    uint64_t bus_output_silent_mask_ = 0;
    std::atomic<uint64_t> bus_cycle_mask_{0};
    std::atomic<uint64_t> sends_refused_{0};
    float master_ = 1, master_target_ = 1;
    float limiter_attenuation_ = 0.0f;
    float limiter_release_coeff_ = 0.0f;
    bool paused_all_ = false;
    std::atomic<int64_t> clock_{0};
    Stats stats_;
    std::atomic<int> frame_starts_{0};
    std::atomic<int64_t> frame_delay_max_{0};
    // Streamer (file-backed streams) and dedicated in-memory decode worker (never waits on disk I/O).
    platform::Mutex streams_mutex_;  // guards streams_
    // Notified whenever work for the streamer (file-backed streams) or the in-memory worker arrives; each sleeps on
    // its own between passes (at most kWorkerIdleMs), never on a condition variable (platform::WakeSignal).
    platform::WakeSignal streamer_wake_;
    platform::NativeThread streamer_;  // never runs managed code: not a GC thread on the Vita
    platform::Mutex mem_start_mutex_;
    platform::WakeSignal mem_wake_;
    platform::NativeThread mem_worker_;
    std::atomic<bool> mem_running_{false};
    bool mem_start_warned_ = false;  // guarded by mem_start_mutex_
    std::atomic<int> fail_mem_worker_starts_{0};
    std::atomic<bool> has_streamer_scan_hook_{false};
    std::atomic<bool> has_mem_worker_open_hook_{false};
    std::atomic<bool> has_loader_decode_step_hook_{false};
    platform::Mutex test_hook_mutex_;
    std::function<void(bool cached_scan)> streamer_scan_hook_;
    std::function<void()> mem_worker_open_hook_;
    std::function<void(bool done)> loader_decode_step_hook_;
    std::atomic<bool> quit_{false};
    // Loader.
    void upgrade_clip(const std::shared_ptr<const ClipAudio>& clip);
    mutable platform::Mutex load_mutex_;
    platform::WakeSignal load_wake_;  // notified whenever a queue below gets a clip, and at the end
    std::vector<std::shared_ptr<const ClipAudio>> load_queue_;     // Play-requested urgent loads
    std::vector<std::shared_ptr<const ClipAudio>> upgrade_queue_;  // Play-requested full-cache upgrades
    std::vector<std::weak_ptr<const ClipAudio>> decode_queue_;     // Play-requested decodes (ClipAudio::begin_decode)
    struct VorbisPrewarmKey {
        int channels = 0;
        int rate = 0;
        uint32_t crc = 0;
    };
    std::vector<VorbisPrewarmKey> vorbis_prewarm_queue_;  // background Vorbis setup rebuilds (zero disk I/O)
    struct PrewarmEntry {
        std::shared_ptr<const ClipAudio> clip;
        std::shared_ptr<Stream> stream;
        uint64_t lru = 0;
    };
    mutable platform::Mutex prewarm_mutex_;  // main-thread pool of pre-warmed streaming Streams
    std::vector<PrewarmEntry> prewarmed_;
    uint64_t prewarm_lru_ = 0;
    std::vector<std::weak_ptr<const ClipAudio>> preload_queue_;    // Low-priority creation-time / loadInBackground reads (weak so released clips drop immediately)
    struct Prime {
        int64_t length;  // the clip's declared length: the shortest first
        uint64_t order;  // then in the order queued
        std::shared_ptr<const ClipAudio> clip;
    };
    std::vector<Prime> prime_queue_;  // a heap (std::push_heap), under load_mutex_
    uint64_t prime_order_ = 0;
    PrimeStats prime_stats_;  // under load_mutex_
    std::atomic<int> primes_{0};
    platform::NativeThread loader_;  // never runs managed code either
    bool loader_running_ = false;
    // Worker figures (take_worker), and the voices waiting (mixer thread).
    std::atomic<int> worker_reads_{0}, worker_opens_{0};
    std::atomic<bool> streams_low_{false};       // a stream that plays is below half its ring (the streamer's last pass)
    std::atomic<bool> streams_critical_{false};  // a stream that plays is below a quarter of its ring (< 0.25 s)
    std::atomic<bool> mem_low_{false};           // a MemWorker stream that plays is below half its ring
    std::atomic<bool> cached_pending_{false};    // a Play made a stream whose first part is in memory (streamer_main)
    std::atomic<bool> open_pending_{false};      // a Play made a live Streamer stream waiting to open (streamer_main)
    std::atomic<bool> mem_open_pending_{false};  // a Play/load/reseek made a live MemWorker stream waiting (mem_worker_main)
    // Lock-free wake requests set by the mixer thread on worker reseek and drained on the main thread in collect().
    std::atomic<bool> reseek_wake_mem_{false};
    std::atomic<bool> reseek_wake_streamer_{false};
    std::atomic<uint64_t> streamer_idle_timeouts_{0};
    std::atomic<int64_t> worker_ns_{0};
    std::atomic<int> waiting_{0};
    // Start records (main thread), and the delays the mixer thread hands back for them (a ring it writes, collect()
    // reads; a full ring drops the figure, so the mixer never waits).
    std::vector<StartRecord> start_records_;
    std::vector<UnderrunRecord> underrun_records_;
    size_t start_record_cap_ = kMaxStartRecords;
    uint64_t starts_unrecorded_ = 0;  // plays past the cap (main thread)
    std::atomic<uint32_t> start_sounded_[kMaxStartRecords / 32] = {};  // a bit a record (mixer thread sets)
    std::atomic<uint64_t> start_lost_{0};                               // delays the full ring dropped
    static constexpr uint32_t kStartRing = 1024;
    struct StartDelay {
        uint32_t record;
        int64_t frames;
        Codec codec;
    };
    StartDelay start_ring_[kStartRing];
    std::atomic<uint32_t> start_head_{0}, start_tail_{0};
};

// Output peak limiter (0 dBFS threshold, instant attack, ~100 ms stereo-linked release).
// Tracks attenuation = (1 - gain) in float so exponential decay toward 0 converges cleanly without float32 ULP stall.
// Non-finite samples are zeroed without updating attenuation; sub-threshold samples at unity pass bit-exact.
void apply_output_limiter(float* stereo, int frames, float& attenuation, float release_coeff);

}  // namespace radical::audio
