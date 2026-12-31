// Unit tests for multi-subsound FSB5 parsing, bounded RIFF FEV/SND container discovery,
// bank path sandboxing, ClipAudio subsound slicing, Vorbis sample-count clamping, and
// Mixer pitch resampling + SetScheduledEndTime behavior.
#include <vorbis/codec.h>
#include <vorbis/vorbisenc.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "audio/bank_io.h"
#include "audio/clip.h"
#include "audio/decoder.h"
#include "audio/fsb5.h"
#include "audio/mixer.h"
#include "test_runner.h"

using namespace radical::audio;

namespace {

int g_failures = 0;

void check(bool cond, const char* what) {
    if (cond) return;
    std::printf("FAIL: %s\n", what);
    g_failures++;
}

void put16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(uint8_t(v));
    b.push_back(uint8_t(v >> 8));
}

void put32(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 0; i < 4; i++) b.push_back(uint8_t(v >> (8 * i)));
}

void put64(std::vector<uint8_t>& b, uint64_t v) {
    for (int i = 0; i < 8; i++) b.push_back(uint8_t(v >> (8 * i)));
}

void put_tag(std::vector<uint8_t>& b, const char tag[4]) {
    b.insert(b.end(), reinterpret_cast<const uint8_t*>(tag), reinterpret_cast<const uint8_t*>(tag) + 4);
}

struct ExtraChunkSpec {
    uint32_t type = 0;
    std::vector<uint8_t> body;
};

struct SoundSpec {
    uint32_t rate_index = 9;  // 48000 Hz
    uint32_t ch_index = 1;    // 2 channels
    uint64_t samples = 1000;
    std::vector<ExtraChunkSpec> chunks;
    std::vector<uint8_t> payload;
};

std::vector<uint8_t> build_fsb5(Codec codec, const std::vector<SoundSpec>& sounds, uint32_t version = 1,
                                uint32_t name_table_size = 0) {
    std::vector<uint8_t> data;
    std::vector<uint64_t> offsets;
    for (const SoundSpec& s : sounds) {
        while (data.size() % 32 != 0) data.push_back(0);
        offsets.push_back(data.size());
        data.insert(data.end(), s.payload.begin(), s.payload.end());
    }
    while (data.size() % 32 != 0) data.push_back(0);

    std::vector<uint8_t> sh;
    for (size_t i = 0; i < sounds.size(); i++) {
        const SoundSpec& s = sounds[i];
        const uint64_t packed = (s.chunks.empty() ? 0ull : 1ull) | (uint64_t(s.rate_index & 0xfu) << 1) |
                                (uint64_t(s.ch_index & 3u) << 5) | (((offsets[i] / 32u) & 0x7ffffffull) << 7) |
                                ((s.samples & 0x3fffffffull) << 34);
        put64(sh, packed);
        for (size_t ci = 0; ci < s.chunks.size(); ci++) {
            const ExtraChunkSpec& c = s.chunks[ci];
            const uint32_t more = (ci + 1 < s.chunks.size()) ? 1u : 0u;
            const uint32_t hdr = more | ((uint32_t(c.body.size()) & 0xffffffu) << 1) | ((c.type & 0x7fu) << 25);
            put32(sh, hdr);
            sh.insert(sh.end(), c.body.begin(), c.body.end());
        }
    }

    std::vector<uint8_t> bank;
    put_tag(bank, "FSB5");
    put32(bank, version);
    put32(bank, uint32_t(sounds.size()));
    put32(bank, uint32_t(sh.size()));
    put32(bank, name_table_size);
    put32(bank, uint32_t(data.size()));
    put32(bank, uint32_t(codec));
    bank.resize(version == 0 ? 0x40 : 0x3c, 0);
    bank.insert(bank.end(), sh.begin(), sh.end());
    bank.resize(bank.size() + name_table_size, 0);
    bank.insert(bank.end(), data.begin(), data.end());
    return bank;
}

std::vector<uint8_t> wrap_riff_fev(const std::vector<uint8_t>& fsb5, size_t list_payload_size, bool align_snd_32) {
    std::vector<uint8_t> out;
    put_tag(out, "RIFF");
    put32(out, 0);  // patched at end
    put_tag(out, "FEV ");

    // FMT chunk (8 bytes)
    put_tag(out, "FMT ");
    put32(out, 8);
    put32(out, 0x00000097u);
    put32(out, 0);

    // LIST chunk (potentially odd size to test RIFF 2-byte word padding)
    put_tag(out, "LIST");
    put32(out, uint32_t(list_payload_size));
    out.resize(out.size() + list_payload_size, 0x55);
    if (list_payload_size & 1u) out.push_back(0);  // RIFF pad byte

    // SND chunk
    put_tag(out, "SND ");
    const size_t snd_size_pos = out.size();
    put32(out, 0);  // patched below
    const size_t snd_data_start = out.size();
    if (align_snd_32) {
        const size_t aligned = (snd_data_start + 31u) & ~size_t(31u);
        out.resize(aligned, 0);
    }
    out.insert(out.end(), fsb5.begin(), fsb5.end());
    const uint32_t snd_size = uint32_t(out.size() - snd_data_start);
    for (int i = 0; i < 4; i++) out[snd_size_pos + i] = uint8_t(snd_size >> (8 * i));

    const uint32_t riff_size = uint32_t(out.size() - 8);
    for (int i = 0; i < 4; i++) out[4 + i] = uint8_t(riff_size >> (8 * i));
    return out;
}

// Virtual file that tracks every read offset/length to prove bounded I/O never reads the whole bank.
class TrackingBytes : public Bytes {
public:
    explicit TrackingBytes(std::vector<uint8_t> bytes) : bytes_(std::move(bytes)) {}
    uint64_t size() const override { return bytes_.size(); }
    bool in_memory() const override { return false; }
    bool read(uint64_t offset, void* dst, size_t len) override {
        if (offset > bytes_.size() || len > bytes_.size() - offset) return false;
        std::memcpy(dst, bytes_.data() + offset, len);
        read_calls++;
        total_bytes_read += len;
        max_single_read = std::max<uint64_t>(max_single_read, len);
        if (len > 0) {
            min_offset_read = std::min(min_offset_read, offset);
            max_end_read = std::max(max_end_read, offset + len);
        }
        return true;
    }
    void reset_stats() {
        read_calls = 0;
        total_bytes_read = 0;
        max_single_read = 0;
        min_offset_read = UINT64_MAX;
        max_end_read = 0;
    }

    uint64_t read_calls = 0;
    uint64_t total_bytes_read = 0;
    uint64_t max_single_read = 0;
    uint64_t min_offset_read = UINT64_MAX;
    uint64_t max_end_read = 0;

private:
    std::vector<uint8_t> bytes_;
};

// Encodes a sine wave as FSB5 Vorbis packets (u16 size + packet) and returns the setup header CRC.
bool encode_fsb5_vorbis(int channels, int rate, int64_t encode_frames, float quality, std::vector<uint8_t>& out_data,
                        uint32_t& crc_out) {
    vorbis_info vi;
    vorbis_comment vc;
    vorbis_dsp_state vd;
    vorbis_block vb;
    vorbis_info_init(&vi);
    if (vorbis_encode_init_vbr(&vi, channels, rate, quality) != 0) {
        vorbis_info_clear(&vi);
        return false;
    }
    vorbis_comment_init(&vc);
    vorbis_analysis_init(&vd, &vi);
    vorbis_block_init(&vd, &vb);

    ogg_packet hdr, hdr_comm, hdr_code;
    vorbis_analysis_headerout(&vd, &vc, &hdr, &hdr_comm, &hdr_code);
    crc_out = crc32(hdr_code.packet, size_t(hdr_code.bytes));

    out_data.clear();
    auto drain = [&] {
        while (vorbis_analysis_blockout(&vd, &vb) == 1) {
            vorbis_analysis(&vb, nullptr);
            vorbis_bitrate_addblock(&vb);
            ogg_packet op;
            while (vorbis_bitrate_flushpacket(&vd, &op)) {
                put16(out_data, uint16_t(op.bytes));
                out_data.insert(out_data.end(), op.packet, op.packet + op.bytes);
            }
        }
    };

    constexpr int kChunk = 1024;
    for (int64_t pos = 0; pos < encode_frames;) {
        const int n = int(std::min<int64_t>(kChunk, encode_frames - pos));
        float** buf = vorbis_analysis_buffer(&vd, n);
        for (int i = 0; i < n; i++) {
            const float v = 0.5f * std::sin(2.0f * 3.14159265f * 440.0f * float(pos + i) / float(rate));
            for (int c = 0; c < channels; c++) buf[c][i] = v;
        }
        vorbis_analysis_wrote(&vd, n);
        drain();
        pos += n;
    }
    vorbis_analysis_wrote(&vd, 0);
    drain();
    put16(out_data, 0);  // FSB5 Vorbis end-of-stream marker

    vorbis_block_clear(&vb);
    vorbis_dsp_clear(&vd);
    vorbis_comment_clear(&vc);
    vorbis_info_clear(&vi);
    return true;
}

void test_fsb5_multi_subsound() {
    SoundSpec s0;
    s0.rate_index = 9;  // 48000
    s0.ch_index = 1;    // 2ch
    s0.samples = 12345;
    s0.payload.assign(128, 0x11);
    {
        // Loop chunk (type 3): start=100, end_inclusive=999 -> loop_end=1000
        ExtraChunkSpec loop_c{3, {}};
        put32(loop_c.body, 100);
        put32(loop_c.body, 999);
        s0.chunks.push_back(loop_c);
        // Unknown extra chunk (type 13, 12 bytes) should be skipped cleanly.
        s0.chunks.push_back(ExtraChunkSpec{13, std::vector<uint8_t>(12, 0xaa)});
        // Vorbis chunk (type 11): CRC + 2 seek entries (one valid at offset 16, one past data_size at 512)
        ExtraChunkSpec vorb_c{11, {}};
        put32(vorb_c.body, 0xc4c30a29u);
        put32(vorb_c.body, 16);  // 2 entries * 8 bytes
        put32(vorb_c.body, 0);
        put32(vorb_c.body, 16);
        put32(vorb_c.body, 4096);
        put32(vorb_c.body, 512);  // >= data_size (128), should be trimmed
        s0.chunks.push_back(vorb_c);
    }

    SoundSpec s1;
    s1.rate_index = 8;  // 44100 (overridden below)
    s1.ch_index = 0;    // 1ch (overridden below)
    s1.samples = 54321;
    s1.payload.assign(256, 0x22);
    {
        // Channel override (type 1) -> 4ch, rate override (type 2) -> 32000 Hz, unknown chunk (type 5)
        s1.chunks.push_back(ExtraChunkSpec{1, {4}});
        ExtraChunkSpec rate_c{2, {}};
        put32(rate_c.body, 32000);
        s1.chunks.push_back(rate_c);
        s1.chunks.push_back(ExtraChunkSpec{5, {1, 2, 3, 4}});
    }

    SoundSpec s2;
    s2.rate_index = 9;
    s2.ch_index = 0;  // 1ch
    s2.samples = 8000;
    s2.payload.assign(96, 0x33);

    const std::vector<uint8_t> bank = build_fsb5(Codec::Vorbis, {s0, s1, s2}, 1, 64);

    // Partial header read returns needed byte count.
    Fsb5Bank parsed;
    std::string err;
    size_t need = 0;
    check(!parse_fsb5_all(bank.data(), kFsb5MinHeader, bank.size(), parsed, &err, &need),
          "fsb5_all: 64-byte prefix requests full sample headers");
    check(need > kFsb5MinHeader && need < bank.size(), "fsb5_all: need is strictly smaller than whole bank");

    // Passing only the header prefix (`need` bytes) with full `bank.size()` succeeds.
    check(parse_fsb5_all(bank.data(), need, bank.size(), parsed, &err), "fsb5_all: parses all 3 subsounds from header");
    check(parsed.version == 1 && parsed.codec == Codec::Vorbis, "fsb5_all: header version and codec");
    check(parsed.sounds.size() == 3, "fsb5_all: 3 subsounds parsed");
    if (parsed.sounds.size() == 3) {
        const Fsb5Sound& a = parsed.sounds[0];
        check(a.channels == 2 && a.rate == 48000 && a.samples == 12345, "fsb5_all: subsound 0 format");
        check(a.has_loop && a.loop_start == 100 && a.loop_end == 1000, "fsb5_all: subsound 0 loop chunk");
        check(a.vorbis_crc == 0xc4c30a29u, "fsb5_all: subsound 0 vorbis crc");
        check(a.vorbis_seek.size() == 1 && a.vorbis_seek[0].offset == 16, "fsb5_all: subsound 0 seek table trimmed");
        check(a.data_offset == parsed.data_start && a.data_size == 128, "fsb5_all: subsound 0 data range");

        const Fsb5Sound& b = parsed.sounds[1];
        check(b.channels == 4 && b.rate == 32000 && b.samples == 54321 && !b.has_loop,
              "fsb5_all: subsound 1 overrides and unknown chunk skip");
        check(b.data_offset == parsed.data_start + 128 && b.data_size == 256, "fsb5_all: subsound 1 data range");

        const Fsb5Sound& c = parsed.sounds[2];
        check(c.channels == 1 && c.rate == 48000 && c.samples == 8000, "fsb5_all: subsound 2 format");
        check(c.data_offset == parsed.data_start + 384 && c.data_size == 96, "fsb5_all: subsound 2 data range");
    }

    // Backwards-compatible parse_fsb5 still parses subsound 0 identically.
    Fsb5Sound first;
    check(parse_fsb5(bank.data(), need, bank.size(), first, &err), "parse_fsb5: subsound 0 backwards-compatible");
    check(first.samples == 12345 && first.data_size == 128 && first.vorbis_crc == 0xc4c30a29u,
          "parse_fsb5: subsound 0 matches parse_fsb5_all[0]");

    // Version 0 multi-subsound bank (0x40 header base).
    const std::vector<uint8_t> bank_v0 = build_fsb5(Codec::PCM16, {s1, s2}, 0, 0);
    Fsb5Bank parsed_v0;
    check(parse_fsb5_all(bank_v0.data(), bank_v0.size(), bank_v0.size(), parsed_v0, &err), "fsb5_all: version 0 bank");
    check(parsed_v0.version == 0 && parsed_v0.sounds.size() == 2 && parsed_v0.sounds[1].samples == 8000,
          "fsb5_all: version 0 subsounds");

    // Malformed / truncated inputs must be rejected cleanly.
    check(!parse_fsb5_all(bank.data(), 16, bank.size(), parsed, &err, &need) && need == kFsb5MinHeader,
          "fsb5_all: short header rejected with kFsb5MinHeader need");
    {
        auto bad = bank;
        bad[0] = 'X';
        check(!parse_fsb5_all(bad.data(), bad.size(), bad.size(), parsed, &err), "fsb5_all: bad magic rejected");
    }
    {
        auto bad = bank;
        // sounds = 0
        bad[8] = bad[9] = bad[10] = bad[11] = 0;
        check(!parse_fsb5_all(bad.data(), bad.size(), bad.size(), parsed, &err), "fsb5_all: zero sounds rejected");
    }
    {
        auto bad = bank;
        // sample_headers = 0xfffffff0 (overflow check)
        bad[0x0c] = 0xf0;
        bad[0x0d] = 0xff;
        bad[0x0e] = 0xff;
        bad[0x0f] = 0xff;
        size_t bad_need = 999;
        check(!parse_fsb5_all(bad.data(), bad.size(), bad.size(), parsed, &err, &bad_need) && bad_need == 0,
              "fsb5_all: overflowing sample_headers rejected without bogus need");
    }
    {
        // Out-of-order subsound offsets (subsound 1 offset < subsound 0 offset)
        auto bad = build_fsb5(Codec::PCM16, {s1, s2}, 1, 0);
        // Set subsound 0 offset = 64 (bits 7..33 = 2), leaving subsound 1 offset = 256 -> swap: make s0=256, s1=0
        const uint64_t sh0 = 0x3c;
        uint64_t p0 = 0;
        for (int i = 0; i < 8; i++) p0 |= uint64_t(bad[sh0 + i]) << (8 * i);
        p0 = (p0 & ~(0x7ffffffull << 7)) | (8ull << 7);  // offset = 256
        for (int i = 0; i < 8; i++) bad[sh0 + i] = uint8_t(p0 >> (8 * i));
        // Find subsound 1 packed header offset: s1 has 3 chunks -> 8 + (4+1) + (4+4) + (4+4) = 29 bytes
        const uint64_t sh1 = sh0 + 29;
        uint64_t p1 = 0;
        for (int i = 0; i < 8; i++) p1 |= uint64_t(bad[sh1 + i]) << (8 * i);
        p1 &= ~(0x7ffffffull << 7);  // offset = 0 < 256
        for (int i = 0; i < 8; i++) bad[sh1 + i] = uint8_t(p1 >> (8 * i));
        check(!parse_fsb5_all(bad.data(), bad.size(), bad.size(), parsed, &err),
              "fsb5_all: out-of-order subsound offsets rejected");
    }
    {
        // Out-of-range sample rate override (extra chunk type 2 = 0x7fffffff) rejected to prevent 32-bit overflow.
        SoundSpec bad_rate = s2;
        ExtraChunkSpec rc{2, {}};
        put32(rc.body, 0x7fffffffu);
        bad_rate.chunks.push_back(rc);
        auto bad = build_fsb5(Codec::PCM16, {bad_rate}, 1, 0);
        check(!parse_fsb5_all(bad.data(), bad.size(), bad.size(), parsed, &err),
              "fsb5_all: absurd sample rate override (0x7fffffff) rejected");
        check(!parse_fsb5(bad.data(), bad.size(), bad.size(), first, &err),
              "parse_fsb5: absurd sample rate override (0x7fffffff) rejected");
        check(!ClipAudio::from_pcm16("bad_rate", std::vector<int16_t>(32, 0), 1, kMaxSampleRate + 1),
              "from_pcm16: rejects sample rate above kMaxSampleRate");
    }
    {
        // Excessive sound count (> kMaxFsb5Sounds) and excessive header metadata size (> kMaxFsb5HeaderBytes).
        auto bad = bank;
        const uint32_t huge_sounds = kMaxFsb5Sounds + 1;
        for (int i = 0; i < 4; i++) bad[8 + i] = uint8_t(huge_sounds >> (8 * i));
        size_t huge_need = 999;
        check(!parse_fsb5_all(bad.data(), bad.size(), UINT64_MAX, parsed, &err, &huge_need) && huge_need == 0,
              "fsb5_all: sound count > kMaxFsb5Sounds rejected cleanly");

        auto bad_hdr = bank;
        const uint32_t huge_shdr = uint32_t(kMaxFsb5HeaderBytes) + 1024;
        for (int i = 0; i < 4; i++) bad_hdr[0x0c + i] = uint8_t(huge_shdr >> (8 * i));
        huge_need = 999;
        check(!parse_fsb5_all(bad_hdr.data(), bad_hdr.size(), UINT64_MAX, parsed, &err, &huge_need) && huge_need == 0,
              "fsb5_all: sample_headers > kMaxFsb5HeaderBytes rejected cleanly");
    }
    {
        // Extra chunk 0x0e (type 14): multichannel Vorbis intra-layers multiplies base channels.
        SoundSpec layered;
        layered.rate_index = 9;  // 48000
        layered.ch_index = 0;    // base 1 channel
        layered.samples = 1000;
        layered.payload.assign(64, 0x44);
        ExtraChunkSpec lc{14, {}};
        put32(lc.body, 6);  // 1 * 6 = 6 channels (5.1)
        layered.chunks.push_back(lc);
        auto b_layer = build_fsb5(Codec::Vorbis, {layered}, 1, 0);
        check(parse_fsb5_all(b_layer.data(), b_layer.size(), b_layer.size(), parsed, &err) &&
                  parsed.sounds.size() == 1 && parsed.sounds[0].channels == 6,
              "fsb5_all: chunk 0x0e multiplies base channels (1 * 6 = 6)");
    }
}

void test_riff_bounded_io_and_vorbis_clamp() {
    // Build a multi-MiB RIFF FEV bank with 3 subsounds:
    //   #0: 2 MiB dummy payload (must NEVER be read when loading #1)
    //   #1: real Vorbis stream encoded with 5000 frames, declared as 4500 frames (tests clamping!)
    //   #2: 2 MiB dummy payload (must NEVER be read when loading #1)
    std::vector<uint8_t> vorbis_payload;
    uint32_t vorbis_crc = 0;
    check(encode_fsb5_vorbis(2, 48000, 5000, 0.30f, vorbis_payload, vorbis_crc), "encode synthetic Vorbis stream");

    SoundSpec s0;
    s0.samples = 48000;
    s0.payload.assign(2 * 1024 * 1024, 0);

    SoundSpec s1;
    s1.rate_index = 9;  // 48000
    s1.ch_index = 1;    // 2ch
    s1.samples = 4500;  // intentionally shorter than the 5000 encoded frames (tests exact clamp)
    s1.payload = vorbis_payload;
    {
        ExtraChunkSpec vc{11, {}};
        put32(vc.body, vorbis_crc);
        s1.chunks.push_back(vc);
    }

    SoundSpec s2;
    s2.samples = 48000;
    s2.payload.assign(2 * 1024 * 1024, 0);

    const std::vector<uint8_t> fsb = build_fsb5(Codec::Vorbis, {s0, s1, s2}, 1, 32);
    // Odd LIST size (101 bytes) forces RIFF 2-byte word alignment AND non-32-aligned SND+8 -> tests align_up(SND+8, 32).
    const std::vector<uint8_t> riff = wrap_riff_fev(fsb, 101, true);
    auto tracked = std::make_shared<TrackingBytes>(riff);

    Fsb5Bank bank;
    Fsb5Location loc;
    std::string err;
    check(parse_fsb5_bank(*tracked, bank, &err, &loc), "riff: parse_fsb5_bank succeeds on 32-byte aligned SND");
    check((loc.offset % 32u) == 0, "riff: located FSB5 offset is 32-byte aligned");
    check(loc.size == fsb.size(), "riff: located FSB5 size matches embedded bank");
    check(bank.sounds.size() == 3, "riff: parsed all 3 subsounds");
    check(tracked->total_bytes_read < 4096 && tracked->max_single_read < 4096,
          "riff: bounded header parse reads < 4 KiB of 4+ MiB container");

    // Load subsound #1 through ClipAudio::from_sound (CompressedInMemory) and verify bounded payload read.
    tracked->reset_stats();
    const Fsb5Sound& sub1 = bank.sounds[1];
    class OffsetBytes : public Bytes {
    public:
        OffsetBytes(std::shared_ptr<Bytes> base, uint64_t off, uint64_t sz)
            : base_(std::move(base)), off_(off), sz_(sz) {}
        uint64_t size() const override { return sz_; }
        bool in_memory() const override { return false; }
        bool read(uint64_t o, void* dst, size_t len) override {
            if (o > sz_ || len > sz_ - o) return false;
            return base_->read(off_ + o, dst, len);
        }
        std::shared_ptr<Bytes> base_;
        uint64_t off_, sz_;
    };

    auto sub1_bytes = std::make_shared<OffsetBytes>(tracked, loc.offset + sub1.data_offset, sub1.data_size);
    auto clip = ClipAudio::from_sound("test#1", sub1, sub1_bytes, LoadType::CompressedInMemory, &err);
    check(clip != nullptr && clip->ready() && clip->in_memory(), "from_sound: CompressedInMemory loads subsound #1");
    check(tracked->total_bytes_read == sub1.data_size,
          "from_sound: reads ONLY subsound #1 payload bytes (never whole 4+ MiB bank)");
    check(tracked->min_offset_read == loc.offset + sub1.data_offset &&
              tracked->max_end_read == loc.offset + sub1.data_offset + sub1.data_size,
          "from_sound: read window stays strictly within subsound #1 range");

    // Decode all frames from subsound #1 and verify exact clamping to declared 4500 frames.
    if (clip) {
        auto dec = clip->open(0);
        check(dec != nullptr && !dec->failed(), "from_sound: Vorbis decoder opens cleanly");
        if (dec) {
            std::vector<float> pcm(1024 * 2);
            int64_t total = 0;
            double energy = 0;
            for (int64_t n; (n = dec->read(pcm.data(), 1024)) > 0;) {
                for (int64_t i = 0; i < n * 2; i++) energy += double(pcm[size_t(i)]) * double(pcm[size_t(i)]);
                total += n;
            }
            check(total == 4500, "vorbis decoder clamps output strictly to declared 4500 frames");
            check(dec->packet_errors() == 0, "vorbis decoder reports 0 packet errors");
            check(energy > 10.0, "vorbis decoder outputs non-silent sine audio");
        }
    }

    // Streaming deferred_sound also stays strictly inside subsound #1's byte range.
    tracked->reset_stats();
    auto stream_clip = ClipAudio::deferred_sound(
        "test#1-stream", sub1, LoadType::Streaming,
        [sub1_bytes](std::string*, double*) -> std::shared_ptr<Bytes> { return sub1_bytes; });
    check(stream_clip->state() == ClipAudio::State::Pending && tracked->total_bytes_read == 0,
          "deferred_sound: zero disk I/O until read()");
    check(stream_clip->read(), "deferred_sound: read() succeeds");
    check(tracked->total_bytes_read <= sub1.data_size &&
              tracked->min_offset_read >= loc.offset + sub1.data_offset &&
              tracked->max_end_read <= loc.offset + sub1.data_offset + sub1.data_size,
          "deferred_sound: read() only touches subsound #1 range");

    // Unaligned SND+8 RIFF container and raw FSB5 also locate cleanly.
    const std::vector<uint8_t> riff_unaligned = wrap_riff_fev(fsb, 100, false);
    MemoryBytes mem_unaligned(riff_unaligned);
    check(parse_fsb5_bank(mem_unaligned, bank, &err, &loc) && bank.sounds.size() == 3,
          "riff: unaligned SND+8 FSB5 parses cleanly");

    MemoryBytes mem_raw(fsb);
    check(parse_fsb5_bank(mem_raw, bank, &err, &loc) && loc.offset == 0 && bank.sounds.size() == 3,
          "raw .fsb: parses cleanly at offset 0");

    // RIFF FEV without SND chunk (like Master.strings.bank) is rejected cleanly.
    std::vector<uint8_t> no_snd;
    put_tag(no_snd, "RIFF");
    put32(no_snd, 24);
    put_tag(no_snd, "FEV ");
    put_tag(no_snd, "FMT ");
    put32(no_snd, 8);
    put32(no_snd, 1);
    put32(no_snd, 0);
    MemoryBytes mem_no_snd(no_snd);
    check(!locate_fsb5(mem_no_snd, loc, &err), "riff: FEV bank without SND chunk rejected");

    // Non-FEV RIFF (WAVE) is rejected cleanly.
    auto bad_wave = no_snd;
    std::memcpy(bad_wave.data() + 8, "WAVE", 4);
    MemoryBytes mem_wave(bad_wave);
    check(!locate_fsb5(mem_wave, loc, &err), "riff: non-FEV RIFF rejected");

    // RIFF FEV with > kMaxRiffChunks empty chunks is rejected without stalling.
    std::vector<uint8_t> many_chunks;
    put_tag(many_chunks, "RIFF");
    put32(many_chunks, 0);
    put_tag(many_chunks, "FEV ");
    for (uint32_t i = 0; i < kMaxRiffChunks + 10; i++) {
        put_tag(many_chunks, "JUNK");
        put32(many_chunks, 0);
    }
    const uint32_t mc_sz = uint32_t(many_chunks.size() - 8);
    for (int i = 0; i < 4; i++) many_chunks[4 + i] = uint8_t(mc_sz >> (8 * i));
    MemoryBytes mem_many(many_chunks);
    check(!locate_fsb5(mem_many, loc, &err), "riff: > kMaxRiffChunks rejected cleanly");
}

void test_bank_path_sandboxing() {
    std::vector<std::string> cands;
    std::string err;
    const std::string sa = "C:/Games/Test/Test_Data/StreamingAssets";
    const std::string data = "C:/Games/Test/Test_Data";

    check(resolve_bank_path("Master.bank", sa, data, cands, &err) && cands.size() == 2 &&
              cands[0] == sa + "/Master.bank" && cands[1] == data + "/Master.bank",
          "sandbox: relative path resolves to StreamingAssets then Data");
    check(resolve_bank_path("Desktop\\Sub\\Master.bank", sa, data, cands, &err) &&
              cands[0] == sa + "/Desktop/Sub/Master.bank",
          "sandbox: relative backslashes normalized");
    check(resolve_bank_path("C:\\Games\\Test\\Test_Data\\StreamingAssets\\Master.bank", sa, data, cands, &err) &&
              cands.size() == 1,
          "sandbox: absolute path inside StreamingAssets accepted");
    check(resolve_bank_path("c:/games/test/test_data/StreamingAssets/Master.bank", sa, data, cands, &err) &&
              cands.size() == 1,
          "sandbox: case-insensitive Windows drive/path inside root accepted");

    // Vita paths
    const std::string vita_sa = "ux0:radical-data/game/Data/StreamingAssets";
    const std::string vita_data = "ux0:radical-data/game/Data";
    check(resolve_bank_path("ux0:radical-data/game/Data/StreamingAssets/Master.bank", vita_sa, vita_data, cands, &err),
          "sandbox: Vita ux0: absolute path inside root accepted");
    check(!resolve_bank_path("ux0:radical-data/other/Master.bank", vita_sa, vita_data, cands, &err),
          "sandbox: Vita ux0: path outside root rejected");

    // A bank's name under StreamingAssets (the first-use trace's and list's), however the path is spelled.
    std::string rel;
    check(bank_path_relative("C:\\Games\\Test\\Test_Data\\StreamingAssets\\Master.bank", sa, rel) && rel == "Master.bank",
          "relative: backslashes under StreamingAssets");
    check(bank_path_relative(sa + "/./Banks//Ghost.bank", sa + "/", rel) && rel == "Banks/Ghost.bank",
          "relative: nested, '.' and doubled separators, root with a trailing slash");
    check(bank_path_relative(vita_sa + "/Ghost.bank", vita_sa, rel) && rel == "Ghost.bank", "relative: Vita ux0: path");
    check(!bank_path_relative("Master.bank", sa, rel), "relative: a relative path isn't under the root");
    check(!bank_path_relative(data + "/Master.bank", sa, rel), "relative: outside the root");
    check(!bank_path_relative(sa + "/../Master.bank", sa, rel), "relative: '..' rejected");

    // Attack / invalid paths
    check(!resolve_bank_path("", sa, data, cands, &err), "sandbox: empty path rejected");
    check(!resolve_bank_path("../secret.bank", sa, data, cands, &err), "sandbox: relative .. rejected");
    check(!resolve_bank_path("sub/../../secret.bank", sa, data, cands, &err), "sandbox: nested .. rejected");
    check(!resolve_bank_path("C:/Games/Test/Test_Data/StreamingAssets/../secret.bank", sa, data, cands, &err),
          "sandbox: absolute .. rejected");
    check(!resolve_bank_path("C:/Games/Test/Test_Data2/Master.bank", sa, data, cands, &err),
          "sandbox: prefix-collision sibling dir outside Data rejected");
    check(!resolve_bank_path("C:/Games/Test/Test_Data/StreamingAssets2/Master.bank", sa, "", cands, &err),
          "sandbox: prefix-collision sibling dir outside StreamingAssets rejected");
    check(!resolve_bank_path("C:/Windows/System32/cmd.exe", sa, data, cands, &err),
          "sandbox: absolute outside root rejected");
    check(!resolve_bank_path("\\\\server\\share\\Master.bank", sa, data, cands, &err), "sandbox: UNC path rejected");
    check(!resolve_bank_path("\\\\?\\C:\\Games\\Test\\Test_Data\\StreamingAssets\\Master.bank", sa, data, cands, &err),
          "sandbox: Win32 device path rejected");
    check(!resolve_bank_path("C:Master.bank", sa, data, cands, &err), "sandbox: drive-relative path rejected");
    check(!resolve_bank_path("Master.bank:ads", sa, data, cands, &err), "sandbox: NTFS ADS rejected");
    check(!resolve_bank_path("StreamingAssets/", sa, data, cands, &err), "sandbox: trailing slash directory rejected");

    // Real filesystem containment, StreamingAssets precedence, and symlink/junction escape rejection.
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path base = fs::temp_directory_path(ec) / ("radical_fsb5_sandbox_test_" + std::to_string(nonce));
    fs::remove_all(base, ec);
    const fs::path data_dir = base / "Game_Data";
    const fs::path sa_dir = data_dir / "StreamingAssets";
    const fs::path outside_dir = base / "Outside";
    fs::create_directories(sa_dir, ec);
    fs::create_directories(outside_dir, ec);
    auto write_tag = [](const fs::path& p, const char* tag) {
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
        f.write(tag, std::streamsize(std::strlen(tag)));
    };
    write_tag(sa_dir / "Same.bank", "SA_COPY!");
    write_tag(data_dir / "Same.bank", "DATA_CP!");
    write_tag(data_dir / "OnlyData.bank", "ONLYDATA");
    write_tag(outside_dir / "Secret.bank", "SECRET!!");

    const std::string sa_s = sa_dir.generic_string();
    const std::string data_s = data_dir.generic_string();
    SandboxedBankFile opened;
    // Opening Data/Same.bank by absolute path works, and a subsequent relative "Same.bank" still
    // resolves strictly to StreamingAssets/Same.bank first.
    check(open_sandboxed_bank((data_dir / "Same.bank").generic_string(), sa_s, data_s, opened, &err),
          "sandbox_open: absolute path inside Data accepted");
    {
        char buf[9] = {};
        check(opened.file && opened.file->read(0, buf, 8) && std::memcmp(buf, "DATA_CP!", 8) == 0,
              "sandbox_open: absolute Data/Same.bank reads Data copy");
    }
    check(open_sandboxed_bank("Same.bank", sa_s, data_s, opened, &err),
          "sandbox_open: relative Same.bank opens");
    {
        char buf[9] = {};
        check(opened.file && opened.file->read(0, buf, 8) && std::memcmp(buf, "SA_COPY!", 8) == 0,
              "sandbox_open: relative lookup prefers StreamingAssets over Data");
    }
    check(open_sandboxed_bank("OnlyData.bank", sa_s, data_s, opened, &err),
          "sandbox_open: relative fallback to Data works");
    check(!open_sandboxed_bank((outside_dir / "Secret.bank").generic_string(), sa_s, data_s, opened, &err),
          "sandbox_open: absolute outside path rejected");

#ifdef _WIN32
    // Create a Windows NTFS directory junction inside StreamingAssets pointing to Outside/.
    // Junction creation does not require administrator privileges.
    const fs::path link_dir = sa_dir / "EscapeJunction";
    const std::string mklink_cmd =
        "cmd /c mklink /J \"" + link_dir.string() + "\" \"" + outside_dir.string() + "\" >nul 2>&1";
    if (std::system(mklink_cmd.c_str()) == 0) {
        check(!open_sandboxed_bank("EscapeJunction/Secret.bank", sa_s, data_s, opened, &err),
              "sandbox_open: Windows directory junction escaping root is rejected");
        const std::string rmdir_cmd = "cmd /c rmdir \"" + link_dir.string() + "\" >nul 2>&1";
        std::system(rmdir_cmd.c_str());
    }
#else
    const fs::path link_dir = sa_dir / "EscapeLink";
    fs::create_directory_symlink(outside_dir, link_dir, ec);
    if (!ec) {
        check(!open_sandboxed_bank("EscapeLink/Secret.bank", sa_s, data_s, opened, &err),
              "sandbox_open: POSIX symlink escaping root is rejected");
        fs::remove(link_dir, ec);
    }
#endif
    fs::remove_all(base, ec);
}

void test_mixer_pitch_and_scheduled_end() {
    constexpr int kRate = 48000;
    constexpr int kBlock = 256;
    // Create a mono linear ramp PCM16 clip of 4800 frames (0.1 s at 48 kHz): value = frame / 4800.
    std::vector<int16_t> ramp(4800);
    for (size_t i = 0; i < ramp.size(); i++) ramp[i] = int16_t(std::lrint((double(i) / 4800.0) * 30000.0));
    auto clip = ClipAudio::from_pcm16("ramp", ramp, 1, kRate);
    check(clip != nullptr, "mixer test: created synthetic ramp clip");

    // 1. Pitch = 2.0 plays twice as fast (finishes in ~2400 output frames instead of 4800).
    {
        MixerConfig cfg;
        cfg.rate = kRate;
        cfg.block = kBlock;
        cfg.frame_driven = true;
        Mixer m(cfg);
        Source s;
        s.pitch = 2.0f;
        m.set_clip(s, clip);
        m.play(s);

        std::vector<float> out(4800 * 2, 0.0f);
        m.render(out.data(), 4800);
        m.collect();
        check(!m.is_playing(s), "pitch 2.0: finished before 4800 frames");
        // At output frame 1000 with pitch=2.0, we are at input frame ~2000 -> ~2000/4800 * (30000/32768) ~= 0.3815.
        const float expected_1000 = float((2000.0 / 4800.0) * (30000.0 / 32768.0));
        check(std::fabs(out[1000 * 2] - expected_1000) < 0.01f, "pitch 2.0: sample at frame 1000 matches 2x speed");
        // After frame 2500 (past 2400 frames), output must be silent.
        float tail_max = 0;
        for (int i = 2500; i < 4800; i++) tail_max = std::max(tail_max, std::fabs(out[size_t(i) * 2]));
        check(tail_max < 1e-6f, "pitch 2.0: silent after half duration (2400 frames)");
    }

    // 2. Pitch = 0.5 plays at half speed (still playing at 4800 frames, finishes by 10000 frames).
    {
        MixerConfig cfg;
        cfg.rate = kRate;
        cfg.block = kBlock;
        cfg.frame_driven = true;
        Mixer m(cfg);
        Source s;
        s.pitch = 0.5f;
        m.set_clip(s, clip);
        m.play(s);

        std::vector<float> out(4800 * 2, 0.0f);
        m.render(out.data(), 4800);
        m.collect();
        check(m.is_playing(s), "pitch 0.5: still playing at 4800 frames");
        const float expected_2000 = float((1000.0 / 4800.0) * (30000.0 / 32768.0));
        check(std::fabs(out[2000 * 2] - expected_2000) < 0.01f, "pitch 0.5: sample at frame 2000 matches 0.5x speed");

        // Live pitch update mid-playback to 2.0x accelerates completion.
        s.pitch = 2.0f;
        m.update_params(s);
        std::vector<float> out2(2048 * 2, 0.0f);
        m.render(out2.data(), 2048);
        m.collect();
        check(!m.is_playing(s), "live pitch update to 2.0x finishes remaining 2400 source frames in < 2048 output frames");
    }

    // 3. SetScheduledEndTime stops a looping source on the exact sample.
    {
        std::vector<int16_t> dc(4800, 16384);  // constant +0.5
        auto dc_clip = ClipAudio::from_pcm16("dc", dc, 1, kRate);

        MixerConfig cfg;
        cfg.rate = kRate;
        cfg.block = kBlock;
        cfg.frame_driven = true;
        Mixer m(cfg);
        Source s;
        s.loop = true;
        m.set_clip(s, dc_clip);
        m.play(s);
        // End at exact frame 1200 (0.025 s at 48 kHz).
        m.set_scheduled_end(s, 1200.0 / double(kRate));

        std::vector<float> out(2048 * 2, 0.0f);
        m.render(out.data(), 2048);
        m.collect();
        check(!m.is_playing(s), "SetScheduledEndTime: looping voice stopped");
        check(out[1199 * 2] > 0.4f, "SetScheduledEndTime: audible at frame 1199");
        float after_max = 0;
        for (int i = 1200; i < 2048; i++) after_max = std::max(after_max, std::fabs(out[size_t(i) * 2]));
        check(after_max < 1e-6f, "SetScheduledEndTime: exact silence from frame 1200 onward");
    }

    // 4. PlayScheduled + SetScheduledEndTime window, plus end <= start and non-finite guards.
    {
        std::vector<int16_t> dc(4800, 16384);
        auto dc_clip = ClipAudio::from_pcm16("dc2", dc, 1, kRate);

        MixerConfig cfg;
        cfg.rate = kRate;
        cfg.block = kBlock;
        cfg.frame_driven = true;
        Mixer m(cfg);
        Source s;
        m.set_clip(s, dc_clip);
        m.play(s, Mixer::When::AtDsp, 512.0 / double(kRate));
        m.set_scheduled_end(s, std::numeric_limits<double>::quiet_NaN());  // must be ignored
        m.set_scheduled_end(s, 1024.0 / double(kRate));

        std::vector<float> out(1536 * 2, 0.0f);
        m.render(out.data(), 1536);
        m.collect();
        check(!m.is_playing(s), "scheduled window: voice ended after end time");
        check(std::fabs(out[256 * 2]) < 1e-6f, "scheduled window: silent before start time");
        check(out[768 * 2] > 0.4f, "scheduled window: audible between start and end");
        check(std::fabs(out[1024 * 2]) < 1e-6f, "scheduled window: silent at end time");

        // End scheduled before start: voice never sounds and ends cleanly.
        Source s2;
        m.set_clip(s2, dc_clip);
        const double now = m.dsp_time();
        m.play(s2, Mixer::When::AtDsp, now + 0.5);
        m.set_scheduled_end(s2, now + 0.01);
        std::vector<float> out2(1024 * 2, 0.0f);
        m.render(out2.data(), 1024);
        m.collect();
        check(!m.is_playing(s2), "scheduled end before start: ends without waiting for start");
        float peak = 0;
        for (float v : out2) peak = std::max(peak, std::fabs(v));
        check(peak < 1e-6f, "scheduled end before start: produces silence");
    }

    // 5. Pitch == 0 and negative pitch pause silently (no DC held sample), resume cleanly, and honor scheduled end.
    {
        std::vector<int16_t> dc(4800, 16384);  // constant +0.5
        auto dc_clip = ClipAudio::from_pcm16("dc_pitch0", dc, 1, kRate);

        MixerConfig cfg;
        cfg.rate = kRate;
        cfg.block = kBlock;
        cfg.frame_driven = true;
        Mixer m(cfg);
        Source s;
        s.loop = true;
        m.set_clip(s, dc_clip);
        m.play(s);

        std::vector<float> out(512 * 2, 0.0f);
        m.render(out.data(), 512);
        check(out[256 * 2] > 0.4f, "pitch pause: audible at pitch 1.0");

        s.pitch = 0.0f;
        m.update_params(s);
        std::fill(out.begin(), out.end(), 0.0f);
        m.render(out.data(), 512);
        float peak0 = 0;
        for (float v : out) peak0 = std::max(peak0, std::fabs(v));
        check(peak0 < 1e-6f && m.is_playing(s), "pitch 0.0: emits silence without holding DC and keeps voice alive");

        s.pitch = -1.0f;
        m.update_params(s);
        std::fill(out.begin(), out.end(), 0.0f);
        m.render(out.data(), 512);
        float peak_neg = 0;
        for (float v : out) peak_neg = std::max(peak_neg, std::fabs(v));
        check(peak_neg < 1e-6f && m.is_playing(s), "pitch < 0: emits silence without crashing");

        s.pitch = 1.0f;
        m.update_params(s);
        std::fill(out.begin(), out.end(), 0.0f);
        m.render(out.data(), 512);
        check(out[256 * 2] > 0.4f, "pitch resume: audible again after returning to pitch 1.0");

        // Scheduled end still fires while pitch is 0.
        s.pitch = 0.0f;
        m.update_params(s);
        m.set_scheduled_end(s, m.dsp_time() + 128.0 / double(kRate));
        m.render(out.data(), 512);
        m.collect();
        check(!m.is_playing(s), "pitch 0.0: honors SetScheduledEndTime");
    }

    // 6. Extreme schedule timestamps, tiny positive pitch, and deferred voice expiring while unopened.
    {
        std::vector<int16_t> dc(4800, 16384);
        auto dc_clip = ClipAudio::from_pcm16("dc_extreme", dc, 1, kRate);

        MixerConfig cfg;
        cfg.rate = kRate;
        cfg.block = kBlock;
        cfg.frame_driven = true;
        Mixer m(cfg);
        Source s;
        s.pitch = 1e-35f;  // tiny positive pitch: 1.0 / ratio overflows int64_t if unguarded
        m.set_clip(s, dc_clip);
        m.play(s, Mixer::When::AtDsp, 0.01);
        m.set_scheduled_start(s, 1e300);  // out-of-range double must be ignored cleanly
        m.set_scheduled_end(s, 0.0);      // past end time must clamp safely in 64-bit
        std::vector<float> out(512 * 2, 0.0f);
        m.render(out.data(), 512);
        m.collect();
        check(!m.is_playing(s), "extreme timestamps & tiny pitch: cleanly ends without UB or overrun");

        // Deferred voice waiting for an unopened stream expires on SetScheduledEndTime without waiting for I/O.
        MixerConfig rt_cfg;
        rt_cfg.rate = kRate;
        rt_cfg.block = kBlock;
        rt_cfg.frame_driven = false;
        Mixer m_rt(rt_cfg);
        // Deferred clip whose opener returns null? No, even a Pending clip before worker opens it:
        // Wait: in frame_driven=false, render() doesn't open streams synchronously on mixer thread,
        // and if open_bank fails or blocks, let's test an unopened stream expiring immediately!
        // Create a deferred clip with a gate so its opener blocks until we release it.
        std::atomic<bool> allow_open{false};
        auto slow_clip = ClipAudio::deferred(
            "slow", LoadType::Streaming, 1, kRate, 4800,
            [&allow_open](std::string* e, double*) -> std::shared_ptr<Bytes> {
                while (!allow_open.load()) std::this_thread::yield();
                if (e) *e = "cancelled";
                return nullptr;
            });
        Source s_def;
        m_rt.set_clip(s_def, slow_clip);
        m_rt.play(s_def);
        m_rt.set_scheduled_end(s_def, 0.0);  // already expired at frame 0
        std::vector<float> out_rt(512 * 2, 0.0f);
        m_rt.render(out_rt.data(), 512);
        m_rt.collect();
        const bool expired_while_unopened = !m_rt.is_playing(s_def);
        allow_open.store(true);
        m_rt.stop_workers();
        check(expired_while_unopened, "deferred voice: expires on SetScheduledEndTime while stream is still unopened");
    }

    // 7. Pitch-paused priority-0 voice must not steal the sole real-voice slot from an audible voice.
    {
        std::vector<int16_t> dc(4800, 16384);
        auto dc_clip = ClipAudio::from_pcm16("dc_slot", dc, 1, kRate);
        MixerConfig cfg;
        cfg.rate = kRate;
        cfg.block = kBlock;
        cfg.real_voices = 1;
        cfg.frame_driven = true;
        Mixer m(cfg);

        Source paused_hi;
        paused_hi.priority = 0;
        paused_hi.pitch = 0.0f;
        m.set_clip(paused_hi, dc_clip);
        m.play(paused_hi);

        Source audible_lo;
        audible_lo.priority = 128;
        audible_lo.pitch = 1.0f;
        m.set_clip(audible_lo, dc_clip);
        m.play(audible_lo);

        std::vector<float> out(512 * 2, 0.0f);
        m.render(out.data(), 512);
        check(out[256 * 2] > 0.4f, "pitch-paused high-priority voice does not silence audible voice when real_voices=1");
    }

    // 8. Multichannel 5.1 (6-channel) clip with audio ONLY in the center channel downmixes audibly to stereo.
    {
        std::vector<int16_t> pcm51(2400 * 6, 0);
        for (size_t i = 0; i < 2400; i++) pcm51[i * 6 + 2] = 16384;  // SMPTE channel 2 = Center (+0.5)
        auto clip51 = ClipAudio::from_pcm16("center51", pcm51, 6, kRate);
        check(clip51 != nullptr, "5.1 clip: created 6-channel PCM16 clip");
        MixerConfig cfg;
        cfg.rate = kRate;
        cfg.block = kBlock;
        cfg.frame_driven = true;
        Mixer m(cfg);
        Source s;
        m.set_clip(s, clip51);
        m.play(s);
        std::vector<float> out(512 * 2, 0.0f);
        m.render(out.data(), 512);
        check(out[256 * 2] > 0.3f && out[256 * 2 + 1] > 0.3f,
              "5.1 downmix: center-only dialogue is audible in both stereo channels");
    }
}


int64_t heap_none() { return 0; }
int64_t heap_plenty() { return int64_t(1) << 40; }

// Primes and full-cache upgrades are optional: short of C heap, or when an allocation for one fails, the clip is left
// as it was (a prime: unread, Pending; an upgrade: streaming), with the read-ahead budget as before, and no throw.
void test_prime_heap_reserve() {
    ClipAudio::set_read_ahead(256 * 1024, 40u << 20, 16u << 20);
    SoundSpec spec;
    spec.rate_index = 9;  // 48000
    spec.ch_index = 1;    // 2ch
    spec.samples = 48000;
    spec.payload.assign(48000 * 4, 0x10);  // PCM16 stereo: 192,000 bytes, under the 256 KiB read-ahead cap
    auto bank = std::make_shared<const std::vector<uint8_t>>(build_fsb5(Codec::PCM16, {spec}));
    auto clip = ClipAudio::deferred(
        "heap-reserve", LoadType::Streaming, 2, 48000, 48000,
        [bank](std::string*, double*) -> std::shared_ptr<Bytes> { return std::make_shared<MemoryBytes>(*bank); },
        Codec::PCM16);
    const uint64_t used0 = ClipAudio::read_ahead_used();

    ClipAudio::set_c_heap_probe(&heap_none);
    ClipAudio::ReadTimes t1;
    check(!clip->read(&t1, nullptr, 4096) && t1.no_room && clip->state() == ClipAudio::State::Pending,
          "heap reserve: a prime short of C heap leaves the clip unread (Pending)");
    check(ClipAudio::read_ahead_used() == used0, "heap reserve: a prime left out keeps no read-ahead");

    ClipAudio::set_c_heap_probe(&heap_plenty);
    ClipAudio::fail_allocations_for_tests(1);
    ClipAudio::ReadTimes t2;
    bool threw = false;
    bool primed = true;
    try {
        primed = clip->read(&t2, nullptr, 4096);
    } catch (...) {
        threw = true;
    }
    check(!threw && !primed && t2.no_room && clip->state() == ClipAudio::State::Pending,
          "heap reserve: a prime whose allocation fails leaves the clip unread, without a throw");
    check(ClipAudio::read_ahead_used() == used0, "heap reserve: a failed prime gives its read-ahead back");

    ClipAudio::ReadTimes t3;
    check(clip->read(&t3, nullptr, 4096) && clip->primed() && ClipAudio::read_ahead_used() == used0 + 4096 * 4,
          "heap reserve: with room, the prime keeps its start");
    check(clip->needs_play_upgrade() && !clip->fully_cached(), "heap reserve: the primed clip can be upgraded");
    const uint64_t used1 = ClipAudio::read_ahead_used();

    ClipAudio::set_c_heap_probe(&heap_none);
    check(!clip->upgrade_read_ahead() && !clip->fully_cached() && ClipAudio::read_ahead_used() == used1,
          "heap reserve: an upgrade short of C heap is left out and gives its reservation back");

    ClipAudio::set_c_heap_probe(&heap_plenty);
    ClipAudio::fail_allocations_for_tests(1);
    threw = false;
    bool upgraded = true;
    try {
        upgraded = clip->upgrade_read_ahead();
    } catch (...) {
        threw = true;
    }
    check(!threw && !upgraded && !clip->fully_cached() && ClipAudio::read_ahead_used() == used1,
          "heap reserve: an upgrade whose allocation fails is left out, without a throw");
    check(!clip->needs_play_upgrade(), "heap reserve: a failed upgrade waits before it is tried again");

    check(clip->upgrade_read_ahead() && clip->fully_cached(), "heap reserve: with room, the upgrade goes ahead");
    check(clip->start_cached(40000, 1024), "heap reserve: the upgraded clip's whole sound is in memory");

    ClipAudio::fail_allocations_for_tests(0);
    ClipAudio::set_c_heap_probe(nullptr);
}

// Non-streaming CreateFsb5Clip() uses ClipAudio::deferred_sound(CompressedInMemory):
// real-time Mixer loads the subsound payload on loader_ (zero main-thread reads), while
// frame-driven Mixer reads synchronously on play() so output stays deterministic.
void test_deferred_in_memory_sound() {
    constexpr int kRate = 48000;
    constexpr int kBlock = 256;
    SoundSpec spec;
    spec.rate_index = 9;  // 48000 Hz
    spec.ch_index = 0;    // mono
    spec.samples = 2048;
    spec.payload.resize(size_t(spec.samples) * 2);
    for (int i = 0; i < spec.samples; i++) {
        const int16_t v = 16384;  // +0.5
        std::memcpy(&spec.payload[size_t(i) * 2], &v, 2);
    }
    const std::vector<uint8_t> bank_bytes = build_fsb5(Codec::PCM16, {spec});
    Fsb5Bank parsed;
    Fsb5Location loc;
    std::string err;
    auto whole = std::make_shared<MemoryBytes>(bank_bytes);
    check(parse_fsb5_bank(*whole, parsed, &err, &loc) && parsed.sounds.size() == 1,
          "deferred in-memory: parsed synthetic FSB5 bank");
    const Fsb5Sound& s = parsed.sounds[0];
    const auto payload = std::make_shared<std::vector<uint8_t>>(
        bank_bytes.begin() + ptrdiff_t(loc.offset + s.data_offset),
        bank_bytes.begin() + ptrdiff_t(loc.offset + s.data_offset + s.data_size));

    // 1. Real-time mixer: Pending at construction, loaded asynchronously by loader_ and opened on MemWorker.
    // Once loaded, the deferred opener is dropped immediately so non-streaming clips do not keep bank handles open.
    {
        std::atomic<int> opens{0};
        auto handle_token = std::make_shared<int>(42);
        std::weak_ptr<int> weak_token = handle_token;
        auto clip = ClipAudio::deferred_sound(
            "sfx#0", s, LoadType::CompressedInMemory,
            [payload, &opens, token = std::move(handle_token)](std::string*, double*) -> std::shared_ptr<Bytes> {
                (void)token;
                opens.fetch_add(1, std::memory_order_relaxed);
                return std::make_shared<MemoryBytes>(*payload);
            });
        check(clip->state() == ClipAudio::State::Pending && opens.load() == 0 && !weak_token.expired(),
              "deferred in-memory (realtime): Pending with zero reads and opener retained at creation");

        MixerConfig cfg;
        cfg.rate = kRate;
        cfg.block = kBlock;
        cfg.frame_driven = false;
        Mixer m(cfg);
        m.load_clip(clip, Mixer::LoadPriority::Background);

        Source src;
        m.set_clip(src, clip);
        m.play(src);

        std::vector<float> out(kBlock * 2, 0.0f);
        bool heard = false;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!heard && std::chrono::steady_clock::now() < deadline) {
            std::fill(out.begin(), out.end(), 0.0f);
            m.render(out.data(), kBlock);
            m.collect();
            for (int i = 0; i < kBlock; i++) {
                if (out[size_t(i) * 2] > 0.4f) {
                    heard = true;
                    break;
                }
            }
            if (!heard) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        check(heard && clip->ready() && opens.load() == 1,
              "deferred in-memory (realtime): loader reads once and mixer outputs audio");
        check(weak_token.expired(),
              "deferred in-memory (realtime): opener (bank handle) is dropped immediately once load finishes");
    }

    // 1b. Failed deferred load also drops its opener immediately.
    {
        auto fail_token = std::make_shared<int>(7);
        std::weak_ptr<int> weak_fail = fail_token;
        auto clip = ClipAudio::deferred_sound(
            "sfx#fail", s, LoadType::CompressedInMemory,
            [token = std::move(fail_token)](std::string* err_out, double*) -> std::shared_ptr<Bytes> {
                (void)token;
                if (err_out) *err_out = "simulated read failure";
                return nullptr;
            });
        check(!clip->read() && clip->state() == ClipAudio::State::Failed && weak_fail.expired(),
              "deferred in-memory (failed): opener is dropped when load settles to Failed");
    }

    // 2. Frame-driven mixer: synchronous read on play(), audible on frame 0.
    {
        auto clip = ClipAudio::deferred_sound(
            "sfx#0-fd", s, LoadType::CompressedInMemory,
            [payload](std::string*, double*) -> std::shared_ptr<Bytes> {
                return std::make_shared<MemoryBytes>(*payload);
            });
        MixerConfig cfg;
        cfg.rate = kRate;
        cfg.block = kBlock;
        cfg.frame_driven = true;
        Mixer m(cfg);
        Source src;
        m.set_clip(src, clip);
        m.play(src);
        std::vector<float> out(kBlock * 2, 0.0f);
        m.render(out.data(), kBlock);
        m.collect();
        check(clip->ready() && out[0] > 0.4f && out[1] > 0.4f,
              "deferred in-memory (frame-driven): synchronous read renders on frame 0");
    }
}

// Creation-time background reads run at low priority; Play() promotes a queued clip ahead of
// earlier creation-time reads so a played clip does not wait behind a creation burst and expire silent.
void test_preload_priority_and_play_promotion() {
    constexpr int kRate = 48000;
    constexpr int kBlock = 256;
    SoundSpec spec;
    spec.rate_index = 9;  // 48000 Hz
    spec.ch_index = 0;    // mono
    spec.samples = 4096;
    spec.payload.resize(size_t(spec.samples) * 2);
    for (int i = 0; i < spec.samples; i++) {
        const int16_t v = 16384;  // +0.5
        std::memcpy(&spec.payload[size_t(i) * 2], &v, 2);
    }
    const std::vector<uint8_t> bank_bytes = build_fsb5(Codec::PCM16, {spec});
    Fsb5Bank parsed;
    Fsb5Location loc;
    std::string err;
    auto whole = std::make_shared<MemoryBytes>(bank_bytes);
    check(parse_fsb5_bank(*whole, parsed, &err, &loc) && parsed.sounds.size() == 1,
          "preload priority: parsed synthetic FSB5 bank");
    const Fsb5Sound& s = parsed.sounds[0];
    const auto payload = std::make_shared<std::vector<uint8_t>>(
        bank_bytes.begin() + ptrdiff_t(loc.offset + s.data_offset),
        bank_bytes.begin() + ptrdiff_t(loc.offset + s.data_offset + s.data_size));

    MixerConfig cfg;
    cfg.rate = kRate;
    cfg.block = kBlock;
    cfg.frame_driven = false;
    Mixer m(cfg);

    std::mutex order_mutex;
    std::vector<std::string> order;
    auto record = [&](const char* tag) {
        std::lock_guard<std::mutex> lock(order_mutex);
        order.emplace_back(tag);
    };

    // Hold loader_ inside the first background read while we queue a burst of background clips
    // and then Play() the last one (plus a brand-new clip).
    std::atomic<bool> blocker_entered{false};
    std::atomic<bool> release_blocker{false};
    auto make_clip = [&](const char* tag, bool block_on_gate, std::atomic<bool>* slow_gate = nullptr) {
        return ClipAudio::deferred_sound(
            tag, s, LoadType::CompressedInMemory,
            [payload, tag, block_on_gate, slow_gate, &blocker_entered, &release_blocker,
             &record](std::string*, double*) -> std::shared_ptr<Bytes> {
                record(tag);
                if (block_on_gate) {
                    blocker_entered.store(true, std::memory_order_release);
                    while (!release_blocker.load(std::memory_order_acquire))
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                if (slow_gate) {
                    while (!slow_gate->load(std::memory_order_acquire))
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                return std::make_shared<MemoryBytes>(*payload);
            });
    };

    std::atomic<bool> release_slow_bg{false};
    auto blocker = make_clip("blocker", true);
    auto bg0 = make_clip("bg0", false, &release_slow_bg);
    auto bg1 = make_clip("bg1", false, &release_slow_bg);
    auto promoted = make_clip("promoted", false);
    auto urgent_new = make_clip("urgent_new", false);

    m.load_clip(blocker, Mixer::LoadPriority::Background);
    const auto gate_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!blocker_entered.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < gate_deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    check(blocker_entered.load(std::memory_order_acquire), "preload priority: loader entered blocker clip");

    // Queue creation-time background reads: bg0, bg1 (both slow), then promoted.
    m.load_clip(bg0, Mixer::LoadPriority::Background);
    m.load_clip(bg1, Mixer::LoadPriority::Background);
    m.load_clip(promoted, Mixer::LoadPriority::Background);

    // Play() promoted (must jump ahead of bg0/bg1) and urgent_new (must also jump ahead of bg0/bg1).
    // Give promoted a scheduled end window: if it waited behind bg0/bg1 (still gated!), it would expire silent.
    Source src_promoted;
    m.set_clip(src_promoted, promoted);
    m.play(src_promoted);
    m.set_scheduled_end(src_promoted, m.dsp_time() + 0.5);

    Source src_new;
    m.set_clip(src_new, urgent_new);
    m.play(src_new);

    // Release only the initial blocker; bg0/bg1 remain gated to prove promoted and urgent_new run BEFORE them!
    release_blocker.store(true, std::memory_order_release);

    std::vector<float> out(kBlock * 2, 0.0f);
    bool heard_both = false;
    const auto play_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!heard_both && std::chrono::steady_clock::now() < play_deadline) {
        std::fill(out.begin(), out.end(), 0.0f);
        m.render(out.data(), kBlock);
        m.collect();
        if (promoted->ready() && urgent_new->ready()) {
            for (int i = 0; i < kBlock; i++) {
                if (out[size_t(i) * 2] > 0.7f) {  // both +0.5 voices audible before bg0/bg1 even unblock
                    heard_both = true;
                    break;
                }
            }
        }
        if (!heard_both) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    check(heard_both, "preload priority: promoted & urgent plays sound while slow background creations are still blocked");

    // Now unblock bg0/bg1 and wait for all reads to finish.
    release_slow_bg.store(true, std::memory_order_release);
    const auto bg_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while ((!bg0->ready() || !bg1->ready()) && std::chrono::steady_clock::now() < bg_deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));

    m.stop_workers();
    std::lock_guard<std::mutex> lock(order_mutex);
    const bool exact_order = order.size() == 5 && order[0] == "blocker" && order[1] == "promoted" &&
                             order[2] == "urgent_new" && order[3] == "bg0" && order[4] == "bg1";
    check(exact_order, "preload priority: read order is [blocker, promoted, urgent_new, bg0, bg1]");

    // Weak preload queue: releasing a queued background clip drops it immediately while loader_ is busy
    // (never opening its bank), whereas an active play keeps strong ownership until decoded and sounded.
    {
        Mixer m2(cfg);
        std::atomic<bool> blk_in{false};
        std::atomic<bool> blk_go{false};
        auto blk = ClipAudio::deferred_sound(
            "blk2", s, LoadType::CompressedInMemory,
            [payload, &blk_in, &blk_go](std::string*, double*) -> std::shared_ptr<Bytes> {
                blk_in.store(true, std::memory_order_release);
                while (!blk_go.load(std::memory_order_acquire))
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                return std::make_shared<MemoryBytes>(*payload);
            });
        m2.load_clip(blk, Mixer::LoadPriority::Background);
        const auto d0 = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!blk_in.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < d0)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        check(blk_in.load(std::memory_order_acquire), "weak preload: loader blocked on first clip");

        std::atomic<int> dropped_opens{0};
        auto drop_tok = std::make_shared<int>(99);
        std::weak_ptr<int> weak_tok = drop_tok;
        std::weak_ptr<const ClipAudio> weak_dropped;
        {
            auto dropped = ClipAudio::deferred_sound(
                "dropped_bg", s, LoadType::CompressedInMemory,
                [payload, &dropped_opens, tok = std::move(drop_tok)](std::string*, double*) -> std::shared_ptr<Bytes> {
                    (void)tok;
                    dropped_opens.fetch_add(1, std::memory_order_relaxed);
                    return std::make_shared<MemoryBytes>(*payload);
                });
            weak_dropped = dropped;
            m2.load_clip(dropped, Mixer::LoadPriority::Background);
            check(!weak_dropped.expired() && !weak_tok.expired(),
                  "weak preload: clip and handle token alive while caller holds reference");
        }
        check(weak_dropped.expired() && weak_tok.expired(),
              "weak preload: dropping caller ref releases queued clip and opener immediately while loader is busy");

        // Active play keeps strong ownership even after caller drops its local shared_ptr.
        std::weak_ptr<const ClipAudio> weak_played;
        Source src_live;
        {
            auto played = ClipAudio::deferred_sound(
                "played_live", s, LoadType::CompressedInMemory,
                [payload](std::string*, double*) -> std::shared_ptr<Bytes> {
                    return std::make_shared<MemoryBytes>(*payload);
                });
            weak_played = played;
            m2.load_clip(played, Mixer::LoadPriority::Background);
            m2.set_clip(src_live, played);
            m2.play(src_live);
        }
        check(!weak_played.expired(), "weak preload: active play retains strong ownership");

        blk_go.store(true, std::memory_order_release);
        std::vector<float> out2(kBlock * 2, 0.0f);
        bool heard_live = false;
        const auto d1 = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!heard_live && std::chrono::steady_clock::now() < d1) {
            std::fill(out2.begin(), out2.end(), 0.0f);
            m2.render(out2.data(), kBlock);
            m2.collect();
            for (int i = 0; i < kBlock; i++) {
                if (out2[size_t(i) * 2] > 0.4f) {
                    heard_live = true;
                    break;
                }
            }
            if (!heard_live) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        m2.stop_workers();
        check(heard_live && dropped_opens.load() == 0,
              "weak preload: active play sounds and expired preload clip is skipped without opening");
    }
}

}  // namespace


// FSB5 IMA ADPCM (Unity's ADPCM format), the Xbox layout: 36-byte blocks a channel, each channel's header first, then
// the channels' nibbles interleaved 4 bytes at a time, low nibble first; 64 frames a block.
void test_ima_adpcm() {
    // Two blocks of stereo. Block 0: left starts at 1000 (step index 0) with nibbles 7 (up), right at -1000 with
    // nibbles 15 (down); block 1: both channels start again from their headers (500 / -500, index 10) with nibbles 0.
    std::vector<uint8_t> payload;
    auto block = [&](int16_t l0, uint8_t li, uint8_t lnib, int16_t r0, uint8_t ri, uint8_t rnib) {
        put16(payload, uint16_t(l0));
        payload.push_back(li);
        payload.push_back(0);
        put16(payload, uint16_t(r0));
        payload.push_back(ri);
        payload.push_back(0);
        for (int w = 0; w < 8; w++) {
            for (int k = 0; k < 4; k++) payload.push_back(uint8_t(lnib | lnib << 4));
            for (int k = 0; k < 4; k++) payload.push_back(uint8_t(rnib | rnib << 4));
        }
    };
    block(1000, 0, 7, -1000, 0, 15);
    block(500, 10, 0, -500, 10, 0);
    check(payload.size() == 2 * 72, "IMA ADPCM: two stereo blocks are 144 bytes");
    SoundSpec spec;
    spec.samples = 100;  // less than the 128 the blocks hold: the header's count wins
    spec.payload = payload;
    const std::vector<uint8_t> bank = build_fsb5(Codec::IMAADPCM, {spec});
    Fsb5Sound s;
    std::string err;
    check(parse_fsb5(bank.data(), bank.size(), bank.size(), s, &err), "IMA ADPCM: the bank parses");
    check(s.codec == Codec::IMAADPCM && s.channels == 2, "IMA ADPCM: codec and channels");
    check(can_decode(Codec::IMAADPCM), "IMA ADPCM is decoded");
    auto data = std::make_shared<MemoryBytes>(
        std::vector<uint8_t>(bank.begin() + ptrdiff_t(s.data_offset), bank.begin() + ptrdiff_t(s.data_offset + s.data_size)));
    std::unique_ptr<Decoder> dec = make_decoder(s, data, &err);
    check(dec != nullptr, "IMA ADPCM: a decoder is made");
    if (!dec) return;
    check(dec->length() == 100, "IMA ADPCM: the length is the header's sample count");
    std::vector<float> all(256 * 2, 0.0f);
    const int64_t n = dec->read(all.data(), 256);
    check(n == 100, "IMA ADPCM: decodes the header's sample count, no more");
    auto at = [&](int64_t frame, int ch) { return int(std::lround(all[size_t(frame * 2 + ch)] * 32768.0f)); };
    // Step 7, nibble 7: 7>>3 + 7>>2 + 7>>1 + 7 = 11, index +8 -> step 16: 2+4+8+16 = 30, index 16 -> step 34: 63.
    check(at(0, 0) == 1000 && at(1, 0) == 1011 && at(2, 0) == 1041 && at(3, 0) == 1104,
          "IMA ADPCM: the left channel decodes its header sample, then its nibbles");
    check(at(0, 1) == -1000 && at(1, 1) == -1011 && at(2, 1) == -1041 && at(3, 1) == -1104,
          "IMA ADPCM: the right channel decodes its own nibbles (sign bit set)");
    // Clamped at full scale, not wrapped.
    check(at(63, 0) == 32767 && at(63, 1) == -32768, "IMA ADPCM: samples clamp at full scale");
    // Block 1 restarts from its header: nibble 0 at step index 10 (step 19) adds 19>>3 = 2, index 9.
    check(at(64, 0) == 500 && at(65, 0) == 502 && at(64, 1) == -500 && at(65, 1) == -498,
          "IMA ADPCM: the next block starts again from its own header");
    // Seeking into the middle of a block gives the same samples as the full decode.
    check(dec->seek(70), "IMA ADPCM: seek");
    float two[4];
    check(dec->read(two, 2) == 2 && two[0] == all[140] && two[1] == all[141] && two[2] == all[142] && two[3] == all[143],
          "IMA ADPCM: a seek into a block decodes the same as the full decode");
    // More than two channels is refused with a reason, not misdecoded.
    Fsb5Sound six = s;
    six.channels = 6;
    err.clear();
    check(!make_decoder(six, data, &err) && !err.empty(), "IMA ADPCM with 6 channels is refused");
}

// A short compressed clip decoded once (ClipAudio::decode_once): its later opens read the decoder's own samples
// (to the 16-bit step, at any start), are mixer-decodable, and the budget is charged while the clip lives.
void test_decode_once() {
    // Kept as 16-bit with full scale at 2.0: each sample within half a step of the decoder's.
    const float kHalfStep = 0.5f * ClipAudio::kDecodedScale + 1e-7f;
    auto max_diff = [](const float* a, const float* b, size_t n) {
        float m = 0;
        for (size_t i = 0; i < n; i++) m = std::max(m, std::fabs(a[i] - b[i]));
        return m;
    };
    std::vector<uint8_t> payload;
    uint32_t crc = 0;
    constexpr int64_t kFrames = 9000;
    check(encode_fsb5_vorbis(2, 48000, kFrames, 0.30f, payload, crc), "decode once: encode synthetic Vorbis stream");
    SoundSpec spec;
    spec.samples = uint64_t(kFrames);
    spec.payload = payload;
    ExtraChunkSpec vc{11, {}};
    put32(vc.body, crc);
    spec.chunks.push_back(vc);
    const std::vector<uint8_t> fsb = build_fsb5(Codec::Vorbis, {spec}, 1, 32);
    auto load = [&]() {
        std::string err;
        return ClipAudio::load("decode-once", std::make_shared<MemoryBytes>(fsb), LoadType::CompressedInMemory, &err);
    };
    auto read_all = [](Decoder& d) {
        std::vector<float> out;
        std::vector<float> buf(1000 * 2);
        for (int64_t n; (n = d.read(buf.data(), 1000)) > 0;) out.insert(out.end(), buf.begin(), buf.begin() + n * 2);
        return out;
    };

    auto clip = load();
    check(clip && clip->ready() && clip->in_memory(), "decode once: clip loads in memory");
    if (!clip) return;
    std::vector<float> ref;
    if (auto d = clip->open(0)) ref = read_all(*d);
    check(int64_t(ref.size()) == kFrames * 2, "decode once: reference decode gives every frame");

    ClipAudio::set_decode_cache(0, 3.0);
    clip->count_play();
    check(!clip->wants_decode(), "decode once: off with no budget");

    ClipAudio::set_decode_cache(1024 * 1024, 3.0);
    auto fresh = load();
    check(fresh && !fresh->wants_decode(), "decode once: not at a clip's first play");
    check(clip->wants_decode() && !clip->decoded() && !clip->mixer_decodable(), "decode once: asked at a later play");
    check(clip->claim_decode() && !clip->claim_decode(), "decode once: claimed once");
    const uint64_t before = ClipAudio::decode_cache_figures().used_bytes;
    check(clip->decode_once() && clip->decoded() && clip->mixer_decodable(), "decode once: decoded");
    check(ClipAudio::decode_cache_figures().used_bytes == before + uint64_t(kFrames) * 2 * sizeof(int16_t),
          "decode once: the budget holds its samples");
    check(!clip->wants_decode(), "decode once: not asked again");

    bool mixer_dec = false;
    auto d = clip->open(0, &mixer_dec);
    check(d && mixer_dec, "decode once: opens are mixer-decodable");
    if (d) {
        const std::vector<float> got = read_all(*d);
        check(got.size() == ref.size() && max_diff(got.data(), ref.data(), ref.size()) <= kHalfStep,
              "decode once: the decoder's samples, to the 16-bit step");
    }
    auto mid = clip->open(1234);
    if (mid) {
        const std::vector<float> got = read_all(*mid);
        check(got.size() == ref.size() - 1234 * 2 && max_diff(got.data(), ref.data() + 1234 * 2, got.size()) <= kHalfStep,
              "decode once: an open past the start reads the same samples from there");
    } else {
        check(false, "decode once: an open past the start");
    }
    // Let go while a voice still reads the samples: the clip decodes again from then on, and the budget keeps the
    // samples charged until that voice lets them go.
    check(ClipAudio::evict_decoded(INT64_MAX, 0.0) == 1 && !clip->decoded(), "decode once: let go");
    check(ClipAudio::decode_cache_figures().used_bytes == before + uint64_t(kFrames) * 2 * sizeof(int16_t),
          "decode once: samples a voice still reads stay charged");
    {
        bool md = true;
        auto again = clip->open(0, &md);
        check(again && !md, "decode once: once let go, an open runs the decoder again");
    }
    d.reset();
    mid.reset();
    check(ClipAudio::decode_cache_figures().used_bytes == before, "decode once: the last voice's end gives them back");
    // Decoded again, in pieces as the loader does it.
    clip->count_play();
    check(clip->wants_decode() && clip->claim_decode(), "decode once: asked again after being let go");
    {
        ClipAudio::DecodeJobPtr job = clip->begin_decode();
        int pieces = 0;
        while (job && !ClipAudio::step_decode(*job, 1000)) pieces++;
        check(job && pieces >= 8 && clip->decoded(), "decode once: in pieces, decoded at the last");
    }
    // A clip played in the last idle_seconds stays.
    clip->note_play();
    check(ClipAudio::evict_decoded(INT64_MAX, 60.0) == 0 && clip->decoded(), "decode once: a clip just played stays");
    clip.reset();
    check(ClipAudio::decode_cache_figures().used_bytes == before, "decode once: freeing the clip gives the budget back");

    // Too long, and no room: left as it was.
    ClipAudio::set_decode_cache(1024 * 1024, 0.1);  // 9000 frames at 48 kHz is 0.19 s
    fresh->count_play();
    check(!fresh->wants_decode(), "decode once: a clip over the longest isn't asked");
    ClipAudio::set_decode_cache(1000, 3.0);
    check(!fresh->wants_decode(), "decode once: a clip over the budget isn't asked");
    check(fresh->claim_decode() && !fresh->decode_once() && !fresh->decoded() && !fresh->decode_claimed(),
          "decode once: no room leaves it as is and releases decode claim");
    ClipAudio::set_decode_cache(0, 3.0);
}

void test_decode_once_edge_cases_and_oom() {
    std::vector<uint8_t> payload;
    uint32_t crc = 0;
    constexpr int64_t kFrames = 9000;
    check(encode_fsb5_vorbis(2, 48000, kFrames, 0.30f, payload, crc), "decode edge: encode Vorbis");
    SoundSpec spec;
    spec.samples = uint64_t(kFrames);
    spec.payload = payload;
    ExtraChunkSpec vc{11, {}};
    put32(vc.body, crc);
    spec.chunks.push_back(vc);
    const std::vector<uint8_t> fsb = build_fsb5(Codec::Vorbis, {spec}, 1, 32);
    auto load = [&](const char* name) {
        std::string err;
        return ClipAudio::load(name, std::make_shared<MemoryBytes>(fsb), LoadType::CompressedInMemory, &err);
    };
    const uint64_t clip_bytes = uint64_t(kFrames) * 2 * sizeof(int16_t);

    // 1. RADICAL_AUDIO_VORBIS_SHARED toggle: shared vs per-decoder produce bit-identical output.
    {
        auto read_all = [](Decoder& d) {
            std::vector<float> out, buf(1024 * 2);
            for (int64_t n; (n = d.read(buf.data(), 1024)) > 0;) out.insert(out.end(), buf.begin(), buf.begin() + n * 2);
            return out;
        };
        auto c = load("vorbis-shared-toggle");
        check(c != nullptr, "vorbis shared toggle: clip loads");
        if (c) {
            set_vorbis_shared_for_tests(1);
            auto d_shared = c->open(0);
            std::vector<float> pcm_shared = d_shared ? read_all(*d_shared) : std::vector<float>{};
            set_vorbis_shared_for_tests(0);
            auto d_priv = c->open(0);
            std::vector<float> pcm_priv = d_priv ? read_all(*d_priv) : std::vector<float>{};
            set_vorbis_shared_for_tests(-1);
            check(!pcm_shared.empty() && pcm_shared == pcm_priv,
                  "vorbis shared toggle: shared and per-decoder outputs are bit-identical");
        }
    }

    // 2. to_decoded_pcm NaN / +/-Inf / clamp safety, and make_pcm16_decoder negative frames / bad args.
    {
        const float nan_v = std::numeric_limits<float>::quiet_NaN();
        const float inf_v = std::numeric_limits<float>::infinity();
        const float in[] = {nan_v, -nan_v, inf_v, -inf_v, 0.0f, 1.0f, -1.0f, 2.0f, -2.0f, 5.0f, -5.0f, 1e30f, -1e30f};
        int16_t out[sizeof(in) / sizeof(in[0])] = {};
        ClipAudio::to_decoded_pcm(in, out, sizeof(in) / sizeof(in[0]));
        check(out[0] == 0 && out[1] == 0 && out[2] == 32767 && out[3] == -32768 && out[4] == 0 && out[5] == 16384 &&
                  out[6] == -16384 && out[7] == 32767 && out[8] == -32768 && out[9] == 32767 && out[10] == -32768 &&
                  out[11] == 32767 && out[12] == -32768,
              "to_decoded_pcm: NaN -> 0, +/-Inf and out-of-range finite values clamp safely");

        auto mem = std::make_shared<MemoryBytes>(std::vector<uint8_t>(64, 0));
        check(!make_pcm16_decoder(2, 48000, -1, mem, ClipAudio::kDecodedScale),
              "make_pcm16_decoder: rejects negative frames (-1)");
        check(!make_pcm16_decoder(2, 48000, -1000, mem, ClipAudio::kDecodedScale),
              "make_pcm16_decoder: rejects negative frames (-1000)");
        check(!make_pcm16_decoder(0, 48000, 10, mem, ClipAudio::kDecodedScale),
              "make_pcm16_decoder: rejects 0 channels");
        check(!make_pcm16_decoder(2, 0, 10, mem, ClipAudio::kDecodedScale),
              "make_pcm16_decoder: rejects 0 sample rate");
        check(!make_pcm16_decoder(2, 48000, 10, mem, nan_v),
              "make_pcm16_decoder: rejects NaN scale");
        auto zero_d = make_pcm16_decoder(2, 48000, 0, mem, ClipAudio::kDecodedScale);
        float tmp[4] = {};
        check(zero_d && zero_d->length() == 0 && zero_d->seek(0) && zero_d->read(tmp, 2) == 0,
              "make_pcm16_decoder: 0 frames succeeds and seeks/reads cleanly");

        // Non-finite / extreme set_decode_cache values are clamped safely.
        ClipAudio::set_decode_cache(UINT64_MAX, std::numeric_limits<double>::infinity());
        auto figs = ClipAudio::decode_cache_figures();
        check(figs.budget_bytes <= (1024ull << 20), "set_decode_cache: clamps UINT64_MAX budget");
        ClipAudio::set_decode_cache(1024 * 1024, std::numeric_limits<double>::quiet_NaN());
        auto c = load("nan-sec");
        if (c) {
            c->count_play();
            check(!c->wants_decode(), "set_decode_cache: NaN max_seconds disables decode");
        }
    }

    // 3. Evicting past a voice-pinned LRU clip: clip A (oldest, pinned), clip B (middle, unpinned), clip C (newest).
    {
        ClipAudio::evict_decoded(INT64_MAX, 0.0);
        ClipAudio::set_decode_cache(4 * 1024 * 1024, 3.0);
        const uint64_t base_used = ClipAudio::decode_cache_figures().used_bytes;
        auto a = load("lru-a");
        auto b = load("lru-b");
        auto c = load("lru-c");
        check(a && b && c, "pinned LRU: clips load");
        if (a && b && c) {
            check(a->decode_once() && b->decode_once() && c->decode_once(), "pinned LRU: all 3 decode");
            a->note_play();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            b->note_play();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            c->note_play();
            // Pin clip A with an active decoder.
            auto pin_a = a->open(0);
            check(pin_a != nullptr, "pinned LRU: clip A pinned by voice");
            // Request eviction of 1 clip's worth of bytes: A is dropped but pinned (0 freed), so eviction must
            // continue past A and actually evict B to reclaim clip_bytes, leaving C intact!
            const uint64_t ev = ClipAudio::evict_decoded(int64_t(clip_bytes), 0.0);
            check(ev == 2 && !a->decoded() && !b->decoded() && c->decoded(),
                  "pinned LRU: evicts past pinned A to actually free B, leaving C decoded");
            check(ClipAudio::decode_cache_figures().used_bytes == base_used + 2 * clip_bytes,
                  "pinned LRU: used_bytes reflects B freed while A stays pinned and C stays cached");
            pin_a.reset();
            check(ClipAudio::decode_cache_figures().used_bytes == base_used + clip_bytes,
                  "pinned LRU: releasing A's voice reclaims A's bytes");
        }
        ClipAudio::evict_decoded(INT64_MAX, 0.0);
    }

    // 4. Repeated evict + re-decode cycles do not accumulate duplicates in g_decoded_clips.
    {
        ClipAudio::evict_decoded(INT64_MAX, 0.0);
        ClipAudio::set_decode_cache(4 * 1024 * 1024, 3.0);
        auto c = load("dedup");
        check(c != nullptr, "dedup: clip loads");
        if (c) {
            for (int i = 0; i < 20; i++) {
                check(c->claim_decode() && c->decode_once() && c->decoded(), "dedup: cycle decode");
                check(ClipAudio::evict_decoded(INT64_MAX, 0.0) == 1 && !c->decoded(), "dedup: cycle evict");
            }
            check(ClipAudio::decoded_list_size_for_tests() <= 1,
                  "dedup: 20 evict+re-decode cycles keep <= 1 entry in g_decoded_clips");
            // One more evict pass prunes the non-decoded entry completely.
            ClipAudio::evict_decoded(INT64_MAX, 0.0);
            check(ClipAudio::decoded_list_size_for_tests() == 0,
                  "dedup: subsequent evict prunes non-decoded entry to 0");
        }
    }

    // 5. OOM resilience across begin_decode, step(buf_.resize), step(make_shared), publish_decoded, evict_decoded,
    //    plus early-abort and bytes==0 decode_claimed_ release.
    {
        ClipAudio::evict_decoded(INT64_MAX, 0.0);
        ClipAudio::set_decode_cache(4 * 1024 * 1024, 3.0);
        const uint64_t base_used = ClipAudio::decode_cache_figures().used_bytes;

        // 5a: begin_decode OOM on make_decoder (skip=0, n=1) and on new DecodeJob (skip=1, n=1)
        auto c1 = load("oom-begin");
        if (c1) {
            ClipAudio::fail_allocations_for_tests(1, 0);
            check(c1->claim_decode() && !c1->begin_decode() && !c1->decode_claimed() &&
                      ClipAudio::decode_cache_figures().used_bytes == base_used,
                  "OOM begin_decode (make_decoder): refunds budget and releases decode_claimed_");
            ClipAudio::fail_allocations_for_tests(1, 1);
            check(c1->claim_decode() && !c1->begin_decode() && !c1->decode_claimed() &&
                      ClipAudio::decode_cache_figures().used_bytes == base_used,
                  "OOM begin_decode (new DecodeJob): refunds budget and releases decode_claimed_");
        }

        // 5b: step() OOM on buf_.resize
        auto c2 = load("oom-buf");
        if (c2) {
            ClipAudio::fail_allocations_for_tests(0);
            check(c2->claim_decode(), "OOM buf: claim");
            auto job = c2->begin_decode();
            check(job != nullptr, "OOM buf: begin_decode succeeds");
            ClipAudio::fail_allocations_for_tests(1, 0);
            check(job && ClipAudio::step_decode(*job, 1000) && !c2->decoded(),
                  "OOM buf: step catches bad_alloc and ends job");
            job.reset();
            check(!c2->decode_claimed() && ClipAudio::decode_cache_figures().used_bytes == base_used,
                  "OOM buf: refunds budget and releases decode_claimed_");
        }

        // 5c: step() OOM on std::make_shared<DecodedBytes>
        auto c3 = load("oom-make-shared");
        if (c3) {
            ClipAudio::fail_allocations_for_tests(0);
            check(c3->claim_decode(), "OOM make_shared: claim");
            auto job = c3->begin_decode();
            check(job && !ClipAudio::step_decode(*job, 1000), "OOM make_shared: first piece succeeds");
            ClipAudio::fail_allocations_for_tests(1, 0);  // fails right at make_shared<DecodedBytes>
            check(job && ClipAudio::step_decode(*job, kFrames) && !c3->decoded(),
                  "OOM make_shared: final step catches bad_alloc without publishing");
            job.reset();
            check(!c3->decode_claimed() && ClipAudio::decode_cache_figures().used_bytes == base_used,
                  "OOM make_shared: refunds budget cleanly and releases decode_claimed_");
        }

        // 5d: publish_decoded() OOM on g_decoded_clips->push_back(self)
        auto c4 = load("oom-publish");
        if (c4) {
            ClipAudio::fail_allocations_for_tests(0);
            check(c4->claim_decode(), "OOM publish: claim");
            auto job = c4->begin_decode();
            check(job && !ClipAudio::step_decode(*job, 1000), "OOM publish: first piece succeeds");
            ClipAudio::fail_allocations_for_tests(1, 1);  // skip make_shared, fail g_decoded_clips->push_back
            check(job && ClipAudio::step_decode(*job, kFrames) && !c4->decoded(),
                  "OOM publish: rejects untracked decoded buffer cleanly");
            job.reset();
            check(!c4->decode_claimed() && ClipAudio::decode_cache_figures().used_bytes == base_used,
                  "OOM publish: DecodedBytes destructor refunds budget and releases decode_claimed_");
        }

        // 5e: evict_decoded() OOM fallback (held.reserve throws bad_alloc, stack-batch fallback still evicts)
        {
            ClipAudio::fail_allocations_for_tests(0);
            auto e1 = load("oom-ev1"), e2 = load("oom-ev2"), e3 = load("oom-ev3");
            check(e1 && e2 && e3 && e1->decode_once() && e2->decode_once() && e3->decode_once(),
                  "OOM evict: 3 clips decoded");
            ClipAudio::fail_allocations_for_tests(1, 0);  // fail held.reserve(v.size())
            const uint64_t ev = ClipAudio::evict_decoded(INT64_MAX, 0.0);
            ClipAudio::fail_allocations_for_tests(0);
            check(ev == 3 && !e1->decoded() && !e2->decoded() && !e3->decoded() &&
                      ClipAudio::decode_cache_figures().used_bytes == base_used,
                  "OOM evict: zero-alloc fallback evicts all 3 clips without throwing and frees budget");
        }

        // 5f: early-abort of DecodeJob and bytes==0 early return both release decode_claimed_
        auto c5 = load("abort-claim");
        if (c5) {
            ClipAudio::fail_allocations_for_tests(0);
            check(c5->claim_decode(), "abort: claim");
            auto job = c5->begin_decode();
            check(job && !ClipAudio::step_decode(*job, 1000), "abort: partial step");
            job.reset();  // aborted mid-decode
            check(!c5->decode_claimed() && !c5->decoded() &&
                      ClipAudio::decode_cache_figures().used_bytes == base_used,
                  "abort: destroying unfinished DecodeJob refunds budget and releases decode_claimed_");

            ClipAudio::set_decode_cache(4 * 1024 * 1024, 0.05);  // clip is 0.1875 s -> bytes == 0
            check(c5->claim_decode() && !c5->begin_decode() && !c5->decode_claimed(),
                  "bytes==0: begin_decode releases decode_claimed_ when max_seconds shrank");
        }
        ClipAudio::fail_allocations_for_tests(0);
        ClipAudio::set_decode_cache(0, 3.0);
    }

    // 6. IMA ADPCM decode-once eligibility and sample accuracy.
    {
        auto encode_ima_block = [](std::vector<uint8_t>& out, int16_t h0, uint8_t idx0, uint8_t n0, int16_t h1,
                                   uint8_t idx1, uint8_t n1) {
            out.push_back(uint8_t(uint16_t(h0) & 0xff));
            out.push_back(uint8_t(uint16_t(h0) >> 8));
            out.push_back(idx0);
            out.push_back(0);
            out.push_back(uint8_t(uint16_t(h1) & 0xff));
            out.push_back(uint8_t(uint16_t(h1) >> 8));
            out.push_back(idx1);
            out.push_back(0);
            for (int w = 0; w < 8; w++) {
                for (int b = 0; b < 4; b++) out.push_back(n0);
                for (int b = 0; b < 4; b++) out.push_back(n1);
            }
        };
        SoundSpec ima;
        ima.rate_index = 9;  // 48000
        ima.ch_index = 1;    // stereo
        ima.samples = 64 * 16;
        for (int b = 0; b < 16; b++)
            encode_ima_block(ima.payload, int16_t(500 * ((b % 4) - 1)), 20, 0x31, int16_t(-400 * ((b % 4) - 1)), 25,
                             0xb9);
        const std::vector<uint8_t> ima_fsb = build_fsb5(Codec::IMAADPCM, {ima}, 1, 0);
        std::string err;
        auto clip = ClipAudio::load("ima-decode-once", std::make_shared<MemoryBytes>(ima_fsb),
                                    LoadType::CompressedInMemory, &err);
        check(clip && clip->ready() && clip->codec() == Codec::IMAADPCM, "IMA decode once: loads");
        if (clip) {
            auto read_all = [](Decoder& d) {
                std::vector<float> out, buf(256 * 2);
                for (int64_t n; (n = d.read(buf.data(), 256)) > 0;)
                    out.insert(out.end(), buf.begin(), buf.begin() + n * 2);
                return out;
            };
            std::vector<float> ref;
            if (auto d = clip->open(0)) ref = read_all(*d);
            ClipAudio::set_decode_cache(1024 * 1024, 3.0);
            clip->count_play();
            check(clip->wants_decode() && clip->claim_decode() && clip->decode_once() && clip->decoded() &&
                      clip->mixer_decodable(),
                  "IMA decode once: eligible, decoded, and mixer-decodable");
            bool md = false;
            auto d = clip->open(0, &md);
            std::vector<float> got = d ? read_all(*d) : std::vector<float>{};
            float worst = 0;
            for (size_t i = 0; i < ref.size() && i < got.size(); i++) worst = std::max(worst, std::fabs(ref[i] - got[i]));
            const float kHalfStep = 0.5f * ClipAudio::kDecodedScale + 1e-7f;
            check(md && got.size() == ref.size() && worst <= kHalfStep,
                  "IMA decode once: samples match decoder within half a 16-bit step");
            ClipAudio::evict_decoded(INT64_MAX, 0.0);
            ClipAudio::set_decode_cache(0, 3.0);
        }
    }
}

void test_decode_once_admission_and_eviction_policy() {
    auto make_clip = [](const char* name, int64_t frames) {
        std::vector<uint8_t> payload;
        uint32_t crc = 0;
        check(encode_fsb5_vorbis(2, 48000, frames, 0.25f, payload, crc), "policy test: encode Vorbis");
        SoundSpec spec;
        spec.samples = uint64_t(frames);
        spec.payload = payload;
        ExtraChunkSpec vc{11, {}};
        put32(vc.body, crc);
        spec.chunks.push_back(vc);
        const std::vector<uint8_t> fsb = build_fsb5(Codec::Vorbis, {spec}, 1, 32);
        std::string err;
        return ClipAudio::load(name, std::make_shared<MemoryBytes>(fsb), LoadType::CompressedInMemory, &err);
    };

    constexpr int64_t kFrames = 9000;  // 0.1875 s stereo -> 36000 B decoded
    const uint64_t clip_bytes = uint64_t(kFrames) * 2 * sizeof(int16_t);
    ClipAudio::evict_decoded(INT64_MAX, 0.0);
    const uint64_t base_used = ClipAudio::decode_cache_figures().used_bytes;

    // 1. Repeat-window gate and post-eviction re-admission gate.
    {
        ClipAudio::set_decode_cache(4 * 1024 * 1024, 3.0);
        auto c = make_clip("policy-window", kFrames);
        check(c != nullptr, "policy window: clip loads");
        if (c) {
            c->count_play();
            c->note_play();
            // Aged beyond kDecodeRepeatWindowSeconds: must not ask to decode on a cold repeat.
            c->age_play_for_tests(ClipAudio::kDecodeRepeatWindowSeconds + 5.0);
            check(!c->wants_decode(), "policy window: stale prior play (> repeat window) is not admitted");
            // A fresh play refreshes last_play_ so the next repeat within the window is admitted.
            c->count_play();
            c->note_play();
            check(c->wants_decode() && c->claim_decode() && c->decode_once() && c->decoded(),
                  "policy window: repeat within window is admitted and decoded");

            // After eviction, plays_since_evict_ resets to 0: first play back does not immediately re-decode.
            check(ClipAudio::evict_decoded(INT64_MAX, 0.0) == 1 && !c->decoded(), "policy window: evicted");
            check(!c->wants_decode(), "policy window: 1st play after eviction does not immediately re-admit");
            c->count_play();
            c->note_play();
            check(c->wants_decode(), "policy window: 2nd play after eviction within window re-admits");
        }
        ClipAudio::evict_decoded(INT64_MAX, 0.0);
    }

    // 2. Heat-ordered eviction: a hotter clip played slightly earlier survives over a colder more-recent clip.
    {
        ClipAudio::set_decode_cache(4 * 1024 * 1024, 3.0);
        auto hot = make_clip("policy-hot", kFrames);
        auto cold = make_clip("policy-cold", kFrames);
        check(hot && cold && hot->decode_once() && cold->decode_once(), "policy heat order: both decode");
        if (hot && cold) {
            for (int i = 0; i < 8; i++) {
                hot->count_play();
                hot->note_play();
            }
            hot->age_play_for_tests(2.5);   // older than cold, but much hotter (~6.9 vs ~0.97)
            cold->count_play();
            cold->note_play();
            cold->age_play_for_tests(0.5);  // more recent than hot, but cold
            const uint64_t ev = ClipAudio::evict_decoded(int64_t(clip_bytes), 0.0);
            check(ev == 1 && hot->decoded() && !cold->decoded(),
                  "policy heat order: evicts colder recent clip while keeping hotter clip cached");
        }
        ClipAudio::evict_decoded(INT64_MAX, 0.0);
    }

    // 3. Admission guard: stream of cold 2-shot clips must not evict hot repeated clips,
    //    and a large newcomer that would need a hot victim must not partially evict a colder neighbor.
    {
        ClipAudio::set_decode_cache(clip_bytes * 2, 3.0);
        auto h1 = make_clip("policy-h1", kFrames);
        auto h2 = make_clip("policy-h2", kFrames);
        check(h1 && h2 && h1->decode_once() && h2->decode_once(), "policy guard: hot clips decode");
        if (h1 && h2) {
            for (int i = 0; i < 8; i++) {
                h1->count_play();
                h1->note_play();
                h2->count_play();
                h2->note_play();
            }
            // Age past kEvictIdleSeconds so LRU would evict them, while decayed heat stays high (~6.7).
            h1->age_play_for_tests(ClipAudio::kEvictIdleSeconds + 1.0);
            h2->age_play_for_tests(ClipAudio::kEvictIdleSeconds + 1.0);

            const uint32_t ev_before = ClipAudio::decode_cache_figures().evicted;
            const uint32_t nor_before = ClipAudio::decode_cache_figures().no_room;
            for (int i = 0; i < 6; i++) {
                auto cold = make_clip(("policy-cold-" + std::to_string(i)).c_str(), kFrames);
                check(cold != nullptr, "policy guard: cold clip loads");
                if (!cold) continue;
                // Two-shot cold clip (heat ~2.0 << ~6.7).
                cold->count_play();
                cold->note_play();
                cold->count_play();
                cold->note_play();
                check(cold->claim_decode() && !cold->decode_once() && !cold->decoded() && !cold->decode_claimed(),
                      "policy guard: cold 2-shot clip is declined without thrashing hot clips");
            }
            const auto figs = ClipAudio::decode_cache_figures();
            check(h1->decoded() && h2->decoded() && figs.evicted == ev_before && figs.no_room >= nor_before + 6,
                  "policy guard: hot clips remain cached with 0 evictions across cold 2-shot stream");

            // Phase transition: once h1 and h2 cool down (aged 40 s -> heat < 0.7), a new active clip (heat ~3)
            // smoothly evicts one stale clip and enters the cache.
            h1->age_play_for_tests(40.0);
            h2->age_play_for_tests(40.0);
            auto phase2 = make_clip("policy-phase2", kFrames);
            if (phase2) {
                for (int i = 0; i < 3; i++) {
                    phase2->count_play();
                    phase2->note_play();
                }
                check(phase2->claim_decode() && phase2->decode_once() && phase2->decoded(),
                      "policy phase shift: new active clip smoothly replaces cooled-down clip");
                check((h1->decoded() != h2->decoded()) &&
                          ClipAudio::decode_cache_figures().used_bytes == base_used + clip_bytes * 2,
                      "policy phase shift: evicts exactly one stale clip and stays within budget");
            }
        }
        ClipAudio::evict_decoded(INT64_MAX, 0.0);
    }

    // 4. Zero partial eviction: a 2x-sized newcomer (heat ~3) needing both a cold clip (heat ~1) and a hot clip
    //    (heat ~8) must be declined without dropping the cold clip.
    {
        ClipAudio::set_decode_cache(clip_bytes * 2, 3.0);
        auto hot = make_clip("policy-partial-hot", kFrames);
        auto cold = make_clip("policy-partial-cold", kFrames);
        auto big = make_clip("policy-partial-big", kFrames * 2);
        check(hot && cold && big && hot->decode_once() && cold->decode_once(), "policy partial: setup clips decode");
        if (hot && cold && big) {
            for (int i = 0; i < 8; i++) {
                hot->count_play();
                hot->note_play();
            }
            cold->count_play();
            cold->note_play();
            hot->age_play_for_tests(ClipAudio::kEvictIdleSeconds + 1.0);
            cold->age_play_for_tests(ClipAudio::kEvictIdleSeconds + 1.0);
            for (int i = 0; i < 3; i++) {
                big->count_play();
                big->note_play();
            }
            const uint32_t ev_before = ClipAudio::decode_cache_figures().evicted;
            check(big->claim_decode() && !big->decode_once() && !big->decoded(),
                  "policy partial: large newcomer needing a hotter victim is declined");
            check(hot->decoded() && cold->decoded() && ClipAudio::decode_cache_figures().evicted == ev_before,
                  "policy partial: neither hot nor cold clip is partially evicted");
        }
        ClipAudio::evict_decoded(INT64_MAX, 0.0);
    }

    // 5. Voice-pinned clips: an active voice holding a DecodedBytes buffer (e.g. a looping <= 3 s clip)
    //    must be skipped by bounded admission eviction so it neither counts toward reclaimable bytes
    //    nor triggers partial eviction of unpinned neighbors.
    {
        ClipAudio::set_decode_cache(clip_bytes * 2, 3.0);
        auto pinned = make_clip("policy-pinned", kFrames);
        auto cold = make_clip("policy-pinned-cold", kFrames);
        auto big = make_clip("policy-pinned-big", kFrames * 2);
        auto small = make_clip("policy-pinned-small", kFrames);
        check(pinned && cold && big && small && pinned->decode_once() && cold->decode_once(),
              "policy pinned: setup clips decode");
        if (pinned && cold && big && small) {
            pinned->count_play();
            pinned->note_play();
            cold->count_play();
            cold->note_play();
            pinned->age_play_for_tests(ClipAudio::kEvictIdleSeconds + 1.0);
            cold->age_play_for_tests(ClipAudio::kEvictIdleSeconds + 1.0);
            auto voice = pinned->open(0);
            check(voice != nullptr, "policy pinned: active voice opens decoded buffer");
            for (int i = 0; i < 3; i++) {
                big->count_play();
                big->note_play();
                small->count_play();
                small->note_play();
            }
            const uint32_t ev_before = ClipAudio::decode_cache_figures().evicted;
            check(big->claim_decode() && !big->decode_once() && !big->decoded(),
                  "policy pinned: 2x newcomer declined because pinned clip cannot reclaim bytes");
            check(pinned->decoded() && cold->decoded() && ClipAudio::decode_cache_figures().evicted == ev_before,
                  "policy pinned: neither pinned nor cold clip is partially evicted");
            check(small->claim_decode() && small->decode_once() && small->decoded(),
                  "policy pinned: 1x newcomer skips pinned clip and evicts unpinned cold clip");
            check(pinned->decoded() && !cold->decoded(),
                  "policy pinned: pinned clip remains cached while unpinned cold clip is evicted");
            voice.reset();
        }
        ClipAudio::evict_decoded(INT64_MAX, 0.0);
        check(ClipAudio::decode_cache_figures().used_bytes == base_used, "policy tests: all decoded bytes reclaimed");
        ClipAudio::set_decode_cache(0, 3.0);
    }
}

void test_clip_decompress_safety() {
    // 1. Non-finite PCMFloat samples (NaN, -NaN, +Inf, -Inf) quantize safely to PCM16 in both
    //    ClipAudio::load and ClipAudio::from_sound under LoadType::DecompressOnLoad.
    {
        const float nan_v = std::numeric_limits<float>::quiet_NaN();
        const float inf_v = std::numeric_limits<float>::infinity();
        const float floats[] = {nan_v, -nan_v, inf_v, -inf_v, 1.0f, -1.0f, 0.5f, -0.5f, 2.0f, -2.0f};
        const int16_t want[] = {0, 0, 32767, -32768, 32767, -32767, 16384, -16384, 32767, -32767};
        const size_t n_floats = sizeof(floats) / sizeof(floats[0]);
        std::vector<uint8_t> payload(n_floats * sizeof(float));
        std::memcpy(payload.data(), floats, payload.size());

        SoundSpec sp;
        sp.rate_index = 9;  // 48000 Hz
        sp.ch_index = 1;    // stereo
        sp.samples = n_floats / 2;
        sp.payload = payload;
        const std::vector<uint8_t> bank = build_fsb5(Codec::PCMFloat, {sp});

        std::string err_load;
        auto clip_load = ClipAudio::load("pcmfloat_nan_load", std::make_shared<MemoryBytes>(bank),
                                         LoadType::DecompressOnLoad, &err_load);
        check(clip_load && clip_load->memory_data() && clip_load->memory_bytes() == n_floats * sizeof(int16_t),
              "decompress safety (load): PCMFloat bank with NaN/Inf decompresses to PCM16");
        if (clip_load && clip_load->memory_data() && clip_load->memory_bytes() == n_floats * sizeof(int16_t)) {
            int16_t got[sizeof(want) / sizeof(want[0])] = {};
            std::memcpy(got, clip_load->memory_data(), sizeof(got));
            bool match = true;
            for (size_t i = 0; i < n_floats; i++) match &= (got[i] == want[i]);
            check(match, "decompress safety (load): NaN->0, +Inf->32767, -Inf->-32768, finite clamped");
        }

        Fsb5Sound parsed;
        std::string parse_err;
        check(parse_fsb5(bank.data(), bank.size(), bank.size(), parsed, &parse_err),
              "decompress safety (from_sound): parsed PCMFloat bank");
        std::string err_sound;
        auto clip_sound = ClipAudio::from_sound("pcmfloat_nan_sound", parsed, std::make_shared<MemoryBytes>(payload),
                                                LoadType::DecompressOnLoad, &err_sound);
        check(clip_sound && clip_sound->memory_data() && clip_sound->memory_bytes() == n_floats * sizeof(int16_t),
              "decompress safety (from_sound): PCMFloat payload with NaN/Inf decompresses to PCM16");
        if (clip_sound && clip_sound->memory_data() && clip_sound->memory_bytes() == n_floats * sizeof(int16_t)) {
            int16_t got[sizeof(want) / sizeof(want[0])] = {};
            std::memcpy(got, clip_sound->memory_data(), sizeof(got));
            bool match = true;
            for (size_t i = 0; i < n_floats; i++) match &= (got[i] == want[i]);
            check(match, "decompress safety (from_sound): NaN->0, +Inf->32767, -Inf->-32768, finite clamped");
        }
        // Malformed pre-parsed zero-channel PCMFloat sound must be rejected before PcmDecoder divides by zero.
        Fsb5Sound zero_ch = parsed;
        zero_ch.channels = 0;
        std::string zero_err;
        auto zero_clip = ClipAudio::from_sound("pcmfloat_zero_ch", zero_ch, std::make_shared<MemoryBytes>(payload),
                                               LoadType::DecompressOnLoad, &zero_err);
        check(!zero_clip && zero_err.find("channel") != std::string::npos,
              "decompress safety (from_sound): rejects zero-channel PCMFloat before make_decoder()");
        std::string zero_cim_err;
        auto zero_cim = ClipAudio::from_sound("pcmfloat_zero_ch_cim", zero_ch, std::make_shared<MemoryBytes>(payload),
                                              LoadType::CompressedInMemory, &zero_cim_err);
        check(!zero_cim || !zero_cim->open(0),
              "decompress safety (from_sound): zero-channel PCMFloat CompressedInMemory never divides by zero on open()");
    }

    // 2. Decompressed size cap (64 MiB), negative length, and genuine uint64_t overflow rejection in both
    //    ClipAudio::load and ClipAudio::from_sound.
    {
        std::vector<uint8_t> vdata;
        uint32_t crc = 0;
        check(encode_fsb5_vorbis(2, 48000, 1024, 0.5f, vdata, crc),
              "decompress safety (cap): encoded tiny Vorbis payload");
        std::vector<uint8_t> vchunk;
        put32(vchunk, crc);
        put32(vchunk, 0);

        // 17M stereo frames -> 68 MiB PCM16 (> 64 MiB cap).
        SoundSpec sp;
        sp.rate_index = 9;
        sp.ch_index = 1;  // stereo
        sp.samples = 17u * 1024u * 1024u;
        sp.chunks = {{11u, vchunk}};
        sp.payload = vdata;
        const std::vector<uint8_t> over_bank = build_fsb5(Codec::Vorbis, {sp});

        std::string err;
        auto over_load = ClipAudio::load("over_cap_load", std::make_shared<MemoryBytes>(over_bank),
                                         LoadType::DecompressOnLoad, &err);
        check(!over_load && err.find("memory limit") != std::string::npos,
              "decompress safety (load): rejects clip exceeding 64 MiB decompressed cap");

        Fsb5Sound parsed;
        std::string parse_err;
        check(parse_fsb5(over_bank.data(), over_bank.size(), over_bank.size(), parsed, &parse_err),
              "decompress safety (cap): parsed Vorbis bank header");

        err.clear();
        auto over_sound = ClipAudio::from_sound("over_cap_sound", parsed, std::make_shared<MemoryBytes>(vdata),
                                                LoadType::DecompressOnLoad, &err);
        check(!over_sound && err.find("memory limit") != std::string::npos,
              "decompress safety (from_sound): rejects clip exceeding 64 MiB decompressed cap");

        Fsb5Sound neg = parsed;
        neg.samples = -1;
        err.clear();
        auto neg_sound = ClipAudio::from_sound("neg_len_sound", neg, std::make_shared<MemoryBytes>(vdata),
                                               LoadType::DecompressOnLoad, &err);
        check(!neg_sound && err.find("memory limit") != std::string::npos,
              "decompress safety (from_sound): rejects negative sample count");

        // Genuine uint64_t multiplication overflow: 4-channel Vorbis with samples = 2^62 ->
        // uint64_t(samples) * uint64_t(4) wraps around 2^64 to 0 if multiplied before bounds-checking.
        std::vector<uint8_t> vdata4;
        uint32_t crc4 = 0;
        check(encode_fsb5_vorbis(4, 48000, 1024, 0.5f, vdata4, crc4),
              "decompress safety (overflow): encoded 4-channel Vorbis payload");
        Fsb5Sound ovf;
        ovf.codec = Codec::Vorbis;
        ovf.channels = 4;
        ovf.rate = 48000;
        ovf.vorbis_crc = crc4;
        ovf.samples = int64_t(1ull << 62);
        err.clear();
        auto ovf_sound = ClipAudio::from_sound("ovf_len_sound", ovf, std::make_shared<MemoryBytes>(vdata4),
                                               LoadType::DecompressOnLoad, &err);
        check(!ovf_sound && err.find("memory limit") != std::string::npos,
              "decompress safety (from_sound): rejects 4-ch 2^62 sample count that wraps uint64_t to 0");
    }
}

static int64_t g_hyst_heap_free = int64_t(1) << 40;
static int64_t hyst_heap_probe() { return g_hyst_heap_free; }

void test_c_heap_eviction_hysteresis() {
    std::vector<uint8_t> vdata;
    uint32_t crc = 0;
    check(encode_fsb5_vorbis(2, 48000, 4800, 0.5f, vdata, crc), "heap hysteresis: encoded Vorbis payload");
    if (vdata.empty()) return;
    std::vector<uint8_t> vchunk;
    put32(vchunk, crc);
    put32(vchunk, 0);
    SoundSpec spec;
    spec.rate_index = 9;
    spec.ch_index = 1;
    spec.samples = 4800;
    spec.chunks = {{11u, vchunk}};
    spec.payload = vdata;
    const std::vector<uint8_t> bank = build_fsb5(Codec::Vorbis, {spec});
    std::string err;
    auto c1 = ClipAudio::load("hyst1", std::make_shared<MemoryBytes>(bank), LoadType::CompressedInMemory, &err);
    auto c2 = ClipAudio::load("hyst2", std::make_shared<MemoryBytes>(bank), LoadType::CompressedInMemory, &err);
    check(c1 && c2, "heap hysteresis: loaded two Vorbis clips");
    if (!c1 || !c2) return;

    ClipAudio::set_decode_cache(8 * 1024 * 1024, 3.0);
    ClipAudio::set_c_heap_probe(&hyst_heap_probe);

    // 11 MiB headroom (like Vita with 59 MiB kernel free - 48 MiB user_reserve) must admit decode_once()
    // and never evict.
    g_hyst_heap_free = 11 * 1024 * 1024;
    c1->note_play();
    check(c1->decode_once() && c1->decoded(), "heap hysteresis: 11 MiB headroom admits decode_once");
    c1->age_play_for_tests(5.0);
    check(ClipAudio::evict_decoded_for_heap() == 0 && c1->decoded(),
          "heap hysteresis: 11 MiB headroom does not evict decoded clips");

    // In the hysteresis band [kCHeapEvictReserveBytes, kCHeapReserveBytes): new decode_once() is skipped
    // while already-decoded clips stay resident instead of thrashing.
    g_hyst_heap_free = ClipAudio::kCHeapEvictReserveBytes + 256 * 1024;
    c2->note_play();
    check(!c2->decode_once() && !c2->decoded(),
          "heap hysteresis: headroom below kCHeapReserveBytes skips new decode_once");
    check(ClipAudio::evict_decoded_for_heap() == 0 && c1->decoded(),
          "heap hysteresis: headroom >= kCHeapEvictReserveBytes preserves existing decoded clips");

    // Below kCHeapEvictReserveBytes: idle decoded clips are evicted to relieve real C-heap pressure.
    g_hyst_heap_free = ClipAudio::kCHeapEvictReserveBytes - 128 * 1024;
    check(ClipAudio::evict_decoded_for_heap() >= 1 && !c1->decoded(),
          "heap hysteresis: headroom < kCHeapEvictReserveBytes evicts idle decoded clips");

    // Non-blocking emergency OOM eviction drops even freshly-played unpinned clips, returns freed bytes,
    // and returns 0 on a second call (or when bytes are pinned by an open decoder) so on_new_failed never loops.
    g_hyst_heap_free = 11 * 1024 * 1024;
    c1->note_play();
    c2->note_play();
    check(c1->decode_once() && c1->decoded(), "oom evict: c1 decoded");
    check(c2->decode_once() && c2->decoded(), "oom evict: c2 decoded");
    auto pinned_dec = c2->open_mixer_decodable(0);
    check(pinned_dec != nullptr, "oom evict: opened mixer decoder pinning c2");
    const size_t freed1 = ClipAudio::try_evict_decoded_for_oom();
    check(freed1 > 0 && !c1->decoded() && !c2->decoded(),
          "oom evict: drops all decoded clips and reports freed bytes of unpinned clip");
    check(ClipAudio::try_evict_decoded_for_oom() == 0,
          "oom evict: second call returns 0 even while pinned decoder still holds c2 buffer");
    pinned_dec.reset();

    ClipAudio::set_c_heap_probe(nullptr);
}

void test_decode_once_byte_budget_and_multi_instance() {
    auto make_vorbis_clip = [](const char* name, int channels, int64_t frames) -> std::shared_ptr<ClipAudio> {
        std::vector<uint8_t> vdata;
        uint32_t crc = 0;
        if (!encode_fsb5_vorbis(channels, 48000, frames, 0.30f, vdata, crc)) return nullptr;
        SoundSpec spec;
        spec.rate_index = 9;  // 48000 Hz
        spec.ch_index = channels == 1 ? 0 : 1;
        spec.samples = uint64_t(frames);
        spec.payload = std::move(vdata);
        ExtraChunkSpec vc{11, {}};
        put32(vc.body, crc);
        spec.chunks.push_back(vc);
        const std::vector<uint8_t> bank = build_fsb5(Codec::Vorbis, {spec}, 1, 32);
        std::string err;
        return ClipAudio::load(name, std::make_shared<MemoryBytes>(bank), LoadType::CompressedInMemory, &err);
    };

    ClipAudio::evict_decoded(INT64_MAX, 0.0);
    // 1. Byte-budgeted standard cap: max_sec = 0.25 s -> stereo 48 kHz cap = 48,000 B.
    //    Mono 0.40 s (19,200 frames = 38,400 B <= 48,000 B) qualifies even though duration > 0.25 s;
    //    Stereo 0.40 s (19,200 frames = 76,800 B > 48,000 B) is rejected at plays < 4.
    ClipAudio::set_decode_cache(2 * 1024 * 1024, 0.25);
    auto mono_clip = make_vorbis_clip("mono-0.4s", 1, 19200);
    auto stereo_clip = make_vorbis_clip("stereo-0.4s", 2, 19200);
    check(mono_clip && stereo_clip, "byte budget: loaded mono and stereo 0.40 s Vorbis clips");
    if (mono_clip && stereo_clip) {
        check(mono_clip->open_mixer_decodable(0) == nullptr,
              "open_mixer_decodable: returns null for non-decoded Vorbis clip");
        mono_clip->count_play();
        mono_clip->note_play();
        check(mono_clip->wants_decode() && mono_clip->claim_decode() && mono_clip->decode_once() && mono_clip->decoded(),
              "byte budget: mono 0.40 s (38.4 KiB) qualifies under 0.25 s stereo cap (48 KiB)");
        check(mono_clip->open_mixer_decodable(0) != nullptr,
              "open_mixer_decodable: succeeds once Vorbis clip is decoded");

        stereo_clip->count_play();
        stereo_clip->note_play();
        check(!stereo_clip->wants_decode(),
              "byte budget: stereo 0.40 s (76.8 KiB) rejected at plays=1 under 48 KiB standard cap");
        stereo_clip->count_play();
        stereo_clip->count_play();
        check(!stereo_clip->wants_decode(),
              "byte budget: stereo 0.40 s still rejected at plays=3 (< 4)");

        // 2. High-fanout multi-instance cap (plays >= 4): budget = 2 MiB -> budget/16 = 128 KiB.
        //    76.8 KiB <= 128 KiB now qualifies at plays == 4!
        stereo_clip->count_play();
        stereo_clip->note_play();
        check(stereo_clip->plays_since_evict() == 4 && stereo_clip->wants_decode() && stereo_clip->claim_decode() &&
                  stereo_clip->decode_once() && stereo_clip->decoded(),
              "multi-instance cap: stereo clip over standard cap qualifies at plays >= 4 (<= min(budget/16, 1.5 MiB))");

        // 3. Budget/16 bound still enforced even at plays >= 4.
        ClipAudio::evict_decoded(INT64_MAX, 0.0);
        check(mono_clip->open_mixer_decodable(0) == nullptr,
              "open_mixer_decodable: returns null again after eviction");
        ClipAudio::set_decode_cache(200 * 1024, 0.25);  // budget/16 = 12.5 KiB < 76.8 KiB
        for (int i = 0; i < 6; i++) {
            stereo_clip->count_play();
            stereo_clip->note_play();
        }
        check(!stereo_clip->wants_decode(),
              "multi-instance cap: rejects clip exceeding budget/16 even at plays >= 4");

        // 4. Tight 1.5 MiB absolute multi-instance ceiling on 32 MiB Vita budget:
        //    a hot < 1 MiB combat clip promotes, while a giant > 1.5 MiB (9.0 s stereo = 1.65 MiB)
        //    ambient/loop clip is rejected even at plays >= 4.
        ClipAudio::evict_decoded(INT64_MAX, 0.0);
        ClipAudio::set_decode_cache(32 * 1024 * 1024, 5.5);
        auto make_ima_clip = [](const char* name, int channels, int64_t frames) -> std::shared_ptr<ClipAudio> {
            // IMA ADPCM block: 36 bytes per channel = 64 samples (4-byte header + 32 nibble bytes).
            const int64_t blocks = (frames + 63) / 64;
            std::vector<uint8_t> payload(size_t(blocks) * 36u * size_t(channels), 0);
            SoundSpec spec;
            spec.rate_index = 9;  // 48000 Hz
            spec.ch_index = channels == 1 ? 0 : 1;
            spec.samples = uint64_t(blocks * 64);
            spec.payload = std::move(payload);
            const std::vector<uint8_t> bank = build_fsb5(Codec::IMAADPCM, {spec}, 1, 32);
            std::string err;
            return ClipAudio::load(name, std::make_shared<MemoryBytes>(bank), LoadType::CompressedInMemory, &err);
        };
        auto combat_clip = make_ima_clip("combat-2s-stereo", 2, 48000 * 2);  // ~375 KiB (< 1 MiB)
        auto giant_clip = make_ima_clip("ambient-9s-stereo", 2, 48000 * 9);  // ~1.65 MiB (> 1.5 MiB)
        check(combat_clip && giant_clip, "multi-instance 1.5 MiB cap: created <1 MiB combat and >1.5 MiB giant clips");
        if (combat_clip && giant_clip) {
            for (int i = 0; i < 6; i++) {
                combat_clip->count_play();
                combat_clip->note_play();
                giant_clip->count_play();
                giant_clip->note_play();
            }
            check(combat_clip->wants_decode() && combat_clip->claim_decode() && combat_clip->decode_once() &&
                      combat_clip->decoded(),
                  "multi-instance 1.5 MiB cap: hot < 1 MiB combat clip promotes cleanly");
            check(!giant_clip->wants_decode() && !giant_clip->decoded(),
                  "multi-instance 1.5 MiB cap: giant > 1.5 MiB clip rejected even at plays >= 4 on 32 MiB budget");
        }

        // 5. max_sec == 0 still disables decode-once even at plays >= 4.
        ClipAudio::set_decode_cache(8 * 1024 * 1024, 0.0);
        check(!stereo_clip->wants_decode(), "multi-instance cap: max_sec=0 keeps decode-once disabled");
    }

    // 6. Resident PCM16 clip opens via open_mixer_decodable().
    auto pcm_clip = ClipAudio::from_pcm16("resident-pcm", std::vector<int16_t>(256 * 2, 1234), 2, 48000);
    check(pcm_clip && pcm_clip->open_mixer_decodable(10) != nullptr,
          "open_mixer_decodable: succeeds for resident PCM16 clip");

    ClipAudio::evict_decoded(INT64_MAX, 0.0);
    ClipAudio::set_decode_cache(0, 3.0);
}

void test_fsb5_xor_bitrev_decryption() {
    auto bitrev = [](uint8_t b) -> uint8_t {
        uint8_t r = 0;
        for (int i = 0; i < 8; i++) {
            r = uint8_t((r << 1) | (b & 1u));
            b >>= 1;
        }
        return r;
    };
    auto encrypt = [&](const std::vector<uint8_t>& plain, std::string_view key) {
        std::vector<uint8_t> enc(plain.size());
        for (size_t i = 0; i < plain.size(); i++) {
            enc[i] = bitrev(uint8_t(plain[i] ^ uint8_t(key[i % key.size()])));
        }
        return enc;
    };

    // Synthetic test key with prime length (13) so reads cross key boundaries at non-aligned offsets.
    const std::string key = "test-key-13!!";
    const std::string wrong_key = "wrong-key-999";

    // 1. Direct Fsb5DecryptBytes random-access & cross-key-boundary seek check.
    {
        std::vector<uint8_t> plain(257);
        for (size_t i = 0; i < plain.size(); i++) plain[i] = uint8_t((i * 37 + 11) & 0xff);
        std::vector<uint8_t> enc = encrypt(plain, key);
        std::vector<uint8_t> padded(40, 0xaa);
        padded.insert(padded.end(), enc.begin(), enc.end());
        auto base = std::make_shared<MemoryBytes>(padded);
        Fsb5DecryptBytes dec(base, 40, plain.size(), key);
        check(!dec.in_memory() && dec.data() == nullptr && dec.view(0, 4) == nullptr && dec.memory_prefix() == 0,
              "fsb5_decrypt: decorator reports non-in-memory and no raw data/view");
        check(dec.size() == plain.size(), "fsb5_decrypt: size matches encrypted slice");

        // Read full range and multiple random slices crossing 13-byte key boundaries.
        std::vector<uint8_t> got(plain.size());
        check(dec.read(0, got.data(), got.size()) && got == plain, "fsb5_decrypt: full slice decrypts bit-exact");
        for (uint64_t off : {uint64_t(1), uint64_t(12), uint64_t(13), uint64_t(14), uint64_t(31), uint64_t(200)}) {
            const size_t len = size_t(std::min<uint64_t>(37, plain.size() - off));
            std::vector<uint8_t> chunk(len);
            check(dec.read(off, chunk.data(), len) &&
                      std::memcmp(chunk.data(), plain.data() + off, len) == 0,
                  "fsb5_decrypt: random-access seek across key boundary matches plaintext");
        }
        // Sub-slice using key_offset matches bank-relative key phase.
        Fsb5DecryptBytes sub_dec(base, 40 + 19, 50, key, 19);
        std::vector<uint8_t> sub_got(50);
        check(sub_dec.read(7, sub_got.data(), 29) &&
                  std::memcmp(sub_got.data(), plain.data() + 19 + 7, 29) == 0,
              "fsb5_decrypt: key_offset sub-slice decrypts at exact bank-relative key phase");
        // Out-of-bounds read fails cleanly.
        uint8_t tmp[4];
        check(!dec.read(plain.size(), tmp, 1) && !dec.read(plain.size() - 2, tmp, 4),
              "fsb5_decrypt: out-of-bounds reads rejected");
    }

    // Build a 2-subsound FSB5 bank: subsound 0 = PCM16 ramp, subsound 1 = Vorbis 440 Hz sine.
    SoundSpec pcm_spec;
    pcm_spec.rate_index = 9;  // 48000 Hz
    pcm_spec.ch_index = 0;    // mono
    pcm_spec.samples = 512;
    pcm_spec.payload.resize(512 * 2);
    for (int i = 0; i < 512; i++) {
        const int16_t v = int16_t((i - 256) * 64);
        pcm_spec.payload[size_t(2 * i)] = uint8_t(v & 0xff);
        pcm_spec.payload[size_t(2 * i + 1)] = uint8_t((uint16_t(v) >> 8) & 0xff);
    }

    std::vector<uint8_t> vorbis_payload;
    uint32_t vorbis_crc = 0;
    check(encode_fsb5_vorbis(2, 48000, 4800, 0.30f, vorbis_payload, vorbis_crc),
          "fsb5_decrypt: encode Vorbis payload");
    SoundSpec vorb_spec;
    vorb_spec.rate_index = 9;  // 48000 Hz
    vorb_spec.ch_index = 1;    // stereo
    vorb_spec.samples = 4800;
    vorb_spec.payload = vorbis_payload;
    {
        ExtraChunkSpec vc{11, {}};
        put32(vc.body, vorbis_crc);
        vorb_spec.chunks.push_back(vc);
    }

    const std::vector<uint8_t> plain_pcm_fsb = build_fsb5(Codec::PCM16, {pcm_spec}, 1, 16);
    const std::vector<uint8_t> enc_pcm_fsb = encrypt(plain_pcm_fsb, key);
    const std::vector<uint8_t> plain_vorb_fsb = build_fsb5(Codec::Vorbis, {vorb_spec}, 1, 16);
    const std::vector<uint8_t> enc_vorb_fsb = encrypt(plain_vorb_fsb, key);

    // 2. Encrypted raw FSB5: rejected without key & with wrong key, accepted with right key.
    set_fsb5_decrypt_key({});
    {
        MemoryBytes raw_enc(enc_pcm_fsb);
        Fsb5Bank parsed;
        Fsb5Location loc;
        std::string err;
        check(!locate_fsb5(raw_enc, loc, &err), "fsb5_decrypt: encrypted raw FSB5 rejected with no key");
        set_fsb5_decrypt_key(wrong_key);
        check(!locate_fsb5(raw_enc, loc, &err), "fsb5_decrypt: encrypted raw FSB5 rejected with wrong key");
        set_fsb5_decrypt_key(key);
        check(parse_fsb5_bank(raw_enc, parsed, &err, &loc) && loc.offset == 0 && loc.encrypted &&
                  parsed.sounds.size() == 1 && parsed.sounds[0].samples == 512,
              "fsb5_decrypt: encrypted raw FSB5 located and parsed with right key");

        // Decode PCM16 subsound via Fsb5DecryptBytes (both CompressedInMemory and Streaming) and seek across key boundary.
        if (parsed.sounds.size() == 1) {
            const Fsb5Sound& s = parsed.sounds[0];
            auto enc_base = std::make_shared<MemoryBytes>(enc_pcm_fsb);
            auto sub_slice = std::make_shared<Fsb5DecryptBytes>(enc_base, loc.offset + s.data_offset, s.data_size, key,
                                                                s.data_offset);
            auto mem_clip = ClipAudio::from_sound("enc-pcm-mem", s, sub_slice, LoadType::CompressedInMemory, &err);
            auto str_clip = ClipAudio::from_sound("enc-pcm-str", s, sub_slice, LoadType::Streaming, &err);
            check(mem_clip && mem_clip->ready() && str_clip && str_clip->ready(),
                  "fsb5_decrypt: encrypted PCM16 loads for both CompressedInMemory and Streaming");
            if (mem_clip && str_clip) {
                auto dm = mem_clip->open(137);
                auto ds = str_clip->open(137);
                float pm[64]{}, ps[64]{};
                check(dm && ds && dm->read(pm, 64) == 64 && ds->read(ps, 64) == 64,
                      "fsb5_decrypt: seeked reads succeed across key boundary");
                float max_err = 0.0f;
                for (int i = 0; i < 64; i++) {
                    const float expected = float((137 + i - 256) * 64) / 32768.0f;
                    max_err = std::max(max_err, std::fabs(pm[i] - expected));
                    max_err = std::max(max_err, std::fabs(ps[i] - expected));
                }
                check(max_err < 1e-4f, "fsb5_decrypt: seeked PCM16 samples match exact plaintext ramp");
            }
        }
    }

    // 3. Encrypted RIFF FEV/SND (both 32-byte aligned and unaligned SND+8) + Vorbis streaming decode.
    for (bool align32 : {true, false}) {
        const std::vector<uint8_t> riff_enc = wrap_riff_fev(enc_vorb_fsb, align32 ? 101 : 100, align32);
        auto tracked = std::make_shared<TrackingBytes>(riff_enc);
        Fsb5Bank parsed;
        Fsb5Location loc;
        std::string err;

        set_fsb5_decrypt_key(wrong_key);
        check(!parse_fsb5_bank(*tracked, parsed, &err, &loc),
              align32 ? "fsb5_decrypt: encrypted RIFF (aligned) rejected with wrong key"
                      : "fsb5_decrypt: encrypted RIFF (unaligned) rejected with wrong key");

        tracked->reset_stats();
        set_fsb5_decrypt_key(key);
        check(parse_fsb5_bank(*tracked, parsed, &err, &loc) && loc.encrypted && loc.size == enc_vorb_fsb.size() &&
                  parsed.sounds.size() == 1 && parsed.sounds[0].codec == Codec::Vorbis,
              align32 ? "fsb5_decrypt: encrypted RIFF (aligned) parsed cleanly"
                      : "fsb5_decrypt: encrypted RIFF (unaligned) parsed cleanly");
        if (align32) check((loc.offset % 32u) == 0, "fsb5_decrypt: aligned RIFF encrypted FSB5 is 32-byte aligned");
        check(tracked->total_bytes_read < 4096, "fsb5_decrypt: bounded header read on encrypted RIFF");

        if (parsed.sounds.size() == 1) {
            const Fsb5Sound& s = parsed.sounds[0];
            auto sub_slice = std::make_shared<Fsb5DecryptBytes>(tracked, loc.offset + s.data_offset, s.data_size, key,
                                                                s.data_offset);
            auto clip = ClipAudio::from_sound("enc-vorb", s, sub_slice, LoadType::Streaming, &err);
            check(clip && clip->ready(), "fsb5_decrypt: encrypted RIFF Vorbis streaming clip ready");
            if (clip) {
                auto dec = clip->open(0);
                std::vector<float> buf(1024 * 2);
                int64_t total = 0;
                double energy = 0.0;
                for (int64_t n; dec && (n = dec->read(buf.data(), 1024)) > 0;) {
                    for (int64_t i = 0; i < n * 2; i++) energy += double(buf[size_t(i)]) * double(buf[size_t(i)]);
                    total += n;
                }
                check(total == 4800 && energy > 10.0 && dec && dec->packet_errors() == 0,
                      "fsb5_decrypt: encrypted RIFF Vorbis decodes full 4800 frames with non-silent sine energy");
            }
        }
    }

    // 4. Plaintext raw FSB5 and plaintext RIFF FEV/SND still work cleanly (encrypted == false) while a key is set!
    {
        set_fsb5_decrypt_key(key);
        MemoryBytes plain_raw(plain_pcm_fsb);
        Fsb5Bank parsed;
        Fsb5Location loc;
        std::string err;
        check(parse_fsb5_bank(plain_raw, parsed, &err, &loc) && !loc.encrypted && parsed.sounds.size() == 1,
              "fsb5_decrypt: plaintext raw FSB5 still parses as unencrypted when key is set");

        const std::vector<uint8_t> plain_riff = wrap_riff_fev(plain_pcm_fsb, 101, true);
        MemoryBytes plain_riff_bytes(plain_riff);
        check(parse_fsb5_bank(plain_riff_bytes, parsed, &err, &loc) && !loc.encrypted && parsed.sounds.size() == 1,
              "fsb5_decrypt: plaintext RIFF FEV/SND still parses as unencrypted when key is set");
    }

    // 5. Clearing key restores rejection of encrypted banks.
    set_fsb5_decrypt_key({});
    {
        MemoryBytes raw_enc(enc_pcm_fsb);
        Fsb5Location loc;
        std::string err;
        check(!locate_fsb5(raw_enc, loc, &err), "fsb5_decrypt: cleared key rejects encrypted bank again");
    }

    // 6. Edge cases: short keys (1-byte & 3-byte), empty-key passthrough, multi-subsound non-key-aligned offset,
    //    and error messages must never leak the configured decryption key.
    {
        for (const std::string& short_key : {std::string("K"), std::string("a!9")}) {
            const std::vector<uint8_t> enc_short = encrypt(plain_pcm_fsb, short_key);
            MemoryBytes mb(enc_short);
            Fsb5Bank parsed;
            Fsb5Location loc;
            std::string err;
            set_fsb5_decrypt_key(short_key);
            check(parse_fsb5_bank(mb, parsed, &err, &loc) && loc.encrypted && parsed.sounds.size() == 1 &&
                      parsed.sounds[0].samples == 512,
                  "fsb5_decrypt: short key (1-byte / 3-byte) locates and parses encrypted FSB5");
        }

        // Empty key in Fsb5DecryptBytes acts as a clean identity passthrough (no div-by-zero).
        std::vector<uint8_t> plain_bytes = {1, 2, 3, 4, 5, 6, 7, 8};
        auto plain_mb = std::make_shared<MemoryBytes>(plain_bytes);
        Fsb5DecryptBytes empty_dec(plain_mb, 0, plain_bytes.size(), "", 0);
        std::vector<uint8_t> passthrough(plain_bytes.size());
        check(empty_dec.read(0, passthrough.data(), passthrough.size()) && passthrough == plain_bytes,
              "fsb5_decrypt: empty key acts as safe passthrough");

        // Multi-subsound encrypted bank: subsound 1 starts at a non-key-aligned offset (key.size() == 13).
        SoundSpec s_first = pcm_spec;
        SoundSpec s_second;
        s_second.rate_index = 9;
        s_second.ch_index = 0;
        s_second.samples = 256;
        s_second.payload.resize(256 * 2);
        for (int i = 0; i < 256; i++) {
            const int16_t v = int16_t(12000 - i * 40);
            s_second.payload[size_t(2 * i)] = uint8_t(v & 0xff);
            s_second.payload[size_t(2 * i + 1)] = uint8_t((uint16_t(v) >> 8) & 0xff);
        }
        const std::vector<uint8_t> plain_two = build_fsb5(Codec::PCM16, {s_first, s_second}, 1, 16);
        const std::vector<uint8_t> enc_two = encrypt(plain_two, key);
        auto enc_two_mb = std::make_shared<MemoryBytes>(enc_two);
        Fsb5Bank parsed_two;
        Fsb5Location loc_two;
        std::string err;
        set_fsb5_decrypt_key(key);
        check(parse_fsb5_bank(*enc_two_mb, parsed_two, &err, &loc_two) && loc_two.encrypted &&
                  parsed_two.sounds.size() == 2 && (parsed_two.sounds[1].data_offset % key.size()) != 0,
              "fsb5_decrypt: multi-subsound encrypted bank parses with non-key-aligned subsound 1 offset");
        if (parsed_two.sounds.size() == 2) {
            const Fsb5Sound& sub1 = parsed_two.sounds[1];
            auto sub1_slice = std::make_shared<Fsb5DecryptBytes>(enc_two_mb, loc_two.offset + sub1.data_offset,
                                                                 sub1.data_size, key, sub1.data_offset);
            auto clip1 = ClipAudio::from_sound("enc-sub1", sub1, sub1_slice, LoadType::CompressedInMemory, &err);
            auto dec1 = clip1 ? clip1->open(17) : nullptr;
            float out1[32]{};
            check(dec1 && dec1->read(out1, 32) == 32, "fsb5_decrypt: subsound 1 decodes cleanly after seek");
            float max_err = 0.0f;
            for (int i = 0; i < 32; i++) {
                const float want = float(12000 - (17 + i) * 40) / 32768.0f;
                max_err = std::max(max_err, std::fabs(out1[i] - want));
            }
            check(max_err < 1e-4f, "fsb5_decrypt: subsound 1 samples match exact plaintext at non-key-aligned offset");
        }

        // Wrong-key error message must never leak the secret key.
        const std::string secret_marker = "SUPER_SECRET_KEY_MARKER_99";
        set_fsb5_decrypt_key(secret_marker);
        MemoryBytes raw_enc(enc_pcm_fsb);
        Fsb5Location loc_fail;
        std::string fail_err;
        check(!locate_fsb5(raw_enc, loc_fail, &fail_err) && fail_err.find(secret_marker) == std::string::npos,
              "fsb5_decrypt: locate_fsb5 error message never leaks key material");
        set_fsb5_decrypt_key({});
    }
}

RADICAL_TEST_MAIN() {
    test_fsb5_multi_subsound();
    test_ima_adpcm();
    test_riff_bounded_io_and_vorbis_clamp();
    test_bank_path_sandboxing();
    test_mixer_pitch_and_scheduled_end();
    test_prime_heap_reserve();
    test_deferred_in_memory_sound();
    test_preload_priority_and_play_promotion();
    test_decode_once();
    test_decode_once_edge_cases_and_oom();
    test_decode_once_admission_and_eviction_policy();
    test_clip_decompress_safety();
    test_c_heap_eviction_hysteresis();
    test_decode_once_byte_budget_and_multi_instance();
    test_fsb5_xor_bitrev_decryption();
    if (g_failures) {
        std::printf("fsb5_audio_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("fsb5_audio_test: all checks passed\n");
    return 0;
}
