// Sample decoders for FSB5 sounds: PCM (8, 16, float), Vorbis and IMA ADPCM. Portable C++.
//
// A decoder reads its sound's bytes through Bytes, which is either memory (the bank kept in
// memory, or PCM decoded at load) or a range of a file shared between streams. Output is
// interleaved float in [-1, 1], at the sound's own rate and channel count.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "audio/fsb5.h"
#include "core/mutex.h"

namespace radical::serialize {
class IFile;
}

namespace radical::audio {

// A steady clock in seconds, for the audio code's own timing.
inline double now_seconds() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

class Bytes {
public:
    virtual ~Bytes() = default;
    virtual uint64_t size() const = 0;
    // Reads exactly len bytes at offset (relative to the range). False past the end or on error.
    virtual bool read(uint64_t offset, void* dst, size_t len) = 0;
    // True when reads never touch a file, so the mixer thread may decode from it.
    virtual bool in_memory() const = 0;
    // Memory ranges: the bytes themselves, else null.
    virtual const uint8_t* data() const { return nullptr; }
    // The `len` bytes at `offset` if they are in memory (all of a memory range, or a file range's read-ahead),
    // else null.
    virtual const uint8_t* view(uint64_t offset, size_t len) const {
        const uint8_t* d = data();
        return d && offset <= size() && len <= size() - offset ? d + offset : nullptr;
    }
    // Bytes from the start held in memory (view() shows any range inside them): all of a memory range, a file
    // range's read-ahead, else 0.
    virtual uint64_t memory_prefix() const { return data() ? size() : 0; }
};

class MemoryBytes : public Bytes {
public:
    explicit MemoryBytes(std::vector<uint8_t> bytes) : bytes_(std::move(bytes)) {}
    uint64_t size() const override { return bytes_.size(); }
    bool read(uint64_t offset, void* dst, size_t len) override;
    bool in_memory() const override { return true; }
    const uint8_t* data() const override { return bytes_.data(); }

private:
    std::vector<uint8_t> bytes_;
};

// A file read from any thread. Each handle reads one thing at a time; a read that finds every handle busy
// opens another (up to kMaxHandles, given `reopen`), so a slow read (the loader's of a clip's bank) never
// holds a read of the same file by another thread (the streamer's refill of a voice that plays). Past
// kMaxHandles a read waits for the first handle.
class SharedFile {
public:
    static constexpr int kMaxHandles = 3;
    using Reopen = std::function<std::unique_ptr<serialize::IFile>()>;
    explicit SharedFile(std::unique_ptr<serialize::IFile> file, Reopen reopen = nullptr);
    ~SharedFile();
    uint64_t size() const { return size_; }
    bool read(uint64_t offset, void* dst, size_t len);
    int handles() const { return count_.load(std::memory_order_acquire); }

private:
    struct Handle {
        std::unique_ptr<serialize::IFile> file;
        platform::Mutex mutex;
    };
    uint64_t size_ = 0;
    Reopen reopen_;  // set once, at construction
    std::atomic<bool> can_reopen_{false};
    std::unique_ptr<Handle> handles_[kMaxHandles];  // the first count_ are set, and stay
    std::atomic<int> count_{0};
    platform::Mutex open_mutex_;  // one thread adds a handle at a time
};

class FileBytes : public Bytes {
public:
    FileBytes(std::shared_ptr<SharedFile> file, uint64_t offset, uint64_t size)
        : file_(std::move(file)), offset_(offset), size_(size) {}
    uint64_t size() const override { return size_; }
    bool read(uint64_t offset, void* dst, size_t len) override;
    bool in_memory() const override { return false; }

private:
    std::shared_ptr<SharedFile> file_;
    uint64_t offset_, size_;
};

class Decoder {
public:
    virtual ~Decoder() = default;
    // Decodes up to `frames` frames into out (frames * channels floats). Returns the frames
    // written: fewer only at the end of the sound, 0 at the end or on an error (see failed()).
    virtual int64_t read(float* out, int64_t frames) = 0;
    // Moves to a frame; the next read starts there. False if it can't.
    virtual bool seek(int64_t frame) = 0;
    int channels() const { return channels_; }
    int rate() const { return rate_; }
    int64_t length() const { return length_; }  // frames
    int64_t position() const { return position_; }
    bool failed() const { return failed_; }
    uint64_t packet_errors() const { return packet_errors_; }
    // Seconds spent reading a file (data that isn't in memory) so far.
    double file_seconds() const { return file_seconds_; }
    // From memory only: reads stop where the data in memory ends, short of the file, and blocked() says so. Nothing
    // is lost: once it is off, the next read goes on from there (Stream::open, from_memory).
    void set_memory_only(bool on) {
        memory_only_ = on;
        blocked_ = false;
    }
    bool blocked() const { return blocked_; }

protected:
    // Reads through `data`, timing it when it reads a file.
    bool read_bytes(Bytes& data, uint64_t offset, void* dst, size_t len) {
        if (data.in_memory()) return data.read(offset, dst, len);
        const double t0 = now_seconds();
        const bool ok = data.read(offset, dst, len);
        file_seconds_ += now_seconds() - t0;
        return ok;
    }
    int channels_ = 0, rate_ = 0;
    int64_t length_ = 0, position_ = 0;
    bool failed_ = false;
    uint64_t packet_errors_ = 0;
    bool memory_only_ = false, blocked_ = false;
    double file_seconds_ = 0;
};

// A decoder for `sound`, whose data (only the sound's data range, not the whole bank) is
// `data`. Null for codecs we don't decode; *error says why.
std::unique_ptr<Decoder> make_decoder(const Fsb5Sound& sound, std::shared_ptr<Bytes> data, std::string* error);

// Interleaved little-endian 16-bit samples in `data` (in memory), each worth `scale`: ClipAudio's decoded-once samples.
std::unique_ptr<Decoder> make_pcm16_decoder(int channels, int rate, int64_t frames, std::shared_ptr<Bytes> data,
                                            float scale);

// True for the codecs make_decoder handles.
bool can_decode(Codec c);

// Vorbis headers for an FSB5 stream: the identification, comment and setup packets. FSB5
// stores only the setup header's CRC-32. We rebuild the headers with libvorbis's own encoder:
// for the stream's channels and rate, the encoder's setup header at some VBR quality has
// exactly that CRC (FMOD encodes with libvorbis). Results are cached; thread-safe.
struct VorbisHeaders {
    std::vector<uint8_t> ident, comment, setup;
    float quality = 0;
};
std::shared_ptr<const VorbisHeaders> vorbis_headers(int channels, int rate, uint32_t crc);

// True if the Vorbis setup header (and shared codebook state, when enabled) is already cached. Thread-safe.
bool vorbis_setup_cached(int channels, int rate, uint32_t crc);
// Rebuilds and caches the Vorbis setup header and shared codebook decode tables for (channels, rate, crc)
// or for a Vorbis Fsb5Sound (no-op for non-Vorbis sounds). Thread-safe.
bool prewarm_vorbis_setup(int channels, int rate, uint32_t crc);
bool prewarm_vorbis_setup(const Fsb5Sound& sound);

// Tests: override RADICAL_AUDIO_VORBIS_SHARED (-1 = follow env, 0 = per decoder, 1 = shared).
void set_vorbis_shared_for_tests(int mode);

// Bounded pool of initialized libvorbis decode states (vorbis_dsp_state + vorbis_block + packet/window/seek
// scratch buffers), keyed by shared Vorbis setup. Eliminates the hundreds of per-voice libvorbis malloc/free
// calls (res0_look decodemap, MDCT tables, floor looks, block arena) on open/close and saves ~1.5-2.5 ms of
// setup CPU per voice open on PS Vita.
struct VorbisDspPoolStats {
    uint64_t acquires = 0;
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t returns = 0;
    uint64_t evicted = 0;
    uint64_t dropped_full = 0;
    uint64_t dropped_oversize = 0;
    uint64_t dropped_failed = 0;
    size_t pooled_count = 0;
};
VorbisDspPoolStats vorbis_dsp_pool_stats();
// Frees all pooled Vorbis DSP states outside the pool mutex (audio::shutdown, tests).
void clear_vorbis_dsp_pool();
// Tests: clears the pool, resets stats, and sets the maximum pooled slot count (0 disables pooling).
void reset_vorbis_dsp_pool_for_tests(size_t max_slots = 16);

uint32_t crc32(const uint8_t* data, size_t size);

}  // namespace radical::audio
