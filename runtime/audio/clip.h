// The playable data of one AudioClip, loaded by Unity's load type. Portable C++.
//
//   DecompressOnLoad    the sound is decoded at load and kept as PCM16 in memory
//   CompressedInMemory  the sound's bytes are kept in memory and decoded per voice as it plays
//   Streaming           nothing is read at load beyond the header and the read-ahead; each voice reads the file
//
// A clip is made either with its data (load, from_pcm16) or deferred: with only the format its AudioClip
// declares, and a way to open its bank, so the data can be read later on another thread (read()). Until then
// it plays nothing: open() gives no decoder, and the mixer's voices of it wait (mixer.h).
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include "audio/decoder.h"
#include "audio/fsb5.h"
#include "core/mutex.h"

namespace radical::audio {

enum class LoadType : int32_t { DecompressOnLoad = 0, CompressedInMemory = 1, Streaming = 2 };

class ClipAudio {
public:
    ~ClipAudio();

    // `bank` is the clip's whole FSB5 bank (a file range for streaming clips). `file_seconds`, if given, gets the
    // time its reads of the bank took.
    static std::shared_ptr<ClipAudio> load(const std::string& name, std::shared_ptr<Bytes> bank, LoadType load_type,
                                           std::string* error, double* file_seconds = nullptr);
    // Wraps a pre-parsed FSB5 subsound and its payload-only Bytes slice (offset 0..sound.data_size),
    // without re-parsing or loading the rest of a multi-subsound bank.
    static std::shared_ptr<ClipAudio> from_sound(const std::string& name, const Fsb5Sound& sound,
                                                 std::shared_ptr<Bytes> sound_data, LoadType load_type,
                                                 std::string* error, double* file_seconds = nullptr);
    // Wraps already-decoded interleaved PCM16 (tests, synthetic clips). Null for 0 or more than
    // kMaxChannels channels.
    static std::shared_ptr<ClipAudio> from_pcm16(const std::string& name, std::vector<int16_t> samples, int channels,
                                                 int rate);

    // Opens the bank of a deferred clip (a file range); null and *error on failure. *file_seconds gets the open's
    // time.
    using BankOpener = std::function<std::shared_ptr<Bytes>(std::string* error, double* file_seconds)>;
    // A clip whose data read() reads later. Until then its channels, rate and length are the declared ones (the
    // AudioClip's), which the bank's replace once read. `declared_codec` (Codec::None if unknown) lets prime
    // short-circuiting distinguish fixed-bytes-per-frame PCM codecs from compressed / different-width codecs.
    static std::shared_ptr<ClipAudio> deferred(const std::string& name, LoadType load_type, int channels, int rate,
                                               int64_t samples, BankOpener open_bank,
                                               Codec declared_codec = Codec::None);
    // A deferred clip for a pre-parsed FSB5 subsound: `open_sound_data` opens only that subsound's
    // compressed payload slice, so read() never re-parses the bank header or reads other subsounds.
    static std::shared_ptr<ClipAudio> deferred_sound(const std::string& name, const Fsb5Sound& sound,
                                                     LoadType load_type, BankOpener open_sound_data);

    enum class State : int { Pending, Ready, Failed };
    State state() const { return State(state_.load(std::memory_order_acquire)); }
    bool ready() const { return state() == State::Ready; }
    // Reads a deferred clip's data, once: any thread but the mixer's. Calls after the first return its result at
    // once; a call while another thread reads it waits for that read. True if the clip has data. The failure is
    // logged once, and kept: the game's data doesn't change while it runs.
    struct ReadTimes {
        double seconds = 0, file_seconds = 0;  // the read's time, and of it the file's open and reads
        bool read = false;                     // this call read it (the file)
        bool no_room = false;  // a prime whose start doesn't fit: the clip is left unread (Pending), for a play
    };
    // With `between_reads`, a bank larger than 256 KiB is read in pieces of that size, and it is called between
    // them (the mixer's loader waits there while a voice's stream needs the disk).
    using Yield = std::function<void()>;
    // `prime_frames` > 0: a read ahead of any play (preloadAudioData; Mixer::prime_clip). A streaming clip then
    // keeps of its start only what a stream's first `prime_frames` frames need, and only within the primes' share
    // of the budget (set_read_ahead), so the clips first read at a play keep room of their own. If that doesn't
    // fit, the clip is left unread (false, times->no_room): a clip read with its header alone could never keep its
    // start, and its first play reads it, keeping its start in the shared budget as any clip read for a play. Once
    // a prime hasn't fit, a later one is left unread without a read while the share has less room than that one
    // needed (they go shortest first, and need about as much or more).
    bool read(ReadTimes* times = nullptr, const Yield& between_reads = nullptr, size_t prime_frames = 0) const;
    // For the mixer's loader: true the first time each is called (the clip is queued once for each).
    bool claim_load() const { return !load_claimed_.exchange(true, std::memory_order_acq_rel); }
    void release_load_claim() const { load_claimed_.store(false, std::memory_order_release); }
    bool load_claimed() const { return load_claimed_.load(std::memory_order_acquire); }
    bool claim_preload() const { return !preload_claimed_.exchange(true, std::memory_order_acq_rel); }
    void release_preload_claim() const { preload_claimed_.store(false, std::memory_order_release); }
    bool claim_prime() const { return !prime_claimed_.exchange(true, std::memory_order_acq_rel); }
    void set_prime_queued(bool queued) const { prime_queued_.store(queued, std::memory_order_release); }
    bool load_queued() const {
        return load_claimed_.load(std::memory_order_acquire) || preload_claimed_.load(std::memory_order_acquire) ||
               prime_queued_.load(std::memory_order_acquire);
    }
    // In-progress claim for full-cache upgrade; cleared on failure or shutdown so a later play can retry.
    bool claim_upgrade() const { return !upgrade_claimed_.exchange(true, std::memory_order_acq_rel); }
    void release_upgrade_claim() const { upgrade_claimed_.store(false, std::memory_order_release); }
    // Read ahead of any play (read with prime_frames).
    bool primed() const { return ready() && primed_; }
    // True when a primed streaming clip's entire sound fits in the played read-ahead cap and remaining budget,
    // so upgrading it on its first play promotes it to fully_cached() (and mixer_decodable() for PCM).
    bool needs_play_upgrade() const;
    // Upgrades a primed streaming clip to keep its entire sound in HeadBytes (within the read-ahead budget).
    // Thread-safe with concurrent open() calls; returns true if promoted to fully_cached().
    // Clears any upgrade claim on failure (and applies a short backoff after an I/O failure) so later plays retry.
    bool upgrade_read_ahead(const Yield& between_reads = nullptr) const;

    // Decoded once (set_decode_cache): a short compressed clip whose bytes are all in memory is decoded in full when
    // played again within kDecodeRepeatWindowSeconds, into 16-bit samples (kDecodedScale), and later opens read those
    // samples instead of running its decoder again: each sample is within half a 16-bit step (3e-5 of full scale) of
    // the decoder's float.
    // True when a play should ask for it now: the clip is read and fully in memory, Vorbis or IMA ADPCM, short
    // enough, played again within kDecodeRepeatWindowSeconds (and since any prior eviction), not decoded or claimed,
    // and not waiting out a retry.
    bool wants_decode() const;
    bool claim_decode() const { return !decode_claimed_.exchange(true, std::memory_order_acq_rel); }
    void release_decode_claim() const { decode_claimed_.store(false, std::memory_order_release); }
    bool decode_claimed() const { return decode_claimed_.load(std::memory_order_acquire); }
    // The decode in pieces, for the loader (any thread but the mixer's): begin_decode charges the budget (evicting
    // colder clips idle for kEvictIdleSeconds to make room, refusing to evict hotter clips) and makes the decoder, or
    // gives null (no room, C heap short, nothing to decode; a later play asks again). step_decode decodes up to
    // `frames` more and is true once the job is over: then the clip's opens read the samples, or, on a failure, the
    // clip stays as it was.
    class DecodeJob;
    struct DecodeJobDelete {
        void operator()(DecodeJob* job) const;
    };
    using DecodeJobPtr = std::unique_ptr<DecodeJob, DecodeJobDelete>;
    DecodeJobPtr begin_decode() const;
    static bool step_decode(DecodeJob& job, int64_t frames);
    // All of it at once (frame-driven runs, tests): true if its opens now read the decoded samples.
    bool decode_once() const;
    bool decoded() const { return decoded_ready_.load(std::memory_order_acquire); }
    // A decoded sample's value: the samples are 16-bit with full scale at 2.0 (6 dB of headroom).
    static constexpr float kDecodedScale = 2.0f / 32768.0f;
    // Quantizes float samples to 16-bit integers at kDecodedScale (NaN -> 0, +/-Inf clamped to full scale).
    static void to_decoded_pcm(const float* src, int16_t* dst, size_t count);
    // Bytes of decoded samples over all clips (at most `budget_bytes`), and clips decoded or left out for the budget.
    // A clip longer than `max_seconds` isn't decoded. A budget of 0 turns it off. The budget counts every buffer of
    // decoded samples that lives, also one a clip has let go while a voice still reads it.
    static void set_decode_cache(uint64_t budget_bytes, double max_seconds);
    // Lets the decoded samples of the coldest clips go first (lowest decayed play heat, tie-breaking least recently
    // played), until `need_bytes` are let go, and none played in the last `idle_seconds`; the clips decode again if
    // repeated again. Their memory comes back once no voice reads it. Any thread. The clips let go.
    static uint64_t evict_decoded(int64_t need_bytes, double idle_seconds);
    // When the C heap is below its reserve (set_c_heap_probe): every decoded clip not played in the last second.
    static uint64_t evict_decoded_for_heap();
    // Non-blocking, zero-allocation emergency eviction for operator new's OOM handler: uses try_lock
    // on every mutex and frees unpinned decoded PCM buffers outside all locks. Returns bytes actually freed.
    static size_t try_evict_decoded_for_oom() noexcept;
    static constexpr double kEvictIdleSeconds = 2.0;
    static constexpr double kDecodeRepeatWindowSeconds = 15.0;
    static constexpr double kDecodeHeatHalfLifeSeconds = 12.0;
    static constexpr double kDecodeAdmissionBackoffSeconds = 0.5;
    // The clip was played (main thread, via the mixer at each voice): updates recency and exponentially decayed play heat.
    void note_play() const;
    double decode_heat() const;
    struct DecodeCacheFigures {
        uint64_t used_bytes = 0, budget_bytes = 0;
        uint32_t clips = 0, no_room = 0, failed = 0, evicted = 0;
        double seconds = 0;  // the decodes' time
    };
    static DecodeCacheFigures decode_cache_figures();

    // A decoder positioned at `frame`. Null on an error (logged once per clip), or before the data is read.
    // When `mixer_decodable_out` is non-null, receives whether the exact byte snapshot bound to the returned
    // decoder is fully resident PCM (safe to decode on the real-time mixer thread).
    std::unique_ptr<Decoder> open(int64_t frame, bool* mixer_decodable_out = nullptr) const;
    // Fast-path decoder open that ONLY succeeds when the clip is ready and currently mixer-decodable
    // (either decoded once into PCM16 or fully resident PCM). Returns null immediately without
    // constructing a compressed decoder if the clip is not mixer-decodable or was concurrently evicted.
    std::unique_ptr<Decoder> open_mixer_decodable(int64_t frame) const;

    const std::string& name() const { return name_; }
    int channels() const { return ready() ? sound_.channels : declared_.channels; }
    int rate() const { return ready() ? sound_.rate : declared_.rate; }
    int64_t length() const { return ready() ? sound_.samples : declared_.samples; }
    Codec codec() const { return ready() ? original_codec_ : declared_.codec; }
    uint32_t vorbis_crc() const { return ready() ? sound_.vorbis_crc : declared_.vorbis_crc; }
    LoadType load_type() const { return load_type_; }
    // True when playing never reads a file (non-streaming clips loaded into memory).
    bool in_memory() const { return ready() && in_memory_; }
    // True when every byte of the sound is already resident in memory (either in_memory(), or a
    // streaming clip whose entire sound data fits in its read-ahead HeadBytes). Never touches disk.
    bool fully_cached() const { return ready() && fully_cached_.load(std::memory_order_acquire); }
    // True when the real-time mixer thread can decode it itself without heap allocations or heavy codec
    // work: fully resident PCM (DecompressOnLoad decodes to PCM16 at load, and short streaming PCM clips
    // whose whole sound fits in HeadBytes read straight from view()), or a compressed clip decoded once (its
    // 16-bit samples). Any other CompressedInMemory or cached Vorbis decodes on the in-memory worker thread.
    bool mixer_decodable() const {
        return decoded() || (fully_cached() && (sound_.codec == Codec::PCM8 || sound_.codec == Codec::PCM16 ||
                                                sound_.codec == Codec::PCM32 || sound_.codec == Codec::PCMFloat));
    }
    uint64_t memory_bytes() const { return in_memory() ? data_->size() : 0; }
    // The sound's bytes when they are in memory, else null. They are the bank as read, not a copy of it.
    const uint8_t* memory_data() const { return in_memory() ? data_->data() : nullptr; }
    // Bytes of a streaming clip's start kept in memory (the read-ahead), 0 for none.
    uint64_t read_ahead_bytes() const { return ready() ? head_bytes_.load(std::memory_order_acquire) : 0; }
    // Whether a stream of it from `frame` can decode its first `frames` frames from memory: the clip is read, and
    // in memory or that part is in its read-ahead (estimated from the sound's mean bytes a frame for codecs whose
    // frames aren't all one size).
    bool start_cached(int64_t frame, size_t frames) const;
    // Plays of it so far (the mixer counts each voice made, main thread): 0 for its first.
    uint32_t count_play() const {
        plays_since_evict_.fetch_add(1, std::memory_order_seq_cst);
        return plays_.fetch_add(1, std::memory_order_relaxed);
    }
    uint32_t plays() const { return plays_.load(std::memory_order_relaxed); }
    uint32_t plays_since_evict() const { return plays_since_evict_.load(std::memory_order_seq_cst); }

    // A streaming clip's first read takes its bank's header and the start of its sound in one read of up to
    // `bytes` (32 KiB by default), and keeps the sound's part, so a voice's first frames need no read of the file.
    // A read that starts in that part takes what it holds from memory and only the rest from the file.
    // At most `budget` bytes are kept over all clips (8 MiB by default). When a clip's part doesn't fit in what is
    // left, that clip keeps none: nothing is evicted (decoders read the kept bytes without a lock), and a clip's
    // part is given back only when the clip is freed. A game with more streaming clips than the budget holds keeps
    // the read-ahead of the first ones played.
    // Primes (reads with prime_frames) keep at most `prime_budget` of it (half the budget by default: 4 MiB), so
    // the clips read ahead of a play can't leave none for the clips the game plays that weren't.
    static constexpr uint64_t kHalf = UINT64_MAX;
    static void set_read_ahead(size_t bytes, uint64_t budget, uint64_t prime_budget = kHalf);
    // Bytes kept over all clips, and of them by primes.
    static uint64_t read_ahead_used();
    static uint64_t read_ahead_primed();
    // Primes, full-cache upgrades, and decode-once jobs are optional: each is left out when it would leave the
    // C heap probe (`probe`: bytes free, or -1 if unknown) below `kCHeapReserveBytes` (2 MiB on top of any
    // platform-level kernel reserve such as Vita's 48 MiB `user_reserve`), and `evict_decoded_for_heap()`
    // evicts idle decoded clips only once free headroom drops below `kCHeapEvictReserveBytes` (1 MiB) so
    // transient dips do not thrash the decode cache. A prime left out keeps the clip unread (Pending, as for
    // no room: its first play reads it); an upgrade left out keeps the clip streaming and is tried again a
    // second later. The first is logged. The engine sets platform::c_heap_free_bytes (audio.cpp; only the PS
    // Vita reports a budget); null, the default, is unknown: no check. Tests: the next `n` allocations of a
    // prime or an upgrade throw std::bad_alloc.
    static constexpr int64_t kCHeapReserveBytes = 2 * 1024 * 1024;
    static constexpr int64_t kCHeapEvictReserveBytes = 1 * 1024 * 1024;
    static void set_c_heap_probe(int64_t (*probe)());
    static void fail_allocations_for_tests(int n, int skip = 0);
    static size_t decoded_list_size_for_tests();
    // Tests: shifts last_play_ back by `seconds` to exercise repeat-window and heat-decay behaviour without sleeping.
    void age_play_for_tests(double seconds) const;

private:
    struct DropResult {
        bool dropped = false;
        uint64_t freed_bytes = 0;
    };
    ClipAudio() = default;
    double decode_heat(double now) const;
    static uint64_t evict_decoded_internal(int64_t need_bytes, double idle_seconds, double max_victim_heat,
                                           bool* declined = nullptr);
    bool publish_decoded(std::shared_ptr<Bytes> pcm, double seconds) const;
    bool decoded_evictable() const;
    DropResult drop_decoded(bool skip_if_pinned = false) const;
    void decode_heap_short() const;
    static std::shared_ptr<ClipAudio> make();  // a new clip that knows its own weak_ptr
    // Fills sound_ and data_ from the bank; false and *error on failure.
    bool load_from(const std::shared_ptr<Bytes>& bank, std::string* error, double& file_seconds,
                   const Yield& between_reads, size_t prime_frames, bool* no_room) const;
    // Fills sound_ and data_ from an already-parsed Fsb5Sound and its payload-only Bytes slice.
    bool load_sound_from(const Fsb5Sound& parsed, const std::shared_ptr<Bytes>& sound_data, std::string* error,
                         double& file_seconds, const Yield& between_reads, size_t prime_frames, bool* no_room) const;

    std::string name_;
    LoadType load_type_ = LoadType::Streaming;
    bool pre_parsed_ = false;  // true for deferred_sound(): open_bank_ yields payload slice for declared_
    Fsb5Sound declared_;       // declared format (deferred) or full parsed Fsb5Sound (deferred_sound)
    mutable BankOpener open_bank_;  // cleared in read() once settled to Ready/Failed so bank handles drop promptly
    // Written once, before state_ becomes Ready (release), and read only after (acquire);
    // streaming data_ may be swapped once by upgrade_read_ahead() under data_mutex_.
    mutable Fsb5Sound sound_;  // as played (PCM16 after decompress-on-load)
    mutable Codec original_codec_ = Codec::None;
    mutable std::shared_ptr<Bytes> data_;       // the sound's data range only (may be HeadBytes)
    mutable std::shared_ptr<Bytes> raw_slice_;  // underlying SliceBytes for streaming clips (upgrade_read_ahead)
    mutable platform::Mutex data_mutex_;             // guards streaming data_ swap vs open()
    mutable bool in_memory_ = false;
    mutable std::atomic<uint64_t> head_bytes_{0};
    mutable std::atomic<bool> fully_cached_{false};
    mutable std::atomic<int> state_{int(State::Pending)};
    mutable platform::Mutex read_mutex_;
    mutable std::atomic<bool> load_claimed_{false};
    mutable std::atomic<bool> preload_claimed_{false};
    mutable std::atomic<bool> prime_claimed_{false};
    mutable std::atomic<bool> prime_queued_{false};
    mutable std::atomic<bool> upgrade_claimed_{false};
    mutable std::atomic<double> upgrade_retry_after_{0.0};
    mutable bool primed_ = false;  // written before state_ is Ready (release), read after (acquire)
    mutable std::atomic<bool> open_failed_logged_{false};
    mutable std::atomic<uint32_t> plays_{0};
    mutable std::atomic<uint32_t> plays_since_evict_{0};
    // Decoded once: interleaved 16-bit samples (kDecodedScale).
    // decoded_lock_ guards decoded_, decoded_ready_, and decode_claimed_ transitions (platform::Mutex holds no
    // kernel object on the PS Vita). Lock order with the decoded-clips registry: g_decoded_lock -> decoded_lock_.
    mutable std::shared_ptr<Bytes> decoded_;
    mutable platform::Mutex decoded_lock_;
    mutable std::atomic<bool> decoded_ready_{false};
    mutable bool in_decoded_list_ = false;  // guarded by g_decoded_lock: prevents duplicate registry entries
    mutable std::atomic<double> heat_{0.0};  // exponentially decayed play count as of last_play_
    mutable std::atomic<double> last_play_{0.0};
    std::weak_ptr<const ClipAudio> weak_self_;  // set at creation, for the decoded clips' list
    mutable std::atomic<bool> decode_claimed_{false};
    mutable std::atomic<double> decode_retry_after_{0.0};  // after the C heap was short or admission declined
};

}  // namespace radical::audio
