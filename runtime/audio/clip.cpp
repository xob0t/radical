#include "audio/clip.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <new>

#include "audio/worker_log.h"
#include "core/log.h"
#include "core/mutex.h"

namespace radical::audio {

namespace {

std::atomic<size_t> g_read_ahead_bytes{32 * 1024};
std::atomic<int64_t> g_read_ahead_budget{8 * 1024 * 1024};
std::atomic<int64_t> g_read_ahead_used{0};
std::atomic<int64_t> g_prime_budget{4 * 1024 * 1024};
std::atomic<int64_t> g_prime_used{0};  // of g_read_ahead_used, kept by primes

// Decoded once (ClipAudio::set_decode_cache): the budget, the longest clip, and what is held.
std::atomic<int64_t> g_decode_budget{0};
std::atomic<double> g_decode_max_seconds{0.0};
std::atomic<int64_t> g_decode_used{0};
std::atomic<uint32_t> g_decode_clips{0}, g_decode_no_room{0}, g_decode_failed{0};
std::atomic<int64_t> g_decode_ns{0};
std::atomic<uint32_t> g_decode_evicted{0};

// What a prime, full-cache upgrade, or decode-once job must leave free in the C heap probe (which on Vita
// already deducts the 48 MiB kernel user_reserve): both are optional, and the streams' rings, decoders and
// the game itself still need headroom. A prime reads at most kPrimeHeapBytes (its bank's head and the start
// it keeps). Eviction uses a lower hysteresis threshold (kCHeapEvictReserveBytes) so hovering near the
// admission floor stops new optional decodes without evicting the entire decode cache in a storm.
constexpr int64_t kCHeapReserve = ClipAudio::kCHeapReserveBytes;
constexpr int64_t kCHeapEvictReserve = ClipAudio::kCHeapEvictReserveBytes;
constexpr uint64_t kPrimeHeapBytes = 64 * 1024;
int64_t heap_unknown() { return -1; }
std::atomic<int64_t (*)()> g_heap_free{&heap_unknown};
std::atomic<int> g_fail_allocations{0};  // tests: the next n allocations (after g_fail_alloc_skip) throw
std::atomic<int> g_fail_alloc_skip{0};
std::atomic<bool> g_heap_short_logged{false};

// Whether `bytes` more leave the C heap its reserve (always, where its free space isn't known).
bool heap_allows(uint64_t bytes) {
    const int64_t avail = g_heap_free.load()();
    return avail < 0 || (bytes <= uint64_t(avail) && avail - int64_t(bytes) >= kCHeapReserve);
}

// Tests' allocation failures (ClipAudio::fail_allocations_for_tests).
void maybe_fail_allocation() {
    for (int s = g_fail_alloc_skip.load(); s > 0;)
        if (g_fail_alloc_skip.compare_exchange_weak(s, s - 1)) return;
    for (int n = g_fail_allocations.load(); n > 0;)
        if (g_fail_allocations.compare_exchange_weak(n, n - 1)) throw std::bad_alloc();
}

// Once a run: a prime or an upgrade left out for the C heap's sake.
void log_heap_short(const char* what, const std::string& clip) {
    if (g_heap_short_logged.exchange(true)) return;
    const int64_t avail = g_heap_free.load()();
    AUDIO_LOG(Warn, "C heap short (%lld KiB free, %lld KiB kept in reserve): %s of clip '%s' left out; later ones are "
              "left out without a line", (long long)(avail / 1024), (long long)(kCHeapReserve / 1024), what, clip.c_str());
}

// Bytes per frame for fixed-width PCM codecs whose prime `keep` is determined by (codec, channels, frames);
// 0 for compressed / variable-bitrate codecs (e.g. Vorbis) or unknown codec (Codec::None).
int pcm_bytes_per_frame(Codec c, int channels) {
    if (channels < 1 || channels > kMaxChannels) return 0;
    int bps = 0;
    switch (c) {
        case Codec::PCM8: bps = 1; break;
        case Codec::PCM16: bps = 2; break;
        case Codec::PCM24: bps = 3; break;
        case Codec::PCM32:
        case Codec::PCMFloat: bps = 4; break;
        default: return 0;
    }
    return channels * bps;
}

// Smallest prime miss (keep bytes, frames) keyed by fixed PCM bytes-per-frame (1..kMaxChannels*4), plus
// whether any prime with keep > 0 has missed (for the room <= 0 fast path). A stereo PCM16 miss (4 B/frame)
// therefore never skips stereo PCM8 (2 B/frame), stereo Vorbis (variable bitrate), or unknown-codec clips
// that would fit in the remaining room.
constexpr int kMaxPcmBytesPerFrame = kMaxChannels * 4;
struct PrimeMissEntry {
    int64_t keep = INT64_MAX;
    int64_t frames = INT64_MAX;
};
struct PrimeMissTable {
    platform::Mutex mutex;
    bool any_miss = false;
    PrimeMissEntry by_bpf[kMaxPcmBytesPerFrame + 1];
};
PrimeMissTable& prime_miss_table() {
    static PrimeMissTable* table = new PrimeMissTable();
    return *table;
}

// A sub-range of another Bytes (the sound's data inside a bank held in memory).
class SliceBytes : public Bytes {
public:
    SliceBytes(std::shared_ptr<Bytes> base, uint64_t offset, uint64_t size)
        : base_(std::move(base)), offset_(offset), size_(size) {}
    uint64_t size() const override { return size_; }
    bool read(uint64_t offset, void* dst, size_t len) override {
        if (offset > size_ || len > size_ - offset) return false;
        return base_->read(offset_ + offset, dst, len);
    }
    bool in_memory() const override { return base_->in_memory(); }
    const uint8_t* data() const override {
        const uint8_t* d = base_->data();
        return d ? d + offset_ : nullptr;
    }
    const uint8_t* view(uint64_t offset, size_t len) const override {
        return offset <= size_ && len <= size_ - offset ? base_->view(offset_ + offset, len) : nullptr;
    }
    uint64_t memory_prefix() const override {
        const uint64_t base = base_->memory_prefix();
        return base > offset_ ? std::min(size_, base - offset_) : 0;
    }

private:
    std::shared_ptr<Bytes> base_;
    uint64_t offset_, size_;
};

// A file range whose first bytes are also kept in memory (a streaming clip's read-ahead): reads inside them are
// served from memory, and view() shows them.
class HeadBytes : public Bytes {
public:
    HeadBytes(std::shared_ptr<Bytes> base, std::vector<uint8_t> head, bool primed)
        : base_(std::move(base)), head_(std::move(head)), primed_(primed) {}
    ~HeadBytes() override {
        g_read_ahead_used.fetch_sub(int64_t(head_.size()));
        if (primed_) g_prime_used.fetch_sub(int64_t(head_.size()));
    }
    uint64_t size() const override { return base_->size(); }
    // What the read-ahead holds comes from memory, and only the rest from the file.
    bool read(uint64_t offset, void* dst, size_t len) override {
        if (offset < head_.size()) {
            const size_t mine = size_t(std::min<uint64_t>(len, head_.size() - offset));
            std::memcpy(dst, head_.data() + offset, mine);
            if (mine == len) return true;
            return base_->read(offset + mine, static_cast<uint8_t*>(dst) + mine, len - mine);
        }
        return base_->read(offset, dst, len);
    }
    bool in_memory() const override { return false; }
    const uint8_t* view(uint64_t offset, size_t len) const override {
        return offset <= head_.size() && len <= head_.size() - offset ? head_.data() + offset : nullptr;
    }
    uint64_t memory_prefix() const override { return head_.size(); }

private:
    std::shared_ptr<Bytes> base_;
    std::vector<uint8_t> head_;
    bool primed_;
};

}  // namespace

ClipAudio::~ClipAudio() = default;

std::shared_ptr<ClipAudio> ClipAudio::make() {
    auto clip = std::shared_ptr<ClipAudio>(new ClipAudio());
    clip->weak_self_ = clip;
    return clip;
}

namespace {
constexpr int64_t kDecodeChunk = 4096;
constexpr uint64_t kMaxDecodeBudgetBytes = 1024ull * 1024ull * 1024ull;  // 1 GiB cap: fits int64_t and 32-bit size_t
constexpr double kMaxDecodeSeconds = 3600.0;                             // 1 hour cap
constexpr uint32_t kMultiInstanceDecodePlays = 4;
constexpr uint64_t kMaxMultiInstanceClipBytes = 3ull * 512ull * 1024ull;  // 1.5 MiB

// The decoded samples' bytes, or 0 when the clip can't be held (over single-clip byte cap, invalid format, or overflow).
// The standard single-clip byte cap is derived from `max_sec` as stereo 48 kHz PCM16 equivalent so mono and lower-rate
// clips qualify by actual decoded memory footprint. High-fanout clips (plays_since_evict >= 4) may exceed the standard
// cap up to min(budget / 16, 1.5 MiB) so hot medium SFX share one PCM buffer without letting giant multi-megabyte
// ambient/loop clips burn worker CPU and evict shorter combat SFX.
uint64_t decoded_size(int channels, int rate, int64_t frames, uint32_t plays_since_evict) {
    if (channels < 1 || channels > kMaxChannels || rate <= 0 || rate > kMaxSampleRate || frames <= 0) return 0;
    const double max_sec = g_decode_max_seconds.load(std::memory_order_relaxed);
    if (!std::isfinite(max_sec) || max_sec <= 0.0) return 0;
    const uint64_t frame_bytes = uint64_t(channels) * sizeof(int16_t);
    if (uint64_t(frames) > kMaxDecodeBudgetBytes / frame_bytes) return 0;
    const uint64_t bytes = uint64_t(frames) * frame_bytes;
    const double std_cap_d = max_sec * 48000.0 * 4.0;
    uint64_t cap = std_cap_d >= double(kMaxDecodeBudgetBytes) ? kMaxDecodeBudgetBytes : uint64_t(std_cap_d);
    if (plays_since_evict >= kMultiInstanceDecodePlays) {
        const int64_t budget = g_decode_budget.load(std::memory_order_relaxed);
        if (budget > 0) {
            const uint64_t multi_cap = std::min<uint64_t>(uint64_t(budget) / 16, kMaxMultiInstanceClipBytes);
            cap = std::max(cap, multi_cap);
        }
    }
    if (bytes > cap) return 0;
    return bytes;
}

// A clip's decoded samples. Charged to the budget for as long as they live: a clip evicted while a voice still reads
// them keeps them charged until that voice lets them go.
class DecodedBytes final : public MemoryBytes {
public:
    DecodedBytes(std::vector<uint8_t> bytes, uint64_t charged) : MemoryBytes(std::move(bytes)), charged_(charged) {}
    ~DecodedBytes() override { g_decode_used.fetch_sub(int64_t(charged_)); }

private:
    uint64_t charged_;
};

// The clips holding decoded samples, for eviction (any thread; platform::Mutex holds no kernel object on the
// PS Vita). Never destroy a shared_ptr<ClipAudio> or shared_ptr<Bytes> while holding g_decoded_lock or
// decoded_lock_. Lock order: g_decoded_lock -> decoded_lock_.
platform::Mutex g_decoded_lock;
std::vector<std::weak_ptr<const ClipAudio>>* g_decoded_clips = new std::vector<std::weak_ptr<const ClipAudio>>();
}  // namespace

// Decoded once, a clip's samples are kept as 16-bit integers with 6 dB of headroom (full scale at 2.0), so a
// decoder's overshoot past 1.0 isn't clipped: half a float clip's memory, the rounding at -96 dB of full scale
// (ClipAudio::kDecodedScale). Non-finite samples are guarded against UB (NaN -> 0, +/-Inf -> full scale).
void ClipAudio::to_decoded_pcm(const float* src, int16_t* dst, size_t count) {
    for (size_t i = 0; i < count; i++) {
        const float s = src[i];
        if (!std::isfinite(s)) {
            dst[i] = std::isnan(s) ? 0 : (s > 0.0f ? int16_t(32767) : int16_t(-32768));
            continue;
        }
        const float v = std::nearbyint(s * (1.0f / ClipAudio::kDecodedScale));
        if (std::isnan(v)) {
            dst[i] = 0;
        } else {
            dst[i] = int16_t(std::clamp(v, -32768.0f, 32767.0f));
        }
    }
}

void ClipAudio::set_decode_cache(uint64_t budget_bytes, double max_seconds) {
    const uint64_t clamped_budget = std::min<uint64_t>(budget_bytes, kMaxDecodeBudgetBytes);
    const double clamped_secs =
        (std::isfinite(max_seconds) && max_seconds > 0.0) ? std::min(max_seconds, kMaxDecodeSeconds) : 0.0;
    g_decode_budget.store(int64_t(clamped_budget));
    g_decode_max_seconds.store(clamped_secs);
}

ClipAudio::DecodeCacheFigures ClipAudio::decode_cache_figures() {
    DecodeCacheFigures f;
    f.used_bytes = uint64_t(std::max<int64_t>(0, g_decode_used.load()));
    f.budget_bytes = uint64_t(std::max<int64_t>(0, g_decode_budget.load()));
    f.clips = g_decode_clips.load();
    f.no_room = g_decode_no_room.load();
    f.failed = g_decode_failed.load();
    f.evicted = g_decode_evicted.load();
    f.seconds = double(g_decode_ns.load()) * 1e-9;
    return f;
}

bool ClipAudio::wants_decode() const {
    if (decoded_ready_.load(std::memory_order_acquire) || decode_claimed_.load(std::memory_order_acquire)) return false;
    const uint32_t plays = plays_since_evict_.load(std::memory_order_relaxed);
    if (plays == 0 || !fully_cached()) return false;
    const double now = now_seconds();
    const double retry_at = decode_retry_after_.load(std::memory_order_acquire);
    if (retry_at > 0.0 && now < retry_at) return false;
    // Require a recent repeat so cold clips played once long ago (or once after eviction) don't churn the cache.
    const double lp = last_play_.load(std::memory_order_acquire);
    if (lp > 0.0 && now - lp > kDecodeRepeatWindowSeconds) return false;
    // Only the compressed codecs a decoder runs on: PCM is read from memory already, and other codecs aren't decoded.
    if (sound_.codec != Codec::Vorbis && sound_.codec != Codec::IMAADPCM) return false;
    const int64_t budget = g_decode_budget.load(std::memory_order_relaxed);
    const uint64_t bytes = decoded_size(sound_.channels, sound_.rate, sound_.samples, plays);
    return budget > 0 && bytes > 0 && bytes <= uint64_t(budget);
}

void ClipAudio::note_play() const {
    const double now = now_seconds();
    const double prev = last_play_.load(std::memory_order_relaxed);
    const double old_heat = heat_.load(std::memory_order_relaxed);
    const double dt = prev > 0.0 ? std::max(0.0, now - prev) : 0.0;
    const double decayed = prev > 0.0 ? old_heat * std::exp2(-dt / kDecodeHeatHalfLifeSeconds) : 0.0;
    const double next = std::min((std::isfinite(decayed) && decayed > 0.0 ? decayed : 0.0) + 1.0, 1e6);
    // Store heat_ before release-storing last_play_ so readers acquiring last_play_ never observe a newer timestamp
    // paired with stale heat_.
    heat_.store(next, std::memory_order_relaxed);
    last_play_.store(now, std::memory_order_release);
}

double ClipAudio::decode_heat(double now) const {
    const double lp = last_play_.load(std::memory_order_acquire);
    const double h = heat_.load(std::memory_order_relaxed);
    if (lp <= 0.0 || h <= 0.0) return 0.0;
    const double dt = std::max(0.0, now - lp);
    const double v = h * std::exp2(-dt / kDecodeHeatHalfLifeSeconds);
    return std::isfinite(v) && v > 0.0 ? v : 0.0;
}

double ClipAudio::decode_heat() const { return decode_heat(now_seconds()); }

void ClipAudio::age_play_for_tests(double seconds) const {
    const double lp = last_play_.load(std::memory_order_acquire);
    if (lp <= 0.0 || !std::isfinite(seconds)) return;
    last_play_.store(std::max(1e-6, lp - seconds), std::memory_order_release);
}

// A clip's decode, in pieces: the loader decodes one piece at a time, and a play's read waiting goes first.
// Holds a strong shared_ptr to its ClipAudio so lifetime is guaranteed regardless of caller local order.
class ClipAudio::DecodeJob {
public:
    DecodeJob(std::shared_ptr<const ClipAudio> clip, uint64_t bytes, std::unique_ptr<Decoder> decoder)
        : clip_(std::move(clip)), bytes_(bytes), decoder_(std::move(decoder)) {}
    ~DecodeJob() {
        if (!published_) {
            g_decode_used.fetch_sub(int64_t(bytes_));  // the samples never made it: their charge goes
            if (!over_ && !clip_->decoded()) clip_->release_decode_claim();
        }
    }
    DecodeJob(const DecodeJob&) = delete;
    DecodeJob& operator=(const DecodeJob&) = delete;

    // Decodes up to `frames` more. True when the job is over: done (published) or failed.
    bool step(int64_t frames) {
        if (over_) return true;
        const double t_start = now_seconds();
        const int channels = clip_->sound_.channels;
        const int64_t total = clip_->sound_.samples;
        try {
            if (buf_.empty()) {
                maybe_fail_allocation();
                buf_.resize(size_t(bytes_));
                chunk_.resize(size_t(kDecodeChunk) * size_t(channels));
            }
            int16_t* out = reinterpret_cast<int16_t*>(buf_.data());
            for (int64_t left = frames; left > 0 && done_ < total;) {
                const int64_t n = decoder_->read(chunk_.data(), std::min({total - done_, kDecodeChunk, left}));
                if (n <= 0) {
                    ended_ = true;  // the data ended early, or an error
                    break;
                }
                ClipAudio::to_decoded_pcm(chunk_.data(), out + done_ * channels, size_t(n) * size_t(channels));
                done_ += n;
                left -= n;
            }
        } catch (const std::bad_alloc&) {
            clip_->decode_heap_short();
            return over_ = true;
        }
        seconds_ += now_seconds() - t_start;
        if (done_ < total && !ended_) return false;  // more to come
        over_ = true;
        // A sound the decoder gives fewer frames of than it declares (or an error) plays as it did, from its decoder.
        if (done_ != total || decoder_->failed() || decoder_->packet_errors() > 0) {
            g_decode_failed.fetch_add(1);
            clip_->decode_retry_after_.store(now_seconds() + 60.0, std::memory_order_release);
            clip_->release_decode_claim();
            return true;
        }
        std::shared_ptr<DecodedBytes> pcm;
        try {
            maybe_fail_allocation();
            pcm = std::make_shared<DecodedBytes>(std::move(buf_), bytes_);
        } catch (const std::bad_alloc&) {
            clip_->decode_heap_short();
            return true;
        }
        // Ownership of `bytes_` in g_decode_used now belongs to `pcm` (~DecodedBytes refunds it).
        published_ = true;
        clip_->publish_decoded(std::move(pcm), seconds_);
        return true;
    }

private:
    std::shared_ptr<const ClipAudio> clip_;
    uint64_t bytes_;
    std::unique_ptr<Decoder> decoder_;
    std::vector<uint8_t> buf_;
    std::vector<float> chunk_;
    int64_t done_ = 0;
    double seconds_ = 0;  // the decode's own time (the loader's other work between pieces left out)
    bool over_ = false, published_ = false, ended_ = false;
};

void ClipAudio::decode_heap_short() const {
    log_heap_short("decoding once", name_);
    g_decode_no_room.fetch_add(1);
    decode_retry_after_.store(now_seconds() + 1.0, std::memory_order_release);
    decode_claimed_.store(false, std::memory_order_release);
}

ClipAudio::DecodeJobPtr ClipAudio::begin_decode() const {
    if (decoded_ready_.load(std::memory_order_acquire)) return nullptr;
    auto release_claim = [this]() { decode_claimed_.store(false, std::memory_order_release); };
    if (!fully_cached()) {
        release_claim();
        return nullptr;
    }
    if (sound_.codec != Codec::Vorbis && sound_.codec != Codec::IMAADPCM) {
        release_claim();
        return nullptr;
    }
    const uint64_t bytes =
        decoded_size(sound_.channels, sound_.rate, sound_.samples, plays_since_evict_.load(std::memory_order_relaxed));
    if (bytes == 0) {
        release_claim();
        return nullptr;
    }
    std::shared_ptr<const ClipAudio> self = weak_self_.lock();
    if (!self) {
        release_claim();
        return nullptr;
    }
    // Room in the budget, made by evicting clips no voice has played for a while; else a later play asks again.
    const int64_t budget = g_decode_budget.load();
    if (budget <= 0 || bytes > uint64_t(budget)) {
        g_decode_no_room.fetch_add(1);
        decode_retry_after_.store(now_seconds() + kEvictIdleSeconds, std::memory_order_release);
        release_claim();
        return nullptr;
    }
    const int64_t used_now = g_decode_used.load();
    bool admission_declined = false;
    if (used_now > budget - int64_t(bytes)) {
        const double my_heat = decode_heat(now_seconds());
        evict_decoded_internal(used_now - (budget - int64_t(bytes)), kEvictIdleSeconds, my_heat, &admission_declined);
    }
    const int64_t prev_used = g_decode_used.fetch_add(int64_t(bytes));
    const int64_t cur_budget = g_decode_budget.load();
    if (cur_budget < int64_t(bytes) || prev_used > cur_budget - int64_t(bytes)) {
        g_decode_used.fetch_sub(int64_t(bytes));
        g_decode_no_room.fetch_add(1);
        const double backoff = admission_declined ? kDecodeAdmissionBackoffSeconds : kEvictIdleSeconds;
        decode_retry_after_.store(now_seconds() + backoff, std::memory_order_release);
        release_claim();
        return nullptr;
    }
    struct BudgetGuard {
        int64_t bytes = 0;
        bool active = true;
        ~BudgetGuard() {
            if (active) g_decode_used.fetch_sub(bytes);
        }
    } budget_guard{int64_t(bytes), true};
    if (!heap_allows(bytes)) {
        decode_heap_short();
        return nullptr;
    }
    // Without data_mutex_: once a clip is fully cached its data_ is never set again (a streaming clip's upgrade sets it
    // before fully_cached_, both under data_mutex_ and with a release, which fully_cached() acquires), and copying a
    // shared_ptr that only other copies read is safe.
    std::shared_ptr<Bytes> data = data_;
    std::unique_ptr<Decoder> d;
    try {
        maybe_fail_allocation();
        d = make_decoder(sound_, std::move(data), nullptr);
    } catch (const std::bad_alloc&) {
        decode_heap_short();
        return nullptr;
    }
    if (!d) {
        g_decode_failed.fetch_add(1);
        decode_retry_after_.store(now_seconds() + 60.0, std::memory_order_release);
        release_claim();
        return nullptr;
    }
    try {
        maybe_fail_allocation();
        DecodeJobPtr job(new DecodeJob(std::move(self), bytes, std::move(d)));
        budget_guard.active = false;
        return job;
    } catch (const std::bad_alloc&) {
        decode_heap_short();
        return nullptr;
    }
}

bool ClipAudio::step_decode(DecodeJob& job, int64_t frames) { return job.step(frames); }

void ClipAudio::DecodeJobDelete::operator()(DecodeJob* job) const { delete job; }

bool ClipAudio::decode_once() const {
    if (decoded_ready_.load(std::memory_order_acquire)) return true;
    DecodeJobPtr job = begin_decode();
    if (!job) return false;
    while (!job->step(kDecodeChunk)) {
    }
    job.reset();
    return decoded_ready_.load(std::memory_order_acquire);
}

bool ClipAudio::publish_decoded(std::shared_ptr<Bytes> pcm, double seconds) const {
    if (!pcm) return false;
    const uint64_t bytes = pcm->size();
    std::shared_ptr<const ClipAudio> self = weak_self_.lock();
    if (!self) {
        release_decode_claim();
        return false;
    }
    std::shared_ptr<Bytes> old_pcm;
    bool pushed = true;
    {
        std::lock_guard<platform::Mutex> list_lock(g_decoded_lock);
        if (!in_decoded_list_) {
            try {
                maybe_fail_allocation();
                g_decoded_clips->push_back(self);
                in_decoded_list_ = true;
            } catch (const std::bad_alloc&) {
                pushed = false;
            }
        }
        if (pushed) {
            std::lock_guard<platform::Mutex> clip_lock(decoded_lock_);
            old_pcm = std::move(decoded_);
            decoded_ = std::move(pcm);
            decoded_ready_.store(true, std::memory_order_release);
        }
    }
    // `self`, `old_pcm`, and (when !pushed) `pcm` are destroyed outside both locks.
    if (!pushed) {
        decode_heap_short();
        return false;
    }
    g_decode_clips.fetch_add(1);
    g_decode_ns.fetch_add(int64_t(seconds * 1e9));
    AUDIO_LOG(Info, "clip '%s' decoded once: %lld frames, %d ch, %llu KiB, in %.1f ms", name_.c_str(),
              (long long)sound_.samples, sound_.channels, (unsigned long long)(bytes / 1024), seconds * 1000);
    return true;
}

bool ClipAudio::decoded_evictable() const {
    std::lock_guard<platform::Mutex> lock(decoded_lock_);
    return decoded_ != nullptr && decoded_.use_count() == 1;
}

ClipAudio::DropResult ClipAudio::drop_decoded(bool skip_if_pinned) const {
    DropResult res;
    std::shared_ptr<Bytes> gone;
    uint64_t bytes = 0;
    {
        std::lock_guard<platform::Mutex> lock(decoded_lock_);
        if (!decoded_) return res;
        if (skip_if_pinned && decoded_.use_count() > 1) return res;
        bytes = decoded_->size();
        decoded_ready_.store(false, std::memory_order_release);
        gone = std::move(decoded_);
        decoded_.reset();
        // Reset plays_since_evict_ so an evicted clip must repeat again within kDecodeRepeatWindowSeconds
        // rather than re-entering immediately on its next single play.
        plays_since_evict_.store(0, std::memory_order_relaxed);
        // Transition decoded_, decoded_ready_, and decode_claimed_ atomically under decoded_lock_ so a
        // concurrent play/re-decode cannot observe decoded_ready_==false before decode_claimed_ resets.
        decode_claimed_.store(false, std::memory_order_release);
    }
    // Destroy `gone` outside decoded_lock_. The weak_ptr probe tells us with certainty whether this drop
    // actually freed the DecodedBytes (reclaiming `bytes` from g_decode_used) or an active voice still pins it.
    std::weak_ptr<Bytes> probe = gone;
    gone.reset();
    res.dropped = true;
    res.freed_bytes = probe.expired() ? bytes : 0;
    g_decode_evicted.fetch_add(1);
    return res;
}

uint64_t ClipAudio::evict_decoded(int64_t need_bytes, double idle_seconds) {
    return evict_decoded_internal(need_bytes, idle_seconds, -1.0, nullptr);
}

uint64_t ClipAudio::evict_decoded_internal(int64_t need_bytes, double idle_seconds, double max_victim_heat,
                                           bool* declined) {
    if (need_bytes <= 0) return 0;
    // The decoded clips, coldest (lowest decayed play heat, tie-breaking least recently played) first; those played
    // within `idle_seconds` stay. When `max_victim_heat >= 0`, only clips no hotter than the incoming clip may be
    // evicted, and nothing is dropped unless colder idle clips can cover `need_bytes` (prevents cold bursts from
    // partially or wholly thrashing hot combat SFX).
    // Never destroy a shared_ptr<ClipAudio> while holding g_decoded_lock, and never throw std::bad_alloc.
    // Snapshot heat and last_play once before sorting: main thread mutates both concurrently in note_play(),
    // and std::sort requires a stable strict weak ordering.
    struct EvictEntry {
        std::shared_ptr<const ClipAudio> clip;
        double heat = 0.0;
        double last_play = 0.0;
        uint64_t bytes = 0;
    };
    std::vector<EvictEntry> held;
    bool oom = false;
    {
        std::lock_guard<platform::Mutex> lock(g_decoded_lock);
        auto& v = *g_decoded_clips;
        try {
            if (!v.empty()) {
                maybe_fail_allocation();
                held.reserve(v.size());
            }
        } catch (const std::bad_alloc&) {
            oom = true;
        }
        if (!oom) {
            size_t w = 0;
            for (size_t r = 0; r < v.size(); r++) {
                if (auto c = v[r].lock()) {
                    if (c->decoded()) {
                        if (w != r) v[w] = std::move(v[r]);
                        w++;
                    } else {
                        c->in_decoded_list_ = false;
                    }
                    const uint64_t b = (c->sound_.samples > 0 && c->sound_.channels > 0)
                                           ? uint64_t(c->sound_.samples) * uint64_t(c->sound_.channels) * sizeof(int16_t)
                                           : 0;
                    held.push_back({std::move(c), 0.0, 0.0, b});  // noexcept: capacity >= v.size()
                }
            }
            v.resize(w);
        }
    }
    const double now = now_seconds();
    uint64_t evicted = 0;
    if (!oom) {
        held.erase(std::remove_if(held.begin(), held.end(),
                                  [](const EvictEntry& e) { return !e.clip->decoded(); }),
                   held.end());
        for (EvictEntry& e : held) {
            e.last_play = e.clip->last_play_.load(std::memory_order_acquire);
            e.heat = e.clip->decode_heat(now);
        }
        std::sort(held.begin(), held.end(), [](const EvictEntry& a, const EvictEntry& b) {
            if (a.heat != b.heat) return a.heat < b.heat;
            return a.last_play < b.last_play;
        });
        if (max_victim_heat >= 0.0) {
            uint64_t eligible_bytes = 0;
            for (const auto& e : held) {
                if (e.heat > max_victim_heat) break;
                if (now - e.clip->last_play_.load(std::memory_order_relaxed) < idle_seconds) continue;
                if (!e.clip->decoded_evictable()) continue;
                eligible_bytes += e.bytes;
                if (eligible_bytes >= uint64_t(need_bytes)) break;
            }
            if (eligible_bytes < uint64_t(need_bytes)) {
                if (declined) *declined = true;
                return 0;
            }
        }
        for (const auto& e : held) {
            if (need_bytes <= 0) break;
            if (max_victim_heat >= 0.0 && e.heat > max_victim_heat) break;
            if (now - e.clip->last_play_.load(std::memory_order_relaxed) < idle_seconds) continue;
            const DropResult r = e.clip->drop_decoded(/*skip_if_pinned=*/max_victim_heat >= 0.0);
            if (r.dropped) {
                if (r.freed_bytes > 0)
                    need_bytes -= int64_t(std::min<uint64_t>(r.freed_bytes, uint64_t(INT64_MAX)));
                evicted++;
            }
        }
        return evicted;
    }
    if (max_victim_heat >= 0.0) {
        // Under C-heap pressure during admission, decline rather than arbitrarily evicting hot clips.
        if (declined) *declined = true;
        return 0;
    }
    // Zero-allocation fallback on low C heap (unconditional eviction): process g_decoded_clips in fixed stack batches
    // so we can still free memory without allocating or destroying any shared_ptr under g_decoded_lock.
    constexpr size_t kBatch = 32;
    std::shared_ptr<const ClipAudio> batch[kBatch];
    size_t cursor = 0;
    while (need_bytes > 0) {
        size_t count = 0;
        bool done = false;
        {
            std::lock_guard<platform::Mutex> lock(g_decoded_lock);
            auto& v = *g_decoded_clips;
            while (cursor < v.size() && count < kBatch) {
                if (auto c = v[cursor].lock()) {
                    if (!c->decoded()) {
                        c->in_decoded_list_ = false;
                        v[cursor].reset();
                    }
                    batch[count++] = std::move(c);
                }
                cursor++;
            }
            if (cursor >= v.size()) {
                // Compact expired/reset entries without locking any shared_ptr.
                size_t w = 0;
                for (size_t r = 0; r < v.size(); r++) {
                    if (!v[r].expired()) {
                        if (w != r) v[w] = std::move(v[r]);
                        w++;
                    }
                }
                v.resize(w);
                done = true;
            }
        }
        for (size_t i = 0; i < count; i++) {
            const auto& c = batch[i];
            if (need_bytes > 0 && c->decoded() &&
                now - c->last_play_.load(std::memory_order_relaxed) >= idle_seconds) {
                const DropResult r = c->drop_decoded();
                if (r.dropped) {
                    if (r.freed_bytes > 0)
                        need_bytes -= int64_t(std::min<uint64_t>(r.freed_bytes, uint64_t(INT64_MAX)));
                    evicted++;
                }
            }
            batch[i].reset();
        }
        if (done) break;
    }
    return evicted;
}

size_t ClipAudio::decoded_list_size_for_tests() {
    std::lock_guard<platform::Mutex> lock(g_decoded_lock);
    return g_decoded_clips->size();
}

uint64_t ClipAudio::evict_decoded_for_heap() {
    const int64_t avail = g_heap_free.load()();
    if (avail < 0 || avail >= kCHeapEvictReserve || g_decode_used.load() <= 0) return 0;
    // Short of C heap: every decoded clip goes that no voice played in the last second; what voices still read goes
    // when they end.
    const uint64_t n = evict_decoded(INT64_MAX, 1.0);
    if (n) AUDIO_LOG(Info, "C heap short (%lld KiB free): %llu decoded clips let go", (long long)(avail / 1024),
                     (unsigned long long)n);
    return n;
}

size_t ClipAudio::try_evict_decoded_for_oom() noexcept {
    if (g_decode_used.load(std::memory_order_relaxed) <= 0) return 0;
    constexpr size_t kBatch = 32;
    std::shared_ptr<const ClipAudio> batch[kBatch];
    size_t cursor = 0;
    size_t total_freed = 0;
    for (;;) {
        size_t count = 0;
        bool done = false;
        {
            std::unique_lock<platform::Mutex> lock(g_decoded_lock, std::try_to_lock);
            if (!lock.owns_lock()) break;
            auto& v = *g_decoded_clips;
            while (cursor < v.size() && count < kBatch) {
                if (auto c = v[cursor].lock()) {
                    if (!c->decoded()) {
                        c->in_decoded_list_ = false;
                        v[cursor].reset();
                    }
                    // Always destroy shared_ptr<const ClipAudio> outside g_decoded_lock.
                    batch[count++] = std::move(c);
                }
                cursor++;
            }
            if (cursor >= v.size()) {
                size_t w = 0;
                for (size_t r = 0; r < v.size(); r++) {
                    if (!v[r].expired()) {
                        if (w != r) v[w] = std::move(v[r]);
                        w++;
                    }
                }
                v.resize(w);
                done = true;
            }
        }
        for (size_t i = 0; i < count; i++) {
            const auto& c = batch[i];
            if (c->decoded()) {
                std::shared_ptr<Bytes> gone;
                uint64_t bytes = 0;
                {
                    std::unique_lock<platform::Mutex> clip_lock(c->decoded_lock_, std::try_to_lock);
                    if (clip_lock.owns_lock() && c->decoded_) {
                        bytes = c->decoded_->size();
                        c->decoded_ready_.store(false, std::memory_order_release);
                        gone = std::move(c->decoded_);
                        c->decoded_.reset();
                        c->plays_since_evict_.store(0, std::memory_order_relaxed);
                        c->decode_claimed_.store(false, std::memory_order_release);
                    }
                }
                if (gone) {
                    std::weak_ptr<Bytes> probe = gone;
                    gone.reset();
                    g_decode_evicted.fetch_add(1, std::memory_order_relaxed);
                    if (probe.expired()) total_freed += size_t(bytes);
                }
            }
            batch[i].reset();
        }
        if (done) break;
    }
    return total_freed;
}

void ClipAudio::set_read_ahead(size_t bytes, uint64_t budget, uint64_t prime_budget) {
    g_read_ahead_bytes.store(bytes);
    g_read_ahead_budget.store(int64_t(budget));
    g_prime_budget.store(int64_t(std::min(budget, prime_budget == kHalf ? budget / 2 : prime_budget)));
    PrimeMissTable& t = prime_miss_table();
    std::lock_guard<platform::Mutex> lock(t.mutex);
    t.any_miss = false;
    for (PrimeMissEntry& e : t.by_bpf) e = PrimeMissEntry{};
}

void ClipAudio::set_c_heap_probe(int64_t (*probe)()) {
    g_heap_free.store(probe ? probe : &heap_unknown);
}
void ClipAudio::fail_allocations_for_tests(int n, int skip) {
    g_fail_alloc_skip.store(std::max(0, skip));
    g_fail_allocations.store(std::max(0, n));
}

uint64_t ClipAudio::read_ahead_used() { return uint64_t(std::max<int64_t>(0, g_read_ahead_used.load())); }
uint64_t ClipAudio::read_ahead_primed() { return uint64_t(std::max<int64_t>(0, g_prime_used.load())); }

namespace {

void set_oom_error(std::string* error, size_t prime_frames, bool* no_room) noexcept {
    if (prime_frames > 0 && no_room) *no_room = true;
    if (!error) return;
    try {
        *error = "out of memory";
    } catch (...) {
        error->clear();
    }
}

// With `between_reads` a large read is made in pieces, and it is called between them.
bool read_chunked(Bytes& src, uint64_t offset, void* dst, size_t len, double& file_seconds,
                  const ClipAudio::Yield& between_reads) {
    constexpr size_t kPiece = 256 * 1024;
    for (size_t done = 0; done < len;) {
        if (done > 0 && between_reads) between_reads();
        const size_t n = between_reads ? std::min(kPiece, len - done) : len - done;
        const double t0 = now_seconds();
        const bool ok = src.read(offset + done, static_cast<uint8_t*>(dst) + done, n);
        file_seconds += now_seconds() - t0;
        if (!ok) return false;
        done += n;
    }
    return true;
}

// Primes only keep the stream's prefill (~16 KiB for stereo PCM16), so avoid reading a large
// played-clip read-ahead (e.g. 128 KiB) only to discard most of it during background priming.
uint64_t desired_read_ahead(size_t prime_frames) {
    const uint64_t read_ahead = g_read_ahead_bytes.load();
    return prime_frames > 0 ? std::min<uint64_t>(read_ahead, 32 * 1024) : read_ahead;
}

struct ReadAheadBudgetGuard {
    int64_t bytes = 0;
    bool primed = false;
    bool active = false;
    ~ReadAheadBudgetGuard() {
        if (!active) return;
        g_read_ahead_used.fetch_sub(bytes);
        if (primed) g_prime_used.fetch_sub(bytes);
    }
    void arm(uint64_t keep, bool is_primed) {
        bytes = int64_t(keep);
        primed = is_primed;
        active = keep > 0;
    }
    void release() { active = false; }
};

// Computes how many streaming read-ahead bytes to keep (capped by `max_keep` and, for primes, the
// first `prime_frames` estimate) and reserves them in g_read_ahead_used / g_prime_used via `guard`.
// Returns false only when a prime did not fit (sets *no_room = true and records the prime miss).
bool reserve_read_ahead(const Fsb5Sound& s, uint64_t max_keep, size_t prime_frames, ReadAheadBudgetGuard& guard,
                        bool* no_room) {
    uint64_t keep = max_keep;
    if (prime_frames > 0 && s.samples > 0) {
        // A prime keeps what a stream's first part needs: exact for fixed-width PCM (frames * bytes per frame,
        // ignoring any trailing bank padding); for the other codecs, the sound's mean bytes a frame with a
        // quarter more, and 4 KiB for the packets that straddle the end.
        const int bpf = pcm_bytes_per_frame(s.codec, s.channels);
        const uint64_t frames = uint64_t(std::min<int64_t>(s.samples, int64_t(prime_frames)));
        const uint64_t need =
            bpf > 0 ? frames * uint64_t(bpf)
                    : uint64_t(std::ceil(double(frames) * (double(s.data_size) / double(s.samples)) * 1.25) + 4096.0);
        keep = std::min<uint64_t>(keep, need);
    }
    bool fits = keep > 0 && g_read_ahead_used.fetch_add(int64_t(keep)) + int64_t(keep) <= g_read_ahead_budget.load();
    if (fits && prime_frames > 0 && g_prime_used.fetch_add(int64_t(keep)) + int64_t(keep) > g_prime_budget.load()) {
        g_prime_used.fetch_sub(int64_t(keep));
        fits = false;
    }
    if (!fits && keep > 0) g_read_ahead_used.fetch_sub(int64_t(keep));
    if (!fits && prime_frames > 0) {
        // A prime that can't keep the start: nothing of it stays, so its first play reads it as any other.
        // Record any_miss (for room <= 0) and, for fixed-width PCM codecs, the smallest positive miss per
        // bytes-per-frame so larger clips never skip smaller-width PCM or compressed clips that would fit.
        if (keep > 0) {
            const int bpf = pcm_bytes_per_frame(s.codec, s.channels);
            const int64_t missed_frames = s.samples > 0 ? std::min<int64_t>(s.samples, int64_t(prime_frames)) : 0;
            PrimeMissTable& t = prime_miss_table();
            std::lock_guard<platform::Mutex> lock(t.mutex);
            t.any_miss = true;
            if (bpf > 0 && missed_frames > 0) {
                const int64_t miss_keep = std::min<int64_t>(int64_t(keep), missed_frames * int64_t(bpf));
                PrimeMissEntry& e = t.by_bpf[bpf];
                if (miss_keep < e.keep || (miss_keep == e.keep && missed_frames < e.frames)) {
                    e.keep = miss_keep;
                    e.frames = missed_frames;
                }
            }
        }
        if (no_room) *no_room = true;
        return false;
    }
    if (fits) guard.arm(keep, prime_frames > 0);
    return true;
}

// Decode now, keep PCM16 (as FMOD does for decompressed samples): straight into the buffer kept, and
// the compressed bank is let go as soon as it is decoded. Enforces the 64 MiB cap without integer
// overflow and guards non-finite float samples before quantization (matching ClipAudio::to_decoded_pcm).
bool decompress_to_pcm16(Fsb5Sound& s, std::shared_ptr<Bytes>& data, std::string* error, size_t prime_frames,
                         bool* no_room) {
    if (s.channels < 1 || s.channels > kMaxChannels) {
        if (error) *error = "invalid audio channel count";
        return false;
    }
    std::unique_ptr<Decoder> dec = make_decoder(s, std::move(data), error);
    if (!dec) return false;
    constexpr uint64_t kMaxDecompressedBytes = 64u * 1024u * 1024u;
    constexpr uint64_t kMaxDecompressedSamples = kMaxDecompressedBytes / 2;
    const int64_t len = dec->length();
    if (len < 0 || uint64_t(len) > kMaxDecompressedSamples / uint64_t(s.channels)) {
        if (error) *error = "decompressed audio clip exceeds memory limit";
        return false;
    }
    const uint64_t total_samples = uint64_t(len) * uint64_t(s.channels);
    std::vector<uint8_t> bytes;
    std::vector<float> buf;
    try {
        bytes.resize(size_t(total_samples * 2));
        buf.resize(4096 * size_t(s.channels));
    } catch (const std::bad_alloc&) {
        set_oom_error(error, prime_frames, no_room);
        return false;
    }
    const size_t count = bytes.size() / 2;
    size_t at = 0;
    for (int64_t n; (n = dec->read(buf.data(), 4096)) > 0;) {
        for (size_t i = 0; i < size_t(n) * size_t(s.channels) && at < count; i++, at++) {
            const float sample = buf[i];
            int16_t v = 0;
            if (!std::isfinite(sample)) {
                v = std::isnan(sample) ? 0 : (sample > 0.0f ? int16_t(32767) : int16_t(-32768));
            } else {
                v = int16_t(std::lrint(std::clamp(sample, -1.0f, 1.0f) * 32767.0f));
            }
            std::memcpy(&bytes[2 * at], &v, 2);
        }
    }
    dec.reset();  // the compressed bank's last reference
    try {
        data = std::make_shared<MemoryBytes>(std::move(bytes));
    } catch (const std::bad_alloc&) {
        set_oom_error(error, prime_frames, no_room);
        return false;
    }
    s.codec = Codec::PCM16;
    s.vorbis_seek.clear();
    return true;
}

}  // namespace

bool ClipAudio::load_from(const std::shared_ptr<Bytes>& bank, std::string* error, double& file_seconds,
                          const Yield& between_reads, size_t prime_frames, bool* no_room) const {
    // One read where it can be: a streaming clip's header with the start of its sound (the read-ahead), and the
    // whole bank of a clip kept in memory.
    const bool streaming = load_type_ == LoadType::Streaming;
    const uint64_t first = streaming ? std::max<uint64_t>(4096, desired_read_ahead(prime_frames)) : bank->size();
    std::vector<uint8_t> head(size_t(std::min<uint64_t>(bank->size(), first)));
    if (!read_chunked(*bank, 0, head.data(), head.size(), file_seconds, between_reads)) {
        if (error) *error = "cannot read the bank";
        return false;
    }
    Fsb5Sound s;
    size_t need = 0;
    if (!parse_fsb5(head.data(), head.size(), bank->size(), s, error, &need)) {
        if (need <= head.size() || need > bank->size()) return false;
        head.resize(need);
        if (!read_chunked(*bank, 0, head.data(), head.size(), file_seconds, between_reads) ||
            !parse_fsb5(head.data(), head.size(), bank->size(), s, error))
            return false;
    }
    if (!can_decode(s.codec)) {
        if (error) *error = std::string("codec ") + codec_name(s.codec) + " is not decoded";
        return false;
    }
    const Codec original_codec = s.codec;

    std::shared_ptr<Bytes> data;
    std::shared_ptr<Bytes> raw_slice;
    const uint64_t bank_size = head.size();
    uint64_t kept = 0;
    if (streaming) {
        raw_slice = std::make_shared<SliceBytes>(bank, s.data_offset, s.data_size);
        data = raw_slice;
        // The sound's part of what was read stays, if the budget has room for it.
        const uint64_t from = std::min<uint64_t>(s.data_offset, head.size());
        const uint64_t max_keep = std::min<uint64_t>(head.size() - from, s.data_size);
        ReadAheadBudgetGuard budget_guard;
        if (!reserve_read_ahead(s, max_keep, prime_frames, budget_guard, no_room)) return false;
        if (budget_guard.active) {
            const uint64_t keep = uint64_t(budget_guard.bytes);
            if (prime_frames > 0) maybe_fail_allocation();
            data = std::make_shared<HeadBytes>(raw_slice, std::vector<uint8_t>(head.begin() + ptrdiff_t(from),
                                                                               head.begin() + ptrdiff_t(from + keep)),
                                               prime_frames > 0);
            budget_guard.release();
            kept = keep;
        }
    } else {
        // The bank read whole is the one copy kept: the sound is its range of it, not a copy.
        if (bank_size < s.data_offset + s.data_size) {
            if (error) *error = "cannot read the sound data";
            return false;
        }
        data = std::make_shared<SliceBytes>(std::make_shared<MemoryBytes>(std::move(head)), s.data_offset,
                                            s.data_size);
    }

    if (load_type_ == LoadType::DecompressOnLoad && s.codec != Codec::PCM16) {
        if (!decompress_to_pcm16(s, data, error, prime_frames, no_room)) return false;
    } else if (s.codec == Codec::Vorbis && on_worker_thread()) {
        // Pre-warm the Vorbis setup header and shared codebook decode tables on the loader thread so the
        // first Play() never pays the 15-70 ms setup rebuild stall.
        (void)prewarm_vorbis_setup(s);
    }
    original_codec_ = original_codec;
    sound_ = std::move(s);
    in_memory_ = data->in_memory();
    raw_slice_ = std::move(raw_slice);
    head_bytes_.store(kept, std::memory_order_relaxed);
    fully_cached_.store(in_memory_ || data->memory_prefix() >= data->size(), std::memory_order_relaxed);
    data_ = std::move(data);
    return true;
}

bool ClipAudio::load_sound_from(const Fsb5Sound& parsed, const std::shared_ptr<Bytes>& sound_data, std::string* error,
                                double& file_seconds, const Yield& between_reads, size_t prime_frames,
                                bool* no_room) const {
    if (!sound_data) {
        if (error) *error = "no sound data";
        return false;
    }
    if (!can_decode(parsed.codec)) {
        if (error) *error = std::string("codec ") + codec_name(parsed.codec) + " is not decoded";
        return false;
    }
    Fsb5Sound s;
    try {
        s = parsed;
    } catch (const std::bad_alloc&) {
        set_oom_error(error, prime_frames, no_room);
        return false;
    }
    s.data_offset = 0;
    s.data_size = sound_data->size();
    const Codec original_codec = s.codec;

    const bool streaming = load_type_ == LoadType::Streaming;
    std::shared_ptr<Bytes> data;
    std::shared_ptr<Bytes> raw_slice;
    uint64_t kept = 0;
    if (streaming) {
        raw_slice = sound_data;
        data = raw_slice;
        const uint64_t max_keep = std::min<uint64_t>(s.data_size, desired_read_ahead(prime_frames));
        ReadAheadBudgetGuard budget_guard;
        if (!reserve_read_ahead(s, max_keep, prime_frames, budget_guard, no_room)) return false;
        if (budget_guard.active) {
            const uint64_t keep = uint64_t(budget_guard.bytes);
            try {
                if (prime_frames > 0) maybe_fail_allocation();
                std::vector<uint8_t> head(static_cast<size_t>(keep));
                if (!read_chunked(*sound_data, 0, head.data(), head.size(), file_seconds, between_reads)) {
                    if (error) *error = "cannot read the sound data";
                    return false;
                }
                data = std::make_shared<HeadBytes>(raw_slice, std::move(head), prime_frames > 0);
                budget_guard.release();
            } catch (const std::bad_alloc&) {
                set_oom_error(error, prime_frames, no_room);
                return false;
            }
            kept = keep;
        }
    } else {
        if (sound_data->in_memory()) {
            data = sound_data;
        } else {
            constexpr uint64_t kMaxInMemorySoundBytes = 32u * 1024u * 1024u;
            if (s.data_size > kMaxInMemorySoundBytes) {
                if (error) *error = "non-streaming subsound exceeds in-memory size limit";
                return false;
            }
            std::vector<uint8_t> bytes;
            try {
                bytes.resize(static_cast<size_t>(s.data_size));
            } catch (const std::bad_alloc&) {
                set_oom_error(error, prime_frames, no_room);
                return false;
            }
            if (!bytes.empty() && !read_chunked(*sound_data, 0, bytes.data(), bytes.size(), file_seconds, between_reads)) {
                if (error) *error = "cannot read the sound data";
                return false;
            }
            try {
                data = std::make_shared<MemoryBytes>(std::move(bytes));
            } catch (const std::bad_alloc&) {
                set_oom_error(error, prime_frames, no_room);
                return false;
            }
        }
    }

    if (load_type_ == LoadType::DecompressOnLoad && s.codec != Codec::PCM16) {
        if (!decompress_to_pcm16(s, data, error, prime_frames, no_room)) return false;
    } else if (s.codec == Codec::Vorbis && on_worker_thread()) {
        // Pre-warm the Vorbis setup header and shared codebook decode tables on the loader thread so the
        // first Play() never pays the 15-70 ms setup rebuild stall.
        (void)prewarm_vorbis_setup(s);
    }
    original_codec_ = original_codec;
    sound_ = std::move(s);
    in_memory_ = data->in_memory();
    raw_slice_ = std::move(raw_slice);
    head_bytes_.store(kept, std::memory_order_relaxed);
    fully_cached_.store(in_memory_ || data->memory_prefix() >= data->size(), std::memory_order_relaxed);
    data_ = std::move(data);
    return true;
}

std::shared_ptr<ClipAudio> ClipAudio::load(const std::string& name, std::shared_ptr<Bytes> bank, LoadType load_type,
                                           std::string* error, double* file_seconds) {
    auto clip = make();
    clip->name_ = name;
    clip->load_type_ = load_type;
    double file_time = 0;
    const bool ok = clip->load_from(bank, error, file_time, nullptr, 0, nullptr);
    if (file_seconds) *file_seconds += file_time;
    if (!ok) return nullptr;
    clip->state_.store(int(State::Ready), std::memory_order_release);
    return clip;
}

std::shared_ptr<ClipAudio> ClipAudio::from_sound(const std::string& name, const Fsb5Sound& sound,
                                                 std::shared_ptr<Bytes> sound_data, LoadType load_type,
                                                 std::string* error, double* file_seconds) {
    auto clip = make();
    clip->name_ = name;
    clip->load_type_ = load_type;
    double file_time = 0;
    const bool ok = clip->load_sound_from(sound, sound_data, error, file_time, nullptr, 0, nullptr);
    if (file_seconds) *file_seconds += file_time;
    if (!ok) return nullptr;
    clip->state_.store(int(State::Ready), std::memory_order_release);
    return clip;
}

std::shared_ptr<ClipAudio> ClipAudio::deferred(const std::string& name, LoadType load_type, int channels, int rate,
                                               int64_t samples, BankOpener open_bank, Codec declared_codec) {
    auto clip = make();
    clip->name_ = name;
    clip->load_type_ = load_type;
    clip->declared_.codec = declared_codec;
    clip->declared_.channels = channels;
    clip->declared_.rate = rate;
    clip->declared_.samples = std::max<int64_t>(0, samples);
    clip->open_bank_ = std::move(open_bank);
    return clip;
}

std::shared_ptr<ClipAudio> ClipAudio::deferred_sound(const std::string& name, const Fsb5Sound& sound,
                                                     LoadType load_type, BankOpener open_sound_data) {
    auto clip = make();
    clip->name_ = name;
    clip->load_type_ = load_type;
    clip->pre_parsed_ = true;
    clip->declared_ = sound;
    clip->declared_.samples = std::max<int64_t>(0, sound.samples);
    clip->open_bank_ = std::move(open_sound_data);
    return clip;
}

bool ClipAudio::read(ReadTimes* times, const Yield& between_reads, size_t prime_frames) const {
    std::lock_guard<platform::Mutex> lock(read_mutex_);
    if (state() != State::Pending) return ready();
    if (prime_frames > 0 && load_type_ == LoadType::Streaming) {
        const int64_t room = std::min(g_read_ahead_budget.load() - g_read_ahead_used.load(),
                                      g_prime_budget.load() - g_prime_used.load());
        const int bpf = pcm_bytes_per_frame(declared_.codec, declared_.channels);
        bool any_miss = false;
        PrimeMissEntry miss;
        {
            PrimeMissTable& t = prime_miss_table();
            std::lock_guard<platform::Mutex> tlock(t.mutex);
            any_miss = t.any_miss;
            if (bpf > 0) miss = t.by_bpf[bpf];
        }
        bool skip = any_miss && room <= 0;
        if (!skip && bpf > 0 && declared_.samples > 0 && miss.keep != INT64_MAX) {
            const int64_t want_frames = std::min<int64_t>(declared_.samples, int64_t(prime_frames));
            if (want_frames >= miss.frames && room < miss.keep) skip = true;
        }
        if (skip) {
            // Either no room remains at all, or a fixed-width PCM prime with the same bytes-per-frame and at
            // most as many frames already failed to fit: leave this clip unread for its first play.
            prime_queued_.store(false, std::memory_order_release);
            if (times) times->no_room = true;
            return false;
        }
        if (!heap_allows(kPrimeHeapBytes)) {
            log_heap_short("the prime", name_);
            prime_queued_.store(false, std::memory_order_release);
            if (times) times->no_room = true;
            return false;
        }
    }
    const double t0 = now_seconds();
    double file_seconds = 0;
    std::string error = "no bank";
    bool no_room = false;
    std::shared_ptr<Bytes> bank;
    try {
        bank = open_bank_ ? open_bank_(&error, &file_seconds) : nullptr;
    } catch (const std::bad_alloc&) {
        error = "out of memory";
        bank.reset();
    }
    bool ok = false;
    try {
        ok = bank && (pre_parsed_
                          ? load_sound_from(declared_, bank, &error, file_seconds, between_reads, prime_frames, &no_room)
                          : load_from(bank, &error, file_seconds, between_reads, prime_frames, &no_room));
    } catch (const std::bad_alloc&) {
        // A prime stays unread (its first play reads it); a play's read fails, as any other the clip can't make.
        ok = false;
        if (prime_frames > 0) {
            no_room = true;
            log_heap_short("the prime", name_);
        } else {
            error = "out of memory";
        }
    }
    // load_sound_from catches its own allocation failures: a prime's leaves it unread (no_room) with this error.
    if (no_room && prime_frames > 0 && error == "out of memory") log_heap_short("the prime", name_);
    if (times) {
        times->seconds = now_seconds() - t0;
        times->file_seconds = file_seconds;
        times->read = true;
        times->no_room = no_room;
    }
    if (no_room) {
        prime_queued_.store(false, std::memory_order_release);
        return false;  // still Pending: its first play reads it
    }
    primed_ = ok && prime_frames > 0;
    prime_queued_.store(false, std::memory_order_release);
    if (!ok)
        AUDIO_LOG(Error, "AudioClip '%s': %s", name_.c_str(), error.c_str());
    else if (sound_.samples > 0 && declared_.rate > 0 &&
             (sound_.channels != declared_.channels || sound_.rate != declared_.rate))
        AUDIO_LOG(Warn, "AudioClip '%s': bank says %d ch %d Hz, clip says %d ch %d Hz", name_.c_str(), sound_.channels,
                  sound_.rate, declared_.channels, declared_.rate);
    // Settling to Ready or Failed: open_bank_ will never be called again. Drop both the temporary
    // bank slice and the deferred opener before publishing state_ so non-streaming clips release
    // any captured SharedFile bank handle immediately once loaded.
    bank.reset();
    open_bank_ = nullptr;
    state_.store(int(ok ? State::Ready : State::Failed), std::memory_order_seq_cst);
    return ok;
}

std::shared_ptr<ClipAudio> ClipAudio::from_pcm16(const std::string& name, std::vector<int16_t> samples, int channels,
                                                 int rate) {
    if (channels < 1 || channels > kMaxChannels || rate <= 0 || rate > kMaxSampleRate) return nullptr;
    auto clip = make();
    clip->name_ = name;
    clip->original_codec_ = Codec::PCM16;
    clip->load_type_ = LoadType::DecompressOnLoad;
    clip->sound_.codec = Codec::PCM16;
    clip->sound_.channels = channels;
    clip->sound_.rate = rate;
    clip->sound_.samples = int64_t(samples.size()) / channels;
    clip->sound_.data_size = samples.size() * 2;
    std::vector<uint8_t> bytes(samples.size() * 2);
    std::memcpy(bytes.data(), samples.data(), bytes.size());
    clip->data_ = std::make_shared<MemoryBytes>(std::move(bytes));
    clip->in_memory_ = true;
    clip->fully_cached_.store(true, std::memory_order_relaxed);
    clip->state_.store(int(State::Ready), std::memory_order_release);
    return clip;
}

bool ClipAudio::needs_play_upgrade() const {
    if (!ready() || !primed_ || load_type_ != LoadType::Streaming) return false;
    if (fully_cached_.load(std::memory_order_acquire) || upgrade_claimed_.load(std::memory_order_acquire))
        return false;
    const uint64_t size = sound_.data_size;
    const uint64_t limit = g_read_ahead_bytes.load(std::memory_order_relaxed);
    if (size == 0 || size > limit || head_bytes_.load(std::memory_order_relaxed) >= size) return false;
    if (g_read_ahead_used.load(std::memory_order_relaxed) + int64_t(size) >
        g_read_ahead_budget.load(std::memory_order_relaxed))
        return false;
    const double retry_at = upgrade_retry_after_.load(std::memory_order_acquire);
    if (retry_at > 0.0 && now_seconds() < retry_at) return false;
    return true;
}

bool ClipAudio::upgrade_read_ahead(const Yield& between_reads) const {
    constexpr double kUpgradeRetryBackoffSeconds = 0.1;
    std::lock_guard<platform::Mutex> rlock(read_mutex_);
    struct ReleaseOnFailure {
        const ClipAudio* self;
        bool succeeded = false;
        ~ReleaseOnFailure() {
            if (!succeeded) self->release_upgrade_claim();
        }
    } guard{this, false};
    if (!ready() || load_type_ != LoadType::Streaming || fully_cached_.load(std::memory_order_acquire)) {
        guard.succeeded = fully_cached_.load(std::memory_order_acquire);
        return false;
    }
    if (!raw_slice_) return false;
    const uint64_t want = sound_.data_size;
    const uint64_t limit = g_read_ahead_bytes.load(std::memory_order_relaxed);
    if (want == 0 || want > limit || head_bytes_.load(std::memory_order_relaxed) >= want) return false;
    // Reserve the full upgraded HeadBytes upfront: any active decoder opened before the swap still holds the
    // old HeadBytes and refunds its primed bytes when that decoder finishes.
    if (g_read_ahead_used.fetch_add(int64_t(want)) + int64_t(want) > g_read_ahead_budget.load()) {
        g_read_ahead_used.fetch_sub(int64_t(want));
        // No time backoff on budget rejection: needs_play_upgrade() checks headroom directly, so retries
        // resume automatically once budget frees up without spinning while full.
        return false;
    }
    // Short of C heap, or out of it: the clip goes on streaming, and the upgrade is tried again later.
    constexpr double kHeapRetrySeconds = 1.0;
    const auto give_up = [&](double retry_seconds) {
        g_read_ahead_used.fetch_sub(int64_t(want));
        upgrade_retry_after_.store(now_seconds() + retry_seconds, std::memory_order_release);
        return false;
    };
    if (!heap_allows(want)) {
        log_heap_short("the full-cache upgrade", name_);
        return give_up(kHeapRetrySeconds);
    }
    std::shared_ptr<Bytes> cur;
    {
        std::lock_guard<platform::Mutex> dlock(data_mutex_);
        cur = data_;
    }
    std::shared_ptr<HeadBytes> upgraded;
    try {
        maybe_fail_allocation();
        std::vector<uint8_t> buf(static_cast<size_t>(want));
        constexpr size_t kPiece = 256 * 1024;
        for (size_t done = 0; done < size_t(want);) {
            if (done > 0 && between_reads) between_reads();
            const size_t n = between_reads ? std::min(kPiece, size_t(want) - done) : size_t(want) - done;
            if (!cur->read(done, buf.data() + done, n)) return give_up(kUpgradeRetryBackoffSeconds);
            done += n;
        }
        upgraded = std::make_shared<HeadBytes>(raw_slice_, std::move(buf), false);
    } catch (const std::bad_alloc&) {
        log_heap_short("the full-cache upgrade", name_);
        return give_up(kHeapRetrySeconds);
    }
    std::shared_ptr<Bytes> old_data;
    {
        std::lock_guard<platform::Mutex> dlock(data_mutex_);
        old_data = std::move(data_);
        data_ = std::move(upgraded);
        head_bytes_.store(want, std::memory_order_release);
        fully_cached_.store(true, std::memory_order_release);
    }
    upgrade_retry_after_.store(0.0, std::memory_order_release);
    guard.succeeded = true;
    return true;
}

bool ClipAudio::start_cached(int64_t frame, size_t frames) const {
    if (!ready()) return false;
    if (in_memory_ || fully_cached_.load(std::memory_order_acquire)) return true;
    const uint64_t hb = head_bytes_.load(std::memory_order_acquire);
    if (hb == 0 || sound_.samples <= 0) return false;
    const double end_frames = std::min(double(std::max<int64_t>(0, frame)) + double(frames), double(sound_.samples));
    const int bpf = pcm_bytes_per_frame(sound_.codec, sound_.channels);
    const double bytes = bpf > 0 ? std::min(end_frames * double(bpf), double(sound_.data_size))
                                 : end_frames * double(sound_.data_size) / double(sound_.samples);
    return bytes <= double(hb);
}

std::unique_ptr<Decoder> ClipAudio::open_mixer_decodable(int64_t frame) const {
    if (!ready()) return nullptr;
    if (decoded_ready_.load(std::memory_order_acquire)) {
        std::shared_ptr<Bytes> pcm;
        {
            std::lock_guard<platform::Mutex> lock(decoded_lock_);
            pcm = decoded_;
        }
        std::unique_ptr<Decoder> d =
            !pcm ? nullptr : make_pcm16_decoder(sound_.channels, sound_.rate, sound_.samples, std::move(pcm), kDecodedScale);
        if (d && frame > 0 && !d->seek(frame)) d.reset();
        if (d) return d;
    }
    const bool is_pcm = (sound_.codec == Codec::PCM8 || sound_.codec == Codec::PCM16 ||
                         sound_.codec == Codec::PCM32 || sound_.codec == Codec::PCMFloat);
    if (!is_pcm || !fully_cached_.load(std::memory_order_acquire)) return nullptr;
    std::shared_ptr<Bytes> data;
    {
        std::lock_guard<platform::Mutex> lock(data_mutex_);
        data = data_;
    }
    if (!data) return nullptr;
    std::unique_ptr<Decoder> d = make_decoder(sound_, std::move(data), nullptr);
    if (d && frame > 0 && !d->seek(frame)) d.reset();
    return d;
}

std::unique_ptr<Decoder> ClipAudio::open(int64_t frame, bool* mixer_decodable_out) const {
    if (mixer_decodable_out) *mixer_decodable_out = false;
    if (!ready()) return nullptr;  // not read yet, or the read failed (logged then)
    if (decoded_ready_.load(std::memory_order_acquire)) {
        std::shared_ptr<Bytes> pcm;
        {
            std::lock_guard<platform::Mutex> lock(decoded_lock_);
            pcm = decoded_;
        }
        std::unique_ptr<Decoder> d = !pcm ? nullptr :
            make_pcm16_decoder(sound_.channels, sound_.rate, sound_.samples, std::move(pcm), kDecodedScale);
        if (d && frame > 0 && !d->seek(frame)) d.reset();
        if (d) {
            if (mixer_decodable_out) *mixer_decodable_out = true;
            return d;
        }
    }
    std::shared_ptr<Bytes> data;
    bool fully = false;
    {
        std::lock_guard<platform::Mutex> lock(data_mutex_);
        data = data_;
        fully = in_memory_ || fully_cached_.load(std::memory_order_acquire);
    }
    std::string error;
    std::unique_ptr<Decoder> d = make_decoder(sound_, std::move(data), &error);
    if (d && frame > 0 && !d->seek(frame)) d.reset(), error = "seek failed";
    if (!d && !open_failed_logged_.exchange(true))
        AUDIO_LOG(Error, "clip '%s': cannot decode: %s", name_.c_str(), error.c_str());
    if (d && mixer_decodable_out) {
        const bool is_pcm = (sound_.codec == Codec::PCM8 || sound_.codec == Codec::PCM16 ||
                             sound_.codec == Codec::PCM32 || sound_.codec == Codec::PCMFloat);
        *mixer_decodable_out = fully && is_pcm;
    }
    return d;
}

}  // namespace radical::audio
