#include "audio/clip.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>

#include "audio/worker_log.h"
#include "core/log.h"

namespace radical::audio {

namespace {

std::atomic<size_t> g_read_ahead_bytes{32 * 1024};
std::atomic<int64_t> g_read_ahead_budget{8 * 1024 * 1024};
std::atomic<int64_t> g_read_ahead_used{0};
std::atomic<int64_t> g_prime_budget{4 * 1024 * 1024};
std::atomic<int64_t> g_prime_used{0};  // of g_read_ahead_used, kept by primes

// Smallest prime miss (keep bytes, frames) per channel count, so a large clip (e.g. 8-ch) missing the budget
// never causes a smaller clip (e.g. stereo, mono, or shorter) that would fit to be skipped.
struct PrimeMissEntry {
    int64_t keep = INT64_MAX;
    int64_t frames = INT64_MAX;
};
struct PrimeMissTable {
    std::mutex mutex;
    PrimeMissEntry by_channels[kMaxChannels + 1];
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

void ClipAudio::set_read_ahead(size_t bytes, uint64_t budget, uint64_t prime_budget) {
    g_read_ahead_bytes.store(bytes);
    g_read_ahead_budget.store(int64_t(budget));
    g_prime_budget.store(int64_t(std::min(budget, prime_budget == kHalf ? budget / 2 : prime_budget)));
    PrimeMissTable& t = prime_miss_table();
    std::lock_guard<std::mutex> lock(t.mutex);
    for (PrimeMissEntry& e : t.by_channels) e = PrimeMissEntry{};
}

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
    const uint64_t first = streaming ? std::max<uint64_t>(4096, g_read_ahead_bytes.load()) : bank->size();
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
    const uint64_t bank_size = head.size();
    if (streaming) {
        data = std::make_shared<SliceBytes>(bank, s.data_offset, s.data_size);
        // The sound's part of what was read stays, if the budget has room for it.
        const uint64_t from = std::min<uint64_t>(s.data_offset, head.size());
        uint64_t keep = std::min<uint64_t>(head.size() - from, s.data_size);
        if (prime_frames > 0 && s.samples > 0) {
            // A prime keeps what a stream's first part needs: exact for PCM, whose frames are all one size; for the
            // other codecs, the sound's mean bytes a frame with a quarter more, and 4 KiB for the packets that
            // straddle the end.
            const bool pcm = s.codec == Codec::PCM8 || s.codec == Codec::PCM16 || s.codec == Codec::PCM24 ||
                             s.codec == Codec::PCM32 || s.codec == Codec::PCMFloat;
            const double per_frame = double(s.data_size) / double(s.samples);
            const double frames = double(std::min<int64_t>(s.samples, int64_t(prime_frames)));
            const double need = pcm ? std::ceil(frames * per_frame) : std::ceil(frames * per_frame * 1.25) + 4096.0;
            keep = std::min<uint64_t>(keep, uint64_t(need));
        }
        bool fits = keep > 0 && g_read_ahead_used.fetch_add(int64_t(keep)) + int64_t(keep) <= g_read_ahead_budget.load();
        if (fits && prime_frames > 0 && g_prime_used.fetch_add(int64_t(keep)) + int64_t(keep) > g_prime_budget.load()) {
            g_prime_used.fetch_sub(int64_t(keep));
            fits = false;
        }
        if (!fits && keep > 0) g_read_ahead_used.fetch_sub(int64_t(keep));
        if (!fits && prime_frames > 0) {
            // A prime that can't keep the start: nothing of it stays, so its first play reads it as any other.
            // Record the smallest positive miss per channel count so larger clips (e.g. 8-ch) never skip smaller
            // clips that would still fit, and keep == 0 never poisons skipping.
            if (keep > 0 && s.channels >= 1 && s.channels <= kMaxChannels && s.samples > 0) {
                const int64_t missed_frames = std::min<int64_t>(s.samples, int64_t(prime_frames));
                PrimeMissTable& t = prime_miss_table();
                std::lock_guard<std::mutex> lock(t.mutex);
                PrimeMissEntry& e = t.by_channels[s.channels];
                if (int64_t(keep) < e.keep || (int64_t(keep) == e.keep && missed_frames < e.frames)) {
                    e.keep = int64_t(keep);
                    e.frames = missed_frames;
                }
            }
            if (no_room) *no_room = true;
            return false;
        }
        if (fits) {
            data = std::make_shared<HeadBytes>(data, std::vector<uint8_t>(head.begin() + ptrdiff_t(from),
                                                                          head.begin() + ptrdiff_t(from + keep)),
                                               prime_frames > 0);
            head_bytes_ = keep;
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

std::shared_ptr<ClipAudio> ClipAudio::deferred(const std::string& name, LoadType load_type, int channels, int rate,
                                               int64_t samples, BankOpener open_bank) {
    auto clip = std::shared_ptr<ClipAudio>(new ClipAudio());
    clip->name_ = name;
    clip->load_type_ = load_type;
    clip->declared_.channels = channels;
    clip->declared_.rate = rate;
    clip->declared_.samples = std::max<int64_t>(0, samples);
    clip->open_bank_ = std::move(open_bank);
    return clip;
}

bool ClipAudio::read(ReadTimes* times, const Yield& between_reads, size_t prime_frames) const {
    std::lock_guard<std::mutex> lock(read_mutex_);
    if (state() != State::Pending) return ready();
    if (prime_frames > 0 && load_type_ == LoadType::Streaming && declared_.channels >= 1 &&
        declared_.channels <= kMaxChannels && declared_.samples > 0) {
        const int64_t want_frames = std::min<int64_t>(declared_.samples, int64_t(prime_frames));
        PrimeMissEntry miss;
        {
            PrimeMissTable& t = prime_miss_table();
            std::lock_guard<std::mutex> lock(t.mutex);
            miss = t.by_channels[declared_.channels];
        }
        if (miss.keep != INT64_MAX && want_frames >= miss.frames) {
            const int64_t room = std::min(g_read_ahead_budget.load() - g_read_ahead_used.load(),
                                          g_prime_budget.load() - g_prime_used.load());
            if (room < miss.keep) {
                // A prime with this channel count and at most as many frames already failed to fit:
                // leave this clip unread for its first play without touching the file.
                if (times) times->no_room = true;
                return false;
            }
        }
    }
    const double t0 = now_seconds();
    double file_seconds = 0;
    std::string error = "no bank";
    bool no_room = false;
    std::shared_ptr<Bytes> bank = open_bank_ ? open_bank_(&error, &file_seconds) : nullptr;
    const bool ok = bank && load_from(bank, &error, file_seconds, between_reads, prime_frames, &no_room);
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
    state_.store(int(ok ? State::Ready : State::Failed), std::memory_order_release);
    return ok;
}

std::shared_ptr<ClipAudio> ClipAudio::from_pcm16(const std::string& name, std::vector<int16_t> samples, int channels,
                                                 int rate) {
    if (channels < 1 || channels > kMaxChannels || rate <= 0) return nullptr;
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
    clip->state_.store(int(State::Ready), std::memory_order_release);
    return clip;
}

bool ClipAudio::start_cached(int64_t frame, size_t frames) const {
    if (!ready()) return false;
    if (data_->in_memory()) return true;
    if (head_bytes_ == 0 || sound_.samples <= 0) return false;
    const double end = double(std::max<int64_t>(0, frame)) + double(frames);
    const double bytes = std::min(end, double(sound_.samples)) * double(sound_.data_size) / double(sound_.samples);
    return bytes <= double(head_bytes_);
}

std::unique_ptr<Decoder> ClipAudio::open(int64_t frame) const {
    if (!ready()) return nullptr;  // not read yet, or the read failed (logged then)
    std::string error;
    std::unique_ptr<Decoder> d = make_decoder(sound_, data_, &error);
    if (d && frame > 0 && !d->seek(frame)) d.reset(), error = "seek failed";
    if (!d && !open_failed_logged_.exchange(true))
        AUDIO_LOG(Error, "clip '%s': cannot decode: %s", name_.c_str(), error.c_str());
    return d;
}

}  // namespace radical::audio
