#include "audio/clip.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <new>

#include "audio/worker_log.h"
#include "core/log.h"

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

// What a prime or a full-cache upgrade must leave free in the C heap (the probe the engine sets): both are
// optional, and the streams' rings, the decoders and the game itself still need that heap. A prime reads at most
// kPrimeHeapBytes (its bank's head and the start it keeps).
constexpr int64_t kCHeapReserve = 16 * 1024 * 1024;
constexpr uint64_t kPrimeHeapBytes = 64 * 1024;
int64_t heap_unknown() { return -1; }
std::atomic<int64_t (*)()> g_heap_free{&heap_unknown};
std::atomic<int> g_fail_allocations{0};  // tests: the next n allocations of a prime or an upgrade throw
std::atomic<bool> g_heap_short_logged{false};

// Whether `bytes` more leave the C heap its reserve (always, where its free space isn't known).
bool heap_allows(uint64_t bytes) {
    const int64_t avail = g_heap_free.load()();
    return avail < 0 || avail - int64_t(bytes) >= kCHeapReserve;
}

// Tests' allocation failures (ClipAudio::fail_allocations_for_tests).
void maybe_fail_allocation() {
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
    std::mutex mutex;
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

ClipAudio::~ClipAudio() {
    if (decoded_bytes_ > 0) g_decode_used.fetch_sub(int64_t(decoded_bytes_));
}

void ClipAudio::set_decode_cache(uint64_t budget_bytes, double max_seconds) {
    g_decode_budget.store(int64_t(std::min<uint64_t>(budget_bytes, uint64_t(INT64_MAX))));
    g_decode_max_seconds.store(max_seconds > 0 ? max_seconds : 0.0);
}

ClipAudio::DecodeCacheFigures ClipAudio::decode_cache_figures() {
    DecodeCacheFigures f;
    f.used_bytes = uint64_t(std::max<int64_t>(0, g_decode_used.load()));
    f.budget_bytes = uint64_t(std::max<int64_t>(0, g_decode_budget.load()));
    f.clips = g_decode_clips.load();
    f.no_room = g_decode_no_room.load();
    f.failed = g_decode_failed.load();
    f.seconds = double(g_decode_ns.load()) * 1e-9;
    return f;
}

namespace {
constexpr int64_t kDecodeChunk = 4096;

// Decoded once, a clip's samples are kept as 16-bit integers with 6 dB of headroom (full scale at 2.0), so a
// decoder's overshoot past 1.0 isn't clipped: half a float clip's memory, the rounding at -96 dB of full scale
// (ClipAudio::kDecodedScale).
void to_decoded_pcm(const float* src, int16_t* dst, size_t count) {
    for (size_t i = 0; i < count; i++) {
        const float v = std::nearbyint(src[i] * (1.0f / ClipAudio::kDecodedScale));
        dst[i] = int16_t(std::clamp(v, -32768.0f, 32767.0f));
    }
}

// The decoded samples' bytes, or 0 when the clip can't be held (too long, or no format).
uint64_t decoded_size(int channels, int rate, int64_t frames) {
    if (channels < 1 || channels > kMaxChannels || rate <= 0 || frames <= 0) return 0;
    if (double(frames) > g_decode_max_seconds.load(std::memory_order_relaxed) * double(rate)) return 0;
    return uint64_t(frames) * uint64_t(channels) * sizeof(int16_t);
}
}  // namespace

bool ClipAudio::wants_decode() const {
    if (decoded_ready_.load(std::memory_order_acquire) || decode_claimed_.load(std::memory_order_acquire)) return false;
    if (plays_.load(std::memory_order_relaxed) == 0 || !fully_cached()) return false;
    const double retry_at = decode_retry_after_.load(std::memory_order_acquire);
    if (retry_at > 0.0 && now_seconds() < retry_at) return false;
    switch (sound_.codec) {
        case Codec::PCM8:
        case Codec::PCM16:
        case Codec::PCM32:
        case Codec::PCMFloat:
        case Codec::None: return false;  // read straight from memory already
        default: break;
    }
    const int64_t budget = g_decode_budget.load(std::memory_order_relaxed);
    const uint64_t bytes = decoded_size(sound_.channels, sound_.rate, sound_.samples);
    return budget > 0 && bytes > 0 && g_decode_used.load(std::memory_order_relaxed) + int64_t(bytes) <= budget;
}

bool ClipAudio::decode_once() const {
    if (decoded_ready_.load(std::memory_order_acquire)) return true;
    if (!fully_cached()) return false;
    const uint64_t bytes = decoded_size(sound_.channels, sound_.rate, sound_.samples);
    if (bytes == 0) return false;
    if (g_decode_used.fetch_add(int64_t(bytes)) + int64_t(bytes) > g_decode_budget.load()) {
        g_decode_used.fetch_sub(int64_t(bytes));
        g_decode_no_room.fetch_add(1);
        return false;
    }
    const auto refund = [&](bool failed) {
        g_decode_used.fetch_sub(int64_t(bytes));
        if (failed) g_decode_failed.fetch_add(1);
        return false;
    };
    // Short of C heap, or out of it: the clip goes on as it was, and a later play asks again in a second.
    const auto heap_short = [&] {
        log_heap_short("decoding once", name_);
        g_decode_no_room.fetch_add(1);
        decode_retry_after_.store(now_seconds() + 1.0, std::memory_order_release);
        decode_claimed_.store(false, std::memory_order_release);
        return refund(false);
    };
    if (!heap_allows(bytes)) return heap_short();
    const double t0 = now_seconds();
    // Without data_mutex_: once a clip is fully cached its data_ is never set again (a streaming clip's upgrade sets it
    // before fully_cached_, both under data_mutex_ and with a release, which fully_cached() acquires), and copying a
    // shared_ptr that only other copies read is safe. On the PS Vita a std::mutex that two threads meet in waits on a
    // kernel semaphore, and a voice's open of this clip on the in-memory worker would meet the loader here.
    std::shared_ptr<Bytes> data = data_;
    std::unique_ptr<Decoder> d = make_decoder(sound_, std::move(data), nullptr);
    if (!d) return refund(true);
    const int64_t frames = sound_.samples;
    std::shared_ptr<Bytes> pcm;
    try {
        maybe_fail_allocation();
        std::vector<uint8_t> buf(static_cast<size_t>(bytes));
        int16_t* out = reinterpret_cast<int16_t*>(buf.data());
        std::vector<float> chunk(size_t(kDecodeChunk) * size_t(sound_.channels));
        int64_t done = 0;
        while (done < frames) {
            const int64_t n = d->read(chunk.data(), std::min<int64_t>(frames - done, kDecodeChunk));
            if (n <= 0) break;
            to_decoded_pcm(chunk.data(), out + done * sound_.channels, size_t(n) * size_t(sound_.channels));
            done += n;
        }
        // A sound the decoder gives fewer frames of than it declares (or an error) plays as it did, from its decoder.
        if (done != frames || d->failed() || d->packet_errors() > 0) return refund(true);
        pcm = std::make_shared<MemoryBytes>(std::move(buf));
    } catch (const std::bad_alloc&) {
        return heap_short();
    }
    // Published once: decoded_ is written here only, before the release; readers read it after acquiring the flag.
    decoded_ = std::move(pcm);
    decoded_bytes_ = bytes;
    decoded_ready_.store(true, std::memory_order_release);
    g_decode_clips.fetch_add(1);
    const double took = now_seconds() - t0;
    g_decode_ns.fetch_add(int64_t(took * 1e9));
    AUDIO_LOG(Info, "clip '%s' decoded once: %lld frames, %d ch, %llu KiB, in %.1f ms", name_.c_str(),
              (long long)frames, sound_.channels, (unsigned long long)(bytes / 1024), took * 1000);
    return true;
}

void ClipAudio::set_read_ahead(size_t bytes, uint64_t budget, uint64_t prime_budget) {
    g_read_ahead_bytes.store(bytes);
    g_read_ahead_budget.store(int64_t(budget));
    g_prime_budget.store(int64_t(std::min(budget, prime_budget == kHalf ? budget / 2 : prime_budget)));
    PrimeMissTable& t = prime_miss_table();
    std::lock_guard<std::mutex> lock(t.mutex);
    t.any_miss = false;
    for (PrimeMissEntry& e : t.by_bpf) e = PrimeMissEntry{};
}

void ClipAudio::set_c_heap_probe(int64_t (*probe)()) {
    g_heap_free.store(probe ? probe : &heap_unknown);
}
void ClipAudio::fail_allocations_for_tests(int n) { g_fail_allocations.store(n); }

uint64_t ClipAudio::read_ahead_used() { return uint64_t(std::max<int64_t>(0, g_read_ahead_used.load())); }
uint64_t ClipAudio::read_ahead_primed() { return uint64_t(std::max<int64_t>(0, g_prime_used.load())); }

bool ClipAudio::load_from(const std::shared_ptr<Bytes>& bank, std::string* error, double& file_seconds,
                          const Yield& between_reads, size_t prime_frames, bool* no_room) const {
    // With `between_reads` a large read is made in pieces, and it is called between them.
    constexpr size_t kPiece = 256 * 1024;
    auto read = [&](uint64_t offset, void* dst, size_t len) {
        for (size_t done = 0; done < len;) {
            if (done > 0 && between_reads) between_reads();
            const size_t n = between_reads ? std::min(kPiece, len - done) : len - done;
            const double t0 = now_seconds();
            const bool ok = bank->read(offset + done, static_cast<uint8_t*>(dst) + done, n);
            file_seconds += now_seconds() - t0;
            if (!ok) return false;
            done += n;
        }
        return true;
    };
    // One read where it can be: a streaming clip's header with the start of its sound (the read-ahead), and the
    // whole bank of a clip kept in memory.
    const bool streaming = load_type_ == LoadType::Streaming;
    const uint64_t read_ahead = g_read_ahead_bytes.load();
    // Primes only keep the stream's prefill (~16 KiB for stereo PCM16), so avoid reading a large
    // played-clip read-ahead (e.g. 128 KiB) only to discard most of it during background priming.
    const uint64_t want_head = prime_frames > 0 ? std::min<uint64_t>(read_ahead, 32 * 1024) : read_ahead;
    const uint64_t first = streaming ? std::max<uint64_t>(4096, want_head) : bank->size();
    std::vector<uint8_t> head(size_t(std::min<uint64_t>(bank->size(), first)));
    if (!read(0, head.data(), head.size())) {
        if (error) *error = "cannot read the bank";
        return false;
    }
    Fsb5Sound s;
    size_t need = 0;
    if (!parse_fsb5(head.data(), head.size(), bank->size(), s, error, &need)) {
        if (need <= head.size() || need > bank->size()) return false;
        head.resize(need);
        if (!read(0, head.data(), head.size()) || !parse_fsb5(head.data(), head.size(), bank->size(), s, error))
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
        uint64_t keep = std::min<uint64_t>(head.size() - from, s.data_size);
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
                std::lock_guard<std::mutex> lock(t.mutex);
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
        if (fits) {
            try {
                if (prime_frames > 0) maybe_fail_allocation();
                data = std::make_shared<HeadBytes>(raw_slice, std::vector<uint8_t>(head.begin() + ptrdiff_t(from),
                                                                                   head.begin() + ptrdiff_t(from + keep)),
                                                   prime_frames > 0);
            } catch (const std::bad_alloc&) {
                // No HeadBytes holds the bytes counted for it: give them back (read() handles the failure).
                g_read_ahead_used.fetch_sub(int64_t(keep));
                if (prime_frames > 0) g_prime_used.fetch_sub(int64_t(keep));
                throw;
            }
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
        // Decode now, keep PCM16 (as FMOD does for decompressed samples): straight into the buffer kept, and the
        // compressed bank is let go as soon as it is decoded.
        std::unique_ptr<Decoder> dec = make_decoder(s, std::move(data), error);
        if (!dec) return false;
        std::vector<uint8_t> bytes(size_t(dec->length()) * size_t(s.channels) * 2);
        const size_t count = bytes.size() / 2;
        std::vector<float> buf(4096 * size_t(s.channels));
        size_t at = 0;
        for (int64_t n; (n = dec->read(buf.data(), 4096)) > 0;) {
            for (size_t i = 0; i < size_t(n) * size_t(s.channels) && at < count; i++, at++) {
                const int16_t v = int16_t(std::lrint(std::clamp(buf[i], -1.0f, 1.0f) * 32767.0f));
                std::memcpy(&bytes[2 * at], &v, 2);
            }
        }
        dec.reset();  // the compressed bank's last reference
        data = std::make_shared<MemoryBytes>(std::move(bytes));
        s.codec = Codec::PCM16;
        s.vorbis_seek.clear();
    }
    original_codec_ = original_codec;
    sound_ = s;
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
    // Out of memory: an error, but a prime stays unread instead (no_room: its first play reads it).
    auto set_oom = [error, no_room, prime_frames]() noexcept {
        if (prime_frames > 0 && no_room) *no_room = true;
        if (!error) return;
        try {
            *error = "out of memory";
        } catch (...) {
            error->clear();
        }
    };
    Fsb5Sound s;
    try {
        s = parsed;
    } catch (const std::bad_alloc&) {
        set_oom();
        return false;
    }
    s.data_offset = 0;
    s.data_size = sound_data->size();
    const Codec original_codec = s.codec;

    constexpr size_t kPiece = 256 * 1024;
    auto read = [&](uint64_t offset, void* dst, size_t len) {
        for (size_t done = 0; done < len;) {
            if (done > 0 && between_reads) between_reads();
            const size_t n = between_reads ? std::min(kPiece, len - done) : len - done;
            const double t0 = now_seconds();
            const bool ok = sound_data->read(offset + done, static_cast<uint8_t*>(dst) + done, n);
            file_seconds += now_seconds() - t0;
            if (!ok) return false;
            done += n;
        }
        return true;
    };

    const bool streaming = load_type_ == LoadType::Streaming;
    std::shared_ptr<Bytes> data;
    std::shared_ptr<Bytes> raw_slice;
    uint64_t kept = 0;
    if (streaming) {
        raw_slice = sound_data;
        data = raw_slice;
        const uint64_t read_ahead = g_read_ahead_bytes.load();
        const uint64_t want_head = prime_frames > 0 ? std::min<uint64_t>(read_ahead, 32 * 1024) : read_ahead;
        uint64_t keep = std::min<uint64_t>(s.data_size, want_head);
        if (prime_frames > 0 && s.samples > 0) {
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
            if (keep > 0) {
                const int bpf = pcm_bytes_per_frame(s.codec, s.channels);
                const int64_t missed_frames = s.samples > 0 ? std::min<int64_t>(s.samples, int64_t(prime_frames)) : 0;
                PrimeMissTable& t = prime_miss_table();
                std::lock_guard<std::mutex> lock(t.mutex);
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
        if (fits) {
            struct BudgetGuard {
                int64_t bytes = 0;
                bool primed = false;
                bool active = true;
                ~BudgetGuard() {
                    if (!active) return;
                    g_read_ahead_used.fetch_sub(bytes);
                    if (primed) g_prime_used.fetch_sub(bytes);
                }
            } budget_guard{int64_t(keep), prime_frames > 0, true};
            try {
                if (prime_frames > 0) maybe_fail_allocation();
                std::vector<uint8_t> head(static_cast<size_t>(keep));
                if (!read(0, head.data(), head.size())) {
                    if (error) *error = "cannot read the sound data";
                    return false;
                }
                data = std::make_shared<HeadBytes>(raw_slice, std::move(head), prime_frames > 0);
                budget_guard.active = false;
            } catch (const std::bad_alloc&) {
                set_oom();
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
                set_oom();
                return false;
            }
            if (!bytes.empty() && !read(0, bytes.data(), bytes.size())) {
                if (error) *error = "cannot read the sound data";
                return false;
            }
            try {
                data = std::make_shared<MemoryBytes>(std::move(bytes));
            } catch (const std::bad_alloc&) {
                set_oom();
                return false;
            }
        }
    }

    if (load_type_ == LoadType::DecompressOnLoad && s.codec != Codec::PCM16) {
        std::unique_ptr<Decoder> dec = make_decoder(s, std::move(data), error);
        if (!dec) return false;
        constexpr uint64_t kMaxDecompressedBytes = 64u * 1024u * 1024u;
        const uint64_t total_samples = dec->length() > 0 ? uint64_t(dec->length()) * uint64_t(s.channels) : 0;
        if (s.channels <= 0 || total_samples > kMaxDecompressedBytes / 2) {
            if (error) *error = "decompressed audio clip exceeds memory limit";
            return false;
        }
        std::vector<uint8_t> bytes;
        std::vector<float> buf;
        try {
            bytes.resize(size_t(total_samples * 2));
            buf.resize(4096 * size_t(s.channels));
        } catch (const std::bad_alloc&) {
            set_oom();
            return false;
        }
        const size_t count = bytes.size() / 2;
        size_t at = 0;
        for (int64_t n; (n = dec->read(buf.data(), 4096)) > 0;) {
            for (size_t i = 0; i < size_t(n) * size_t(s.channels) && at < count; i++, at++) {
                const int16_t v = int16_t(std::lrint(std::clamp(buf[i], -1.0f, 1.0f) * 32767.0f));
                std::memcpy(&bytes[2 * at], &v, 2);
            }
        }
        dec.reset();
        data = std::make_shared<MemoryBytes>(std::move(bytes));
        s.codec = Codec::PCM16;
        s.vorbis_seek.clear();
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
    auto clip = std::shared_ptr<ClipAudio>(new ClipAudio());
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
    auto clip = std::shared_ptr<ClipAudio>(new ClipAudio());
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
    auto clip = std::shared_ptr<ClipAudio>(new ClipAudio());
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
    auto clip = std::shared_ptr<ClipAudio>(new ClipAudio());
    clip->name_ = name;
    clip->load_type_ = load_type;
    clip->pre_parsed_ = true;
    clip->declared_ = sound;
    clip->declared_.samples = std::max<int64_t>(0, sound.samples);
    clip->open_bank_ = std::move(open_sound_data);
    return clip;
}

bool ClipAudio::read(ReadTimes* times, const Yield& between_reads, size_t prime_frames) const {
    std::lock_guard<std::mutex> lock(read_mutex_);
    if (state() != State::Pending) return ready();
    if (prime_frames > 0 && load_type_ == LoadType::Streaming) {
        const int64_t room = std::min(g_read_ahead_budget.load() - g_read_ahead_used.load(),
                                      g_prime_budget.load() - g_prime_used.load());
        const int bpf = pcm_bytes_per_frame(declared_.codec, declared_.channels);
        bool any_miss = false;
        PrimeMissEntry miss;
        {
            PrimeMissTable& t = prime_miss_table();
            std::lock_guard<std::mutex> tlock(t.mutex);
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
            if (times) times->no_room = true;
            return false;
        }
        if (!heap_allows(kPrimeHeapBytes)) {
            log_heap_short("the prime", name_);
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
    if (no_room) return false;  // still Pending: its first play reads it
    primed_ = ok && prime_frames > 0;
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
    state_.store(int(ok ? State::Ready : State::Failed), std::memory_order_release);
    return ok;
}

std::shared_ptr<ClipAudio> ClipAudio::from_pcm16(const std::string& name, std::vector<int16_t> samples, int channels,
                                                 int rate) {
    if (channels < 1 || channels > kMaxChannels || rate <= 0 || rate > kMaxSampleRate) return nullptr;
    auto clip = std::shared_ptr<ClipAudio>(new ClipAudio());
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
    std::lock_guard<std::mutex> rlock(read_mutex_);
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
        std::lock_guard<std::mutex> dlock(data_mutex_);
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
        std::lock_guard<std::mutex> dlock(data_mutex_);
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

std::unique_ptr<Decoder> ClipAudio::open(int64_t frame, bool* mixer_decodable_out) const {
    if (mixer_decodable_out) *mixer_decodable_out = false;
    if (!ready()) return nullptr;  // not read yet, or the read failed (logged then)
    if (decoded_ready_.load(std::memory_order_acquire)) {
        std::shared_ptr<Bytes> pcm = decoded_;  // set once before the flag (decode_once): no lock
        std::unique_ptr<Decoder> d =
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
        std::lock_guard<std::mutex> lock(data_mutex_);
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
