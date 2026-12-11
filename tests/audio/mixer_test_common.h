// Shared fixtures and helpers for Radical's audio mixer, streamer, and priming ctest suites.
#pragma once

#include <vorbis/codec.h>
#include <vorbis/vorbisenc.h>

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include "audio/clip.h"
#include "audio/decoder.h"
#include "audio/fsb5.h"
#include "audio/mixer.h"
#include "audio/output.h"
#include "audio/vorbis_setup.h"
#include "audio/worker_log.h"
#include "core/foreground_io.h"
#include "core/log.h"
#include "serialize/io.h"

namespace radical::audio_test {

using namespace radical;
using namespace radical::audio;
namespace ser = radical::serialize;

constexpr double kPi = 3.14159265358979323846;

extern int g_failures;
extern thread_local bool g_track_heap;
extern thread_local uint64_t g_heap_allocs;
extern thread_local uint64_t g_heap_frees;

struct TrackHeap {
    uint64_t allocs0, frees0;
    TrackHeap() : allocs0(g_heap_allocs), frees0(g_heap_frees) { g_track_heap = true; }
    ~TrackHeap() { g_track_heap = false; }
    uint64_t allocs() const { return g_heap_allocs - allocs0; }
    uint64_t frees() const { return g_heap_frees - frees0; }
};

void check(bool ok, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
int finish_suite(const char* name);

inline float s16(int v) { return float(v) / 32768.0f; }

std::shared_ptr<ClipAudio> ramp_clip(const char* name, int frames, int rate, int base);
std::shared_ptr<ClipAudio> sine_clip(const char* name, int64_t from, int64_t frames, int rate, double hz);

struct Rig {
    Mixer mixer;
    std::vector<float> out;  // everything rendered
    explicit Rig(int rate, int real = 32, int virt = 512) : mixer(cfg(rate, real, virt)) {}
    explicit Rig(const MixerConfig& c) : mixer(c) {}
    static MixerConfig cfg(int rate, int real, int virt) {
        MixerConfig c;
        c.rate = rate;
        c.block = 1024;
        c.real_voices = real;
        c.virtual_voices = virt;
        c.frame_driven = true;
        return c;
    }
    void run(int64_t frames) {
        mixer.flush_staged();  // as audio::update_frame does once a frame
        size_t at = out.size();
        out.resize(at + size_t(frames) * 2);
        mixer.render(&out[at], int(frames));
        mixer.collect();
    }
    float l(int64_t i) const { return out[size_t(2 * i)]; }
    float r(int64_t i) const { return out[size_t(2 * i + 1)]; }
};

// A synthetic FSB5 bank (version 1 unless `version0`), PCM16 (or PCM8), one sound.
struct BankSpec {
    Codec codec = Codec::PCM16;
    int channels = 2;
    int rate_index = 8;  // 44100
    int samples = 1000;
    int channel_chunk = -1;  // a channels extra chunk with this value, -1 for none
    uint32_t offset = 0;     // the sound's data offset (multiple of 32)
    int64_t declared_data = -1;  // the header's data size, -1 for the real one
    bool version0 = false;
    int64_t sample_headers = -1;  // the header's sample-header size, -1 for the real one
    bool dangling_chunk = false;  // "more chunks follow" with none there
    size_t tail_padding = 0;      // extra trailing bytes inside the FSB5 data section
};

std::vector<uint8_t> make_bank(const BankSpec& b, std::vector<int16_t>* pcm_out = nullptr);
std::vector<uint8_t> make_vorbis_bank(int64_t samples, int64_t loud, int64_t* samples_out);
bool parses(const std::vector<uint8_t>& bank, std::string* why = nullptr);

// File-like bytes (not in memory, so the streamer thread reads them) whose reads past `allowed`
// wait until the test lets them through: a disk that falls behind.
class GatedBytes : public Bytes {
public:
    explicit GatedBytes(std::vector<uint8_t> b) : bytes_(std::move(b)) {}
    uint64_t size() const override { return bytes_.size(); }
    bool in_memory() const override { return false; }
    bool read(uint64_t off, void* dst, size_t len) override {
        if (off > bytes_.size() || len > bytes_.size() - off) return false;
        while (off + len > allowed.load() && !open_all.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        std::memcpy(dst, bytes_.data() + off, len);
        return true;
    }
    std::atomic<uint64_t> allowed{0};
    std::atomic<bool> open_all{false};

private:
    std::vector<uint8_t> bytes_;
};

// A device port that fails on cue, for the WASAPI loop's recovery.
struct FakePort : DevicePort {
    enum Fail { None, Padding, GetBuffer, ReleaseBuffer, NoEvents } fail = None;
    int fail_after = 5;
    std::atomic<int> calls{0};
    std::vector<float> buf = std::vector<float>(4096);
    bool wait(int) override {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (fail == NoEvents && calls.load() >= fail_after) return false;
        return true;
    }
    Status free_frames(uint32_t& frames) override {
        frames = 441;
        return ++calls > fail_after && fail == Padding ? Status::Lost : Status::Ok;
    }
    Status begin(uint32_t, void*& b) override {
        b = buf.data();
        return calls.load() > fail_after && fail == GetBuffer ? Status::Lost : Status::Ok;
    }
    void convert(const float*, void*, uint32_t) override {}
    Status end(uint32_t) override { return calls.load() > fail_after && fail == ReleaseBuffer ? Status::Lost : Status::Ok; }
    const char* last_error() const override { return "injected failure"; }
};

// --- A Play costs the main thread nothing; voices wait for their data (mixer.h, "Opening") --------------

// A real-time mixer (a streamer and a loader thread), rendered by the test as the device would.
struct RtRig {
    Mixer mixer;
    std::vector<float> out;
    explicit RtRig(int rate) : mixer(cfg(rate)) {}
    static MixerConfig cfg(int rate) {
        MixerConfig c;
        c.rate = rate;
        c.block = 1024;
        c.frame_driven = false;
        return c;
    }
    void run(int64_t frames, int pace_ms = 0) {
        for (int64_t k = 0; k < frames; k += 1024) {
            size_t at = out.size();
            out.resize(at + 1024 * 2);
            mixer.render(&out[at], 1024);
            mixer.collect();
            if (pace_ms) std::this_thread::sleep_for(std::chrono::milliseconds(pace_ms));
        }
    }
    float l(int64_t i) const { return out[size_t(2 * i)]; }
    int64_t first_sound() const {
        for (size_t i = 0; i < out.size() / 2; i++)
            if (out[2 * i] != 0) return int64_t(i);
        return -1;
    }
};

bool wait_for(const std::function<bool()>& done);

// File-like bytes that log their reads (bank offsets and destinations) and can fail past an offset.
class LoggedBytes : public Bytes {
public:
    explicit LoggedBytes(std::vector<uint8_t> b) : bytes_(std::move(b)) {}
    uint64_t size() const override { return bytes_.size(); }
    bool in_memory() const override { return false; }
    bool read(uint64_t off, void* dst, size_t len) override {
        {
            std::lock_guard<std::mutex> lock(mutex);
            reads.push_back({off, len, dst});
        }
        if (off > bytes_.size() || len > bytes_.size() - off || off + len > fail_past.load()) return false;
        if (delay_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
        std::memcpy(dst, bytes_.data() + off, len);
        return true;
    }
    struct Read {
        uint64_t offset;
        size_t len;
        void* dst;
    };
    std::mutex mutex;
    std::vector<Read> reads;
    std::atomic<uint64_t> fail_past{UINT64_MAX};
    int delay_ms = 0;

private:
    std::vector<uint8_t> bytes_;
};

// A file (for SharedFile) whose reads inside [lo, hi) wait until `open` is set: a slow card read of one clip's
// bank, with other clips in the same file. Every handle of it shares the gate.
struct FileGate {
    std::vector<uint8_t> bytes;
    uint64_t lo = 0, hi = 0;
    std::atomic<bool> open{false};
    std::atomic<bool> waiting{false};
    std::atomic<int> handles{0};
};
class GatedFile : public ser::IFile {
public:
    explicit GatedFile(std::shared_ptr<FileGate> g) : g_(std::move(g)) { g_->handles++; }
    uint64_t size() const override { return g_->bytes.size(); }
    bool read(uint64_t off, void* dst, size_t len) override {
        if (off > g_->bytes.size() || len > g_->bytes.size() - off) return false;
        while (off < g_->hi && off + len > g_->lo && !g_->open.load()) {
            g_->waiting.store(true);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        std::memcpy(dst, g_->bytes.data() + off, len);
        return true;
    }

private:
    std::shared_ptr<FileGate> g_;
};

void run_realtime(RtRig& rig, int64_t frames);

// File-like bytes whose reads wait while `hold` is set (`waiting` says one does), then take `delay_ms` (the next
// one also `delay_once_ms`).
class HoldBytes : public Bytes {
public:
    explicit HoldBytes(std::vector<uint8_t> b) : bytes_(std::move(b)) {}
    uint64_t size() const override { return bytes_.size(); }
    bool in_memory() const override { return false; }
    bool read(uint64_t off, void* dst, size_t len) override {
        if (off > bytes_.size() || len > bytes_.size() - off) return false;
        while (hold.load()) {
            waiting.store(true);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const int ms = delay_ms.load() + delay_once_ms.exchange(0);
        if (ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        reads++;
        std::memcpy(dst, bytes_.data() + off, len);
        return true;
    }
    std::atomic<bool> hold{false}, waiting{false};
    std::atomic<int> delay_ms{0}, delay_once_ms{0}, reads{0};

private:
    std::vector<uint8_t> bytes_;
};

void render_block(RtRig& rig);
std::vector<float> decode_all(const ClipAudio& clip, int64_t from);

}  // namespace radical::audio_test
