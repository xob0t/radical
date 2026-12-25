#include "audio/decoder.h"

#include <vorbis/codec.h>
#include <vorbis/vorbisenc.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <thread>
#include <tuple>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

#include "audio/vorbis_setup.h"
#include "audio/worker_log.h"
#include "core/env_switch.h"
#include "core/log.h"
#include "core/native_thread.h"
#include "serialize/io.h"
#include "core/mutex.h"

namespace radical::audio {

// --- Worker threads' log lines (worker_log.h) ------------------------------------------------------

namespace {
struct WorkerRegistry {
    platform::Mutex mutex;
    std::vector<std::thread::id> ids;  // a few: two or three a mixer
};
// Never destroyed: outlives every global Engine/Mixer regardless of static destruction order across TUs.
WorkerRegistry& worker_registry() {
    static WorkerRegistry* reg = new WorkerRegistry();
    return *reg;
}
}  // namespace

WorkerThreadLogs::WorkerThreadLogs() : id_(std::this_thread::get_id()) {
    WorkerRegistry& reg = worker_registry();
    std::lock_guard<platform::Mutex> lock(reg.mutex);
    reg.ids.push_back(id_);
}

WorkerThreadLogs::~WorkerThreadLogs() {
    WorkerRegistry& reg = worker_registry();
    std::lock_guard<platform::Mutex> lock(reg.mutex);
    auto it = std::find(reg.ids.begin(), reg.ids.end(), id_);
    if (it != reg.ids.end()) reg.ids.erase(it);
}

bool on_worker_thread() {
    const std::thread::id me = std::this_thread::get_id();
    WorkerRegistry& reg = worker_registry();
    std::lock_guard<platform::Mutex> lock(reg.mutex);
    return std::find(reg.ids.begin(), reg.ids.end(), me) != reg.ids.end();
}

size_t worker_thread_count() {
    WorkerRegistry& reg = worker_registry();
    std::lock_guard<platform::Mutex> lock(reg.mutex);
    return reg.ids.size();
}

// --- Bytes ----------------------------------------------------------------------------------------

bool MemoryBytes::read(uint64_t offset, void* dst, size_t len) {
    if (offset > bytes_.size() || len > bytes_.size() - offset) return false;
    std::memcpy(dst, bytes_.data() + offset, len);
    return true;
}

SharedFile::SharedFile(std::unique_ptr<serialize::IFile> file, Reopen reopen)
    : reopen_(std::move(reopen)), can_reopen_(bool(reopen_)) {
    if (!file) return;
    size_ = file->size();
    handles_[0] = std::make_unique<Handle>();
    handles_[0]->file = std::move(file);
    count_.store(1, std::memory_order_release);
}

SharedFile::~SharedFile() = default;

bool SharedFile::read(uint64_t offset, void* dst, size_t len) {
    const int n = count_.load(std::memory_order_acquire);
    if (n == 0) return false;
    // A free handle.
    for (int i = 0; i < n; i++) {
        std::unique_lock<platform::Mutex> lock(handles_[i]->mutex, std::try_to_lock);
        if (lock.owns_lock()) return handles_[i]->file->read(offset, dst, len);
    }
    // Every handle reads: another one, if the file can be opened again.
    if (n < kMaxHandles && can_reopen_.load(std::memory_order_relaxed)) {
        std::unique_lock<platform::Mutex> open_lock(open_mutex_);
        const int at = count_.load(std::memory_order_acquire);
        if (at < kMaxHandles) {
            std::unique_ptr<Handle> h;
            try {
                h = std::make_unique<Handle>();
                h->file = reopen_();
            } catch (const std::bad_alloc&) {
                h.reset();
            }
            if (h && h->file) {
                Handle* mine = h.get();
                std::lock_guard<platform::Mutex> lock(mine->mutex);
                handles_[at] = std::move(h);
                count_.store(at + 1, std::memory_order_release);
                open_lock.unlock();
                return mine->file->read(offset, dst, len);
            }
            can_reopen_.store(false);  // it can't be opened again: share the ones there are
        }
    }
    std::lock_guard<platform::Mutex> lock(handles_[0]->mutex);
    return handles_[0]->file->read(offset, dst, len);
}

bool FileBytes::read(uint64_t offset, void* dst, size_t len) {
    if (offset > size_ || len > size_ - offset) return false;
    return file_->read(offset_ + offset, dst, len);
}

uint32_t crc32(const uint8_t* p, size_t n) {
    static uint32_t table[256];
    static const bool init = [] {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1)));
            table[i] = c;
        }
        return true;
    }();
    (void)init;
    uint32_t c = 0xffffffffu;
    for (size_t i = 0; i < n; i++) c = table[(c ^ p[i]) & 0xff] ^ (c >> 8);
    return ~c;
}

namespace {

// --- PCM ------------------------------------------------------------------------------------------

class PcmDecoder : public Decoder {
public:
    PcmDecoder(const Fsb5Sound& s, std::shared_ptr<Bytes> data) : data_(std::move(data)), codec_(s.codec) {
        channels_ = s.channels;
        rate_ = s.rate;
        bytes_per_sample_ = codec_ == Codec::PCM8 ? 1 : codec_ == Codec::PCM16 ? 2 : 4;
        const int64_t frame_bytes = int64_t(bytes_per_sample_) * channels_;
        const int64_t in_data = int64_t(data_->size()) / frame_bytes;
        length_ = s.samples > 0 ? std::min<int64_t>(s.samples, in_data) : in_data;
    }

    int64_t read(float* out, int64_t frames) override {
        frames = std::min(frames, length_ - position_);
        if (frames <= 0) return 0;
        const size_t frame_bytes = size_t(bytes_per_sample_) * channels_;
        int64_t done = 0;
        while (done < frames) {
            const uint8_t* src = nullptr;
            int64_t n = frames - done;
            if (const uint8_t* mem = data_->data()) {
                src = mem + uint64_t(position_) * frame_bytes;
            } else if (const uint8_t* head = data_->view(uint64_t(position_) * frame_bytes, size_t(n) * frame_bytes)) {
                src = head;  // a file range's read-ahead
            } else if (memory_only_) {
                // What the read-ahead holds of it, and no more.
                const uint64_t at = uint64_t(position_) * frame_bytes, have = data_->memory_prefix();
                n = std::min<int64_t>(n, at < have ? int64_t((have - at) / frame_bytes) : 0);
                src = n > 0 ? data_->view(at, size_t(n) * frame_bytes) : nullptr;
                if (!src) {
                    blocked_ = true;
                    break;
                }
            } else {
                n = std::min<int64_t>(n, int64_t(kChunk / frame_bytes));
                scratch_.resize(size_t(n) * frame_bytes);
                if (!read_bytes(*data_, uint64_t(position_) * frame_bytes, scratch_.data(), scratch_.size())) {
                    failed_ = true;
                    break;
                }
                src = scratch_.data();
            }
            convert(src, out + done * channels_, size_t(n) * channels_);
            done += n;
            position_ += n;
        }
        return done;
    }

    bool seek(int64_t frame) override {
        position_ = std::clamp<int64_t>(frame, 0, length_);
        return true;
    }

private:
    static constexpr size_t kChunk = 64 * 1024;

    void convert(const uint8_t* src, float* dst, size_t count) const {
        switch (codec_) {
            case Codec::PCM8:  // FSB PCM8 is signed
                for (size_t i = 0; i < count; i++) dst[i] = float(int8_t(src[i])) * (1.0f / 128.0f);
                break;
            case Codec::PCM16: {
                constexpr float kScale = 1.0f / 32768.0f;
                size_t i = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
                const float32x4_t vscale = vdupq_n_f32(kScale);
                for (; i + 8 <= count; i += 8) {
                    int16_t tmp[8];
                    std::memcpy(tmp, src + 2 * i, sizeof(tmp));
                    const int16x8_t s16 = vld1q_s16(tmp);
                    const int32x4_t lo32 = vmovl_s16(vget_low_s16(s16));
                    const int32x4_t hi32 = vmovl_s16(vget_high_s16(s16));
                    vst1q_f32(dst + i, vmulq_f32(vcvtq_f32_s32(lo32), vscale));
                    vst1q_f32(dst + i + 4, vmulq_f32(vcvtq_f32_s32(hi32), vscale));
                }
#endif
                for (; i < count; i++)
                    dst[i] = float(int16_t(uint16_t(src[2 * i]) | uint16_t(src[2 * i + 1]) << 8)) * kScale;
                break;
            }
            case Codec::PCMFloat:
                std::memcpy(dst, src, count * 4);  // little-endian hosts
                break;
            default:  // PCM32
                for (size_t i = 0; i < count; i++) {
                    int32_t v;
                    std::memcpy(&v, src + 4 * i, 4);
                    dst[i] = float(double(v) * (1.0 / 2147483648.0));
                }
                break;
        }
    }

    std::shared_ptr<Bytes> data_;
    Codec codec_;
    int bytes_per_sample_ = 2;
    std::vector<uint8_t> scratch_;
};

// --- Scaled 16-bit PCM in memory ------------------------------------------------------------------

class ScaledPcm16Decoder : public Decoder {
public:
    ScaledPcm16Decoder(int channels, int rate, int64_t frames, std::shared_ptr<Bytes> data, float scale)
        : data_(std::move(data)), scale_(scale) {
        channels_ = channels;
        rate_ = rate;
        const uint64_t avail = data_->size() / (sizeof(int16_t) * size_t(channels));
        const int64_t clamped_avail = avail > uint64_t(INT64_MAX) ? INT64_MAX : int64_t(avail);
        length_ = std::min(std::max<int64_t>(0, frames), clamped_avail);
        samples_ = reinterpret_cast<const int16_t*>(data_->data());
    }

    int64_t read(float* out, int64_t frames) override {
        if (frames <= 0 || position_ >= length_) return 0;
        frames = std::min(frames, length_ - position_);
        const int16_t* src = samples_ + position_ * channels_;
        const size_t count = size_t(frames) * size_t(channels_);
        size_t i = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
        const float32x4_t vscale = vdupq_n_f32(scale_);
        for (; i + 8 <= count; i += 8) {
            const int16x8_t s16 = vld1q_s16(src + i);
            const int32x4_t lo32 = vmovl_s16(vget_low_s16(s16));
            const int32x4_t hi32 = vmovl_s16(vget_high_s16(s16));
            vst1q_f32(out + i, vmulq_f32(vcvtq_f32_s32(lo32), vscale));
            vst1q_f32(out + i + 4, vmulq_f32(vcvtq_f32_s32(hi32), vscale));
        }
#endif
        for (; i < count; i++) out[i] = float(src[i]) * scale_;
        position_ += frames;
        return frames;
    }

    bool seek(int64_t frame) override {
        position_ = std::clamp<int64_t>(frame, 0, length_);
        return true;
    }

private:
    std::shared_ptr<Bytes> data_;
    const int16_t* samples_;  // data_'s bytes (a vector's storage: aligned for int16_t)
    float scale_;
};

// --- IMA ADPCM ------------------------------------------------------------------------------------

// FSB5 IMA ADPCM (Unity's "ADPCM" compression format), the Xbox layout as vgmstream's xbox_ima decodes it: blocks of
// 36 bytes a channel. A block starts with each channel's 4-byte header (the first sample as a little-endian int16, the
// step index, a reserved byte), then the channels' nibbles interleaved 4 bytes (8 samples) at a time, low nibble
// first. A block holds 64 samples a channel: the header's sample, then 63 decoded nibbles; the last nibble is not
// used. One and two channels only (FMOD lays out more channels differently, and no game we run has them).
class ImaAdpcmDecoder : public Decoder {
public:
    static constexpr int kBlockBytesPerChannel = 36;
    static constexpr int kBlockFrames = 64;

    ImaAdpcmDecoder(const Fsb5Sound& s, std::shared_ptr<Bytes> data) : data_(std::move(data)) {
        channels_ = s.channels;
        rate_ = s.rate;
        block_bytes_ = size_t(kBlockBytesPerChannel) * size_t(channels_);
        const int64_t blocks = int64_t(data_->size() / block_bytes_);
        const int64_t in_data = blocks * kBlockFrames;
        length_ = s.samples > 0 ? std::min<int64_t>(s.samples, in_data) : in_data;
    }

    int64_t read(float* out, int64_t frames) override {
        frames = std::min(frames, length_ - position_);
        int64_t done = 0;
        while (done < frames) {
            const int64_t block = position_ / kBlockFrames;
            if (block != decoded_block_ && !decode_block(block)) break;
            const int64_t within = position_ - block * kBlockFrames;
            const int64_t n = std::min<int64_t>(frames - done, kBlockFrames - within);
            std::memcpy(out + done * channels_, block_ + within * channels_,
                        size_t(n) * size_t(channels_) * sizeof(float));
            done += n;
            position_ += n;
        }
        return done;
    }

    bool seek(int64_t frame) override {
        position_ = std::clamp<int64_t>(frame, 0, length_);
        return true;
    }

private:
    bool decode_block(int64_t block) {
        const uint64_t at = uint64_t(block) * block_bytes_;
        const uint8_t* src = data_->view(at, block_bytes_);  // memory, or a file range's read-ahead
        if (!src) {
            if (memory_only_) {
                blocked_ = true;
                return false;
            }
            if (!read_bytes(*data_, at, scratch_, block_bytes_)) {
                failed_ = true;
                return false;
            }
            src = scratch_;
        }
        static const int16_t kSteps[89] = {
            7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,    23,    25,    28,
            31,    34,    37,    41,    45,    50,    55,    60,    66,    73,    80,    88,    97,    107,   118,
            130,   143,   157,   173,   190,   209,   230,   253,   279,   307,   337,   371,   408,   449,   494,
            544,   598,   658,   724,   796,   876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
            2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,
            9493,  10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
        static const int8_t kIndex[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};
        const int ch = channels_;
        for (int c = 0; c < ch; c++) {
            const uint8_t* h = src + 4 * c;
            int32_t hist = int16_t(uint16_t(h[0]) | uint16_t(h[1]) << 8);
            int index = std::clamp<int>(int8_t(h[2]), 0, 88);
            float* dst = block_ + c;
            dst[0] = float(hist) * (1.0f / 32768.0f);
            for (int i = 0; i < kBlockFrames - 1; i++) {
                const uint8_t byte = src[4 * ch + (i / 8) * 4 * ch + 4 * c + (i % 8) / 2];
                const int nibble = (byte >> ((i & 1) * 4)) & 0xf;
                const int step = kSteps[index];
                int delta = step >> 3;
                if (nibble & 1) delta += step >> 2;
                if (nibble & 2) delta += step >> 1;
                if (nibble & 4) delta += step;
                if (nibble & 8) delta = -delta;
                hist = std::clamp<int32_t>(hist + delta, -32768, 32767);
                index = std::clamp<int>(index + kIndex[nibble], 0, 88);
                dst[size_t(i + 1) * size_t(ch)] = float(hist) * (1.0f / 32768.0f);
            }
        }
        decoded_block_ = block;
        return true;
    }

    std::shared_ptr<Bytes> data_;
    size_t block_bytes_ = 0;
    int64_t decoded_block_ = -1;
    float block_[kBlockFrames * 2]{};             // decoded block, interleaved (1-2 ch)
    uint8_t scratch_[kBlockBytesPerChannel * 2]{};  // compressed block read buffer (1-2 ch)
};

// --- Vorbis ---------------------------------------------------------------------------------------

// FSB5 Vorbis data: packets one after another, each a little-endian u16 size and the packet;
// a size of 0 (padding) ends the stream. The three header packets are not stored.
// A setup header's decoding state, shared by every decoder of a sound encoded with it: the vorbis_info with its
// codebooks unpacked and their decode tables built. libvorbis builds those tables on a vorbis_info's first
// vorbis_synthesis_init and keeps them in it; decoding only reads them (the dsp state and block are per decoder).
// Building them is most of what opening a Vorbis stream costs (about 0.5 ms of 0.75 on a PC; on the PS Vita 9-12 ms
// a decoder, 1.4-2.6 ms shared), and every Play opens a stream, while a game's banks use a few setups.
// RADICAL_AUDIO_VORBIS_SHARED=0 builds them per decoder again.
struct VorbisSharedInfo {
    vorbis_info vi{};
    vorbis_comment vc{};
    bool ok = false;

    explicit VorbisSharedInfo(const VorbisHeaders& h) {
        vorbis_info_init(&vi);
        vorbis_comment_init(&vc);
        if (!headerin(&vi, &vc, h)) return;
        vorbis_dsp_state vd{};
        if (vorbis_synthesis_init(&vd, &vi) != 0) return;  // builds the codebooks' decode tables into vi
        vorbis_dsp_clear(&vd);                              // leaves them there
        ok = true;
    }
    ~VorbisSharedInfo() {
        vorbis_comment_clear(&vc);
        vorbis_info_clear(&vi);
    }
    VorbisSharedInfo(const VorbisSharedInfo&) = delete;
    VorbisSharedInfo& operator=(const VorbisSharedInfo&) = delete;

    static bool headerin(vorbis_info* vi, vorbis_comment* vc, const VorbisHeaders& h) {
        ogg_packet op{};
        const std::vector<uint8_t>* packets[3] = {&h.ident, &h.comment, &h.setup};
        for (int i = 0; i < 3; i++) {
            op.packet = const_cast<unsigned char*>(packets[i]->data());
            op.bytes = long(packets[i]->size());
            op.b_o_s = i == 0;
            op.packetno = i;
            op.granulepos = -1;
            if (vorbis_synthesis_headerin(vi, vc, &op) != 0) return false;
        }
        return true;
    }
};

std::atomic<int> g_vorbis_shared_override{-1};

bool vorbis_shared_enabled() {
    const int ov = g_vorbis_shared_override.load(std::memory_order_acquire);
    if (ov >= 0) return ov != 0;
    static const bool on = [] {
        const bool v = env_switch("RADICAL_AUDIO_VORBIS_SHARED", true);
        if (!v) AUDIO_LOG(Info, "Vorbis setups built per decoder (RADICAL_AUDIO_VORBIS_SHARED=0)");
        return v;
    }();
    return on;
}

struct VorbisSharedCache {
    platform::Mutex mutex;
    std::map<const VorbisHeaders*, std::shared_ptr<const VorbisSharedInfo>> entries;
};
// Never destroyed: worker threads may still open streams while statics are torn down at exit.
VorbisSharedCache& vorbis_shared_cache() {
    static VorbisSharedCache* cache = new VorbisSharedCache();
    return *cache;
}

bool vorbis_shared_cached(const VorbisHeaders* headers) {
    if (!headers) return false;
    VorbisSharedCache& c = vorbis_shared_cache();
    std::lock_guard<platform::Mutex> lock(c.mutex);
    return c.entries.find(headers) != c.entries.end();
}

// The shared state for a setup's headers (vorbis_headers keeps those for the process, so the pointer names the
// setup). Null when it can't be built: the decoder then builds its own, as it would without sharing.
// Builds outside the cache lock so a cold codebook unpack on the loader thread never stalls warm cache hits.
std::shared_ptr<const VorbisSharedInfo> vorbis_shared_info(const std::shared_ptr<const VorbisHeaders>& headers) {
    if (!headers) return nullptr;
    VorbisSharedCache& c = vorbis_shared_cache();
    {
        std::lock_guard<platform::Mutex> lock(c.mutex);
        auto it = c.entries.find(headers.get());
        if (it != c.entries.end()) return it->second;
    }
    auto info = std::make_shared<const VorbisSharedInfo>(*headers);
    if (!info->ok) info.reset();
    std::lock_guard<platform::Mutex> lock(c.mutex);
    auto [it, inserted] = c.entries.emplace(headers.get(), std::move(info));
    return it->second;
}

// Reusable per-voice libvorbis decode state keyed by VorbisSharedInfo. Keeping initialized
// vorbis_dsp_state (MDCT/floor/residue lookups + PCM double buffer), vorbis_block (consolidated
// localstore arena), and packet/window/seek vectors across voice lifecycles avoids hundreds of
// _ogg_malloc/_ogg_free calls per voice open/close (reducing newlib __malloc_lock contention on
// PS Vita and cutting ~1.5-2.5 ms of setup CPU per open).
struct VorbisDspState {
    std::shared_ptr<const VorbisSharedInfo> shared;
    vorbis_dsp_state vd{};
    vorbis_block vb{};
    bool ready = false;
    std::vector<uint8_t> packet;
    std::vector<uint8_t> window;
    std::vector<VorbisSeekEntry> seek;

    explicit VorbisDspState(std::shared_ptr<const VorbisSharedInfo> s) : shared(std::move(s)) {
        if (!shared || !shared->ok) return;
        // libvorbis takes vorbis_info* non-const; decoding only reads its immutable setup & fullbooks.
        vorbis_info* vi = const_cast<vorbis_info*>(&shared->vi);
        if (vorbis_synthesis_init(&vd, vi) != 0) return;
        vorbis_block_init(&vd, &vb);
        ready = true;
    }
    ~VorbisDspState() {
        if (ready) {
            vorbis_block_clear(&vb);
            vorbis_dsp_clear(&vd);
        }
    }
    VorbisDspState(const VorbisDspState&) = delete;
    VorbisDspState& operator=(const VorbisDspState&) = delete;

    // Resets all per-stream synthesis state while preserving backend lookups and buffer capacities.
    bool reset() {
        if (!ready || vorbis_synthesis_restart(&vd) != 0) return false;
        vd.lW = 0;
        vd.W = 0;
        vd.nW = 0;
        vd.glue_bits = 0;
        vd.time_bits = 0;
        vd.floor_bits = 0;
        vd.res_bits = 0;
        if (vd.pcm && vd.vi && vd.pcm_storage > 0) {
            for (int c = 0; c < vd.vi->channels; ++c) {
                if (vd.pcm[c]) std::memset(vd.pcm[c], 0, size_t(vd.pcm_storage) * sizeof(float));
            }
        }
        vb.pcm = nullptr;
        vb.pcmend = 0;
        vb.eofflag = 0;
        vb.granulepos = 0;
        vb.sequence = 0;
        vb.lW = 0;
        vb.W = 0;
        vb.nW = 0;
        vb.mode = 0;
        vb.glue_bits = 0;
        vb.time_bits = 0;
        vb.floor_bits = 0;
        vb.res_bits = 0;
        packet.clear();
        window.clear();
        seek.clear();
        return true;
    }
};

class VorbisDspPool {
public:
    static constexpr size_t kDefaultMaxSlots = 24;
    static constexpr size_t kWindowBytes = 128 * 1024;
    static constexpr size_t kMaxPacketBytes = 64 * 1024;
    static constexpr size_t kMaxSeekEntries = 4096;
    static constexpr long kMaxBlockArenaBytes = 256 * 1024;

    VorbisDspPool() : max_slots_(kDefaultMaxSlots), slots_(kDefaultMaxSlots) {}

    std::unique_ptr<VorbisDspState> acquire(const std::shared_ptr<const VorbisSharedInfo>& shared,
                                            bool prefer_window) {
        if (!shared || !shared->ok) return nullptr;
        std::unique_ptr<VorbisDspState> out;
        {
            std::lock_guard<platform::Mutex> lock(mutex_);
            acquires_++;
            size_t best = SIZE_MAX;
            bool best_win_match = false;
            uint64_t best_lru = 0;
            for (size_t i = 0; i < count_; ++i) {
                if (slots_[i].state->shared.get() != shared.get()) continue;
                const bool win_match = (slots_[i].state->window.capacity() > 0) == prefer_window;
                if (best == SIZE_MAX || (win_match && !best_win_match) ||
                    (win_match == best_win_match && slots_[i].lru > best_lru)) {
                    best = i;
                    best_win_match = win_match;
                    best_lru = slots_[i].lru;
                }
            }
            if (best != SIZE_MAX) {
                out = std::move(slots_[best].state);
                slots_[best] = std::move(slots_[--count_]);
                hits_++;
            } else {
                misses_++;
            }
        }
        // Reset or construct outside mutex_ so no heap or libvorbis work happens under the lock.
        if (out) {
            if (out->reset()) return out;
            out.reset();
        }
        out = std::make_unique<VorbisDspState>(shared);
        if (!out->ready) out.reset();
        return out;
    }

    void release(std::unique_ptr<VorbisDspState> state, bool poisoned) noexcept {
        if (!state || !state->ready || !state->shared) return;
        if (poisoned) {
            {
                std::lock_guard<platform::Mutex> lock(mutex_);
                returns_++;
                dropped_failed_++;
            }
            return;  // `state` destroys outside mutex_
        }
        // Trim anomalously large scratch buffers outside mutex_.
        if (state->window.capacity() > kWindowBytes) std::vector<uint8_t>().swap(state->window);
        if (state->packet.capacity() > kMaxPacketBytes) std::vector<uint8_t>().swap(state->packet);
        if (state->seek.capacity() > kMaxSeekEntries) std::vector<VorbisSeekEntry>().swap(state->seek);
        if (state->vb.localalloc > kMaxBlockArenaBytes) {
            {
                std::lock_guard<platform::Mutex> lock(mutex_);
                returns_++;
                dropped_oversize_++;
            }
            return;  // `state` destroys outside mutex_
        }
        std::unique_ptr<VorbisDspState> discard;  // destroyed outside mutex_
        {
            std::lock_guard<platform::Mutex> lock(mutex_);
            returns_++;
            if (max_slots_ == 0) {
                dropped_full_++;
                discard = std::move(state);
            } else if (count_ < max_slots_) {
                slots_[count_++] = Slot{std::move(state), ++lru_};
            } else {
                // Full: evict the oldest slot belonging to a different Vorbis setup so scene transitions
                // shift the pool cleanly; if all slots already match this setup, drop the incoming one.
                size_t victim = SIZE_MAX;
                uint64_t oldest_lru = UINT64_MAX;
                for (size_t i = 0; i < count_; ++i) {
                    if (slots_[i].state->shared.get() != state->shared.get() && slots_[i].lru < oldest_lru) {
                        victim = i;
                        oldest_lru = slots_[i].lru;
                    }
                }
                if (victim != SIZE_MAX) {
                    discard = std::move(slots_[victim].state);
                    slots_[victim] = Slot{std::move(state), ++lru_};
                    evicted_++;
                } else {
                    dropped_full_++;
                    discard = std::move(state);
                }
            }
        }
    }

    void clear() noexcept {
        for (;;) {
            std::unique_ptr<VorbisDspState> batch[16];
            size_t taken = 0;
            {
                std::lock_guard<platform::Mutex> lock(mutex_);
                while (count_ > 0 && taken < 16) batch[taken++] = std::move(slots_[--count_].state);
            }
            if (taken == 0) break;
            // `batch` destroys outside mutex_.
        }
    }

    void reset_for_tests(size_t max_slots) {
        clear();
        std::vector<Slot> fresh(max_slots);
        std::vector<Slot> old;
        {
            std::lock_guard<platform::Mutex> lock(mutex_);
            old.swap(slots_);
            slots_.swap(fresh);
            max_slots_ = max_slots;
            count_ = 0;
            lru_ = 0;
            acquires_ = hits_ = misses_ = returns_ = evicted_ = 0;
            dropped_full_ = dropped_oversize_ = dropped_failed_ = 0;
        }
        // `old` (and any concurrently released entries) destroy outside mutex_.
    }

    VorbisDspPoolStats stats() const {
        std::lock_guard<platform::Mutex> lock(mutex_);
        return VorbisDspPoolStats{acquires_, hits_, misses_, returns_, evicted_, dropped_full_, dropped_oversize_,
                                  dropped_failed_, count_};
    }

private:
    struct Slot {
        std::unique_ptr<VorbisDspState> state;
        uint64_t lru = 0;
    };
    mutable platform::Mutex mutex_;
    size_t max_slots_ = kDefaultMaxSlots;
    std::vector<Slot> slots_;  // fixed to max_slots_: O(1) push/pop, never reallocs under mutex_
    size_t count_ = 0;
    uint64_t lru_ = 0;
    uint64_t acquires_ = 0;
    uint64_t hits_ = 0;
    uint64_t misses_ = 0;
    uint64_t returns_ = 0;
    uint64_t evicted_ = 0;
    uint64_t dropped_full_ = 0;
    uint64_t dropped_oversize_ = 0;
    uint64_t dropped_failed_ = 0;
};

// Never destroyed: worker threads may still release decoders while statics are torn down at exit.
VorbisDspPool& vorbis_dsp_pool() {
    static VorbisDspPool* pool = new VorbisDspPool();
    return *pool;
}

// FSB5 Vorbis data: packets one after another, each a little-endian u16 size and the packet;
// a size of 0 (padding) ends the stream. The three header packets are not stored.
class VorbisDecoder : public Decoder {
public:
    VorbisDecoder(const Fsb5Sound& s, std::shared_ptr<Bytes> data, std::shared_ptr<const VorbisHeaders> headers)
        : data_(std::move(data)), headers_(std::move(headers)) {
        channels_ = s.channels;
        rate_ = s.rate;
        length_ = s.samples;
        std::shared_ptr<const VorbisSharedInfo> shared;
        if (vorbis_shared_enabled()) shared = vorbis_shared_info(headers_);
        if (shared) {
            if (shared->vi.channels != channels_ || shared->vi.rate != rate_) {
                failed_ = true;
                return;
            }
            const bool prefer_window = !data_->in_memory() && data_->memory_prefix() < data_->size();
            dsp_ = vorbis_dsp_pool().acquire(shared, prefer_window);
            if (!dsp_) {
                failed_ = true;
                return;
            }
            dsp_->seek.assign(s.vorbis_seek.begin(), s.vorbis_seek.end());
            vd_ = &dsp_->vd;
            vb_ = &dsp_->vb;
            ready_ = true;
            return;
        }
        // Fallback path when RADICAL_AUDIO_VORBIS_SHARED=0 (or shared setup build failed): unpooled per-decoder state.
        own_ = std::make_unique<OwnState>(*headers_, s.vorbis_seek, channels_, rate_);
        if (!own_->ready) {
            own_.reset();
            failed_ = true;
            return;
        }
        vd_ = &own_->vd;
        vb_ = &own_->vb;
        ready_ = true;
    }

    ~VorbisDecoder() override {
        if (dsp_) vorbis_dsp_pool().release(std::move(dsp_), failed_ || packet_errors_ > 0);
    }

    bool ok() const { return ready_ && !failed_; }

    int64_t read(float* out, int64_t frames) override {
        if (!ready_) return 0;
        // Cooperatively yield every kSeekYieldFrames discarded frames during coarse seek catch-up so
        // multi-second Vorbis seeks (which decode and discard packets between seek-table entries)
        // never monopolize a shared Core 2 worker core and convoy Core 0 on __malloc_lock.
        constexpr int64_t kSeekYieldFrames = 2048;
        int64_t skipped_since_yield = 0;
        int64_t done = 0;
        while (done < frames && position_ < length_) {
            float** pcm = nullptr;
            int n = vorbis_synthesis_pcmout(vd_, &pcm);
            if (n > 0) {
                if (skip_ > 0) {
                    int take = int(std::min<int64_t>(n, skip_));
                    vorbis_synthesis_read(vd_, take);
                    skip_ -= take;
                    skipped_since_yield += take;
                    if (skip_ > 0 && skipped_since_yield >= kSeekYieldFrames) {
                        skipped_since_yield = 0;
                        platform::yield_thread();
                    }
                    continue;
                }
                int take = int(std::min<int64_t>({int64_t(n), frames - done, length_ - position_}));
                float* dst = out + done * channels_;
                if (channels_ == 1) {
                    std::memcpy(dst, pcm[0], size_t(take) * sizeof(float));
                } else if (channels_ == 2) {
                    const float* src0 = pcm[0];
                    const float* src1 = pcm[1];
                    int i = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
                    for (; i + 4 <= take; i += 4) {
                        float32x4x2_t v;
                        v.val[0] = vld1q_f32(src0 + i);
                        v.val[1] = vld1q_f32(src1 + i);
                        vst2q_f32(dst + 2 * i, v);
                    }
#endif
                    for (; i < take; i++) {
                        dst[2 * i] = src0[i];
                        dst[2 * i + 1] = src1[i];
                    }
                } else {
                    // Map Vorbis I channel order to standard SMPTE/WAVE order (FL, FR, C, LFE, RL, RR, SL, SR)
                    // so multichannel stereo downmixing handles PCM and Vorbis uniformly.
                    static constexpr int kVorbisToSmpte[9][8] = {
                        {0},                          // 0 (unused)
                        {0},                          // 1: M
                        {0, 1},                       // 2: L, R
                        {0, 2, 1},                    // 3: L, C, R -> L, R, C
                        {0, 1, 2, 3},                 // 4: FL, FR, RL, RR
                        {0, 2, 1, 3, 4},              // 5: FL, C, FR, RL, RR -> FL, FR, C, RL, RR
                        {0, 2, 1, 5, 3, 4},           // 6: FL, C, FR, RL, RR, LFE -> FL, FR, C, LFE, RL, RR
                        {0, 2, 1, 6, 5, 3, 4},        // 7: FL, C, FR, SL, SR, RC, LFE -> FL, FR, C, LFE, RC, SL, SR
                        {0, 2, 1, 7, 5, 6, 3, 4},     // 8: FL, C, FR, SL, SR, RL, RR, LFE -> FL, FR, C, LFE, RL, RR, SL, SR
                    };
                    const int* ch_map = (channels_ >= 1 && channels_ <= 8) ? kVorbisToSmpte[channels_] : nullptr;
                    for (int c = 0; c < channels_; c++) {
                        const float* src = pcm[ch_map ? ch_map[c] : c];
                        for (int i = 0; i < take; i++) dst[i * channels_ + c] = src[i];
                    }
                }
                vorbis_synthesis_read(vd_, take);
                done += take;
                position_ += take;
                continue;
            }
            if (!feed_packet()) break;
        }
        return done;
    }

    bool seek(int64_t frame) override {
        if (!ready_) return false;
        frame = std::clamp<int64_t>(frame, 0, length_);
        VorbisSeekEntry from{0, 0};
        for (const VorbisSeekEntry& e : seek_table()) {
            if (int64_t(e.sample) > frame) break;
            from = e;
        }
        vorbis_synthesis_restart(vd_);
        offset_ = from.offset;
        packetno_ = 3;
        skip_ = frame - int64_t(from.sample);
        position_ = frame;
        ended_ = false;
        return true;
    }

private:
    struct OwnState {
        vorbis_info vi{};
        vorbis_comment vc{};
        vorbis_dsp_state vd{};
        vorbis_block vb{};
        bool ready = false;
        std::vector<uint8_t> packet;
        std::vector<uint8_t> window;
        std::vector<VorbisSeekEntry> seek;

        OwnState(const VorbisHeaders& h, const std::vector<VorbisSeekEntry>& seek_in, int channels, int rate)
            : seek(seek_in) {
            vorbis_info_init(&vi);
            vorbis_comment_init(&vc);
            if (!VorbisSharedInfo::headerin(&vi, &vc, h)) return;
            if (vi.channels != channels || vi.rate != rate || vorbis_synthesis_init(&vd, &vi) != 0) return;
            vorbis_block_init(&vd, &vb);
            ready = true;
        }
        ~OwnState() {
            if (ready) {
                vorbis_block_clear(&vb);
                vorbis_dsp_clear(&vd);
            }
            vorbis_comment_clear(&vc);
            vorbis_info_clear(&vi);
        }
        OwnState(const OwnState&) = delete;
        OwnState& operator=(const OwnState&) = delete;
    };

    std::vector<uint8_t>& packet_buf() { return dsp_ ? dsp_->packet : own_->packet; }
    std::vector<uint8_t>& window_buf() { return dsp_ ? dsp_->window : own_->window; }
    const std::vector<VorbisSeekEntry>& seek_table() const { return dsp_ ? dsp_->seek : own_->seek; }

    bool feed_packet() {
        if (ended_) return false;
        uint8_t sz[2];
        if (!fetch(offset_, sz, 2)) return blocked_ ? false : end();  // blocked: the same packet next time
        const size_t size = size_t(sz[0]) | size_t(sz[1]) << 8;
        if (size == 0) return end();
        std::vector<uint8_t>& packet = packet_buf();
        packet.resize(size);
        if (!fetch(offset_ + 2, packet.data(), size)) return blocked_ ? false : end();
        offset_ += 2 + size;
        ogg_packet op{};
        op.packet = packet.data();
        op.bytes = long(size);
        op.packetno = packetno_++;
        op.granulepos = -1;
        if (vorbis_synthesis(vb_, &op) == 0) vorbis_synthesis_blockin(vd_, vb_);
        else packet_errors_++;
        return true;
    }

    bool end() {
        ended_ = true;
        return false;
    }

    // Reads through a window, so streams from files read in large pieces.
    bool fetch(uint64_t off, uint8_t* dst, size_t len) {
        if (const uint8_t* mem = data_->data()) {
            if (off > data_->size() || len > data_->size() - off) return false;
            std::memcpy(dst, mem + off, len);
            return true;
        }
        if (const uint8_t* head = data_->view(off, len)) {  // a file range's read-ahead
            std::memcpy(dst, head, len);
            return true;
        }
        std::vector<uint8_t>& window = window_buf();
        if (off < window_start_ || off + len > window_start_ + window.size()) {
            if (off >= data_->size()) return false;
            if (memory_only_) {  // the file's turn comes later
                blocked_ = true;
                return false;
            }
            size_t want = size_t(std::min<uint64_t>(std::max<size_t>(kWindow, len), data_->size() - off));
            window.resize(want);
            if (!read_bytes(*data_, off, window.data(), want)) {
                failed_ = true;
                window.clear();
                return false;
            }
            window_start_ = off;
            if (len > want) return false;
        }
        std::memcpy(dst, window.data() + (off - window_start_), len);
        return true;
    }

    static constexpr size_t kWindow = VorbisDspPool::kWindowBytes;
    std::shared_ptr<Bytes> data_;
    std::shared_ptr<const VorbisHeaders> headers_;
    std::unique_ptr<VorbisDspState> dsp_;  // pooled when vorbis_shared_enabled()
    std::unique_ptr<OwnState> own_;        // unpooled fallback when RADICAL_AUDIO_VORBIS_SHARED=0
    vorbis_dsp_state* vd_ = nullptr;
    vorbis_block* vb_ = nullptr;
    bool ready_ = false, ended_ = false;
    uint64_t offset_ = 0;
    int64_t packetno_ = 3;
    int64_t skip_ = 0;
    uint64_t window_start_ = 0;
};

}  // namespace

bool can_decode(Codec c) {
    return c == Codec::PCM8 || c == Codec::PCM16 || c == Codec::PCM32 || c == Codec::PCMFloat || c == Codec::Vorbis ||
           c == Codec::IMAADPCM;
}

namespace {
struct VorbisHeadersCache {
    platform::Mutex mutex;
    std::map<std::tuple<int, int, uint32_t>, std::shared_ptr<const VorbisHeaders>> entries;
};
// Never destroyed: worker threads may still open/prewarm streams while statics are torn down at exit.
VorbisHeadersCache& vorbis_headers_cache() {
    static VorbisHeadersCache* cache = new VorbisHeadersCache();
    return *cache;
}
}  // namespace

std::shared_ptr<const VorbisHeaders> vorbis_headers(int channels, int rate, uint32_t crc) {
    VorbisHeadersCache& c = vorbis_headers_cache();
    const auto key = std::make_tuple(channels, rate, crc);
    {
        std::lock_guard<platform::Mutex> lock(c.mutex);
        auto it = c.entries.find(key);
        if (it != c.entries.end()) return it->second;
    }
    const double t0 = now_seconds();
    std::shared_ptr<VorbisHeaders> found;
    // libvorbis's VBR modes from quality -0.1 to 1.0 (in 0.01 steps). Its setup header depends only on
    // channels, rate and quality (and is the same across a range of qualities). The headers are packed
    // from the encoder's setup alone (vorbis_setup.c): the same bytes as through vorbis_analysis_init,
    // without building the encoder's tables. Try Unity's default (0.7) and the 0.1 steps first so
    // common settings match quickly, then the remaining 0.01 steps so every quality is still covered.
    // Built outside the cache lock so a cold rebuild on the loader thread never stalls warm cache hits.
    auto try_quality = [&](int qi) {
        const float q = float(qi) / 100.0f;
        vorbis_info vi;
        vorbis_info_init(&vi);
        RadicalVorbisHeaders h;
        if (vorbis_encode_init_vbr(&vi, channels, rate, q) == 0 && radical_vorbis_headers(&vi, &h)) {
            if (crc32(h.setup, size_t(h.setup_bytes)) == crc) {
                found = std::make_shared<VorbisHeaders>();
                found->ident.assign(h.ident, h.ident + h.ident_bytes);
                found->comment.assign(h.comment, h.comment + h.comment_bytes);
                found->setup.assign(h.setup, h.setup + h.setup_bytes);
                found->quality = q;
            }
            radical_vorbis_headers_free(&h);
        }
        vorbis_info_clear(&vi);
    };
    static constexpr int kCommon[] = {70, 100, 80, 90, 60, 50, 40, 30, 20, 10, 0, -10};
    for (int qi : kCommon) {
        if (found) break;
        try_quality(qi);
    }
    for (int qi = 100; qi >= -10 && !found; qi--) {
        if (qi % 10 == 0) continue;  // already tried in kCommon
        try_quality(qi);
    }
    bool inserted = false;
    std::shared_ptr<const VorbisHeaders> result;
    {
        std::lock_guard<platform::Mutex> lock(c.mutex);
        auto [it, ok] = c.entries.emplace(key, std::move(found));
        inserted = ok;
        result = it->second;
    }
    if (inserted) {
        if (result)
            AUDIO_LOG(Info, "Vorbis setup %08x (%d ch, %d Hz): rebuilt with libvorbis at quality %.2f (%zu bytes) in %.1f ms",
                      crc, channels, rate, double(result->quality), result->setup.size(), (now_seconds() - t0) * 1000);
        else
            AUDIO_LOG(Error, "Vorbis setup %08x (%d ch, %d Hz): no libvorbis VBR mode has this setup header (%.1f ms)",
                      crc, channels, rate, (now_seconds() - t0) * 1000);
    }
    return result;
}

bool vorbis_setup_cached(int channels, int rate, uint32_t crc) {
    VorbisHeadersCache& c = vorbis_headers_cache();
    std::shared_ptr<const VorbisHeaders> h;
    {
        std::lock_guard<platform::Mutex> lock(c.mutex);
        auto it = c.entries.find(std::make_tuple(channels, rate, crc));
        if (it == c.entries.end()) return false;
        h = it->second;
    }
    if (!h) return true;  // negative-cached
    return !vorbis_shared_enabled() || vorbis_shared_cached(h.get());
}

bool prewarm_vorbis_setup(int channels, int rate, uint32_t crc) {
    if (channels < 1 || channels > kMaxChannels || rate <= 0 || rate > kMaxSampleRate) return false;
    auto h = vorbis_headers(channels, rate, crc);
    if (!h) return false;
    if (vorbis_shared_enabled()) (void)vorbis_shared_info(h);
    return true;
}

bool prewarm_vorbis_setup(const Fsb5Sound& sound) {
    if (sound.codec != Codec::Vorbis) return true;
    return prewarm_vorbis_setup(sound.channels, sound.rate, sound.vorbis_crc);
}

void set_vorbis_shared_for_tests(int mode) { g_vorbis_shared_override.store(mode, std::memory_order_release); }

VorbisDspPoolStats vorbis_dsp_pool_stats() { return vorbis_dsp_pool().stats(); }
void clear_vorbis_dsp_pool() { vorbis_dsp_pool().clear(); }
void reset_vorbis_dsp_pool_for_tests(size_t max_slots) { vorbis_dsp_pool().reset_for_tests(max_slots); }

std::unique_ptr<Decoder> make_pcm16_decoder(int channels, int rate, int64_t frames, std::shared_ptr<Bytes> data,
                                            float scale) {
    if (!data || !data->data() || channels < 1 || channels > kMaxChannels || rate <= 0 || rate > kMaxSampleRate ||
        frames < 0 || !std::isfinite(scale))
        return nullptr;
    return std::make_unique<ScaledPcm16Decoder>(channels, rate, frames, std::move(data), scale);
}

std::unique_ptr<Decoder> make_decoder(const Fsb5Sound& s, std::shared_ptr<Bytes> data, std::string* error) {
    switch (s.codec) {
        case Codec::PCM8:
        case Codec::PCM16:
        case Codec::PCM32:
        case Codec::PCMFloat:
            if (s.channels < 1 || s.channels > kMaxChannels) {
                if (error) *error = "invalid audio channel count";
                return nullptr;
            }
            return std::make_unique<PcmDecoder>(s, std::move(data));
        case Codec::IMAADPCM:
            if (s.channels < 1 || s.channels > 2) {
                if (error) *error = "IMA ADPCM with " + std::to_string(s.channels) + " channels is not decoded";
                return nullptr;
            }
            return std::make_unique<ImaAdpcmDecoder>(s, std::move(data));
        case Codec::Vorbis: {
            auto headers = vorbis_headers(s.channels, s.rate, s.vorbis_crc);
            if (!headers) {
                if (error) *error = "unknown Vorbis setup header";
                return nullptr;
            }
            auto d = std::make_unique<VorbisDecoder>(s, std::move(data), std::move(headers));
            if (!d->ok()) {
                if (error) *error = "Vorbis headers rejected";
                return nullptr;
            }
            return d;
        }
        default:
            if (error) *error = std::string("codec ") + codec_name(s.codec) + " is not decoded";
            return nullptr;
    }
}

}  // namespace radical::audio
