// radical-audio: checks for the audio engine (runtime/audio). Writes nothing outside the
// paths it is given; point those at work/.
//
//   radical-audio census <data dir> [--schemas <dir>]
//       every AudioClip in resources.assets: codec, load type, channels, rate, Vorbis setup CRCs
//   radical-audio list <data dir> [--schemas <dir>]
//       one line per clip: path id, name, codec, load type, channels, rate, samples, m_Length
//   radical-audio decode <data dir> --clip <name> --out <file.f32> [--from <frame>] [--load-type <n>]
//       decodes a clip (as the engine loads it) to raw interleaved float32
//   radical-audio ogg <data dir> --clip <name> --out <file.ogg>
//       rewraps a Vorbis clip as Ogg Vorbis with the rebuilt headers, for an independent decoder
//   radical-audio seektest <data dir> --clip <name>
//       decodes from every Vorbis seek point and from other frames, compared with a full decode
//   radical-audio streamtest <data dir> --clip <name>
//       plays a clip through the real-time mixer and its streamer thread; the mix must equal the decode
//   radical-audio mixtest
//       mixer behaviour on synthetic clips (scheduling, isPlaying, loops, one-shots, limits)
#include <vorbis/codec.h>

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <climits>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <new>
#include <string>
#include <vector>
#include <chrono>
#include <thread>

#include "audio/clip.h"
#include "audio/decoder.h"
#include "audio/fsb5.h"
#include "audio/mixer.h"
#include "audio/output.h"
#include "audio/vorbis_setup.h"
#include "audio/worker_log.h"
#include <vorbis/vorbisenc.h>
#include "core/foreground_io.h"
#include "core/log.h"
#include "serialize/asset_db.h"
#include "serialize/classes.h"
#include "serialize/io.h"

using namespace radical;
using namespace radical::audio;
namespace ser = radical::serialize;
namespace u = radical::serialize::unity;

namespace {
thread_local bool g_track_heap = false;
thread_local uint64_t g_heap_allocs = 0;
thread_local uint64_t g_heap_frees = 0;

struct TrackHeap {
    uint64_t allocs0, frees0;
    TrackHeap() : allocs0(g_heap_allocs), frees0(g_heap_frees) { g_track_heap = true; }
    ~TrackHeap() { g_track_heap = false; }
    uint64_t allocs() const { return g_heap_allocs - allocs0; }
    uint64_t frees() const { return g_heap_frees - frees0; }
};
}  // namespace

__attribute__((noinline)) void* operator new(size_t n) {
    if (g_track_heap) g_heap_allocs++;
    void* p = std::malloc(n ? n : 1);
    if (!p) throw std::bad_alloc();
    return p;
}
__attribute__((noinline)) void* operator new[](size_t n) {
    if (g_track_heap) g_heap_allocs++;
    void* p = std::malloc(n ? n : 1);
    if (!p) throw std::bad_alloc();
    return p;
}
__attribute__((noinline)) void operator delete(void* p) noexcept {
    if (p && g_track_heap) g_heap_frees++;
    std::free(p);
}
__attribute__((noinline)) void operator delete(void* p, size_t) noexcept {
    if (p && g_track_heap) g_heap_frees++;
    std::free(p);
}
__attribute__((noinline)) void operator delete[](void* p) noexcept {
    if (p && g_track_heap) g_heap_frees++;
    std::free(p);
}
__attribute__((noinline)) void operator delete[](void* p, size_t) noexcept {
    if (p && g_track_heap) g_heap_frees++;
    std::free(p);
}

namespace {

struct Args {
    std::string cmd, data_dir, schemas = "work/typetrees", clip, out;
    int64_t from = 0;
    int load_type = -1;
};

struct ClipInfo {
    int64_t path_id;
    u::AudioClip clip;
};

struct Data {
    ser::StdFileSystem fs;
    std::unique_ptr<ser::AssetDatabase> db;
    std::vector<ClipInfo> clips;
    std::map<std::string, std::shared_ptr<SharedFile>> files;

    bool open(const Args& a) {
        db = std::make_unique<ser::AssetDatabase>(fs, a.data_dir, a.schemas);
        ser::SerializedFile* f = db->file("resources.assets");
        if (!f) {
            std::fprintf(stderr, "cannot open resources.assets in %s\n", a.data_dir.c_str());
            return false;
        }
        for (const ser::ObjectInfo& o : f->objects()) {
            if (o.class_id != u::AudioClip::kClassId) continue;
            ClipInfo ci{o.path_id, {}};
            if (db->load_into(ser::ObjectHandle{f, &o}, u::AudioClip::kFields, &ci.clip)) clips.push_back(ci);
        }
        return true;
    }

    std::shared_ptr<Bytes> bank(const u::AudioClip& c) {
        std::string path = db->data_dir() + "/" + ser::AssetDatabase::external_name(c.resource.path);
        auto& f = files[path];
        if (!f) {
            auto file = fs.open(path);
            if (!file) return nullptr;
            f = std::make_shared<SharedFile>(std::move(file));
        }
        return std::make_shared<FileBytes>(f, c.resource.offset, c.resource.size);
    }

    const ClipInfo* find(const std::string& name) const {
        for (const ClipInfo& c : clips)
            if (c.clip.name == name || std::to_string(c.path_id) == name) return &c;
        return nullptr;
    }

    bool header(const u::AudioClip& c, Fsb5Sound& s) {
        auto b = bank(c);
        if (!b) return false;
        std::vector<uint8_t> head(std::min<uint64_t>(b->size(), 8192));
        if (!b->read(0, head.data(), head.size())) return false;
        std::string err;
        return parse_fsb5(head.data(), head.size(), b->size(), s, &err);
    }
};

const char* load_type_name(int t) { return t == 0 ? "DecompressOnLoad" : t == 1 ? "CompressedInMemory" : "Streaming"; }

int census(Data& d) {
    std::map<std::string, int> codecs, loads, formats, crcs;
    int bad = 0;
    for (const ClipInfo& c : d.clips) {
        Fsb5Sound s;
        if (!d.header(c.clip, s)) {
            bad++;
            continue;
        }
        codecs[codec_name(s.codec)]++;
        loads[load_type_name(c.clip.load_type)]++;
        formats[std::to_string(s.channels) + " ch " + std::to_string(s.rate) + " Hz"]++;
        if (s.codec == Codec::Vorbis) {
            char k[64];
            std::snprintf(k, sizeof k, "%08x (%d ch, %d Hz)", s.vorbis_crc, s.channels, s.rate);
            crcs[k]++;
        }
    }
    std::printf("AudioClips: %zu (%d without a readable FSB5 bank)\n", d.clips.size(), bad);
    auto dump = [](const char* what, const std::map<std::string, int>& m) {
        std::printf("%s:\n", what);
        for (auto& [k, v] : m) std::printf("  %-28s %d\n", k.c_str(), v);
    };
    dump("codec", codecs);
    dump("load type", loads);
    dump("format", formats);
    dump("Vorbis setup CRC", crcs);
    return bad ? 1 : 0;
}

int list(Data& d) {
    for (const ClipInfo& c : d.clips) {
        Fsb5Sound s;
        bool ok = d.header(c.clip, s);
        std::printf("%lld\t%s\t%s\t%s\t%d\t%d\t%lld\t%.9g\t%08x\n", (long long)c.path_id, c.clip.name.c_str(),
                    ok ? codec_name(s.codec) : "?", load_type_name(c.clip.load_type), ok ? s.channels : 0,
                    ok ? s.rate : 0, ok ? (long long)s.samples : -1LL, double(c.clip.length), s.vorbis_crc);
    }
    return 0;
}

std::shared_ptr<ClipAudio> load_clip(Data& d, const Args& a, const ClipInfo** info = nullptr) {
    const ClipInfo* c = d.find(a.clip);
    if (!c) {
        std::fprintf(stderr, "no AudioClip '%s'\n", a.clip.c_str());
        return nullptr;
    }
    if (info) *info = c;
    std::string err;
    auto bank = d.bank(c->clip);
    LoadType lt = LoadType(a.load_type >= 0 ? a.load_type : c->clip.load_type);
    auto clip = bank ? ClipAudio::load(c->clip.name, bank, lt, &err) : nullptr;
    if (!clip) std::fprintf(stderr, "cannot load '%s': %s\n", a.clip.c_str(), err.c_str());
    return clip;
}

int decode(Data& d, const Args& a) {
    auto clip = load_clip(d, a);
    if (!clip) return 1;
    auto dec = clip->open(a.from);
    if (!dec) return 1;
    std::FILE* f = std::fopen(a.out.c_str(), "wb");
    if (!f) return 1;
    std::vector<float> buf(4096 * size_t(clip->channels()));
    int64_t total = 0;
    for (int64_t n; (n = dec->read(buf.data(), 4096)) > 0; total += n)
        std::fwrite(buf.data(), sizeof(float) * size_t(clip->channels()), size_t(n), f);
    std::fclose(f);
    std::printf("%s: %s %s, %d ch, %d Hz, %lld frames decoded from %lld (length %lld)%s\n", clip->name().c_str(),
                codec_name(clip->codec()), load_type_name(int(clip->load_type())), clip->channels(), clip->rate(),
                (long long)total, (long long)a.from, (long long)clip->length(), dec->failed() ? " DECODE ERROR" : "");
    return dec->failed() ? 1 : 0;
}

int ogg(Data& d, const Args& a) {
    const ClipInfo* c = d.find(a.clip);
    if (!c) return 1;
    Fsb5Sound s;
    if (!d.header(c->clip, s) || s.codec != Codec::Vorbis) {
        std::fprintf(stderr, "'%s' is not Vorbis\n", a.clip.c_str());
        return 1;
    }
    auto h = vorbis_headers(s.channels, s.rate, s.vorbis_crc);
    if (!h) return 1;
    auto bank = d.bank(c->clip);
    std::vector<uint8_t> data(size_t(s.data_size));
    if (!bank->read(s.data_offset, data.data(), data.size())) return 1;

    vorbis_info vi;
    vorbis_comment vc;
    vorbis_info_init(&vi);
    vorbis_comment_init(&vc);
    ogg_stream_state os;
    ogg_stream_init(&os, 1);
    std::FILE* f = std::fopen(a.out.c_str(), "wb");
    if (!f) return 1;
    auto flush = [&](bool force) {
        ogg_page og;
        while (force ? ogg_stream_flush(&os, &og) : ogg_stream_pageout(&os, &og)) {
            std::fwrite(og.header, 1, size_t(og.header_len), f);
            std::fwrite(og.body, 1, size_t(og.body_len), f);
        }
    };
    const std::vector<uint8_t>* hp[3] = {&h->ident, &h->comment, &h->setup};
    for (int i = 0; i < 3; i++) {
        ogg_packet p{};
        p.packet = const_cast<unsigned char*>(hp[i]->data());
        p.bytes = long(hp[i]->size());
        p.b_o_s = i == 0;
        p.packetno = i;
        vorbis_synthesis_headerin(&vi, &vc, &p);
        ogg_stream_packetin(&os, &p);
    }
    flush(true);
    // Audio packets with granule positions: packet i>0 ends bs(i-1)/4 + bs(i)/4 samples later.
    std::vector<std::pair<size_t, size_t>> packets;
    for (size_t off = 0; off + 2 <= data.size();) {
        size_t n = size_t(data[off]) | size_t(data[off + 1]) << 8;
        if (n == 0 || off + 2 + n > data.size()) break;
        packets.push_back({off + 2, n});
        off += 2 + n;
    }
    int64_t granule = 0;
    long prev = -1;
    for (size_t i = 0; i < packets.size(); i++) {
        ogg_packet p{};
        p.packet = data.data() + packets[i].first;
        p.bytes = long(packets[i].second);
        p.packetno = int64_t(i) + 3;
        long bs = vorbis_packet_blocksize(&vi, &p);
        if (prev >= 0) granule += prev / 4 + bs / 4;
        prev = bs;
        p.granulepos = std::min<int64_t>(granule, s.samples);
        p.e_o_s = i + 1 == packets.size();
        ogg_stream_packetin(&os, &p);
        flush(false);
    }
    flush(true);
    std::fclose(f);
    std::printf("%s: %zu packets, granule %lld, header samples %lld, setup at quality %.2f\n", c->clip.name.c_str(),
                packets.size(), (long long)granule, (long long)s.samples, double(h->quality));
    ogg_stream_clear(&os);
    vorbis_comment_clear(&vc);
    vorbis_info_clear(&vi);
    return 0;
}

std::vector<float> decode_all(const ClipAudio& clip, int64_t from) {
    auto d = clip.open(from);
    std::vector<float> out;
    if (!d) return out;
    std::vector<float> buf(4096 * size_t(clip.channels()));
    for (int64_t n; (n = d->read(buf.data(), 4096)) > 0;)
        out.insert(out.end(), buf.begin(), buf.begin() + n * clip.channels());
    return out;
}

int seektest(Data& d, const Args& a) {
    auto clip = load_clip(d, a);
    if (!clip) return 1;
    Fsb5Sound s;
    d.header(d.find(a.clip)->clip, s);
    const std::vector<float> full = decode_all(*clip, 0);
    const int ch = clip->channels();
    std::vector<int64_t> points;
    for (const auto& e : s.vorbis_seek) points.push_back(e.sample), points.push_back(e.sample + 777);
    for (int i = 1; i < 8; i++) points.push_back(clip->length() * i / 8 + 13);
    int bad = 0;
    double worst = 0;
    for (int64_t p : points) {
        if (p >= clip->length()) continue;
        auto dec = clip->open(p);
        std::vector<float> buf(2048 * size_t(ch));
        int64_t n = dec->read(buf.data(), 2048);
        double diff = 0;
        for (int64_t i = 0; i < n * ch; i++) diff = std::max(diff, double(std::fabs(buf[i] - full[size_t(p * ch + i)])));
        worst = std::max(worst, diff);
        if (diff > 0) bad++;
    }
    std::printf("%s: %zu seek points tested, %d differ from the full decode, worst |diff| %.3g\n", a.clip.c_str(),
                points.size(), bad, worst);
    return bad ? 1 : 0;
}

// A clip streamed from the file through the streamer thread, the mixer running in real time
// (about four times faster than a device would pull): the mix must equal the decode.
int streamtest(Data& d, const Args& a) {
    auto clip = load_clip(d, a);
    if (!clip) return 1;
    const std::vector<float> full = decode_all(*clip, 0);
    MixerConfig cfg;
    cfg.rate = clip->rate();
    cfg.frame_driven = false;
    Mixer m(cfg);
    Source s;
    s.clip = clip;
    m.play(s);
    const int64_t frames = clip->length();
    std::vector<float> out(size_t(frames + 4096) * 2);
    for (int64_t at = 0; at < frames; at += 1024) {
        m.render(&out[size_t(at) * 2], 1024);
        std::this_thread::sleep_for(std::chrono::microseconds(5000));
    }
    double worst = 0;
    for (int64_t i = 0; i < frames * 2; i++) worst = std::max(worst, double(std::fabs(out[size_t(i)] - full[size_t(i)])));
    const auto& st = m.stats();
    std::printf("%s: streamed %lld frames from %s in real time: %llu underruns, max |mix - decode| %.3g, isPlaying after %d\n",
                clip->name().c_str(), (long long)frames, clip->in_memory() ? "memory" : "the file",
                (unsigned long long)st.underruns.load(), worst, int(m.is_playing(s)));
    return worst == 0 && st.underruns.load() == 0 ? 0 : 1;
}

// --- Mixer tests ----------------------------------------------------------------------------------

constexpr double kPi = 3.14159265358979323846;
int g_failures = 0;
void check(bool ok, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
void check(bool ok, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::printf("%s ", ok ? "  ok  " : "  FAIL");
    std::vprintf(fmt, ap);
    std::printf("\n");
    va_end(ap);
    if (!ok) g_failures++;
}

// A stereo clip: left a ramp of distinct values, right its negative, so any sample slip shows.
std::shared_ptr<ClipAudio> ramp_clip(const char* name, int frames, int rate, int base) {
    std::vector<int16_t> pcm(size_t(frames) * 2);
    for (int i = 0; i < frames; i++) {
        pcm[2 * i] = int16_t((base + i) % 30000 + 1);
        pcm[2 * i + 1] = int16_t(-pcm[2 * i]);
    }
    return ClipAudio::from_pcm16(name, std::move(pcm), 2, rate);
}

// Sine pieces: one continuous sine over intro and loop, cut at `cut`.
std::shared_ptr<ClipAudio> sine_clip(const char* name, int64_t from, int64_t frames, int rate, double hz) {
    std::vector<int16_t> pcm(size_t(frames) * 2);
    for (int64_t i = 0; i < frames; i++) {
        double v = std::sin(2 * kPi * hz * double(from + i) / rate) * 16000.0;
        pcm[size_t(2 * i)] = pcm[size_t(2 * i + 1)] = int16_t(std::lrint(v));
    }
    return ClipAudio::from_pcm16(name, std::move(pcm), 2, rate);
}

struct Rig {
    Mixer mixer;
    std::vector<float> out;  // everything rendered
    explicit Rig(int rate, int real = 32, int virt = 512) : mixer(cfg(rate, real, virt)) {}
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
        size_t at = out.size();
        out.resize(at + size_t(frames) * 2);
        mixer.render(&out[at], int(frames));
        mixer.collect();
    }
    float l(int64_t i) const { return out[size_t(2 * i)]; }
    float r(int64_t i) const { return out[size_t(2 * i + 1)]; }
};

float s16(int v) { return float(v) / 32768.0f; }

// --- Hardening tests (review fixes) --------------------------------------------------------------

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

std::vector<uint8_t> make_bank(const BankSpec& b, std::vector<int16_t>* pcm_out = nullptr) {
    auto put32 = [](std::vector<uint8_t>& v, uint32_t x) {
        for (int i = 0; i < 4; i++) v.push_back(uint8_t(x >> (8 * i)));
    };
    const int file_ch = b.channel_chunk >= 0 ? b.channel_chunk : b.channels;
    const size_t nsamples = size_t(b.samples) * size_t(std::max(1, file_ch));
    std::vector<int16_t> pcm(nsamples);
    for (size_t i = 0; i < pcm.size(); i++) pcm[i] = int16_t(int(i % 20000) + 1);
    std::vector<uint8_t> sh;
    const int chmode = b.channels == 1 ? 0 : b.channels == 2 ? 1 : b.channels == 6 ? 2 : 3;
    const bool chunk = b.channel_chunk >= 0 || b.dangling_chunk;
    const uint64_t packed = uint64_t(chunk ? 1 : 0) | uint64_t(b.rate_index) << 1 | uint64_t(chmode) << 5 |
                            uint64_t(b.offset / 32) << 7 | uint64_t(b.samples) << 34;
    put32(sh, uint32_t(packed));
    put32(sh, uint32_t(packed >> 32));
    if (b.channel_chunk >= 0) {
        put32(sh, 0u | 1u << 1 | 1u << 25);  // last chunk, size 1, type 1 (channels)
        sh.push_back(uint8_t(b.channel_chunk));
        while (sh.size() % 4) sh.push_back(0);
    }
    const size_t bps = b.codec == Codec::PCM8 ? 1 : 2;
    std::vector<uint8_t> data(b.offset + nsamples * bps + b.tail_padding, 0);
    if (b.codec == Codec::PCM8) {
        for (size_t i = 0; i < nsamples; i++) data[b.offset + i] = uint8_t(int8_t((i % 100) + 1));
    } else {
        std::memcpy(data.data() + b.offset, pcm.data(), pcm.size() * 2);
    }
    std::vector<uint8_t> bank = {'F', 'S', 'B', '5'};
    put32(bank, b.version0 ? 0 : 1);
    put32(bank, 1);
    put32(bank, uint32_t(b.sample_headers >= 0 ? b.sample_headers : int64_t(sh.size())));
    put32(bank, 0);
    put32(bank, uint32_t(b.declared_data >= 0 ? b.declared_data : int64_t(data.size())));
    put32(bank, uint32_t(b.codec));
    bank.resize(b.version0 ? 0x40 : 0x3c, 0);
    bank.insert(bank.end(), sh.begin(), sh.end());
    bank.insert(bank.end(), data.begin(), data.end());
    if (pcm_out) *pcm_out = pcm;
    return bank;
}

// A synthetic FSB5 bank of one stereo 44.1 kHz Vorbis sound (libvorbis at quality 1.0, whose setup header
// vorbis_headers finds again): `loud` frames of noise, then a quiet sine to `samples`. FSB5 stores the packets as
// a u16 size and the packet. *samples_out gets the frames the bank declares.
std::vector<uint8_t> make_vorbis_bank(int64_t samples, int64_t loud, int64_t* samples_out) {
    auto put32 = [](std::vector<uint8_t>& v, uint32_t x) {
        for (int i = 0; i < 4; i++) v.push_back(uint8_t(x >> (8 * i)));
    };
    vorbis_info vi;
    vorbis_info_init(&vi);
    vorbis_encode_init_vbr(&vi, 2, 44100, 1.0f);
    vorbis_comment vc;
    vorbis_comment_init(&vc);
    vorbis_dsp_state vd;
    vorbis_analysis_init(&vd, &vi);
    vorbis_block vb;
    vorbis_block_init(&vd, &vb);
    ogg_packet id, comment, setup;
    vorbis_analysis_headerout(&vd, &vc, &id, &comment, &setup);
    const uint32_t crc = crc32(setup.packet, size_t(setup.bytes));
    std::vector<uint8_t> data;
    auto drain = [&] {
        while (vorbis_analysis_blockout(&vd, &vb) == 1) {
            vorbis_analysis(&vb, nullptr);
            vorbis_bitrate_addblock(&vb);
            ogg_packet op;
            while (vorbis_bitrate_flushpacket(&vd, &op)) {
                data.push_back(uint8_t(op.bytes & 0xff));
                data.push_back(uint8_t(op.bytes >> 8));
                data.insert(data.end(), op.packet, op.packet + op.bytes);
            }
        }
    };
    uint32_t rng = 12345;
    for (int64_t at = 0; at < samples; at += 1024) {
        const int n = int(std::min<int64_t>(1024, samples - at));
        float** buf = vorbis_analysis_buffer(&vd, n);
        for (int i = 0; i < n; i++) {
            float l, r;
            if (at + i < loud) {
                rng = rng * 1664525u + 1013904223u;
                l = float(int32_t(rng)) / 2147483648.0f * 0.9f;
                rng = rng * 1664525u + 1013904223u;
                r = float(int32_t(rng)) / 2147483648.0f * 0.9f;
            } else {
                l = r = 0.01f * float(std::sin(2 * kPi * 440.0 * double(at + i) / 44100.0));
            }
            buf[0][i] = l;
            buf[1][i] = r;
        }
        vorbis_analysis_wrote(&vd, n);
        drain();
    }
    vorbis_analysis_wrote(&vd, 0);
    drain();
    vorbis_block_clear(&vb);
    vorbis_dsp_clear(&vd);
    vorbis_comment_clear(&vc);
    vorbis_info_clear(&vi);
    std::vector<uint8_t> sh;
    const uint64_t packed = 1ull | 8ull << 1 | 1ull << 5 | uint64_t(samples) << 34;  // a chunk follows; 44100; stereo
    put32(sh, uint32_t(packed));
    put32(sh, uint32_t(packed >> 32));
    put32(sh, 0u | 8u << 1 | 11u << 25);  // the last chunk: 8 bytes, Vorbis (its setup's CRC, no seek table)
    put32(sh, crc);
    put32(sh, 0);
    std::vector<uint8_t> bank = {'F', 'S', 'B', '5'};
    put32(bank, 1);
    put32(bank, 1);
    put32(bank, uint32_t(sh.size()));
    put32(bank, 0);
    put32(bank, uint32_t(data.size()));
    put32(bank, uint32_t(Codec::Vorbis));
    bank.resize(0x3c, 0);
    bank.insert(bank.end(), sh.begin(), sh.end());
    bank.insert(bank.end(), data.begin(), data.end());
    if (samples_out) *samples_out = samples;
    return bank;
}

bool parses(const std::vector<uint8_t>& bank, std::string* why = nullptr) {
    Fsb5Sound s;
    std::string err;
    bool ok = parse_fsb5(bank.data(), bank.size(), bank.size(), s, &err);
    if (why) *why = ok ? "ok" : err;
    return ok;
}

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

// Waits (up to 2 s) until `done`, for the worker threads.
bool wait_for(const std::function<bool()>& done) {
    for (int i = 0; i < 400 && !done(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    return done();
}

// The Vorbis headers packed from an encoder setup alone (vorbis_setup.c) are libvorbis's own, as
// vorbis_analysis_init and vorbis_analysis_headerout make them.
void vorbis_setup_tests() {
    std::printf("Vorbis setup headers without the encoder's state:\n");
    int same = 0, total = 0;
    for (int ch : {1, 2, 6})
        for (int rate : {22050, 32000, 44100, 48000})
            for (int qi : {100, 70, 40, 10, -10}) {
                vorbis_info vi;
                vorbis_info_init(&vi);
                if (vorbis_encode_init_vbr(&vi, ch, rate, float(qi) / 100.0f) != 0) {
                    vorbis_info_clear(&vi);
                    continue;
                }
                total++;
                RadicalVorbisHeaders h;
                vorbis_dsp_state vd;
                vorbis_comment vc;
                vorbis_comment_init(&vc);
                ogg_packet id, comment, setup;
                if (radical_vorbis_headers(&vi, &h) && vorbis_analysis_init(&vd, &vi) == 0) {
                    if (vorbis_analysis_headerout(&vd, &vc, &id, &comment, &setup) == 0 && id.bytes == h.ident_bytes &&
                        comment.bytes == h.comment_bytes && setup.bytes == h.setup_bytes &&
                        std::memcmp(id.packet, h.ident, size_t(id.bytes)) == 0 &&
                        std::memcmp(comment.packet, h.comment, size_t(comment.bytes)) == 0 &&
                        std::memcmp(setup.packet, h.setup, size_t(setup.bytes)) == 0)
                        same++;
                    vorbis_dsp_clear(&vd);
                    radical_vorbis_headers_free(&h);
                }
                vorbis_comment_clear(&vc);
                vorbis_info_clear(&vi);
            }
    check(total > 0 && same == total, "%d of %d encoder setups (1, 2, 6 channels; 22.05-48 kHz; quality -0.1 to 1) pack "
          "the same three headers as through vorbis_analysis_init", same, total);
}

void first_play_tests() {
    std::printf("First plays (the loader reads, the streamer opens, the voice waits):\n");
    BankSpec spec;
    spec.samples = 30000;
    std::vector<int16_t> pcm;
    const std::vector<uint8_t> bank = make_bank(spec, &pcm);
    auto clip_l = [&](int64_t f) { return float(pcm[size_t(2 * f)]) / 32768.0f; };
    // A deferred streaming clip on a gated "file": the opener counts the bank's opens and the threads they ran on.
    struct Opened {
        std::shared_ptr<GatedBytes> bytes;
        std::atomic<int> opens{0};
        std::atomic<bool> on_test_thread{false};
    };
    const std::thread::id test_thread = std::this_thread::get_id();
    auto deferred = [&](const char* name, Opened& o, bool fail = false) {
        return ClipAudio::deferred(name, LoadType::Streaming, 2, 44100, spec.samples,
                                   [&o, fail, test_thread](std::string* error, double*) -> std::shared_ptr<Bytes> {
                                       o.opens++;
                                       if (std::this_thread::get_id() == test_thread) o.on_test_thread = true;
                                       if (fail) {
                                           *error = "no such file (test)";
                                           return nullptr;
                                       }
                                       return o.bytes;
                                   });
    };
    {
        Opened o;
        o.bytes = std::make_shared<GatedBytes>(bank);  // allowed 0: every read waits for the gate
        auto clip = deferred("slow", o);
        RtRig rig(44100);
        Source s;
        s.clip = clip;
        rig.mixer.play(s);
        check(rig.mixer.is_playing(s) && clip->state() == ClipAudio::State::Pending && !o.on_test_thread,
              "Play of a clip not read yet returns at once, reads nothing on its thread, and isPlaying is true");
        rig.run(8192, 2);
        check(rig.first_sound() < 0 && rig.mixer.waiting() == 1 && rig.mixer.is_playing(s),
              "while its read waits for the disk the voice waits, silent (1 waiting), and isPlaying stays true");
        o.bytes->open_all = true;
        check(wait_for([&] { return clip->ready(); }), "the loader reads it once the disk answers");
        std::this_thread::sleep_for(std::chrono::milliseconds(50));  // the streamer opens it
        rig.run(4096 * 9, 1);
        const int64_t s0 = rig.first_sound();
        bool whole = s0 >= 8192 && s0 % 1024 == 0;
        for (int64_t f = 0; whole && f < spec.samples; f++) whole = rig.out[size_t(2 * (s0 + f))] == clip_l(f);
        check(whole, "then it starts at a DSP block (output frame %lld) from the clip's first frame, whole",
              (long long)s0);
        check(o.opens == 1 && !o.on_test_thread && rig.mixer.stats().underruns.load() == 0,
              "its bank was opened once, on a worker thread, with no underrun");
        check(!rig.mixer.is_playing(s) && rig.mixer.waiting() == 0, "and isPlaying is false after it ended");
    }
    {
        Opened o;
        o.bytes = std::make_shared<GatedBytes>(bank);
        o.bytes->open_all = true;
        auto clip = deferred("scheduled", o);
        RtRig rig(44100);
        Source s;
        s.clip = clip;
        rig.mixer.play(s, Mixer::When::AtDsp, 0.5);  // frame 22050
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        rig.run(22050 + 32000, 1);
        const int64_t s0 = rig.first_sound();
        bool exact = s0 == 22050;
        for (int64_t f = 0; exact && f < spec.samples; f++) exact = rig.out[size_t(2 * (s0 + f))] == clip_l(f);
        check(exact, "PlayScheduled of a clip not read yet, its read done in time: it starts on its exact sample "
              "(%lld)", (long long)s0);
        int starts = 0;
        int64_t delay = -1;
        rig.mixer.take_starts(starts, delay);
        check(starts == 1 && delay == 0, "and its start delay is 0 (%d started, %lld frames)", starts, (long long)delay);
    }
    {
        Opened o;
        o.bytes = std::make_shared<GatedBytes>(bank);
        auto clip = deferred("late", o);
        RtRig rig(44100);
        Source s;
        s.clip = clip;
        rig.mixer.play(s, Mixer::When::AtDsp, 4096.0 / 44100);
        rig.run(10240, 1);  // past its time, the read still waiting
        o.bytes->open_all = true;
        wait_for([&] { return clip->ready(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        rig.run(4096 * 9, 1);
        const int64_t s0 = rig.first_sound();
        bool whole = s0 >= 10240;
        for (int64_t f = 0; whole && f < spec.samples; f++) whole = rig.out[size_t(2 * (s0 + f))] == clip_l(f);
        check(whole, "PlayScheduled whose read comes after its time: it starts late (%lld), from its first frame, "
              "whole", (long long)s0);
    }
    {
        Opened o;
        auto clip = deferred("missing", o, true);
        RtRig rig(44100);
        Source s;
        s.clip = clip;
        rig.mixer.play(s);
        check(rig.mixer.is_playing(s), "Play of a clip whose read will fail: isPlaying at first");
        wait_for([&] { return clip->state() == ClipAudio::State::Failed; });
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        rig.run(4096, 1);
        check(!rig.mixer.is_playing(s) && rig.first_sound() < 0 && rig.mixer.waiting() == 0,
              "then the voice ends, silent: isPlaying false");
        Source t;
        t.clip = clip;
        rig.mixer.play(t);
        check(!rig.mixer.is_playing(t) && o.opens == 1, "a later Play of it plays nothing and reads nothing again");
    }
    {
        // The read-ahead: header and the start of the sound in one read; the prefill needs no other.
        Opened o;
        o.bytes = std::make_shared<GatedBytes>(bank);
        o.bytes->allowed = 32 * 1024;  // the read-ahead only
        auto clip = deferred("ahead", o);
        check(clip->read() && clip->read_ahead_bytes() == 32 * 1024 - (0x3c + 8),
              "a streaming clip's read keeps the start of its sound (%llu bytes) with the header, in one read",
              (unsigned long long)clip->read_ahead_bytes());
        RtRig rig(44100);
        Source s;
        s.clip = clip;
        rig.mixer.play(s);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        rig.run(4096, 1);
        const int64_t s0 = rig.first_sound();
        bool head = s0 >= 0;
        for (int64_t f = 0; head && f < 3072 - s0; f++) head = rig.out[size_t(2 * (s0 + f))] == clip_l(f);
        check(head, "its voice opens and plays its first frames from the read-ahead, the disk not answering");
        o.bytes->open_all = true;
    }
    {
        // Frame-driven runs read and open at the Play, on the caller's thread.
        Opened o;
        o.bytes = std::make_shared<GatedBytes>(bank);
        o.bytes->open_all = true;
        auto clip = deferred("frame-driven", o);
        Rig rig(44100);
        Source s;
        s.clip = clip;
        rig.mixer.play(s);
        check(clip->ready() && o.on_test_thread, "frame-driven: the Play reads a deferred clip itself");
        rig.run(4096);
        check(rig.l(5) == clip_l(5) && rig.l(100) == clip_l(100), "and its voice starts at once");
    }
}

// --- The first-play review's fixes (radical#40) ----------------------------------------------------------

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
    std::atomic<int> handles{0};
};
class GatedFile : public ser::IFile {
public:
    explicit GatedFile(std::shared_ptr<FileGate> g) : g_(std::move(g)) { g_->handles++; }
    uint64_t size() const override { return g_->bytes.size(); }
    bool read(uint64_t off, void* dst, size_t len) override {
        if (off > g_->bytes.size() || len > g_->bytes.size() - off) return false;
        while (off < g_->hi && off + len > g_->lo && !g_->open.load())
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        std::memcpy(dst, g_->bytes.data() + off, len);
        return true;
    }

private:
    std::shared_ptr<FileGate> g_;
};

// Renders in real time (a block of 1024 frames at 44.1 kHz every ~23 ms) as a device would.
void run_realtime(RtRig& rig, int64_t frames) {
    auto next = std::chrono::steady_clock::now();
    for (int64_t k = 0; k < frames; k += 1024) {
        size_t at = rig.out.size();
        rig.out.resize(at + 1024 * 2);
        rig.mixer.render(&rig.out[at], 1024);
        rig.mixer.collect();
        next += std::chrono::microseconds(23220);
        std::this_thread::sleep_until(next);
    }
}

void first_play_review_tests() {
    std::printf("First plays, review fixes (radical#40):\n");
    BankSpec spec;
    spec.samples = 60000;
    std::vector<int16_t> pcm;
    const std::vector<uint8_t> bank = make_bank(spec, &pcm);
    const uint64_t header = 0x3c + 8;
    auto clip_l = [&](int64_t f) { return float(pcm[size_t(2 * f)]) / 32768.0f; };

    {
        // 1. A seek while it plays: the voice waits for its new stream, its cursor still, and goes on from
        // exactly the frame asked for.
        auto gated = std::make_shared<GatedBytes>(bank);
        gated->allowed = header + 30000 * 4;  // the new stream (at 40000) can't open until the gate opens
        std::string err;
        auto clip = ClipAudio::load("seek", gated, LoadType::Streaming, &err);
        RtRig rig(44100);
        Source s;
        s.clip = clip;
        rig.mixer.play(s);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        rig.run(4096, 2);
        const int64_t played = rig.first_sound();
        rig.mixer.set_position(s, 40000);
        const int64_t asked = rig.mixer.position(s);
        const size_t seek_at = rig.out.size() / 2;
        rig.run(3072, 5);  // three blocks while the new stream waits for the disk
        bool silent = true;
        for (size_t i = seek_at; i < rig.out.size() / 2; i++) silent &= rig.out[2 * i] == 0;
        check(played >= 0 && silent && rig.mixer.position(s) == 40000 && asked == 40000 && rig.mixer.is_playing(s),
              "a seek of a voice that plays (to 40000): while its stream opens the voice is silent and still, "
              "position %lld, isPlaying", (long long)rig.mixer.position(s));
        gated->open_all = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        rig.run(8192, 2);
        int64_t s1 = -1;
        for (size_t i = seek_at; i < rig.out.size() / 2 && s1 < 0; i++)
            if (rig.out[2 * i] != 0) s1 = int64_t(i);
        bool exact = s1 >= 0 && s1 % 1024 == 0;
        for (int64_t f = 0; exact && f < 4096; f++) exact = rig.out[size_t(2 * (s1 + f))] == clip_l(40000 + f);
        check(exact, "then it goes on at a DSP block (%lld) from clip frame 40000 exactly, its first sample "
              "included", (long long)s1);
    }
    {
        // 1, frame-driven: the same seek lands on the next block.
        Rig rig(44100);
        auto c = ramp_clip("c", 20000, 44100, 0);
        Source s;
        s.clip = c;
        rig.mixer.play(s);
        rig.run(1024);
        rig.mixer.set_position(s, 15000);
        check(rig.mixer.position(s) == 15000, "frame-driven seek: position is the frame asked for at once");
        rig.run(1024);
        check(rig.l(1024) == s16(15001) && rig.l(2047) == s16(16024), "and the next block plays from it");
    }
    {
        // 3. A slow read of one clip's bank doesn't hold the refills of a clip in the same file.
        auto gate = std::make_shared<FileGate>();
        gate->bytes = bank;
        BankSpec bs;
        bs.samples = 2000;
        std::vector<uint8_t> other = make_bank(bs);
        const uint64_t off_b = gate->bytes.size();
        gate->bytes.insert(gate->bytes.end(), other.begin(), other.end());
        gate->lo = off_b;
        gate->hi = gate->bytes.size();
        auto file = std::make_shared<SharedFile>(std::make_unique<GatedFile>(gate),
                                                 [gate] { return std::make_unique<GatedFile>(gate); });
        std::string err;
        ClipAudio::set_read_ahead(4096, 8 << 20);  // the header alone: A's refills read the file
        auto a = ClipAudio::load("a", std::make_shared<FileBytes>(file, 0, bank.size()), LoadType::Streaming, &err);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        auto b = ClipAudio::deferred("b", LoadType::CompressedInMemory, 2, 44100, 2000,
                                     [file, off_b, n = other.size()](std::string*, double*) -> std::shared_ptr<Bytes> {
                                         return std::make_shared<FileBytes>(file, off_b, n);
                                     });
        RtRig rig(44100);
        Source sa, sb;
        sa.clip = a;
        sb.clip = b;
        rig.mixer.play(sa);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        rig.mixer.play(sb);  // the loader's read of b's bank waits on the card
        run_realtime(rig, 44100);
        bool whole = true;
        for (int64_t f = 0; whole && f < 44000; f++) whole = rig.l(f) == clip_l(f);
        check(whole && rig.mixer.stats().underruns.load() == 0 && rig.mixer.is_playing(sb) && file->handles() >= 2,
              "a clip's bank read stuck on the card (%d handles): another clip of the same file plays a second "
              "whole, 0 underruns", file->handles());
        gate->open = true;
    }
    {
        // 3. Twenty first plays whose opens read a slow disk (40 ms a read) don't starve a voice that plays.
        std::string err;
        auto a = ClipAudio::load("a", std::make_shared<LoggedBytes>(bank), LoadType::Streaming, &err);
        std::vector<std::shared_ptr<ClipAudio>> slow;
        BankSpec bs;
        bs.samples = 4000;  // within an open's first part: no refills of their own
        ClipAudio::set_read_ahead(4096, 8 << 20);
        for (int i = 0; i < 20; i++) {
            auto bytes = std::make_shared<LoggedBytes>(make_bank(bs));
            auto c = ClipAudio::load("slow", bytes, LoadType::Streaming, &err);
            bytes->delay_ms = 40;
            slow.push_back(c);
        }
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        RtRig rig(44100);
        Source sa;
        sa.clip = a;
        sa.loop = true;
        rig.mixer.play(sa);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        rig.run(1024);
        std::vector<Source> s(20);
        for (int i = 0; i < 20; i++) {
            s[size_t(i)].clip = slow[size_t(i)];
            rig.mixer.play(s[size_t(i)]);
        }
        run_realtime(rig, 44100 * 3 / 2);
        int started = 0;
        int64_t delay = 0;
        rig.mixer.take_starts(started, delay);
        check(rig.mixer.stats().underruns.load() == 0 && started == 21,
              "20 first plays whose opens take 40 ms each: the voice that plays has 0 underruns (%llu), and all "
              "20 start (%d)", (unsigned long long)rig.mixer.stats().underruns.load(), started - 1);
    }
    {
        // 3. A Stop before the stream opened: it is never opened.
        auto gated = std::make_shared<GatedBytes>(bank);
        auto clip = ClipAudio::deferred("stopped", LoadType::Streaming, 2, 44100, spec.samples,
                                        [gated](std::string*, double*) -> std::shared_ptr<Bytes> { return gated; });
        RtRig rig(44100);
        Source s;
        s.clip = clip;
        rig.mixer.play(s);
        rig.run(2048, 2);
        rig.mixer.stop(s);
        Source t;
        t.clip = clip;
        rig.mixer.play(t);
        rig.mixer.play(t);  // played again: the first of these two is gone too
        rig.run(1024, 2);
        int reads = 0, opens = 0;
        double secs = 0;
        rig.mixer.take_worker(reads, opens, secs);
        gated->open_all = true;
        wait_for([&] { return clip->ready(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        rig.run(2048, 2);
        int reads2 = 0, opens2 = 0;
        rig.mixer.take_worker(reads2, opens2, secs);
        check(opens + opens2 == 1 && rig.mixer.is_playing(t) && !rig.mixer.is_playing(s),
              "Play, Stop, Play, Play before the clip is read: only the last voice's stream is opened (%d opened)",
              opens + opens2);
    }
    {
        // 4. A loop whose reads fail: the voice ends rather than play silence for ever.
        for (bool realtime : {false, true}) {
            auto bytes = std::make_shared<LoggedBytes>(bank);
            std::string err;
            ClipAudio::set_read_ahead(4096, 8 << 20);
            auto clip = ClipAudio::load("failing", bytes, LoadType::Streaming, &err);
            ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
            bytes->fail_past = header + 10000 * 4;  // reads past frame 10000 fail
            Source s;
            s.clip = clip;
            s.loop = true;
            bool ended = false;
            if (realtime) {
                RtRig rig(44100);
                rig.mixer.play(s);
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                rig.run(44100, 1);
                ended = !rig.mixer.is_playing(s);
            } else {
                Rig rig(44100);
                rig.mixer.play(s);
                rig.run(44100);
                ended = !rig.mixer.is_playing(s);
            }
            check(ended, "%s: a looping voice whose stream's reads fail ends (isPlaying false)",
                  realtime ? "real-time" : "frame-driven");
        }
    }
    {
        // 6. A read across the end of the read-ahead takes the kept part from memory, and only the rest from disk.
        auto bytes = std::make_shared<LoggedBytes>(bank);
        std::string err;
        ClipAudio::set_read_ahead(32769, 8 << 20);  // keeps 32701 bytes: frame 8175 straddles the end
        auto clip = ClipAudio::load("boundary", bytes, LoadType::Streaming, &err);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        const uint64_t kept = clip ? clip->read_ahead_bytes() : 0;
        bytes->reads.clear();
        std::unique_ptr<Decoder> d = clip ? clip->open(0) : nullptr;
        std::vector<float> out(16384 * 2);
        const int64_t got = d ? d->read(out.data(), 16384) : 0;
        bool exact = got == 16384;
        for (int64_t f = 0; exact && f < got; f++) exact = out[size_t(2 * f)] == clip_l(f);
        const bool one = bytes->reads.size() == 1 && bytes->reads[0].offset == header + kept &&
                         bytes->reads[0].len == 16384 * 4 - kept;
        check(kept == 32701 && exact && one,
              "16384 frames across the read-ahead's end (%llu bytes kept): one disk read, of the %llu bytes after it, "
              "at bank offset %llu", (unsigned long long)kept,
              (unsigned long long)(bytes->reads.empty() ? 0 : bytes->reads[0].len),
              (unsigned long long)(bytes->reads.empty() ? 0 : bytes->reads[0].offset));
    }
    {
        // The budget: a clip whose part doesn't fit keeps none; a freed clip's part is given back.
        std::string err;
        ClipAudio::set_read_ahead(32 * 1024, 40000);
        auto c1 = ClipAudio::load("c1", std::make_shared<LoggedBytes>(bank), LoadType::Streaming, &err);
        auto c2 = ClipAudio::load("c2", std::make_shared<LoggedBytes>(bank), LoadType::Streaming, &err);
        const uint64_t k1 = c1->read_ahead_bytes(), k2 = c2->read_ahead_bytes();
        c1.reset();
        auto c3 = ClipAudio::load("c3", std::make_shared<LoggedBytes>(bank), LoadType::Streaming, &err);
        const uint64_t k3 = c3->read_ahead_bytes();
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        check(k1 > 0 && k2 == 0 && k3 == k1, "a full read-ahead budget: the next clip keeps none (%llu, %llu); a freed "
              "clip's room goes to a later one (%llu)", (unsigned long long)k1, (unsigned long long)k2,
              (unsigned long long)k3);
    }
    {
        // 7. A clip kept in memory is the bank as read: no second copy.
        auto bytes = std::make_shared<LoggedBytes>(bank);
        std::string err;
        auto clip = ClipAudio::load("in memory", bytes, LoadType::CompressedInMemory, &err);
        const bool one = bytes->reads.size() == 1 && bytes->reads[0].len == bank.size();
        check(clip && one && clip->memory_data() == static_cast<uint8_t*>(bytes->reads[0].dst) + header &&
                  clip->memory_bytes() == uint64_t(spec.samples) * 4,
              "a clip kept in memory reads its bank once, and its sound is that buffer, not a copy");
        // Read by the loader: in pieces of 256 KiB, with a wait between them.
        BankSpec big;
        big.samples = 300000;  // 1.2 MB
        std::vector<int16_t> big_pcm;
        auto big_bytes = std::make_shared<LoggedBytes>(make_bank(big, &big_pcm));
        auto deferred = ClipAudio::deferred("big", LoadType::DecompressOnLoad, 2, 44100, big.samples,
                                            [big_bytes](std::string*, double*) -> std::shared_ptr<Bytes> { return big_bytes; });
        int yields = 0;
        const bool ok = deferred->read(nullptr, [&] { yields++; });
        const bool same = ok && deferred->memory_data() && deferred->memory_bytes() == big_pcm.size() * 2 &&
                          std::memcmp(deferred->memory_data(), big_pcm.data(), big_pcm.size() * 2) == 0;
        check(same && yields == int(big_bytes->reads.size()) - 1 && big_bytes->reads.size() == 5 &&
                  deferred->memory_data() == static_cast<uint8_t*>(big_bytes->reads[0].dst) + header,
              "a 1.2 MB bank read with waits between reads: %d reads of up to 256 KiB, %d waits, one buffer",
              int(big_bytes->reads.size()), yields);
    }
    {
        // 9. A clip whose AudioClip declares 0 channels and no length plays by its bank's format, from its preset
        // position; while it waits, it reports that position.
        auto gated = std::make_shared<GatedBytes>(bank);
        auto clip = ClipAudio::deferred("undeclared", LoadType::Streaming, 0, 44100, 0,
                                        [gated](std::string*, double*) -> std::shared_ptr<Bytes> { return gated; });
        RtRig rig(44100);
        Source s;
        s.clip = clip;
        rig.mixer.set_position(s, 5000);  // timeSamples before Play
        rig.mixer.play(s);
        const int64_t p0 = rig.mixer.position(s);
        rig.run(3072, 2);
        const int64_t p1 = rig.mixer.position(s);
        rig.mixer.set_position(s, 7000);  // a seek while it waits
        rig.run(1024, 2);
        const int64_t p2 = rig.mixer.position(s);
        check(rig.mixer.is_playing(s) && p0 == 5000 && p1 == 5000 && p2 == 7000 && rig.first_sound() < 0,
              "a voice waiting for its clip's read reports its preset position (%lld, %lld), and a seek's (%lld)",
              (long long)p0, (long long)p1, (long long)p2);
        gated->open_all = true;
        wait_for([&] { return clip->ready(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        rig.run(8192, 1);
        const int64_t s0 = rig.first_sound();
        bool exact = s0 >= 0;
        for (int64_t f = 0; exact && f < 4096; f++) exact = rig.out[size_t(2 * (s0 + f))] == clip_l(7000 + f);
        check(exact && rig.mixer.position(s) > 7000,
              "a clip declared with 0 channels and no length plays by its bank (2 ch), from frame 7000 exactly");
    }
}

// --- Priming (preloadAudioData; mixer.h, "Priming") and opening from memory ----------------------------------

void prime_tests() {
    std::printf("Priming, and streams opened from memory:\n");
    BankSpec spec;
    spec.samples = 60000;
    std::vector<int16_t> pcm;
    const std::vector<uint8_t> bank = make_bank(spec, &pcm);
    auto clip_l = [&](int64_t f) { return float(pcm[size_t(2 * f)]) / 32768.0f; };
    // A streaming clip of `bytes`, deferred as the engine makes it: its bank is opened when it is read.
    auto deferred = [](const char* name, std::shared_ptr<Bytes> bytes, int64_t samples) {
        return ClipAudio::deferred(name, LoadType::Streaming, 2, 44100, samples,
                                   [bytes](std::string*, double*) -> std::shared_ptr<Bytes> { return bytes; },
                                   Codec::PCM16);
    };
    {
        // A prime keeps what a stream's first part needs (4096 frames of PCM16 stereo: 16 KiB), within the primes'
        // share of the budget; a clip read for a play still keeps its read-ahead from the rest. A prime whose start
        // doesn't fit leaves its clip unread, so its first play reads it and keeps its start in the shared budget
        // (radical#42 review: a clip primed with its header alone could never keep it, and every play read the disk).
        ClipAudio::set_read_ahead(32 * 1024, 100000, 40000);
        std::vector<std::shared_ptr<ClipAudio>> primed;
        std::vector<std::shared_ptr<LoggedBytes>> files;
        std::vector<ClipAudio::ReadTimes> times(4);
        for (const char* n : {"p1", "p2", "p3", "p4"}) {
            files.push_back(std::make_shared<LoggedBytes>(bank));
            primed.push_back(deferred(n, files.back(), spec.samples));
            primed.back()->read(&times[primed.size() - 1], nullptr, 4096);
        }
        const uint64_t k1 = primed[0]->read_ahead_bytes(), k2 = primed[1]->read_ahead_bytes();
        const uint64_t by_primes = ClipAudio::read_ahead_primed();
        check(k1 == 16384 && k2 == 16384 && by_primes == 32768 && primed[2]->state() == ClipAudio::State::Pending &&
                  times[2].no_room && times[2].read && !primed[2]->primed() && times[3].no_room && !times[3].read &&
                  files[3]->reads.empty() && primed[3]->state() == ClipAudio::State::Pending,
              "primes keep 16 KiB each up to their share (40000 bytes: %llu, %llu); the third doesn't fit and is left "
              "unread, the fourth too, without a read of its file", (unsigned long long)k1, (unsigned long long)k2);
        auto played = deferred("played", std::make_shared<LoggedBytes>(bank), spec.samples);
        played->read();
        primed[2]->read();  // its first play
        const uint64_t kp = played->read_ahead_bytes(), k3 = primed[2]->read_ahead_bytes();
        check(kp > 16384 && k3 == kp && primed[2]->ready() && !primed[2]->primed() && primed[2]->start_cached(0, 4096) &&
                  ClipAudio::read_ahead_used() == 32768 + kp + k3,
              "a clip read for a play keeps %llu bytes beside them; so does the clip the primes had no room for, at its "
              "first play (%llu): its later plays open from memory", (unsigned long long)kp, (unsigned long long)k3);
        check(primed[0]->start_cached(0, 4096) && !primed[0]->start_cached(1, 4096) && played->start_cached(4000, 4096),
              "start_cached: a prime covers a stream's first part from frame 0, not from frame 1");
        primed.clear();
        played.reset();
        check(ClipAudio::read_ahead_used() == 0 && ClipAudio::read_ahead_primed() == 0,
              "freed clips give their read-ahead back, primes' included");
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
    }
    {
        // The shortest clips are primed first; frame-driven runs don't prime.
        std::mutex m;
        std::vector<std::string> order;
        auto logged = [&](const char* name, int64_t samples) {
            BankSpec bs;
            bs.samples = int(samples);
            auto bytes = std::make_shared<LoggedBytes>(make_bank(bs));
            return ClipAudio::deferred(name, LoadType::Streaming, 2, 44100, samples,
                                       [bytes, name, &m, &order](std::string*, double*) -> std::shared_ptr<Bytes> {
                                           std::lock_guard<std::mutex> lock(m);
                                           order.push_back(name);
                                           return bytes;
                                       });
        };
        RtRig rig(44100);
        auto a = logged("5000", 5000), b = logged("1000", 1000), c = logged("3000", 3000);
        const bool queued = rig.mixer.prime_clip(a) && rig.mixer.prime_clip(b) && rig.mixer.prime_clip(c);
        const bool again = rig.mixer.prime_clip(b);
        wait_for([&] { return a->ready() && b->ready() && c->ready(); });
        wait_for([&] { return rig.mixer.prime_stats().primed == 3; });  // counted after the clip is shown read
        std::string got;
        for (const std::string& n : order) got += (got.empty() ? "" : ", ") + n;
        const Mixer::PrimeStats ps = rig.mixer.prime_stats();
        check(queued && !again && got == "1000, 3000, 5000" && ps.primed == 3 && b->primed(),
              "three clips primed, the shortest first: %s (a clip queued twice is primed once)", got.c_str());
        Rig fd(44100);
        auto d = logged("fd", 1000);
        check(!fd.mixer.prime_clip(d) && d->state() == ClipAudio::State::Pending,
              "a frame-driven mixer doesn't prime (its reads stay at the Play)");
    }
    {
        // A primed clip's first Play opens from memory: the voice starts at the next DSP block, bit-exact.
        auto bytes = std::make_shared<LoggedBytes>(bank);
        auto clip = deferred("primed", bytes, spec.samples);
        RtRig rig(44100);
        rig.mixer.prime_clip(clip);
        wait_for([&] { return clip->ready(); });
        bytes->delay_ms = 200;  // the disk is slow now: an open that read it would show
        Source s;
        s.clip = clip;
        rig.mixer.play(s);
        run_realtime(rig, 4 * 1024);
        int started = 0;
        int64_t delay = 0;
        rig.mixer.take_starts(started, delay);
        const int64_t s0 = rig.first_sound();
        bool exact = s0 >= 0;
        for (int64_t f = 0; exact && f < 2048; f++) exact = rig.l(s0 + f) == clip_l(f);
        check(clip->primed() && started == 1 && delay <= 1024 && exact,
              "a primed clip's first Play, with a 200 ms disk: it sounds %lld frames after its Play (at most a block), "
              "from frame 0 exactly", (long long)delay);
        bytes->delay_ms = 0;
    }
    {
        // A stream whose start is in memory doesn't wait for the streams that play to be half full: with one starved
        // by a slow disk (150 ms a read), a first play of a clip whose start is cached sounds within a pass.
        auto slow = std::make_shared<LoggedBytes>(bank);
        std::string err;
        ClipAudio::set_read_ahead(4096, 8 << 20);  // the header alone: its refills read the disk
        auto starved = ClipAudio::load("starved", slow, LoadType::Streaming, &err);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        auto cached = ClipAudio::load("cached", std::make_shared<LoggedBytes>(bank), LoadType::Streaming, &err);
        RtRig rig(44100);
        Source a, b;
        a.clip = starved;
        a.loop = true;
        rig.mixer.play(a);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        slow->delay_ms = 150;
        run_realtime(rig, 12 * 1024);  // its ring runs down below half
        b.clip = cached;
        rig.mixer.play(b);
        int started = 0;
        int64_t delay = 0;
        rig.mixer.take_starts(started, delay);
        run_realtime(rig, 24 * 1024);
        rig.mixer.take_starts(started, delay);
        check(started == 1 && delay <= 13 * 1024,
              "a stream that plays below half its ring on a 150 ms disk (a top-up is one or two reads): a cached first "
              "play sounds %lld frames after its Play, after at most the top-up in progress, not held for the streams "
              "that play", (long long)delay);
        slow->delay_ms = 0;
    }
    {
        // A Play of a clip still queued to be primed reads it for the play, ahead of the primes queued before it.
        RtRig rig(44100);
        std::vector<std::shared_ptr<ClipAudio>> clips;
        for (int i = 0; i < 40; i++) {
            auto bytes = std::make_shared<LoggedBytes>(make_bank(BankSpec()));
            bytes->delay_ms = 25;
            clips.push_back(deferred("queued", bytes, 1000 + i));  // the last is primed last
            rig.mixer.prime_clip(clips.back());
        }
        Source s;
        s.clip = clips.back();
        rig.mixer.play(s);
        const double t0 = now_seconds();
        wait_for([&] { return clips.back()->ready(); });
        const double waited = now_seconds() - t0;
        int primed = 0;
        for (const auto& c : clips) primed += c->primed();
        check(clips.back()->ready() && !clips.back()->primed() && primed < 10 && waited < 0.2,
              "a Play of the last of 40 clips queued to be primed (25 ms a read): read for the play in %.0f ms, %d "
              "primed before it", waited * 1000, primed);
        wait_for([&] { return rig.mixer.prime_stats().primed + rig.mixer.prime_stats().played_first == 40; });
        const Mixer::PrimeStats ps = rig.mixer.prime_stats();
        check(ps.primed == 39 && ps.played_first == 1, "then the other 39 are primed (%llu), and it isn't read again (%llu "
              "read for a play first)", (unsigned long long)ps.primed, (unsigned long long)ps.played_first);
    }
}

// --- Priming, review fixes (radical#42) --------------------------------------------------------------------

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

// Renders one block now, then keeps the real-time pace (a block of 1024 frames at 44.1 kHz every ~23 ms).
void render_block(RtRig& rig) {
    size_t at = rig.out.size();
    rig.out.resize(at + 1024 * 2);
    rig.mixer.render(&rig.out[at], 1024);
    rig.mixer.collect();
}

void prime_review_tests() {
    std::printf("Priming, review fixes (radical#42):\n");
    BankSpec spec;
    spec.samples = 60000;
    std::vector<int16_t> pcm;
    const std::vector<uint8_t> bank = make_bank(spec, &pcm);
    auto clip_l = [&](int64_t f) { return float(pcm[size_t(2 * f)]) / 32768.0f; };
    auto deferred = [](const char* name, std::shared_ptr<Bytes> bytes, int64_t samples) {
        return ClipAudio::deferred(name, LoadType::Streaming, 2, 44100, samples,
                                   [bytes](std::string*, double*) -> std::shared_ptr<Bytes> { return bytes; });
    };
    {
        // An older voice plays, below half its ring after its disk stalled, when a new stream whose start is in
        // memory opens. The new stream's first read of the disk (250 ms: a card busy then) comes after the older
        // stream's top-up, so the older voice never underruns: its output is its clip, sample for sample, from its
        // first sound to the end. (Before the fix the new stream, emptier, was topped up first, and the older voice
        // ran dry during its read.)
        std::vector<uint8_t> quiet = make_bank(spec);  // the new clip is silent: the output is the older voice's
        std::fill(quiet.begin() + 0x3c + 8, quiet.end(), uint8_t(0));
        std::string err;
        auto old_bytes = std::make_shared<HoldBytes>(bank);
        ClipAudio::set_read_ahead(4096, 8 << 20);  // the header alone: its refills read the disk
        auto older = ClipAudio::load("older", old_bytes, LoadType::Streaming, &err);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        auto new_bytes = std::make_shared<HoldBytes>(quiet);
        auto fresh = ClipAudio::load("new", new_bytes, LoadType::Streaming, &err);
        RtRig rig(44100);
        Source a, b;
        a.clip = older;
        a.loop = true;
        rig.mixer.play(a);
        run_realtime(rig, 16 * 1024);  // its ring is full
        old_bytes->hold = true;        // its disk stalls: the streamer's next top-up of it waits
        for (int i = 0; i < 200 && !old_bytes->waiting.load(); i++) {
            render_block(rig);
            std::this_thread::sleep_for(std::chrono::milliseconds(23));
        }
        // 13 blocks more: about 2,600 of its 22,050 frames are left. With the top-up that waited it has 8,000-10,000
        // when the new stream opens, below half: enough for 250 ms after one more top-up, not without it.
        for (int i = 0; i < 13; i++) render_block(rig);
        new_bytes->delay_once_ms = 250;
        b.clip = fresh;
        rig.mixer.play(b);
        old_bytes->hold = false;
        run_realtime(rig, 48 * 1024);
        const int64_t s0 = rig.first_sound();
        int64_t bad = -1;
        const int64_t total = int64_t(rig.out.size() / 2);
        for (int64_t f = s0; s0 >= 0 && f < total && bad < 0; f++)
            if (rig.l(f) != clip_l((f - s0) % spec.samples)) bad = f - s0;
        check(fresh->start_cached(0, 4096) && s0 >= 0 && bad < 0 && old_bytes->waiting.load(),
              "an older voice below half its ring, and a new stream with its start in memory whose first disk read "
              "takes 250 ms: the older voice never underruns (%lld frames exact%s)", (long long)(total - std::max<int64_t>(0, s0)),
              bad >= 0 ? (", first wrong at " + std::to_string(bad)).c_str() : "");
    }
    {
        // The other way round: an older voice at half its ring or more, on a disk whose reads take 80 ms, and a new
        // stream whose start is in memory (4,096 frames, 93 ms). The new stream's first top-up (a quick read) comes
        // before the older stream's, which can wait: the new voice never underruns either. (With every older stream
        // first, the new voice ran dry behind the older one's read: T2D's sound effects on a PS Vita, behind the
        // music's and the other effects' card reads.)
        std::vector<uint8_t> quiet = make_bank(spec);  // the older clip is silent: the output is the new voice's
        std::fill(quiet.begin() + 0x3c + 8, quiet.end(), uint8_t(0));
        std::string err;
        auto old_bytes = std::make_shared<HoldBytes>(quiet);
        ClipAudio::set_read_ahead(4096, 8 << 20);
        auto older = ClipAudio::load("older, silent", old_bytes, LoadType::Streaming, &err);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        auto fresh = ClipAudio::load("new", std::make_shared<HoldBytes>(bank), LoadType::Streaming, &err);
        RtRig rig(44100);
        Source a, b;
        a.clip = older;
        a.loop = true;
        rig.mixer.play(a);
        run_realtime(rig, 16 * 1024);
        old_bytes->delay_ms = 80;  // a top-up is one or two reads: it keeps up, with little to spare
        run_realtime(rig, 8 * 1024);
        b.clip = fresh;
        const size_t from = rig.out.size() / 2;
        rig.mixer.play(b);
        run_realtime(rig, 40 * 1024);
        int64_t s0 = -1;
        for (size_t i = from; i < rig.out.size() / 2 && s0 < 0; i++)
            if (rig.out[2 * i] != 0) s0 = int64_t(i);
        int64_t bad = -1;
        const int64_t total = int64_t(rig.out.size() / 2);
        for (int64_t f = s0; s0 >= 0 && f < total && f - s0 < spec.samples && bad < 0; f++)
            if (rig.l(f) != clip_l(f - s0)) bad = f - s0;
        check(fresh->start_cached(0, 4096) && s0 >= 0 && bad < 0,
              "an older voice at half its ring or more on an 80 ms disk, and a new stream with its start in memory: "
              "the new voice never underruns (%lld frames exact%s)", (long long)(total - std::max<int64_t>(0, s0)),
              bad >= 0 ? (", first wrong at " + std::to_string(bad)).c_str() : "");
        old_bytes->delay_ms = 0;
    }
    {
        // The loader waits to prime while a read the frame waits for is in progress, and a Play queued meanwhile wakes
        // it: its clip is read at once, not after the wait. The prime doesn't start while the read goes on, however
        // long, and starts once it has ended and kPrimeQuietMs have passed.
        RtRig rig(44100);
        auto a_bytes = std::make_shared<HoldBytes>(bank), b_bytes = std::make_shared<HoldBytes>(bank);
        auto a = deferred("prime", a_bytes, spec.samples), b = deferred("played", b_bytes, spec.samples);
        auto fg = std::make_unique<io::ForegroundRead>();
        rig.mixer.prime_clip(a);
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        Source s;
        s.clip = b;
        rig.mixer.play(s);
        const double t0 = now_seconds();
        wait_for([&] { return b->ready(); });
        const double waited = now_seconds() - t0;
        check(b->ready() && waited < 0.1 && a_bytes->reads.load() == 0,
              "a Play while the loader waits to prime: its clip is read in %.0f ms; the prime hasn't read", waited * 1000);
        std::this_thread::sleep_for(std::chrono::milliseconds(900));
        const bool held = a_bytes->reads.load() == 0 && a->state() == ClipAudio::State::Pending;
        const double t1 = now_seconds();
        fg.reset();
        wait_for([&] { return a->ready(); });
        const double after = now_seconds() - t1;
        check(held && a->ready() && a->primed() && after >= 0.045,
              "a foreground read of 0.9 s holds the prime for all of it; it is primed %.0f ms after the read ends",
              after * 1000);
        rig.mixer.stop(s);
    }
    {
        // An open from memory reads no file. A PCM stream from frame 2048 of a clip whose prime kept 4096 frames
        // decodes the 2048 in memory, stops short of the file and stays unopened; the open that may read goes on from
        // there, and the stream is the clip's frames exactly.
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        auto bytes = std::make_shared<LoggedBytes>(bank);
        auto clip = deferred("pcm", bytes, spec.samples);
        clip->read(nullptr, nullptr, 4096);
        const size_t reads = bytes->reads.size();
        Stream st(clip, 2048, false);
        const Stream::Opening r1 = st.open(22050, 4096, nullptr, true);
        const bool short_of_file = r1 == Stream::Opening::NeedsFile && st.needs_file() && !st.settled() &&
                                   bytes->reads.size() == reads;
        const Stream::Opening r2 = st.open(22050, 4096, nullptr, false);
        std::vector<float> got(4096 * 2);
        const size_t n = st.read(got.data(), 4096);
        bool exact = n == 4096;
        for (size_t f = 0; exact && f < n; f++) exact = got[2 * f] == clip_l(int64_t(2048 + f));
        check(clip->primed() && short_of_file && r2 == Stream::Opening::Opened && bytes->reads.size() > reads && exact,
              "PCM from frame 2048 of a 4,096-frame prime: the open from memory stops short of the file (no read), the "
              "next open reads it and the stream is exact (%llu frames)", (unsigned long long)n);
    }
    {
        // A Vorbis clip whose start is loud and the rest near silence: start_cached's estimate (the sound's mean bytes
        // a frame) says its first part is in memory, but its first packets are larger. The open from memory reads no
        // file and stops; the open after reads the file, and the stream decodes as the clip held in memory does.
        int64_t samples = 0;
        const std::vector<uint8_t> vbank = make_vorbis_bank(441000, 16384, &samples);
        auto bytes = std::make_shared<LoggedBytes>(vbank);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        auto clip = ClipAudio::deferred("vorbis", LoadType::Streaming, 2, 44100, samples,
                                        [bytes](std::string*, double*) -> std::shared_ptr<Bytes> { return bytes; });
        clip->read(nullptr, nullptr, 4096);
        std::string err;
        auto whole = ClipAudio::load("vorbis in memory", std::make_shared<MemoryBytes>(vbank), LoadType::CompressedInMemory,
                                     &err);
        std::vector<float> want(4096 * 2);
        auto dec = whole ? whole->open(0) : nullptr;
        const int64_t wn = dec ? dec->read(want.data(), 4096) : 0;
        const size_t reads = bytes->reads.size();
        Stream st(clip, 0, false);
        const Stream::Opening r1 = st.open(22050, 4096, nullptr, true);
        const bool short_of_file = r1 == Stream::Opening::NeedsFile && bytes->reads.size() == reads;
        const Stream::Opening r2 = st.open(22050, 4096, nullptr, false);
        std::vector<float> got(4096 * 2);
        const size_t n = st.read(got.data(), 4096);
        bool exact = n == 4096 && wn == 4096;
        for (size_t i = 0; exact && i < n * 2; i++) exact = got[i] == want[i];
        check(clip->ready() && clip->codec() == Codec::Vorbis && clip->start_cached(0, 4096) && short_of_file &&
                  r2 == Stream::Opening::Opened && bytes->reads.size() > reads && exact,
              "Vorbis, a loud start in a quiet clip (%llu of %llu bytes kept): start_cached says yes, the open from "
              "memory stops short of the file (no read), the next open reads it; %llu frames as decoded in memory",
              (unsigned long long)clip->read_ahead_bytes(), (unsigned long long)(vbank.size()), (unsigned long long)n);
    }
}

// --- Start records, review fixes (radical#42) ---------------------------------------------------------------

void start_record_tests() {
    std::printf("Start records, review fixes (radical#42):\n");
    auto clip = ramp_clip("short", 300, 44100, 1);
    {
        // PlayScheduled, then SetScheduledStartTime later: the delay is from the new time, not the first one.
        Rig rig(44100);
        Source s;
        s.clip = clip;
        rig.mixer.play(s, Mixer::When::AtDsp, 2048.0 / 44100.0);
        rig.mixer.set_scheduled_start(s, 8192.0 / 44100.0);
        rig.run(12 * 1024);
        const auto& recs = rig.mixer.start_records();
        const double d = recs.empty() ? -1 : recs[0].delay_seconds * 44100.0;
        const double due = recs.empty() ? -1 : recs[0].due * 44100.0;
        check(recs.size() == 1 && d >= 0 && d < 1024 && due == 8192 && recs[0].scheduled,
              "PlayScheduled at frame 2048 moved to 8192: due %.0f, delay %.0f frames (less than a block)", due, d);
    }
    {
        // 1,100 voices start in one block, with no collect() between: the ring holds 1,024 delays. The rest are
        // counted as lost, and their plays as sounded, not as never sounded.
        Rig rig(44100, 32, 2048);
        std::vector<Source> srcs(1100);
        for (Source& s : srcs) {
            s.clip = clip;
            rig.mixer.play(s, Mixer::When::AtDsp, 2048.0 / 44100.0);
        }
        std::vector<float> out(4096 * 2);
        rig.mixer.render(out.data(), 4096);  // no collect(): the mixer's ring fills
        rig.mixer.collect();
        const auto& recs = rig.mixer.start_records();
        size_t with_delay = 0, sounded = 0;
        for (size_t i = 0; i < recs.size(); i++) {
            with_delay += recs[i].delay_seconds >= 0;
            sounded += rig.mixer.start_sounded(i);
        }
        check(recs.size() == 1100 && with_delay == 1024 && sounded == 1100 && rig.mixer.start_delays_lost() == 76,
              "1,100 starts in a block: %llu delays handed back, %llu lost (counted), %llu sounded",
              (unsigned long long)with_delay, (unsigned long long)rig.mixer.start_delays_lost(), (unsigned long long)sounded);
    }
    {
        // Past the records' cap, plays are counted, not recorded.
        Rig rig(44100);
        rig.mixer.set_start_record_cap(10);
        Source s;
        s.clip = clip;
        for (int i = 0; i < 15; i++) {
            rig.mixer.play(s);
            rig.run(1024);
        }
        check(rig.mixer.start_records().size() == 10 && rig.mixer.starts_unrecorded() == 5,
              "a cap of 10 records and 15 plays: %llu recorded, %llu counted past it",
              (unsigned long long)rig.mixer.start_records().size(),
              (unsigned long long)rig.mixer.starts_unrecorded());
    }
}

// --- Audio review fixes (findings 1-4) ---------------------------------------------------------------------

// Same as make_vorbis_bank, except the first `quiet` frames are near-silence (small packets) and the rest
// loud noise (much larger packets): a decoder opened on the quiet start grows its packet buffer later.
std::vector<uint8_t> make_vorbis_quiet_then_loud(int64_t samples, int64_t quiet) {
    auto put32 = [](std::vector<uint8_t>& v, uint32_t x) {
        for (int i = 0; i < 4; i++) v.push_back(uint8_t(x >> (8 * i)));
    };
    vorbis_info vi;
    vorbis_info_init(&vi);
    vorbis_encode_init_vbr(&vi, 2, 44100, 1.0f);
    vorbis_comment vc;
    vorbis_comment_init(&vc);
    vorbis_dsp_state vd;
    vorbis_analysis_init(&vd, &vi);
    vorbis_block vb;
    vorbis_block_init(&vd, &vb);
    ogg_packet id, comment, setup;
    vorbis_analysis_headerout(&vd, &vc, &id, &comment, &setup);
    const uint32_t crc = crc32(setup.packet, size_t(setup.bytes));
    std::vector<uint8_t> data;
    auto drain = [&] {
        while (vorbis_analysis_blockout(&vd, &vb) == 1) {
            vorbis_analysis(&vb, nullptr);
            vorbis_bitrate_addblock(&vb);
            ogg_packet op;
            while (vorbis_bitrate_flushpacket(&vd, &op)) {
                data.push_back(uint8_t(op.bytes & 0xff));
                data.push_back(uint8_t(op.bytes >> 8));
                data.insert(data.end(), op.packet, op.packet + op.bytes);
            }
        }
    };
    uint32_t rng = 54321;
    for (int64_t at = 0; at < samples; at += 1024) {
        const int n = int(std::min<int64_t>(1024, samples - at));
        float** buf = vorbis_analysis_buffer(&vd, n);
        for (int i = 0; i < n; i++) {
            float l, r;
            if (at + i < quiet) {
                l = r = 0.001f * float(std::sin(2 * kPi * 440.0 * double(at + i) / 44100.0));
            } else {
                rng = rng * 1664525u + 1013904223u;
                l = float(int32_t(rng)) / 2147483648.0f * 0.9f;
                rng = rng * 1664525u + 1013904223u;
                r = float(int32_t(rng)) / 2147483648.0f * 0.9f;
            }
            buf[0][i] = l;
            buf[1][i] = r;
        }
        vorbis_analysis_wrote(&vd, n);
        drain();
    }
    vorbis_analysis_wrote(&vd, 0);
    drain();
    vorbis_block_clear(&vb);
    vorbis_dsp_clear(&vd);
    vorbis_comment_clear(&vc);
    vorbis_info_clear(&vi);
    std::vector<uint8_t> sh;
    const uint64_t packed = 1ull | 8ull << 1 | 1ull << 5 | uint64_t(samples) << 34;
    put32(sh, uint32_t(packed));
    put32(sh, uint32_t(packed >> 32));
    put32(sh, 0u | 8u << 1 | 11u << 25);
    put32(sh, crc);
    put32(sh, 0);
    std::vector<uint8_t> bank = {'F', 'S', 'B', '5'};
    put32(bank, 1);
    put32(bank, 1);
    put32(bank, uint32_t(sh.size()));
    put32(bank, 0);
    put32(bank, uint32_t(data.size()));
    put32(bank, uint32_t(Codec::Vorbis));
    bank.resize(0x3c, 0);
    bank.insert(bank.end(), sh.begin(), sh.end());
    bank.insert(bank.end(), data.begin(), data.end());
    return bank;
}

void audio_review_fixes_tests() {
    std::printf("Audio review fixes (findings 1-4):\n");
    // 1a. Commands hold shared_ptr<SourceShared>: destroying a Source after queueing a command must not
    // run delete on the mixer thread during render(); collect() frees it on the main thread.
    {
        MixerConfig cfg;
        cfg.rate = 44100;
        cfg.frame_driven = false;
        Mixer m(cfg);
        std::weak_ptr<SourceShared> weak;
        {
            Source s;
            weak = s.shared;
            m.update_params(s);  // Command holds the last shared_ptr<SourceShared> once s leaves scope
        }
        std::vector<float> buf(1024 * 2);
        uint64_t allocs = 0, frees = 0;
        {
            TrackHeap th;
            m.render(buf.data(), 1024);  // applies the command
            m.render(buf.data(), 1024);  // hands the applied batch back to retired_
            allocs = th.allocs();
            frees = th.frees();
        }
        const bool alive_after_render = !weak.expired();
        m.collect();
        const bool freed_by_collect = weak.expired();
        check(alive_after_render && freed_by_collect && allocs == 0 && frees == 0,
              "1a: Command's SourceShared survives render() (alive=%d, allocs=%llu, frees=%llu) and is freed by collect() (%d)",
              int(alive_after_render), (unsigned long long)allocs, (unsigned long long)frees, int(freed_by_collect));
    }
    // 1b. More than 1,024 voices finishing between collect() calls must not allocate on the mixer thread.
    {
        MixerConfig cfg;
        cfg.rate = 44100;
        cfg.real_voices = 32;
        cfg.virtual_voices = 2048;
        cfg.frame_driven = false;
        Mixer m(cfg);
        auto clip = ramp_clip("tiny", 100, 44100, 1);
        Source s;
        for (int i = 0; i < 1500; i++) m.play_one_shot(s, clip, 0.01f);
        // Wait for the streamer to open all 1,500 streams so every voice runs and finishes on the next block.
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        std::vector<float> buf(1024 * 2);
        uint64_t allocs = 0, frees = 0;
        {
            TrackHeap th;
            for (int b = 0; b < 4; b++) m.render(buf.data(), 1024);
            allocs = th.allocs();
            frees = th.frees();
        }
        const uint64_t ended = m.stats().voices_ended.load();
        m.collect();
        check(ended == 1500 && allocs == 0 && frees == 0,
              "1b: 1,500 voices finish without collect(): %llu ended, %llu allocs and %llu frees on the mixer thread",
              (unsigned long long)ended, (unsigned long long)allocs, (unsigned long long)frees);
    }
    // 1c. CompressedInMemory Vorbis decodes on the streamer thread, not on the mixer thread:
    // render() does 0 heap allocations even when later packets are much larger than the quiet start,
    // and the mix still matches the decoded reference with 0 underruns.
    {
        const int64_t samples = 44100;
        const std::vector<uint8_t> vbank = make_vorbis_quiet_then_loud(samples, 6000);
        std::string err;
        auto clip = ClipAudio::load("vorbis-mem", std::make_shared<MemoryBytes>(vbank), LoadType::CompressedInMemory, &err);
        const std::vector<float> ref = clip ? decode_all(*clip, 0) : std::vector<float>();
        MixerConfig cfg;
        cfg.rate = 44100;
        cfg.frame_driven = false;
        Mixer m(cfg);
        Source s;
        s.clip = clip;
        m.play(s);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        std::vector<float> out(size_t(samples + 4096) * 2);
        uint64_t allocs = 0, frees = 0;
        for (int64_t at = 0; at < samples; at += 1024) {
            {
                TrackHeap th;
                m.render(&out[size_t(at) * 2], 1024);
                allocs += th.allocs();
                frees += th.frees();
            }
            m.collect();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        double worst = 0;
        for (int64_t i = 0; i < samples * 2 && size_t(i) < ref.size(); i++)
            worst = std::max(worst, double(std::fabs(out[size_t(i)] - ref[size_t(i)])));
        check(clip && allocs == 0 && frees == 0 && m.stats().underruns.load() == 0 && worst == 0,
              "1c: CompressedInMemory Vorbis: %llu allocs, %llu frees on mixer thread; %llu underruns, max diff %.3g",
              (unsigned long long)allocs, (unsigned long long)frees, (unsigned long long)m.stats().underruns.load(), worst);
    }
    // 2. Prime short-circuit must check the shared read-ahead budget as well as the prime budget,
    // and keep == 0 must not poison g_prime_miss.
    {
        BankSpec spec;
        spec.samples = 20000;  // 80 KiB PCM16
        const std::vector<uint8_t> bank = make_bank(spec);
        // 2a: 64 KiB total read-ahead budget, 32 KiB prime budget. Fill all 64 KiB with non-prime reads
        // so prime_used == 0 (32 KiB prime budget "free") while total read-ahead has 0 bytes left.
        {
            ClipAudio::set_read_ahead(32 * 1024, 64 * 1024, 32 * 1024);
            std::string err;
            auto play1 = ClipAudio::load("play1", std::make_shared<LoggedBytes>(bank), LoadType::Streaming, &err);
            auto play2 = ClipAudio::load("play2", std::make_shared<LoggedBytes>(bank), LoadType::Streaming, &err);
            std::vector<std::shared_ptr<LoggedBytes>> prime_bytes;
            std::vector<std::shared_ptr<ClipAudio>> prime_clips;
            int reads_count = 0, no_room_count = 0;
            for (int i = 0; i < 5; i++) {
                auto b = std::make_shared<LoggedBytes>(bank);
                auto c = ClipAudio::deferred("p", LoadType::Streaming, 2, 44100, spec.samples,
                                             [b](std::string*, double*) -> std::shared_ptr<Bytes> { return b; },
                                             Codec::PCM16);
                ClipAudio::ReadTimes t;
                c->read(&t, nullptr, 4096);
                reads_count += !b->reads.empty();
                no_room_count += t.no_room;
                prime_bytes.push_back(b);
                prime_clips.push_back(c);
            }
            check(play1 && play2 && ClipAudio::read_ahead_primed() == 0 && no_room_count == 5 && reads_count == 1,
                  "2a: total read-ahead full (prime share untouched): 5 primes all no_room (%d), only 1 read disk (%d)",
                  no_room_count, reads_count);
        }
        // 2b: a prime with keep == 0 (0-sample bank) must not set g_prime_miss to 0 and disable skipping.
        {
            ClipAudio::set_read_ahead(32 * 1024, 64 * 1024, 32 * 1024);
            BankSpec empty_spec;
            empty_spec.samples = 0;
            auto empty_bytes = std::make_shared<LoggedBytes>(make_bank(empty_spec));
            auto empty_clip = ClipAudio::deferred("empty", LoadType::Streaming, 2, 44100, 0,
                                                  [empty_bytes](std::string*, double*) -> std::shared_ptr<Bytes> {
                                                      return empty_bytes;
                                                  });
            ClipAudio::ReadTimes te;
            empty_clip->read(&te, nullptr, 4096);  // keep == 0
            // Fill the 32 KiB prime budget with two 16 KiB primes.
            auto fill1 = ClipAudio::deferred("f1", LoadType::Streaming, 2, 44100, spec.samples,
                                             [&](std::string*, double*) -> std::shared_ptr<Bytes> {
                                                 return std::make_shared<LoggedBytes>(bank);
                                             });
            auto fill2 = ClipAudio::deferred("f2", LoadType::Streaming, 2, 44100, spec.samples,
                                             [&](std::string*, double*) -> std::shared_ptr<Bytes> {
                                                 return std::make_shared<LoggedBytes>(bank);
                                             });
            fill1->read(nullptr, nullptr, 4096);
            fill2->read(nullptr, nullptr, 4096);
            auto b1 = std::make_shared<LoggedBytes>(bank), b2 = std::make_shared<LoggedBytes>(bank);
            auto m1 = ClipAudio::deferred("m1", LoadType::Streaming, 2, 44100, spec.samples,
                                          [b1](std::string*, double*) -> std::shared_ptr<Bytes> { return b1; });
            auto m2 = ClipAudio::deferred("m2", LoadType::Streaming, 2, 44100, spec.samples,
                                          [b2](std::string*, double*) -> std::shared_ptr<Bytes> { return b2; });
            ClipAudio::ReadTimes t1, t2;
            m1->read(&t1, nullptr, 4096);
            m2->read(&t2, nullptr, 4096);
            check(te.no_room && t1.no_room && t2.no_room && !b1->reads.empty() && b2->reads.empty(),
                  "2b: keep==0 prime does not poison g_prime_miss: after budget fills, next prime reads (%d) and the one "
                  "after skips without reading (%d)", int(!b1->reads.empty()), int(b2->reads.empty()));
        }
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
    }
    // 3a. Loader-to-streamer handoff uses an epoch predicate so notifications during a pass aren't lost.
    {
        BankSpec spec;
        spec.samples = 10000;
        const std::vector<uint8_t> bank = make_bank(spec);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        RtRig rig(44100);
        std::mutex cv_mu;
        std::condition_variable cv;
        int opened_count = 0;
        rig.mixer.set_open_hook([&](const OpenTimes& o) {
            if (o.clip_read) return;
            {
                std::lock_guard<std::mutex> lock(cv_mu);
                opened_count++;
            }
            cv.notify_one();
        });
        // 30 sequential deferred plays with instant in-memory bank reads: without lost wakeups, each
        // open completes right after loader_main finishes rather than sitting in a 4 ms+ wait_for.
        const double t0 = now_seconds();
        int opened_all = 0;
        for (int i = 0; i < 30; i++) {
            auto bytes = std::make_shared<LoggedBytes>(bank);
            auto clip = ClipAudio::deferred("fast", LoadType::Streaming, 2, 44100, spec.samples,
                                            [bytes](std::string*, double*) -> std::shared_ptr<Bytes> { return bytes; });
            Source s;
            s.clip = clip;
            const int want = i + 1;
            rig.mixer.play(s);
            {
                std::unique_lock<std::mutex> lock(cv_mu);
                cv.wait_for(lock, std::chrono::seconds(2), [&] { return opened_count >= want; });
            }
            opened_all += s.stream && s.stream->opened();
            rig.mixer.stop(s);
        }
        const double ms = (now_seconds() - t0) * 1000.0;
        check(opened_all == 30 && ms < 100.0,
              "3a: 30 sequential deferred plays wake streamer promptly (%d opened in %.1f ms)", opened_all, ms);
    }
    // 3b. Recheck cancelled before open_on_streamer after top-ups that took time (with low == false so the
    // old code didn't skip opening).
    {
        BankSpec spec;
        spec.samples = 60000;
        const std::vector<uint8_t> bank = make_bank(spec);
        std::string err;
        ClipAudio::set_read_ahead(4096, 8 << 20);  // header alone so opens and refills read the file
        auto a1_bytes = std::make_shared<HoldBytes>(bank);
        auto a2_bytes = std::make_shared<HoldBytes>(bank);
        auto b_bytes = std::make_shared<LoggedBytes>(bank);
        auto a1 = ClipAudio::load("a1", a1_bytes, LoadType::Streaming, &err);
        auto a2 = ClipAudio::load("a2", a2_bytes, LoadType::Streaming, &err);
        auto b = ClipAudio::load("b", b_bytes, LoadType::Streaming, &err);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        const size_t b_reads_after_load = b_bytes->reads.size();
        RtRig rig(44100);
        std::atomic<int> b_opens{0};
        rig.mixer.set_open_hook([&](const OpenTimes& o) {
            if (!o.clip_read && o.clip == b.get()) b_opens++;
        });
        Source sa1, sa2, sb;
        sa1.clip = a1;
        sa1.loop = true;
        sa2.clip = a2;
        sa2.loop = true;
        sb.clip = b;
        rig.mixer.play(sa1);
        rig.mixer.play(sa2);
        run_realtime(rig, 12 * 1024);  // both rings full (~22,050 frames) and topped_up = true
        // Pause a2 so it stays full during pass 1; hold a1 and drain 6 blocks so a1 blocks in pass 1's fill().
        rig.mixer.pause(sa2);
        a1_bytes->hold = true;
        for (int i = 0; i < 6; i++) render_block(rig);
        wait_for([&] { return a1_bytes->waiting.load(); });
        // Now pass 1 is blocked inside a1->fill() (a2 is full, b isn't queued yet).
        // Pause a1, unpause a2, drain 6 blocks from a2 (~15,906 frames left: wants_fill() && !low()),
        // hold a2, and queue b.
        rig.mixer.pause(sa1);
        rig.mixer.unpause(sa2);
        a2_bytes->hold = true;
        for (int i = 0; i < 6; i++) render_block(rig);
        rig.mixer.play(sb);
        // Release pass 1: pass 2 now snapshots BOTH a2 (in `rest`, !low) and b (in `opening`),
        // then blocks inside a2->fill().
        a1_bytes->hold = false;
        wait_for([&] { return a2_bytes->waiting.load(); });
        // Cancel b while pass 2 is inside a2's top-up (which will end with low == false).
        rig.mixer.stop(sb);
        a2_bytes->hold = false;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        check(a2_bytes->waiting.load() && b_opens.load() == 0 && b_bytes->reads.size() == b_reads_after_load,
              "3b: stream cancelled during top-ups is never opened (opens=%d, extra reads=%llu)", b_opens.load(),
              (unsigned long long)(b_bytes->reads.size() - b_reads_after_load));
    }
    // 3c. When the loader finishes a live Play's clip whose start is cached, it sets cached_pending_ so
    // the new voice opens before top-ups of older streams already >= half full.
    {
        BankSpec spec;
        spec.samples = 60000;
        const std::vector<uint8_t> bank = make_bank(spec);
        std::string err;
        ClipAudio::set_read_ahead(4096, 8 << 20);  // a1/a2 refills hit the file
        auto a1_bytes = std::make_shared<HoldBytes>(bank);
        auto a2_bytes = std::make_shared<HoldBytes>(bank);
        auto a1 = ClipAudio::load("a1", a1_bytes, LoadType::Streaming, &err);
        auto a2 = ClipAudio::load("a2", a2_bytes, LoadType::Streaming, &err);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);  // c keeps 32 KiB read-ahead (start_cached once read)
        auto c_bytes = std::make_shared<HoldBytes>(bank);
        c_bytes->hold = true;
        auto c = ClipAudio::deferred("c", LoadType::Streaming, 2, 44100, spec.samples,
                                     [c_bytes](std::string*, double*) -> std::shared_ptr<Bytes> { return c_bytes; });
        RtRig rig(44100);
        Source sa1, sa2, sc;
        sa1.clip = a1;
        sa1.loop = true;
        sa2.clip = a2;
        sa2.loop = true;
        sc.clip = c;
        rig.mixer.play(sa1);
        rig.mixer.play(sa2);
        run_realtime(rig, 12 * 1024);  // both rings full and topped_up = true
        // Play c so the streamer hands it to the loader (which blocks on c_bytes->hold).
        rig.mixer.play(sc);
        wait_for([&] { return c_bytes->waiting.load(); });
        // Drain a1 1 block more than a2 so both are >= half full (in `rest`) and a1 ALWAYS sorts before a2.
        a1_bytes->hold = true;
        a2_bytes->delay_ms = 250;
        rig.mixer.pause(sa2);
        render_block(rig);
        rig.mixer.unpause(sa2);
        for (int i = 0; i < 6; i++) render_block(rig);
        wait_for([&] { return a1_bytes->waiting.load(); });
        // Let c finish loading while the streamer is blocked in a1's top-up (before a2's 250 ms top-up).
        c_bytes->hold = false;
        wait_for([&] { return c->ready(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(10));  // let loader set cached_pending_
        const double t0 = now_seconds();
        a1_bytes->hold = false;
        wait_for([&] { return sc.stream && sc.stream->opened(); });
        const double open_ms = (now_seconds() - t0) * 1000.0;
        a2_bytes->delay_ms = 0;
        check(sc.stream && sc.stream->opened() && open_ms < 150.0,
              "3c: loader finishing a live Play's cached clip wakes cached_pending_ (opened in %.1f ms, before 250 ms rest top-up)",
              open_ms);
    }
    // 4a. AudioSource.time validation: reject non-finite / negative, clamp huge finite floats to INT64_MAX.
    {
        int64_t f = -1;
        const bool rej_inf = !seconds_to_sample(INFINITY, 44100, f);
        const bool rej_ninf = !seconds_to_sample(-INFINITY, 44100, f);
        const bool rej_nan = !seconds_to_sample(NAN, 44100, f);
        const bool rej_neg = !seconds_to_sample(-0.5f, 44100, f);
        int64_t huge = 0, fltmax = 0, normal = 0, zero_rate = -1;
        const bool ok_huge = seconds_to_sample(1e30f, 48000, huge) && huge == INT64_MAX;
        const bool ok_fltmax = seconds_to_sample(FLT_MAX, 44100, fltmax) && fltmax == INT64_MAX;
        const bool ok_normal = seconds_to_sample(1.5f, 44100, normal) && normal == 66150;
        const bool ok_zrate = seconds_to_sample(1.0f, 0, zero_rate) && zero_rate == 0;
        check(rej_inf && rej_ninf && rej_nan && rej_neg && ok_huge && ok_fltmax && ok_normal && ok_zrate,
              "4a: seconds_to_sample rejects +/-inf/NaN/neg and clamps huge finite floats to INT64_MAX");
    }
    // 4b. FSB5 header_end overflow check (sample_headers = 0xfffffff0 wraps base + sample_headers on 32-bit
    // and exceeds bank_size on 64-bit).
    {
        BankSpec wrap;
        wrap.sample_headers = 0xfffffff0u;
        std::vector<uint8_t> bank = make_bank(wrap);
        bank.resize(0x48);  // 0x3c + 8 + 4; on 32-bit 0x3c + 0xfffffff0 wraps to 0x2c < 0x48
        Fsb5Sound s;
        std::string err;
        size_t need = 12345;
        const bool ok = parse_fsb5(bank.data(), bank.size(), bank.size(), s, &err, &need);
        check(!ok && need == 0,
              "4b: FSB5 sample_headers=0xfffffff0 rejected without wrap or bogus need (ok=%d, need=%llu, err=%s)",
              int(ok), (unsigned long long)need, err.c_str());
    }
    // 6b. worker_thread_logs removes thread ids when worker threads exit (including mem_worker_).
    {
        const size_t before = worker_thread_count();
        auto c = ramp_clip("worker-cleanup", 1000, 44100, 1);
        {
            MixerConfig cfg;
            cfg.rate = 44100;
            cfg.frame_driven = false;
            Mixer m(cfg);
            Source s;
            s.clip = c;
            m.play(s);  // starts mem_worker_ alongside streamer_ and loader_
            wait_for([&] { return worker_thread_count() >= before + 3; });
        }
        const size_t after = worker_thread_count();
        check(before == 0 && after == 0,
              "6b: worker thread log registry cleans up exited threads including mem_worker (before=%llu, after=%llu)",
              (unsigned long long)before, (unsigned long long)after);
    }
    // 6d. Vorbis setup search finds Unity's default 0.70, T2D's 1.00, 0.50, 0.00, -0.10, and off-grid 0.73.
    {
        int matched = 0, tested = 0;
        for (int qi : {70, 100, 50, 0, -10, 73}) {
            vorbis_info vi;
            vorbis_info_init(&vi);
            if (vorbis_encode_init_vbr(&vi, 2, 44100, float(qi) / 100.0f) != 0) {
                vorbis_info_clear(&vi);
                continue;
            }
            RadicalVorbisHeaders h;
            if (radical_vorbis_headers(&vi, &h)) {
                tested++;
                const uint32_t crc = crc32(h.setup, size_t(h.setup_bytes));
                auto found = vorbis_headers(2, 44100, crc);
                if (found && found->setup.size() == size_t(h.setup_bytes) &&
                    std::memcmp(found->setup.data(), h.setup, size_t(h.setup_bytes)) == 0)
                    matched++;
                radical_vorbis_headers_free(&h);
            }
            vorbis_info_clear(&vi);
        }
        check(tested == 6 && matched == 6,
              "6d: Vorbis setup search matches common (0.7, 1.0, ...) and off-grid (0.73) qualities (%d/%d)",
              matched, tested);
    }

    // --- Follow-up review fixes (PR #46 review findings 1-5) ---------------------------------------------
    std::printf("PR #46 follow-up review fixes (findings 1-5):\n");
    // R1. Voice bursts well above the default 512 virtual-voice limit (one-shots, paused, scheduled,
    // and unopened voices) must never allocate or free on the mixer thread during render().
    {
        auto clip = ramp_clip("burst", 20000, 44100, 1);
        // R1a: 1,500 one-shots with default virtual_voices = 512.
        {
            MixerConfig cfg;
            cfg.rate = 44100;
            cfg.frame_driven = true;
            Mixer m(cfg);
            Source s;
            for (int i = 0; i < 1500; i++) m.play_one_shot(s, clip, 0.01f);
            std::vector<float> buf(1024 * 2);
            uint64_t allocs = 0, frees = 0;
            {
                TrackHeap th;
                m.render(buf.data(), 1024);
                m.render(buf.data(), 1024);
                allocs = th.allocs();
                frees = th.frees();
            }
            const uint64_t stolen = m.stats().stolen.load();
            m.collect();
            check(allocs == 0 && frees == 0 && stolen >= 1500 - 512,
                  "R1a: 1,500 one-shots with 512 virtual voices: %llu allocs, %llu frees, %llu stolen",
                  (unsigned long long)allocs, (unsigned long long)frees, (unsigned long long)stolen);
        }
        // R1b: 1,200 paused voices with default virtual_voices = 512.
        {
            MixerConfig cfg;
            cfg.rate = 44100;
            cfg.frame_driven = true;
            Mixer m(cfg);
            std::vector<Source> srcs(1200);
            for (Source& s : srcs) {
                s.clip = clip;
                m.play(s);
                m.pause(s);
            }
            std::vector<float> buf(1024 * 2);
            uint64_t allocs = 0, frees = 0;
            {
                TrackHeap th;
                m.render(buf.data(), 1024);
                m.render(buf.data(), 1024);
                allocs = th.allocs();
                frees = th.frees();
            }
            const uint64_t stolen = m.stats().stolen.load();
            m.collect();
            check(allocs == 0 && frees == 0 && stolen >= 1200 - 512,
                  "R1b: 1,200 paused voices with 512 virtual voices: %llu allocs, %llu frees, %llu stolen",
                  (unsigned long long)allocs, (unsigned long long)frees, (unsigned long long)stolen);
        }
        // R1c: 1,200 scheduled voices far in the future with default virtual_voices = 512.
        {
            MixerConfig cfg;
            cfg.rate = 44100;
            cfg.frame_driven = true;
            Mixer m(cfg);
            std::vector<Source> srcs(1200);
            for (Source& s : srcs) {
                s.clip = clip;
                m.play(s, Mixer::When::AtDsp, 10.0);
            }
            std::vector<float> buf(1024 * 2);
            uint64_t allocs = 0, frees = 0;
            {
                TrackHeap th;
                m.render(buf.data(), 1024);
                m.render(buf.data(), 1024);
                allocs = th.allocs();
                frees = th.frees();
            }
            const uint64_t stolen = m.stats().stolen.load();
            m.collect();
            check(allocs == 0 && frees == 0 && stolen >= 1200 - 512,
                  "R1c: 1,200 scheduled voices with 512 virtual voices: %llu allocs, %llu frees, %llu stolen",
                  (unsigned long long)allocs, (unsigned long long)frees, (unsigned long long)stolen);
        }
        // R1d: 1,200 unopened voices (disk gated) with default virtual_voices = 512.
        {
            BankSpec bs;
            bs.samples = 10000;
            auto gated = std::make_shared<GatedBytes>(make_bank(bs));  // allowed = 0: stays unopened
            auto dclip = ClipAudio::deferred("gated-burst", LoadType::Streaming, 2, 44100, bs.samples,
                                             [gated](std::string*, double*) -> std::shared_ptr<Bytes> { return gated; });
            MixerConfig cfg;
            cfg.rate = 44100;
            cfg.frame_driven = false;
            Mixer m(cfg);
            std::vector<Source> srcs(1200);
            for (Source& s : srcs) {
                s.clip = dclip;
                m.play(s);
            }
            std::vector<float> buf(1024 * 2);
            uint64_t allocs = 0, frees = 0;
            {
                TrackHeap th;
                m.render(buf.data(), 1024);
                m.render(buf.data(), 1024);
                allocs = th.allocs();
                frees = th.frees();
            }
            const int waiting = m.waiting();
            const uint64_t stolen = m.stats().stolen.load();
            for (Source& s : srcs) m.stop(s);
            gated->open_all = true;
            m.render(buf.data(), 1024);
            m.collect();
            check(allocs == 0 && frees == 0 && waiting <= 512 && stolen >= 1200 - 512,
                  "R1d: 1,200 unopened voices with 512 virtual voices: %llu allocs, %llu frees, waiting=%d, %llu stolen",
                  (unsigned long long)allocs, (unsigned long long)frees, waiting, (unsigned long long)stolen);
        }
        // R1e: Stealing respects priority and effective audibility across paused and active voices.
        {
            Rig rig(44100, 2, 4);
            std::vector<Source> paused(2), quiet(2), incoming(2), high(2);
            for (Source& s : paused) {
                s.clip = clip;
                s.volume = 1.0f;
                rig.mixer.play(s);
                rig.mixer.pause(s);
            }
            for (Source& s : quiet) {
                s.clip = clip;
                s.volume = 0.5f;
                rig.mixer.play(s);
            }
            for (Source& s : incoming) {
                s.clip = clip;
                s.volume = 0.5f;
                rig.mixer.play(s);
            }
            rig.run(1024);
            const bool paused_stolen = !rig.mixer.is_playing(paused[0]) && !rig.mixer.is_playing(paused[1]);
            // Unpause the stolen ones: they must stay stopped.
            rig.mixer.unpause(paused[0]);
            rig.mixer.unpause(paused[1]);
            const bool paused_gone = !rig.mixer.is_playing(paused[0]) && !rig.mixer.is_playing(paused[1]);
            const bool active_kept = rig.mixer.is_playing(quiet[0]) && rig.mixer.is_playing(quiet[1]) &&
                                     rig.mixer.is_playing(incoming[0]) && rig.mixer.is_playing(incoming[1]);
            for (Source& s : high) {
                s.clip = clip;
                s.priority = 0;
                s.volume = 0.25f;
                rig.mixer.play(s);
            }
            rig.run(1024);
            const bool high_kept = rig.mixer.is_playing(high[0]) && rig.mixer.is_playing(high[1]);
            int active_left = 0;
            for (Source& s : quiet) active_left += rig.mixer.is_playing(s);
            for (Source& s : incoming) active_left += rig.mixer.is_playing(s);
            check(paused_stolen && paused_gone && active_kept && high_kept && active_left == 2,
                  "R1e: active voices steal paused voices, and priority-0 voices steal priority-128 voices (left=%d)",
                  active_left);
        }
    }
    // R2. Concurrent loader read completion and streamer open with out-of-range start frames.
    {
        BankSpec spec;
        spec.samples = 5000;
        const std::vector<uint8_t> bank = make_bank(spec);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        RtRig rig(44100);
        constexpr int kClips = 32;
        std::vector<std::shared_ptr<ClipAudio>> clips;
        std::vector<Source> s1(kClips), s2(kClips);
        for (int i = 0; i < kClips; i++) {
            auto bytes = std::make_shared<LoggedBytes>(bank);
            clips.push_back(ClipAudio::deferred("race", LoadType::Streaming, 2, 44100, 0,
                                                [bytes](std::string*, double*) -> std::shared_ptr<Bytes> { return bytes; }));
            s1[size_t(i)].clip = clips.back();
            s2[size_t(i)].clip = clips.back();
            rig.mixer.set_position(s1[size_t(i)], 100000);  // clamped to 4999 in Stream::open()
            rig.mixer.set_position(s2[size_t(i)], 200000);
            rig.mixer.play(s1[size_t(i)]);
            rig.mixer.play(s2[size_t(i)]);
        }
        const bool all_open = wait_for([&] {
            for (int i = 0; i < kClips; i++)
                if (!s1[size_t(i)].stream || !s1[size_t(i)].stream->opened() || !s2[size_t(i)].stream ||
                    !s2[size_t(i)].stream->opened())
                    return false;
            return true;
        });
        int clamped_ok = 0;
        for (int i = 0; i < kClips; i++) {
            clamped_ok += (s1[size_t(i)].stream && s1[size_t(i)].stream->first_frame() == spec.samples - 1);
            clamped_ok += (s2[size_t(i)].stream && s2[size_t(i)].stream->first_frame() == spec.samples - 1);
        }
        rig.run(2048, 1);
        check(all_open && clamped_ok == kClips * 2,
              "R2: %d concurrent deferred streams with clamped first_frame opened cleanly (%d/%d clamped to %d)",
              kClips * 2, clamped_ok, kClips * 2, spec.samples - 1);
    }
    // R3. A slow file read (700+ ms stall) must not interrupt an in-memory CompressedInMemory Vorbis loop,
    // and render() must remain allocation-free.
    {
        const int64_t vsamples = 44100;
        const std::vector<uint8_t> vbank = make_vorbis_quiet_then_loud(vsamples, 6000);
        std::string err;
        auto vclip = ClipAudio::load("vorbis-loop", std::make_shared<MemoryBytes>(vbank), LoadType::CompressedInMemory, &err);
        const std::vector<float> vref = vclip ? decode_all(*vclip, 0) : std::vector<float>();
        BankSpec fspec;
        fspec.samples = 60000;
        std::vector<uint8_t> fbank = make_bank(fspec);
        std::fill(fbank.begin() + 0x3c + 8, fbank.end(), uint8_t(0));  // silent file stream so output is Vorbis alone
        auto fbytes = std::make_shared<HoldBytes>(fbank);
        ClipAudio::set_read_ahead(4096, 8 << 20);  // header alone: refills hit the file
        auto fclip = ClipAudio::load("slow-file", fbytes, LoadType::Streaming, &err);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        RtRig rig(44100);
        Source vs, fs;
        vs.clip = vclip;
        vs.loop = true;
        fs.clip = fclip;
        fs.loop = true;
        rig.mixer.play(vs);
        rig.mixer.play(fs);
        wait_for([&] { return vs.stream && vs.stream->opened() && fs.stream && fs.stream->opened(); });
        run_realtime(rig, 12 * 1024);  // both streams open and playing smoothly
        // Hold the file stream's next disk read for >700 ms (longer than the 500 ms ring buffer).
        fbytes->hold = true;
        for (int i = 0; i < 40 && !fbytes->waiting.load(); i++) {
            render_block(rig);
            std::this_thread::sleep_for(std::chrono::milliseconds(23));
        }
        const bool stalled = fbytes->waiting.load();
        uint64_t allocs = 0, frees = 0;
        auto next = std::chrono::steady_clock::now();
        for (int b = 0; b < 32; b++) {  // 32 * 23.22 ms = 743 ms while file read is blocked
            size_t at = rig.out.size();
            rig.out.resize(at + 1024 * 2);
            {
                TrackHeap th;
                rig.mixer.render(&rig.out[at], 1024);
                allocs += th.allocs();
                frees += th.frees();
            }
            rig.mixer.collect();
            next += std::chrono::microseconds(23220);
            std::this_thread::sleep_until(next);
        }
        fbytes->hold = false;
        const int64_t s0 = rig.first_sound();
        const int64_t total = int64_t(rig.out.size() / 2);
        int64_t bad = -1;
        for (int64_t f = s0; s0 >= 0 && f < total && bad < 0; f++) {
            const int64_t vf = (f - s0) % vsamples;
            if (rig.out[size_t(2 * f)] != vref[size_t(2 * vf)] ||
                rig.out[size_t(2 * f + 1)] != vref[size_t(2 * vf + 1)])
                bad = f - s0;
        }
        check(vclip && fclip && stalled && s0 >= 0 && bad < 0 && allocs == 0 && frees == 0,
              "R3: CompressedInMemory Vorbis loop through 743 ms file stall: 0 underruns (%lld frames exact%s), "
              "%llu allocs, %llu frees on mixer thread",
              (long long)(total - std::max<int64_t>(0, s0)),
              bad >= 0 ? (", first wrong at " + std::to_string(bad)).c_str() : "",
              (unsigned long long)allocs, (unsigned long long)frees);
    }
    // R4. A cached Play must not lose its cached_pending_ notification when streamer_main scans concurrently.
    {
        BankSpec spec;
        spec.samples = 60000;
        const std::vector<uint8_t> bank = make_bank(spec);
        std::string err;
        ClipAudio::set_read_ahead(4096, 8 << 20);  // a1/a2 refills hit the file
        auto a1_bytes = std::make_shared<HoldBytes>(bank);
        auto a2_bytes = std::make_shared<HoldBytes>(bank);
        auto a1 = ClipAudio::load("a1", a1_bytes, LoadType::Streaming, &err);
        auto a2 = ClipAudio::load("a2", a2_bytes, LoadType::Streaming, &err);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);  // cached keeps 32 KiB read-ahead
        auto cached = ClipAudio::load("cached", std::make_shared<LoggedBytes>(bank), LoadType::Streaming, &err);
        MixerConfig cfg;
        cfg.rate = 44100;
        cfg.virtual_voices = 2048;
        cfg.frame_driven = false;
        Mixer m(cfg);
        Source sa1, sa2, sc;
        sa1.clip = a1;
        sa1.loop = true;
        sa2.clip = a2;
        sa2.loop = true;
        sc.clip = cached;
        m.play(sa1);
        m.play(sa2);
        m.play(sc);
        std::vector<float> buf(1024 * 2);
        wait_for([&] {
            return sa1.stream && sa1.stream->opened() && sa2.stream && sa2.stream->opened() && sc.stream &&
                   sc.stream->opened();
        });
        // Add 1,000 idle paused sources so streams_ scans hold streams_mutex_ long enough to expose an out-of-order
        // cached_pending_.store(true) before streams_.push_back().
        std::vector<Source> idle(1000);
        for (Source& s : idle) {
            s.clip = cached;
            m.play(s);
            m.pause(s);
        }
        for (int b = 0; b < 12; b++) {
            m.render(buf.data(), 1024);
            m.collect();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        // Run 6 trials: hold a1, drain both a1 & a2 (a1 emptier than a2, both >= half), make a2 take 250 ms,
        // seek sc (open_stream without preceding collect()) while a1 is held, then release a1.
        // sc must always open via cached_pending_ before a2's 250 ms top-up runs.
        double worst_ms = 0;
        int fast_opens = 0;
        constexpr int kTrials = 6;
        for (int trial = 0; trial < kTrials; trial++) {
            a1_bytes->waiting = false;
            a1_bytes->hold = true;
            a2_bytes->delay_ms = 250;
            m.pause(sa2);
            m.render(buf.data(), 1024);
            m.unpause(sa2);
            for (int i = 0; i < 6; i++) m.render(buf.data(), 1024);
            wait_for([&] { return a1_bytes->waiting.load(); });
            m.set_position(sc, 0);
            const double t0 = now_seconds();
            a1_bytes->hold = false;
            wait_for([&] { return sc.stream && sc.stream->opened(); });
            const double open_ms = (now_seconds() - t0) * 1000.0;
            worst_ms = std::max(worst_ms, open_ms);
            fast_opens += (open_ms < 150.0);
            a2_bytes->delay_ms = 0;
            wait_for([&] { return sa1.stream->available() > 16000 && sa2.stream->available() > 16000; });
            m.collect();
        }
        check(fast_opens == kTrials,
              "R4: cached Play/seek keeps its priority notification across %d/%d trials (worst %.1f ms, before 250 ms top-up)",
              fast_opens, kTrials, worst_ms);
    }
    // R5. Shared-budget prime shortcut must not skip a smaller prime (stereo, short, or mono) that fits
    // after a larger (8-channel) prime missed.
    {
        ClipAudio::set_read_ahead(32 * 1024, 64 * 1024, 24 * 1024);  // 24 KiB prime share: fits stereo 16 KiB, not 8-ch ~32 KiB
        BankSpec s8;
        s8.channels = 8;
        s8.channel_chunk = 8;
        s8.samples = 8000;
        const std::vector<uint8_t> bank8 = make_bank(s8);
        BankSpec s2;
        s2.channels = 2;
        s2.samples = 8000;
        const std::vector<uint8_t> bank2 = make_bank(s2);
        BankSpec s2_short;
        s2_short.channels = 2;
        s2_short.samples = 1000;
        const std::vector<uint8_t> bank2s = make_bank(s2_short);
        BankSpec s1;
        s1.channels = 1;
        s1.samples = 1000;
        const std::vector<uint8_t> bank1 = make_bank(s1);
        auto mk = [](const char* name, int ch, int samples, std::shared_ptr<LoggedBytes> b) {
            return ClipAudio::deferred(name, LoadType::Streaming, ch, 44100, samples,
                                       [b](std::string*, double*) -> std::shared_ptr<Bytes> { return b; },
                                       Codec::PCM16);
        };
        auto b8a = std::make_shared<LoggedBytes>(bank8);
        auto b8b = std::make_shared<LoggedBytes>(bank8);
        auto b2a = std::make_shared<LoggedBytes>(bank2);
        auto b2b = std::make_shared<LoggedBytes>(bank2);
        auto b2c = std::make_shared<LoggedBytes>(bank2);
        auto b2s = std::make_shared<LoggedBytes>(bank2s);
        auto b1 = std::make_shared<LoggedBytes>(bank1);
        auto c8a = mk("8ch-a", 8, 8000, b8a);
        auto c8b = mk("8ch-b", 8, 8000, b8b);
        auto c2a = mk("2ch-a", 2, 8000, b2a);
        auto c2b = mk("2ch-b", 2, 8000, b2b);
        auto c2c = mk("2ch-c", 2, 8000, b2c);
        auto c2s = mk("2ch-short", 2, 1000, b2s);
        auto c1 = mk("1ch-short", 1, 1000, b1);
        ClipAudio::ReadTimes t8a, t8b, t2a, t2b, t2c, t2s, t1;
        c8a->read(&t8a, nullptr, 4096);  // ~32 KiB > 24 KiB: misses
        c2a->read(&t2a, nullptr, 4096);  // 16 KiB <= 24 KiB: MUST fit and prime! (8 KiB left)
        c8b->read(&t8b, nullptr, 4096);  // 8-ch again: MUST skip without reading
        c2b->read(&t2b, nullptr, 4096);  // 16 KiB > 8 KiB left: reads and misses
        c2c->read(&t2c, nullptr, 4096);  // stereo 4096 again: MUST skip without reading
        c2s->read(&t2s, nullptr, 4096);  // short stereo (1000 frames = 4,000 B <= 8,192 B): MUST fit! (4,192 B left)
        c1->read(&t1, nullptr, 4096);    // short mono (1000 frames = 2,000 B <= 4,192 B): MUST fit!
        check(t8a.no_room && t8a.read && !c8a->ready() &&
                  c2a->ready() && c2a->primed() && c2a->read_ahead_bytes() == 16384 && !t2a.no_room &&
                  t8b.no_room && !t8b.read && b8b->reads.empty() &&
                  t2b.no_room && t2b.read && !c2b->ready() &&
                  t2c.no_room && !t2c.read && b2c->reads.empty() &&
                  c2s->ready() && c2s->primed() && c2s->read_ahead_bytes() == 4000 &&
                  c1->ready() && c1->primed() && c1->read_ahead_bytes() == 2000,
              "R5: after 8-ch prime miss, stereo (16 KiB, primed=%d), short stereo (4000 B, primed=%d), and mono "
              "(2000 B, primed=%d) still prime; repeat 8-ch (%d) and repeat stereo (%d) skip without reading",
              int(c2a->primed()), int(c2s->primed()), int(c1->primed()), int(b8b->reads.empty()), int(b2c->reads.empty()));
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
    }

    // --- Round 3 review fixes (PR #46) -------------------------------------------------------------------
    std::printf("PR #46 round-3 review fixes:\n");
    // F1a. Starting mem_worker_ while streamer_ is paused right at open_cached() before streams_mutex_
    // (where 1cfb55a already loaded mem_running_ == false), with mem_worker_ held before it opens:
    // explicit barriers force the bad interleaving deterministically, and workers are joined before
    // captured test state is destroyed.
    {
        BankSpec fspec;
        fspec.samples = 44100;
        const std::vector<uint8_t> fbank = make_bank(fspec);
        const std::vector<uint8_t> vbank = make_vorbis_quiet_then_loud(44100, 6000);
        std::string err;
        ClipAudio::set_read_ahead(4096, 8 << 20);
        auto fclip = ClipAudio::load("stream-cycle", std::make_shared<LoggedBytes>(fbank), LoadType::Streaming, &err);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        auto vclip = ClipAudio::load("mem-vorbis", std::make_shared<MemoryBytes>(vbank), LoadType::CompressedInMemory, &err);
        // Declare all state captured by worker hooks BEFORE RtRig so it always outlives the workers.
        std::atomic<int> streamer_opens{0}, mem_opens{0}, wrong_opener{0};
        std::mutex hook_mu;
        std::condition_variable hook_cv;
        bool streamer_at_cached_scan = false;
        bool release_streamer = false;
        bool streamer_finished_cached_scan = false;
        bool mem_at_open = false;
        bool release_mem = false;
        RtRig rig(44100);
        struct WorkerCleanup {
            Mixer& mixer;
            std::mutex& mu;
            std::condition_variable& cv;
            bool& rel_s;
            bool& rel_m;
            ~WorkerCleanup() {
                {
                    std::lock_guard<std::mutex> lock(mu);
                    rel_s = true;
                    rel_m = true;
                }
                cv.notify_all();
                mixer.stop_workers();
            }
        } cleanup{rig.mixer, hook_mu, hook_cv, release_streamer, release_mem};
        rig.mixer.set_open_hook([&](const OpenTimes& o) {
            if (o.clip_read) return;
            if (o.clip == fclip.get()) {
                if (o.opener == OpenTimes::Opener::Streamer) streamer_opens++;
                else wrong_opener++;
            } else if (o.clip == vclip.get()) {
                if (o.opener == OpenTimes::Opener::MemWorker) mem_opens++;
                else wrong_opener++;
            }
        });
        Source fs;
        fs.clip = fclip;
        fs.loop = true;
        constexpr int kMemStreams = 4;
        std::vector<Source> vs(kMemStreams);
        rig.mixer.play(fs);
        do {
            if (!wait_for([&] { return fs.stream && fs.stream->opened(); })) {
                check(false, "F1a: timed out waiting for streaming clip to open");
                break;
            }
            rig.run(4096, 2);  // streamer_ is actively cycling streaming clips, mem_worker_ not started yet
            rig.mixer.set_streamer_scan_hook([&](bool cached_scan) {
                std::unique_lock<std::mutex> lock(hook_mu);
                if (cached_scan && !streamer_at_cached_scan) {
                    streamer_at_cached_scan = true;
                    hook_cv.notify_all();
                    hook_cv.wait(lock, [&] { return release_streamer; });
                } else if (!cached_scan && release_streamer && !streamer_finished_cached_scan) {
                    streamer_finished_cached_scan = true;
                    hook_cv.notify_all();
                }
            });
            rig.mixer.set_mem_worker_open_hook([&] {
                std::unique_lock<std::mutex> lock(hook_mu);
                if (!mem_at_open) {
                    mem_at_open = true;
                    hook_cv.notify_all();
                    hook_cv.wait(lock, [&] { return release_mem; });
                }
            });
            // 1. Wait deterministically for streamer_ to pause inside open_cached() right before streams_mutex_.
            bool b1 = false;
            {
                std::unique_lock<std::mutex> lock(hook_mu);
                b1 = hook_cv.wait_for(lock, std::chrono::seconds(5), [&] { return streamer_at_cached_scan; });
            }
            if (!b1) {
                check(false, "F1a: timed out waiting for streamer_ to reach open_cached() barrier");
                break;
            }
            // 2. Play in-memory Vorbis clips (calls ensure_mem_worker() and starts mem_worker_ while streamer_
            //    is held at the open_cached() scan boundary), then wait for mem_worker_ to pause before opening.
            for (int i = 0; i < kMemStreams; i++) {
                vs[size_t(i)].clip = vclip;
                vs[size_t(i)].loop = true;
                rig.mixer.play(vs[size_t(i)]);
            }
            bool b2 = false;
            {
                std::unique_lock<std::mutex> lock(hook_mu);
                b2 = hook_cv.wait_for(lock, std::chrono::seconds(5), [&] { return mem_at_open; });
            }
            if (!b2) {
                check(false, "F1a: timed out waiting for mem_worker_ to reach open barrier");
                break;
            }
            // 3. Release streamer_ while mem_worker_ is still held before opening, and wait until streamer_
            //    has completed open_cached() (reaches the main scan right after).
            {
                std::lock_guard<std::mutex> lock(hook_mu);
                release_streamer = true;
            }
            hook_cv.notify_all();
            bool b3 = false;
            {
                std::unique_lock<std::mutex> lock(hook_mu);
                b3 = hook_cv.wait_for(lock, std::chrono::seconds(5), [&] { return streamer_finished_cached_scan; });
            }
            if (!b3) {
                check(false, "F1a: timed out waiting for streamer_ to finish open_cached()");
                break;
            }
            int opened_while_mem_held = 0;
            for (const Source& s : vs)
                if (s.stream && s.stream->opened()) opened_while_mem_held++;
            // 4. Release mem_worker_ so it opens and refills its streams, then join all workers before checks/teardown.
            {
                std::lock_guard<std::mutex> lock(hook_mu);
                release_mem = true;
            }
            hook_cv.notify_all();
            if (!wait_for([&] {
                    for (const Source& s : vs)
                        if (!s.stream || !s.stream->opened()) return false;
                    return true;
                })) {
                check(false, "F1a: timed out waiting for mem_worker_ to open in-memory streams");
                break;
            }
            rig.run(24 * 1024, 2);
            rig.mixer.stop_workers();  // join workers while hook_mu, hook_cv, and counters are still alive
            int dual_worker = 0, wrong_worker = 0;
            for (const Source& s : vs) {
                const uint8_t m = s.stream ? s.stream->worker_mask() : 0;
                if (m == 3) dual_worker++;
                if (m != 2) wrong_worker++;
            }
            const uint8_t fmask = fs.stream ? fs.stream->worker_mask() : 0;
            check(opened_while_mem_held == 0 && fmask == 1 && dual_worker == 0 && wrong_worker == 0 &&
                      streamer_opens == 1 && mem_opens == kMemStreams && wrong_opener == 0,
                  "F1a: barrier-forced ensure_mem_worker() while streamer paused at open_cached() and mem_worker held: "
                  "0 stolen opens (%d), 0 dual/wrong workers (%d/%d, file_mask=%u, opens=%d/%d, wrong_opener=%d)",
                  opened_while_mem_held, dual_worker, wrong_worker, unsigned(fmask), streamer_opens.load(),
                  mem_opens.load(), wrong_opener.load());
        } while (false);
    }
    // F1b. If mem_worker_ fails to start for an in-memory clip, that stream stays on streamer_ forever even
    // after a later retry starts mem_worker_ for new in-memory clips.
    {
        const std::vector<uint8_t> vbank = make_vorbis_quiet_then_loud(44100, 6000);
        std::string err;
        auto vclip = ClipAudio::load("mem-retry", std::make_shared<MemoryBytes>(vbank), LoadType::CompressedInMemory, &err);
        std::atomic<int> s_opens{0}, m_opens{0};
        RtRig rig(44100);
        rig.mixer.set_open_hook([&](const OpenTimes& o) {
            if (o.clip_read) return;
            if (o.opener == OpenTimes::Opener::Streamer) s_opens++;
            else if (o.opener == OpenTimes::Opener::MemWorker) m_opens++;
        });
        rig.mixer.set_fail_mem_worker_starts(1);
        Source s1, s2;
        s1.clip = vclip;
        s1.loop = true;
        rig.mixer.play(s1);  // mem_worker_ start fails -> s1 owned by streamer_
        wait_for([&] { return s1.stream && s1.stream->opened(); });
        rig.run(8 * 1024, 2);
        s2.clip = vclip;
        s2.loop = true;
        rig.mixer.play(s2);  // retry succeeds -> mem_worker_ starts, owns s2 only
        wait_for([&] { return s2.stream && s2.stream->opened(); });
        rig.run(24 * 1024, 2);
        rig.mixer.stop_workers();
        const uint8_t m1 = s1.stream ? s1.stream->worker_mask() : 0;
        const uint8_t m2 = s2.stream ? s2.stream->worker_mask() : 0;
        check(m1 == 1 && m2 == 2 && s_opens == 1 && m_opens == 1 && rig.mixer.stats().underruns.load() == 0,
              "F1b: failed mem_worker_ start keeps s1 on streamer_ (mask=%u, s_opens=%d) after retry puts s2 on "
              "mem_worker_ (mask=%u, m_opens=%d), %llu underruns",
              unsigned(m1), s_opens.load(), unsigned(m2), m_opens.load(),
              (unsigned long long)rig.mixer.stats().underruns.load());
    }
    // F1c. Deferred CompressedInMemory Vorbis clip (loaded asynchronously by loader_main) is owned solely by
    // mem_worker_ from creation through opening and refills.
    {
        const std::vector<uint8_t> vbank = make_vorbis_quiet_then_loud(44100, 6000);
        auto bytes = std::make_shared<LoggedBytes>(vbank);
        auto vclip = ClipAudio::deferred("deferred-mem-vorbis", LoadType::CompressedInMemory, 2, 44100, 44100,
                                         [bytes](std::string*, double*) -> std::shared_ptr<Bytes> { return bytes; },
                                         Codec::Vorbis);
        std::atomic<int> mem_opens{0}, other_opens{0};
        RtRig rig(44100);
        rig.mixer.set_open_hook([&](const OpenTimes& o) {
            if (o.clip_read) return;
            if (o.opener == OpenTimes::Opener::MemWorker) mem_opens++;
            else other_opens++;
        });
        Source s;
        s.clip = vclip;
        s.loop = true;
        rig.mixer.play(s);
        wait_for([&] { return s.stream && s.stream->opened(); });
        rig.run(16 * 1024, 2);
        rig.mixer.stop_workers();
        const uint8_t m = s.stream ? s.stream->worker_mask() : 0;
        check(vclip->ready() && vclip->in_memory() && m == 2 && mem_opens == 1 && other_opens == 0,
              "F1c: deferred CompressedInMemory Vorbis owned solely by mem_worker_ (mask=%u, mem_opens=%d, other=%d)",
              unsigned(m), mem_opens.load(), other_opens.load());
    }
    // F2. Mixed-codec prime test: a stereo PCM16 miss must not skip stereo PCM8, stereo Vorbis, or unknown-codec
    // clips that fit in the remaining prime budget, and a high-bitrate Vorbis miss must not skip a lower-bitrate
    // Vorbis clip that fits; same-width PCM16 still skips, and room <= 0 skips all codecs after a miss.
    {
        BankSpec s16;
        s16.codec = Codec::PCM16;
        s16.channels = 2;
        s16.samples = 8000;
        const std::vector<uint8_t> bank16 = make_bank(s16);

        BankSpec s8;
        s8.codec = Codec::PCM8;
        s8.channels = 2;
        s8.samples = 8000;
        const std::vector<uint8_t> bank8 = make_bank(s8);

        // Low-bitrate quiet Vorbis (mean ~0.2 B/frame -> prime keep ~5 KiB) vs high-bitrate loud Vorbis (keep ~24 KiB).
        int64_t vq_samples = 0, vl_samples = 0;
        const std::vector<uint8_t> vbank_quiet = make_vorbis_bank(80000, 0, &vq_samples);
        const std::vector<uint8_t> vbank_loud = make_vorbis_bank(80000, 80000, &vl_samples);

        auto mk = [](const char* name, int ch, int64_t samples, std::shared_ptr<LoggedBytes> b, Codec c) {
            return ClipAudio::deferred(name, LoadType::Streaming, ch, 44100, samples,
                                       [b](std::string*, double*) -> std::shared_ptr<Bytes> { return b; }, c);
        };

        // Part A: Stereo PCM16 misses with 8 KiB left -> stereo PCM8 (8 KiB) fits and primes!
        // Repeat stereo PCM16 still skips without reading disk.
        {
            ClipAudio::set_read_ahead(32 * 1024, 64 * 1024, 24 * 1024);
            auto b16a = std::make_shared<LoggedBytes>(bank16);
            auto b16b = std::make_shared<LoggedBytes>(bank16);
            auto b16c = std::make_shared<LoggedBytes>(bank16);
            auto b8 = std::make_shared<LoggedBytes>(bank8);
            auto c16a = mk("p16a", 2, 8000, b16a, Codec::PCM16);
            auto c16b = mk("p16b", 2, 8000, b16b, Codec::PCM16);
            auto c16c = mk("p16c", 2, 8000, b16c, Codec::PCM16);
            auto c8 = mk("p8", 2, 8000, b8, Codec::PCM8);
            ClipAudio::ReadTimes t16a, t16b, t16c, t8;
            c16a->read(&t16a, nullptr, 4096);  // 16 KiB <= 24 KiB: primes (8 KiB left)
            c16b->read(&t16b, nullptr, 4096);  // 16 KiB > 8 KiB: reads and misses
            c16c->read(&t16c, nullptr, 4096);  // repeat stereo PCM16: skips without reading
            c8->read(&t8, nullptr, 4096);      // stereo PCM8 (8 KiB <= 8 KiB): MUST prime!
            check(c16a->primed() && t16b.no_room && t16b.read && t16c.no_room && !t16c.read && b16c->reads.empty() &&
                      c8->primed() && c8->read_ahead_bytes() == 8192 && !t8.no_room,
                  "F2a: after stereo PCM16 miss (8 KiB left), stereo PCM8 primes (%llu B) while repeat PCM16 skips (%d)",
                  (unsigned long long)c8->read_ahead_bytes(), int(b16c->reads.empty()));
        }
        // Part B: Stereo PCM16 misses with 8 KiB left -> high-bitrate Vorbis (~11 KiB) misses, low-bitrate Vorbis
        // (~5 KiB) primes, and unknown-codec (Codec::None) PCM8 (2000 B) still primes while room > 0.
        {
            ClipAudio::set_read_ahead(32 * 1024, 64 * 1024, 24 * 1024);
            auto b16a = std::make_shared<LoggedBytes>(bank16);
            auto b16b = std::make_shared<LoggedBytes>(bank16);
            auto bvl = std::make_shared<LoggedBytes>(vbank_loud);
            auto bvq = std::make_shared<LoggedBytes>(vbank_quiet);
            BankSpec s8s;
            s8s.codec = Codec::PCM8;
            s8s.channels = 2;
            s8s.samples = 1000;  // 2000 bytes
            auto b8u = std::make_shared<LoggedBytes>(make_bank(s8s));
            auto c16a = mk("p16a", 2, 8000, b16a, Codec::PCM16);
            auto c16b = mk("p16b", 2, 8000, b16b, Codec::PCM16);
            auto cvl = mk("vloud", 2, vl_samples, bvl, Codec::Vorbis);
            auto cvq = mk("vquiet", 2, vq_samples, bvq, Codec::Vorbis);
            auto cunk = mk("unk-pcm8", 2, 1000, b8u, Codec::None);
            ClipAudio::ReadTimes t16a, t16b, tvl, tvq, tunk;
            c16a->read(&t16a, nullptr, 4096);  // 16 KiB <= 28 KiB: primes (12 KiB left)
            c16b->read(&t16b, nullptr, 4096);  // 16 KiB > 12 KiB: misses
            cvl->read(&tvl, nullptr, 4096);    // loud Vorbis (~24 KiB > 12 KiB): reads and misses
            cvq->read(&tvq, nullptr, 4096);    // quiet Vorbis (~5 KiB <= 12 KiB): MUST prime!
            cunk->read(&tunk, nullptr, 4096);  // unknown codec (2000 B <= remaining ~7 KiB): MUST prime!
            check(c16a->primed() && t16b.no_room && tvl.no_room && tvl.read && cvq->primed() &&
                      cvq->read_ahead_bytes() > 0 && cunk->primed() && cunk->read_ahead_bytes() == 2000,
                  "F2b: after stereo PCM16 and loud Vorbis misses, quiet Vorbis (%llu B) and unknown-codec PCM8 "
                  "(%llu B) still prime",
                  (unsigned long long)cvq->read_ahead_bytes(), (unsigned long long)cunk->read_ahead_bytes());
        }
        // Part C: When prime budget has 0 bytes left, a Vorbis clip skips without reading after a miss.
        {
            ClipAudio::set_read_ahead(32 * 1024, 64 * 1024, 16 * 1024);
            auto b16a = std::make_shared<LoggedBytes>(bank16);
            auto b16b = std::make_shared<LoggedBytes>(bank16);
            auto bvq = std::make_shared<LoggedBytes>(vbank_quiet);
            auto c16a = mk("p16a", 2, 8000, b16a, Codec::PCM16);
            auto c16b = mk("p16b", 2, 8000, b16b, Codec::PCM16);
            auto cvq = mk("vquiet", 2, vq_samples, bvq, Codec::Vorbis);
            ClipAudio::ReadTimes t16a, t16b, tvq;
            c16a->read(&t16a, nullptr, 4096);  // fills all 16 KiB -> room == 0
            c16b->read(&t16b, nullptr, 4096);  // misses -> any_miss = true
            cvq->read(&tvq, nullptr, 4096);    // room == 0 -> skips without reading disk
            check(c16a->primed() && t16b.no_room && tvq.no_room && !tvq.read && bvq->reads.empty(),
                  "F2c: with 0 bytes of prime room left, Vorbis skips without reading after a miss (reads=%llu)",
                  (unsigned long long)bvq->reads.size());
        }
        // Part D: Padded PCM bank (2,048 stereo PCM16 frames + 32 B trailing padding) must compute its keep and
        // recorded miss from the fixed PCM frame width (8,192 B), not the padded bank size (8,224 B):
        // (1) with 8,192 B left it primes directly (keeping 8,192 B with start_cached true);
        // (2) after missing with 8,191 B left, freeing 16 B to reach 8,207 B (< 8,224 B) lets an unpadded
        //     2,048-frame clip prime instead of being skipped.
        {
            BankSpec padded_spec;
            padded_spec.codec = Codec::PCM16;
            padded_spec.channels = 2;
            padded_spec.samples = 2048;
            padded_spec.tail_padding = 32;  // data_size = 8224, PCM frames = 8192 B
            const std::vector<uint8_t> padded_bank = make_bank(padded_spec);

            BankSpec unpadded_spec;
            unpadded_spec.codec = Codec::PCM16;
            unpadded_spec.channels = 2;
            unpadded_spec.samples = 2048;
            const std::vector<uint8_t> unpadded_bank = make_bank(unpadded_spec);

            // (1) Exactly 8,192 B prime room: padded bank fits (8,192 B) and reports start_cached(0, 4096).
            ClipAudio::set_read_ahead(32 * 1024, 64 * 1024, 8192);
            auto bpad = std::make_shared<LoggedBytes>(padded_bank);
            auto cpad = mk("padded-2048", 2, 2048, bpad, Codec::PCM16);
            ClipAudio::ReadTimes tpad;
            cpad->read(&tpad, nullptr, 4096);
            const bool pad_ok = cpad->primed() && !tpad.no_room && cpad->read_ahead_bytes() == 8192 &&
                                cpad->start_cached(0, 4096);
            cpad.reset();  // frees 8,192 B back to prime budget

            // (2) 8,191 B room: padded bank misses (must record 8,192 B miss, not 8,224 B); then freeing a tiny
            //     primed clip brings room to 8,207 B and an unpadded 2,048-frame bank must NOT be skipped.
            BankSpec tiny_spec;
            tiny_spec.codec = Codec::PCM8;
            tiny_spec.channels = 1;
            tiny_spec.samples = 16;  // 16 B
            const std::vector<uint8_t> tiny_bank = make_bank(tiny_spec);
            ClipAudio::set_read_ahead(32 * 1024, 64 * 1024, 8192 + 15);
            auto btiny = std::make_shared<LoggedBytes>(tiny_bank);
            auto ctiny = mk("tiny-16", 1, 16, btiny, Codec::PCM8);
            ClipAudio::ReadTimes ttiny;
            ctiny->read(&ttiny, nullptr, 4096);  // takes 16 B -> 8,191 B room left
            auto bpad2 = std::make_shared<LoggedBytes>(padded_bank);
            auto cpad2 = mk("padded-miss", 2, 2048, bpad2, Codec::PCM16);
            ClipAudio::ReadTimes tpad2;
            cpad2->read(&tpad2, nullptr, 4096);  // 8,192 > 8,191: misses, records 8,192 B
            ctiny.reset();                       // frees 16 B -> 8,207 B (>= 8,192 B, < 8,224 B) room left
            auto bunpad = std::make_shared<LoggedBytes>(unpadded_bank);
            auto cunpad = mk("unpadded-2048", 2, 2048, bunpad, Codec::PCM16);
            ClipAudio::ReadTimes tunpad;
            cunpad->read(&tunpad, nullptr, 4096);  // 8,192 <= 8,207: MUST prime!
            check(pad_ok && ctiny == nullptr && tpad2.no_room && tpad2.read && !cpad2->ready() &&
                      cunpad->primed() && !tunpad.no_room && cunpad->read_ahead_bytes() == 8192,
                  "F2d: padded stereo PCM16 (2048 frames + 32 B pad) fits 8192 B (%d) and misses as 8192 B so "
                  "unpadded 2048-frame clip primes when 8207 B remain (primed=%d, bytes=%llu)",
                  int(pad_ok), int(cunpad->primed()), (unsigned long long)cunpad->read_ahead_bytes());
        }
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
    }
    // F3. NaN/Inf/negative volume_scale in PlayOneShot and NaN volume/pan in voice_better must preserve
    // strict weak ordering in std::sort and admit_voice without UB or NaN samples in output.
    {
        Rig rig(44100, 4, 12);
        auto c = ramp_clip("nan-test", 10000, 44100, 10);
        Source oneshot_src;
        // Mix NaN, +Inf, -Inf, negative one-shots with valid voices and direct NaN Source fields.
        for (int i = 0; i < 16; i++) {
            const float bad_scale = (i % 4 == 0) ? NAN : (i % 4 == 1) ? INFINITY : (i % 4 == 2) ? -INFINITY : -0.5f;
            rig.mixer.play_one_shot(oneshot_src, c, bad_scale);
        }
        std::vector<Source> nan_srcs(4);
        for (int i = 0; i < 4; i++) {
            nan_srcs[size_t(i)].clip = c;
            nan_srcs[size_t(i)].volume = (i % 2 == 0) ? NAN : 1.0f;
            nan_srcs[size_t(i)].pan = (i % 2 == 1) ? NAN : 0.0f;
            rig.mixer.play(nan_srcs[size_t(i)]);
        }
        std::vector<Source> good(4);
        for (Source& s : good) {
            s.clip = c;
            s.volume = 0.5f;
            rig.mixer.play(s);
        }
        rig.run(2048);
        bool all_finite = true;
        for (float x : rig.out) all_finite &= std::isfinite(x);
        // The 4 good voices at volume 0.5 (audibility 0.5) plus 2 pan=NAN/vol=1.0 voices (audibility 1.0 -> pan treated as 0)
        // or the 4 loudest voices win; importantly no crash, all outputs finite, and valid voices play cleanly.
        bool good_alive = true;
        for (const Source& s : good) good_alive &= rig.mixer.is_playing(s);
        // Also test a pure NaN-volume_scale vs valid-voices scenario where good voices get all 4 real slots.
        Rig rig2(44100, 4, 8);
        Source os2;
        for (int i = 0; i < 20; i++) rig2.mixer.play_one_shot(os2, c, NAN);
        std::vector<Source> g2(4);
        for (Source& s : g2) {
            s.clip = c;
            s.volume = 0.25f;
            rig2.mixer.play(s);
        }
        rig2.run(1024);
        bool all_finite2 = true;
        for (float x : rig2.out) all_finite2 &= std::isfinite(x);
        const bool exact_sum = std::fabs(rig2.l(100) - s16(111)) < 1e-5f;  // 4 * 0.25 * clip[100]
        check(all_finite && good_alive && all_finite2 && exact_sum,
              "F3: NaN/Inf/neg PlayOneShot & NaN voice params preserve strict weak ordering, finite mix, and valid voices win "
              "(finite=%d/%d, exact=%d)", int(all_finite), int(all_finite2), int(exact_sum));

        // F3b. Extreme finite gains (FLT_MAX listener volume, voice volume, or PlayOneShot scale) must never
        // overflow ramps or sums into Inf/NaN, and silence must stay 0.
        Rig rig3(44100);
        rig3.mixer.set_listener_volume(FLT_MAX);
        rig3.run(1024);  // silent mix ramped from 1.0 -> FLT_MAX (previously overflowed to INF and 0 * INF = NaN)
        bool silent_zero = true;
        for (float x : rig3.out) silent_zero &= (x == 0.0f);
        Source loud;
        loud.clip = c;
        loud.volume = FLT_MAX;
        rig3.mixer.play(loud);
        rig3.mixer.play_one_shot(loud, c, FLT_MAX);
        rig3.run(1024);
        rig3.mixer.set_listener_volume(0.0f);
        rig3.run(1024);  // ramp down from clamped max -> 0
        rig3.mixer.set_listener_volume(FLT_MAX);
        rig3.run(1024);  // ramp back up from 0 -> clamped max
        bool extreme_finite = true;
        for (float x : rig3.out) extreme_finite &= std::isfinite(x);
        check(silent_zero && extreme_finite && rig3.mixer.listener_volume() < FLT_MAX,
              "F3b: FLT_MAX listener/voice/oneshot gains stay finite across ramps and preserve silence "
              "(silent_zero=%d, finite=%d, listener_vol=%g)",
              int(silent_zero), int(extreme_finite), double(rig3.mixer.listener_volume()));

        // F3c. PlayOneShot scale is not clamped by itself: only the final combined gain
        // (source volume * one-shot scale * listener) is clamped to the maximum (1024.0f), while
        // NaN/Inf/negative scales still produce silence.
        Rig rig4(44100);
        Source tiny_src;
        tiny_src.volume = 0.0001f;
        rig4.mixer.play_one_shot(tiny_src, c, 2000.0f);  // 0.0001 * 2000 * 1.0 = 0.2
        rig4.run(1024);
        const float want_02 = 0.2f * s16(111);
        const bool ok_small_vol = std::fabs(rig4.l(100) - want_02) < 1e-5f;

        Rig rig5(44100);
        rig5.mixer.set_listener_volume(0.0001f);
        rig5.run(1024);  // settle listener ramp to 0.0001
        Source unit_src;
        unit_src.volume = 1.0f;
        rig5.mixer.play_one_shot(unit_src, c, 2000.0f);  // 1.0 * 2000 * 0.0001 = 0.2
        rig5.run(1024);
        const bool ok_small_listener = std::fabs(rig5.l(1024 + 100) - want_02) < 1e-5f;

        Rig rig6(44100);
        rig6.mixer.set_listener_volume(100.0f);
        rig6.run(1024);  // settle listener ramp to 100.0
        Source big_src;
        big_src.volume = 100.0f;
        rig6.mixer.play_one_shot(big_src, c, 100.0f);  // 100 * 100 * 100 = 1e6 -> clamped to 1024
        rig6.run(1024);
        const float want_cap = 1024.0f * s16(111);
        const bool ok_combined_cap = std::isfinite(rig6.l(1024 + 100)) &&
                                     std::fabs(rig6.l(1024 + 100) - want_cap) < 1e-2f;

        Rig rig7(44100);
        Source bad_src;
        bad_src.volume = 0.0001f;
        rig7.mixer.play_one_shot(bad_src, c, NAN);
        rig7.mixer.play_one_shot(bad_src, c, INFINITY);
        rig7.mixer.play_one_shot(bad_src, c, -INFINITY);
        rig7.mixer.play_one_shot(bad_src, c, -2000.0f);
        rig7.run(1024);
        bool bad_silent = true;
        for (float x : rig7.out) bad_silent &= (x == 0.0f);
        check(ok_small_vol && ok_small_listener && ok_combined_cap && bad_silent,
              "F3c: PlayOneShot clamps combined gain only (0.0001*2000*1=%g want %g, 1*2000*0.0001=%g, "
              "100^3->cap=%g want %g, bad_silent=%d)",
              double(rig4.l(100)), double(want_02), double(rig5.l(1024 + 100)),
              double(rig6.l(1024 + 100)), double(want_cap), int(bad_silent));
    }
    // F4. An orphaned Stream from Command::SetStream (when no live voice matches in apply()) must be marked
    // released so workers never open or fill it.
    {
        BankSpec spec;
        spec.samples = 10000;
        auto gated = std::make_shared<GatedBytes>(make_bank(spec));
        auto dclip = ClipAudio::deferred("orphan-seek", LoadType::Streaming, 2, 44100, spec.samples,
                                         [gated](std::string*, double*) -> std::shared_ptr<Bytes> { return gated; },
                                         Codec::PCM16);
        MixerConfig cfg;
        cfg.rate = 44100;
        cfg.real_voices = 1;
        cfg.virtual_voices = 1;
        cfg.frame_driven = false;
        Mixer m(cfg);
        Source low, high;
        low.clip = dclip;
        low.priority = 200;
        high.clip = dclip;
        high.priority = 0;
        // Queue Play(low), Play(high) (which will steal low on apply()), then SetStream(low) in the same batch.
        m.play(low);
        m.play(high);
        m.set_position(low, 500);
        std::shared_ptr<Stream> orphan = low.stream;
        std::vector<float> buf(1024 * 2);
        m.render(buf.data(), 1024);
        const bool marked_released = orphan && orphan->released.load();
        gated->open_all = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        const bool never_opened = orphan && !orphan->opened();
        m.stop(high);
        m.render(buf.data(), 1024);
        m.collect();
        check(marked_released && never_opened,
              "F4: orphaned Stream from unmatched Command::SetStream is marked released (%d) and never opened (%d)",
              int(marked_released), int(never_opened));
    }

    // F5. Streaming stall resilience:
    //   (a) stream_buffer_ms=3000 rides through a 1.5 s file stall with 0 underruns and bit-exact samples.
    //   (b) A short Streaming clip whose entire data fits in HeadBytes (fully_cached) opens on MemWorker
    //       immediately while streamer_ is blocked inside a file read.
    {
        BankSpec long_spec;
        long_spec.samples = 44100 * 4;  // 4 s stereo PCM16 (~705 KiB)
        std::vector<int16_t> long_pcm;
        auto long_bytes = std::make_shared<HoldBytes>(make_bank(long_spec, &long_pcm));

        BankSpec short_spec;
        short_spec.samples = 6000;  // ~24 KiB: fits completely inside 32 KiB read-ahead HeadBytes
        std::vector<int16_t> short_pcm;
        auto short_bytes = std::make_shared<LoggedBytes>(make_bank(short_spec, &short_pcm));

        std::string err;
        ClipAudio::set_read_ahead(4096, 8 << 20);
        auto long_clip = ClipAudio::load("long-stream", long_bytes, LoadType::Streaming, &err);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        auto short_clip = ClipAudio::load("short-cached-stream", short_bytes, LoadType::Streaming, &err);

        MixerConfig cfg;
        cfg.rate = 44100;
        cfg.frame_driven = false;
        cfg.stream_buffer_ms = 3000;
        Mixer m(cfg);

        Source s_long, s_short;
        s_long.clip = long_clip;
        s_long.loop = true;
        m.play(s_long);
        wait_for([&] { return s_long.stream && s_long.stream->opened() && s_long.stream->available() >= 44100 * 2 + 20000; });

        // Hold the long stream's next file refill, then consume 1.5 s (66,150 frames -> 65 blocks = 66,560 frames).
        long_bytes->waiting = false;
        long_bytes->hold = true;
        std::vector<float> out(65 * 1024 * 2);
        bool stall_entered = false;
        bool short_opened_during_stall = false;
        double short_open_ms = -1.0;
        auto read_count = [&] {
            std::lock_guard<std::mutex> lock(short_bytes->mutex);
            return int(short_bytes->reads.size());
        };
        const int short_reads_before = read_count();
        for (int b = 0; b < 65; b++) {
            m.render(&out[size_t(b) * 1024 * 2], 1024);
            if (!stall_entered && long_bytes->waiting.load()) {
                stall_entered = true;
                // While streamer_ is blocked inside long_bytes->read(), play the fully-cached Streaming SFX.
                s_short.clip = short_clip;
                const double t0 = now_seconds();
                m.play(s_short);
                short_opened_during_stall = wait_for([&] { return s_short.stream && s_short.stream->opened(); });
                short_open_ms = (now_seconds() - t0) * 1000.0;
                m.stop(s_short);
            }
            if (b < 20 && !stall_entered) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        const int short_reads_after = read_count();
        const uint64_t underruns = m.stats().underruns.load();
        long_bytes->hold = false;
        m.stop(s_long);
        std::vector<float> discard(1024 * 2);
        m.render(discard.data(), 1024);
        m.collect();

        // Check every rendered frame of the long stream was bit-exact during the 1.5 s stall (skipping any
        // block where s_short overlapped if it ever sounded; s_short was stopped before the next render()).
        bool exact = true;
        for (int64_t f = 0; f < 65 * 1024; f++) {
            if (out[size_t(2 * f)] != s16(long_pcm[size_t(2 * f)]) ||
                out[size_t(2 * f + 1)] != s16(long_pcm[size_t(2 * f + 1)])) {
                exact = false;
                break;
            }
        }
        check(short_clip && short_clip->fully_cached() && short_clip->mixer_decodable() && !long_clip->fully_cached() &&
                  stall_entered && underruns == 0 && exact,
              "F5a: 3 s stream buffer rides through 1.5 s disk stall (stall=%d, underruns=%llu, exact=%d)",
              int(stall_entered), (unsigned long long)underruns, int(exact));
        check(short_opened_during_stall && short_open_ms < 200.0 && short_reads_after == short_reads_before,
              "F5b: fully-cached Streaming SFX opens on MemWorker while streamer is stalled (opened=%d in %.1f ms, extra reads=%d)",
              int(short_opened_during_stall), short_open_ms, short_reads_after - short_reads_before);
    }

    // F5c. A primed short Streaming SFX (4096-frame prime < full clip size) automatically upgrades to
    //      fully_cached() + mixer_decodable() on its first play so subsequent plays open on MemWorker
    //      with 0 disk reads.
    // F5d. A 3 s stream ring is not considered low() when >= 0.5 s is buffered (even though < capacity/2).
    {
        BankSpec ps;
        ps.samples = 10000;  // 40 KiB stereo PCM16 (> 16 KiB prime, <= 64 KiB read-ahead cap)
        auto pbytes = std::make_shared<LoggedBytes>(make_bank(ps));
        ClipAudio::set_read_ahead(64 * 1024, 8 << 20, 4 << 20);
        auto pclip = ClipAudio::deferred(
            "primed-upgrade-sfx", LoadType::Streaming, 2, 44100, ps.samples,
            [pbytes](std::string*, double*) -> std::shared_ptr<Bytes> { return pbytes; }, Codec::PCM16);

        MixerConfig cfg;
        cfg.rate = 44100;
        cfg.block = 1024;
        cfg.stream_buffer_ms = 3000;
        Mixer mixer(cfg);
        std::atomic<int> mem_opens{0};
        mixer.set_open_hook([&](const OpenTimes& o) {
            if (o.clip == pclip.get() && !o.clip_read && o.opener == OpenTimes::Opener::MemWorker) mem_opens++;
        });
        mixer.prime_clip(pclip);
        wait_for([&] { return pclip->ready(); });
        const bool primed_partial = pclip->primed() && !pclip->fully_cached() && pclip->needs_play_upgrade();
        auto read_count = [&]() {
            std::lock_guard<std::mutex> lock(pbytes->mutex);
            return pbytes->reads.size();
        };
        Source s;
        s.clip = pclip;
        mixer.play(s);
        std::vector<float> render_buf(1024 * 2);
        wait_for([&] {
            mixer.render(render_buf.data(), 1024);
            return pclip->fully_cached();
        });
        const bool upgraded = pclip->fully_cached() && pclip->mixer_decodable() && pclip->primed();
        // Wait for the first stream to finish or settle before measuring reads on the 2nd play.
        mixer.stop(s);
        for (int i = 0; i < 4; i++) mixer.render(render_buf.data(), 1024);
        mixer.collect();
        const size_t reads_before_second = read_count();
        mixer.play(s);
        wait_for([&] {
            mixer.render(render_buf.data(), 1024);
            return mem_opens.load() >= 1;
        });
        for (int i = 0; i < 12; i++) mixer.render(render_buf.data(), 1024);
        const size_t reads_after_second = read_count();
        mixer.stop(s);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        check(primed_partial && upgraded && mem_opens.load() >= 1 && reads_after_second == reads_before_second,
              "F5c: primed 40 KiB Streaming SFX upgrades on first play -> MemWorker on 2nd play with 0 extra reads "
              "(partial=%d, upgraded=%d, mem_opens=%d, extra_reads=%llu)",
              int(primed_partial), int(upgraded), mem_opens.load(),
              (unsigned long long)(reads_after_second - reads_before_second));

        // F5d: 3 s ring (132300 frames at 44100 Hz) with 1.0 s (44100 frames) buffered must NOT report low().
        BankSpec ls;
        ls.samples = 44100 * 4;
        std::string err;
        auto lclip = ClipAudio::load("long-3s-ring", std::make_shared<LoggedBytes>(make_bank(ls)), LoadType::Streaming, &err);
        auto dec = lclip->open(0);
        Stream st(lclip, std::move(dec), 44100 * 3, true);
        st.fill(44100);  // 1.0 s buffered (< 1.5 s half-ring, >= 0.5 s low-water cap)
        const bool not_low_at_1s = !st.low();
        std::vector<float> drain(size_t(30000) * 2);
        st.read(drain.data(), 30000);  // 14100 frames (~0.32 s) left (< 0.5 s)
        const bool low_at_032s = st.low();
        check(not_low_at_1s && low_at_032s,
              "F5d: 3 s ring low() threshold capped at 0.5 s (not_low_at_1s=%d, low_at_032s=%d)",
              int(not_low_at_1s), int(low_at_032s));
    }

    // F5e: Upgrading a primed clip while an existing stream is mid-fill and the mixer is rendering must NEVER
    //      switch that existing stream's producer to the mixer thread (no audio-thread Bytes::read() and no race).
    {
        struct BarrierBytes : Bytes {
            std::vector<uint8_t> data;
            std::thread::id mixer_tid;
            std::atomic<int> mixer_reads{0};
            std::atomic<bool> block_tail{false};
            std::atomic<bool> tail_blocked{false};
            std::atomic<bool> release_tail{false};
            uint64_t tail_threshold = 0;

            explicit BarrierBytes(std::vector<uint8_t> d, std::thread::id mtid, uint64_t thresh)
                : data(std::move(d)), mixer_tid(mtid), tail_threshold(thresh) {}
            uint64_t size() const override { return data.size(); }
            bool in_memory() const override { return false; }
            bool read(uint64_t offset, void* dst, size_t n) override {
                if (std::this_thread::get_id() == mixer_tid) mixer_reads.fetch_add(1, std::memory_order_relaxed);
                if (block_tail.load(std::memory_order_acquire) && offset + n > tail_threshold) {
                    tail_blocked.store(true, std::memory_order_release);
                    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                    while (!release_tail.load(std::memory_order_acquire) &&
                           std::chrono::steady_clock::now() < deadline) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    }
                }
                if (offset + n > data.size()) return false;
                std::memcpy(dst, data.data() + offset, n);
                return true;
            }
        };

        BankSpec bs;
        bs.samples = 16000;  // 64 KiB stereo PCM16 (> 16 KiB prime, <= 128 KiB cap)
        std::vector<int16_t> pcm;
        auto raw = make_bank(bs, &pcm);
        auto bbytes = std::make_shared<BarrierBytes>(raw, std::this_thread::get_id(), 0x3c + 8 + 4096 * 4);
        ClipAudio::set_read_ahead(128 * 1024, 8 << 20, 4 << 20);
        auto bclip = ClipAudio::deferred(
            "barrier-upgrade-sfx", LoadType::Streaming, 2, 44100, bs.samples,
            [bbytes](std::string*, double*) -> std::shared_ptr<Bytes> { return bbytes; }, Codec::PCM16);

        // Prime first (keeps only 4096 frames = 16 KiB in HeadBytes).
        const bool primed_ok = bclip->read(nullptr, nullptr, 4096);
        const bool partial = primed_ok && !bclip->fully_cached() && bclip->needs_play_upgrade();

        // Arm the tail barrier for the streamer's fill of the old stream BEFORE starting playback.
        // Note: mixer.play(s) also queues an async upgrade on loader_, so we check that the clip becomes
        // fully_cached() while the old stream's streamer fill is parked inside the barrier loop, and verify
        // that mixer.render() on this thread NEVER touches BarrierBytes.
        bbytes->block_tail.store(true, std::memory_order_release);
        MixerConfig cfg;
        cfg.rate = 44100;
        cfg.block = 1024;
        cfg.stream_buffer_ms = 500;
        Mixer mixer(cfg);
        Source s;
        s.clip = bclip;
        mixer.play(s);
        // Wait until the streamer's fill of the old stream hits the tail read barrier.
        wait_for([&] { return bbytes->tail_blocked.load(std::memory_order_acquire); });
        // Unblock future tail reads (the streamer is already parked inside the barrier loop) so loader_'s
        // async upgrade completes while the old stream is still stalled mid-fill.
        bbytes->block_tail.store(false, std::memory_order_release);
        wait_for([&] { return bclip->fully_cached(); });
        const bool up_ok = bclip->fully_cached() && bclip->mixer_decodable();
        // Reset mixer_reads right before calling mixer.render() on this thread.
        bbytes->mixer_reads.store(0, std::memory_order_release);
        // Render many blocks on the mixer thread while the old stream is still stalled in the streamer!
        // If Stream::streamer_filled() flipped dynamically to false, mix_voice() would call st.fill() on the
        // mixer thread, racing with streamer_main() and reading from BarrierBytes on mixer_tid.
        std::vector<float> buf(1024 * 2);
        for (int i = 0; i < 20; i++) mixer.render(buf.data(), 1024);
        const bool old_still_streamer = s.stream && s.stream->streamer_filled();
        const int mixer_reads_during_stall = bbytes->mixer_reads.load(std::memory_order_relaxed);
        // Release the streamer barrier and finish rendering cleanly.
        bbytes->release_tail.store(true, std::memory_order_release);
        for (int i = 0; i < 20; i++) {
            mixer.render(buf.data(), 1024);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const int mixer_reads_total = bbytes->mixer_reads.load(std::memory_order_relaxed);
        // A new stream opened now must capture the upgraded snapshot (mixer_decodable -> !streamer_filled).
        Source s2;
        s2.clip = bclip;
        mixer.play(s2);
        wait_for([&] { return s2.stream && s2.stream->opened(); });
        const bool new_is_mixer_decodable = s2.stream && !s2.stream->streamer_filled();
        mixer.stop(s);
        mixer.stop(s2);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        check(partial && up_ok && old_still_streamer && mixer_reads_during_stall == 0 && mixer_reads_total == 0 &&
                  new_is_mixer_decodable,
              "F5e: upgrading clip during active streamer fill keeps old stream on streamer with 0 mixer-thread reads "
              "(partial=%d, up=%d, old_streamer=%d, mixer_reads=%d/%d, new_mixer=%d)",
              int(partial), int(up_ok), int(old_still_streamer), mixer_reads_during_stall, mixer_reads_total,
              int(new_is_mixer_decodable));
    }

    // F5f: Failed upgrades (budget rejection + transient read failure) clear their claim so later plays retry,
    //      and read-ahead accounting balances across old-decoder survival, rollback, and destruction.
    {
        struct FlakyBytes : Bytes {
            std::vector<uint8_t> data;
            std::atomic<bool> fail_tail{false};
            uint64_t tail_threshold = 0;

            FlakyBytes(std::vector<uint8_t> d, uint64_t thresh) : data(std::move(d)), tail_threshold(thresh) {}
            uint64_t size() const override { return data.size(); }
            bool in_memory() const override { return false; }
            bool read(uint64_t offset, void* dst, size_t n) override {
                if (fail_tail.load(std::memory_order_acquire) && offset + n > tail_threshold) return false;
                if (offset + n > data.size()) return false;
                std::memcpy(dst, data.data() + offset, n);
                return true;
            }
        };

        const uint64_t used_before = ClipAudio::read_ahead_used();
        const uint64_t primed_before = ClipAudio::read_ahead_primed();
        BankSpec fs;
        fs.samples = 10000;  // 40 KiB stereo PCM16
        auto fbytes = std::make_shared<FlakyBytes>(make_bank(fs), 0x3c + 8 + 4096 * 4);
        // Tight budget: enough for 16 KiB prime, NOT enough for simultaneous 16 KiB + 40 KiB upgrade.
        ClipAudio::set_read_ahead(64 * 1024, used_before + 32 * 1024, used_before + 32 * 1024);
        auto fclip = ClipAudio::deferred(
            "retry-upgrade-sfx", LoadType::Streaming, 2, 44100, fs.samples,
            [fbytes](std::string*, double*) -> std::shared_ptr<Bytes> { return fbytes; }, Codec::PCM16);
        const bool primed_ok = fclip->read(nullptr, nullptr, 4096);
        const uint64_t primed_bytes = fclip->read_ahead_bytes();
        const uint64_t used_after_prime = ClipAudio::read_ahead_used();
        const uint64_t primed_after_prime = ClipAudio::read_ahead_primed();
        // While budget is too tight, needs_play_upgrade() is false and direct upgrade_read_ahead() fails cleanly.
        const bool no_room_before = !fclip->needs_play_upgrade();
        const bool claim1 = fclip->claim_upgrade();
        const bool fail_budget = !fclip->upgrade_read_ahead();
        const uint64_t used_after_budget_fail = ClipAudio::read_ahead_used();

        // Raise budget, but inject a transient read failure on the tail.
        ClipAudio::set_read_ahead(64 * 1024, used_before + 512 * 1024, used_before + 256 * 1024);
        const bool retryable_after_budget = fclip->needs_play_upgrade();
        fbytes->fail_tail.store(true, std::memory_order_release);
        const bool claim2 = fclip->claim_upgrade();
        const bool fail_io = !fclip->upgrade_read_ahead();
        const uint64_t used_after_io_fail = ClipAudio::read_ahead_used();
        // Immediately after an I/O failure, backoff suppresses instant re-queuing; after 120 ms it becomes eligible again.
        const bool backed_off = !fclip->needs_play_upgrade();
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        fbytes->fail_tail.store(false, std::memory_order_release);
        const bool retryable_after_backoff = fclip->needs_play_upgrade();

        // Hold an old decoder open across the upgrade swap to verify dual-reservation accounting and refund on close.
        bool old_dec_mixer = true;
        auto old_dec = fclip->open(0, &old_dec_mixer);
        const bool claim3 = fclip->claim_upgrade();
        const bool up_ok = fclip->upgrade_read_ahead();
        const uint64_t upgraded_bytes = fclip->read_ahead_bytes();
        const uint64_t used_while_old_lives = ClipAudio::read_ahead_used();
        const uint64_t primed_while_old_lives = ClipAudio::read_ahead_primed();
        old_dec.reset();  // old HeadBytes destructor refunds primed_bytes from both used and primed
        const uint64_t used_after_old_dies = ClipAudio::read_ahead_used();
        const uint64_t primed_after_old_dies = ClipAudio::read_ahead_primed();
        bool new_dec_mixer = false;
        auto new_dec = fclip->open(0, &new_dec_mixer);
        new_dec.reset();
        fclip.reset();  // upgraded HeadBytes destructor refunds upgraded_bytes
        const uint64_t used_after_clip_dies = ClipAudio::read_ahead_used();
        const uint64_t primed_after_clip_dies = ClipAudio::read_ahead_primed();
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);

        check(primed_ok && primed_bytes == 16384 && no_room_before && claim1 && fail_budget &&
                  used_after_budget_fail == used_after_prime && retryable_after_budget && claim2 && fail_io &&
                  used_after_io_fail == used_after_prime && backed_off && retryable_after_backoff &&
                  !old_dec_mixer && claim3 && up_ok && upgraded_bytes == 40000 && new_dec_mixer &&
                  used_while_old_lives == used_before + primed_bytes + upgraded_bytes &&
                  primed_while_old_lives == primed_after_prime &&
                  used_after_old_dies == used_before + upgraded_bytes &&
                  primed_after_old_dies == primed_before &&
                  used_after_clip_dies == used_before && primed_after_clip_dies == primed_before,
              "F5f: failed upgrade retries with backoff and read-ahead accounting balances "
              "(primed=%d/%llu, budget=%d/%d/%d, io=%d/%d/%d/%d, up=%d, dec=%d/%d, acct=%llu/%llu/%llu/%llu)",
              int(primed_ok), (unsigned long long)primed_bytes, int(no_room_before), int(fail_budget),
              int(retryable_after_budget), int(fail_io), int(backed_off), int(retryable_after_backoff),
              int(used_after_io_fail == used_after_prime), int(up_ok), int(old_dec_mixer), int(new_dec_mixer),
              (unsigned long long)(used_while_old_lives - used_before),
              (unsigned long long)(used_after_old_dies - used_before),
              (unsigned long long)(used_after_clip_dies - used_before),
              (unsigned long long)(primed_after_clip_dies - primed_before));
    }
}

void review_tests() {
    std::printf("FSB5 parsing of bad banks:\n");
    {
        std::string why;
        bool r = parses(make_bank({}), &why);
        check(r, "a well-formed stereo bank parses (%s)", why.c_str());
        BankSpec b;
        b.channel_chunk = 9;
        r = parses(make_bank(b), &why);
        check(!r, "a channels chunk of 9 is rejected (%s)", why.c_str());
        b.channel_chunk = 200;
        r = parses(make_bank(b), &why);
        check(!r, "a channels chunk of 200 is rejected (%s)", why.c_str());
        BankSpec v0;
        v0.version0 = true;
        v0.sample_headers = 0;
        std::vector<uint8_t> bank0 = make_bank(v0);
        bank0.resize(0x40);  // nothing past the version-0 header
        Fsb5Sound s;
        std::string err;
        size_t need = 0;
        r = parse_fsb5(bank0.data(), bank0.size(), bank0.size(), s, &err, &need);
        check(!r,
              "a version-0 bank of 0x40 bytes with sample_headers 0 is rejected without reading past it (%s)", err.c_str());
        BankSpec off;
        off.offset = 64;
        off.declared_data = 32;  // the sound starts past the data section
        r = parses(make_bank(off), &why);
        check(!r, "a sound offset past the declared data is rejected (%s)", why.c_str());
        BankSpec big;
        big.declared_data = 1 << 20;  // data section larger than the bank
        r = parses(make_bank(big), &why);
        check(!r, "a data section past the end of the bank is rejected (%s)", why.c_str());
        BankSpec dang;
        dang.dangling_chunk = true;
        r = parses(make_bank(dang), &why);
        check(!r, "an extra-chunk flag with no chunk is rejected (%s)", why.c_str());
        check(!ClipAudio::from_pcm16("x", std::vector<int16_t>(90), 9, 44100) &&
                  !ClipAudio::from_pcm16("x", std::vector<int16_t>(90), 0, 44100),
              "PCM clips with 0 or 9 channels are refused");
        // Eight channels is the most: it loads and downmixes all 8 channels (7.1 SMPTE) to stereo.
        BankSpec eight;
        eight.channels = 8;
        eight.channel_chunk = 8;
        std::vector<int16_t> pcm;
        auto bytes = std::make_shared<MemoryBytes>(make_bank(eight, &pcm));
        auto clip = ClipAudio::load("eight", bytes, LoadType::CompressedInMemory, &err);
        check(clip && clip->channels() == 8, "an 8-channel bank loads");
        if (clip) {
            Rig rig(44100);
            Source src;
            src.clip = clip;
            rig.mixer.play(src);
            rig.run(1024);
            constexpr float kInvSqrt2 = 0.7071067811865475f;
            const float want_l = s16(pcm[5 * 8 + 0]) + kInvSqrt2 * (s16(pcm[5 * 8 + 2]) + s16(pcm[5 * 8 + 4]) + s16(pcm[5 * 8 + 6])) +
                                 0.5f * s16(pcm[5 * 8 + 3]);
            const float want_r = s16(pcm[5 * 8 + 1]) + kInvSqrt2 * (s16(pcm[5 * 8 + 2]) + s16(pcm[5 * 8 + 5]) + s16(pcm[5 * 8 + 7])) +
                                 0.5f * s16(pcm[5 * 8 + 3]);
            check(std::fabs(rig.l(5) - want_l) < 1e-5f && std::fabs(rig.r(5) - want_r) < 1e-5f,
                  "and downmixes all 8 channels (7.1) to stereo");
        }
    }

    std::printf("Underrun of a streamed clip (a disk that falls behind):\n");
    {
        BankSpec spec;
        spec.samples = 60000;
        std::vector<int16_t> pcm;
        auto gated = std::make_shared<GatedBytes>(make_bank(spec, &pcm));
        gated->allowed = 0x3c + 8 + 4096 * 4;  // the header and 4096 frames, the prefill
        std::string err;
        ClipAudio::set_read_ahead(4096, 8 << 20);  // the header alone: the prefill reads the file
        auto clip = ClipAudio::load("gated", gated, LoadType::Streaming, &err);
        ClipAudio::set_read_ahead(32 * 1024, 8 << 20);
        auto loop = ramp_clip("loop", 5000, 44100, 9);
        MixerConfig cfg;
        cfg.rate = 44100;
        cfg.frame_driven = false;
        Mixer m(cfg);
        Source a, b;
        a.clip = clip;
        b.clip = loop;
        b.loop = true;
        m.play(a, Mixer::When::AtDsp, 0.5);                            // frame 22050
        m.play(b, Mixer::When::AtDsp, 0.5 + double(spec.samples) / 44100);  // exactly at a's end
        std::this_thread::sleep_for(std::chrono::milliseconds(100));  // the streamer opens both, well before 0.5 s
        std::vector<float> out(size_t(22050 + 60000 + 10000) * 2);
        int64_t at = 0;
        auto render = [&](int64_t frames, int pace_ms) {
            for (int64_t k = 0; k < frames; k += 1024) {
                m.render(&out[size_t(at) * 2], 1024);
                at += 1024;
                if (pace_ms) std::this_thread::sleep_for(std::chrono::milliseconds(pace_ms));
            }
        };
        render(22528 + 10240, 0);  // a starts at 22050, has 4096 frames, then starves
        gated->open_all = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));  // the streamer catches up
        render(int64_t(out.size() / 2) - at - 1024, 3);  // about 8x real time
        const int64_t s0 = 22050;
        auto clip_l = [&](int64_t f) { return s16(pcm[size_t(2 * f)]); };
        bool head = true, tail = true, silent_gap = true;
        for (int64_t f = 0; f < 4096; f++) head &= out[size_t(2 * (s0 + f))] == clip_l(f);
        for (int64_t f = 4096; f < 10000; f++) silent_gap &= out[size_t(2 * (s0 + f))] == 0;
        for (int64_t f = 20000; f < spec.samples; f++) tail &= out[size_t(2 * (s0 + f))] == clip_l(f);
        check(head && silent_gap, "a plays its prefill, then silence while the stream has nothing");
        check(tail, "after the stream catches up, a plays clip frame t at its output frame s0 + t (no delay)");
        bool join = true;
        for (int64_t f = 0; f < 5000; f++) join &= out[size_t(2 * (s0 + spec.samples + f))] == s16(int(f + 9) % 30000 + 1);
        check(join && out[size_t(2 * (s0 + spec.samples - 1))] == clip_l(spec.samples - 1),
              "the loop scheduled at a's end still joins sample for sample (underruns counted: %llu)",
              (unsigned long long)m.stats().underruns.load());
    }

    first_play_tests();
    first_play_review_tests();
    prime_tests();
    prime_review_tests();
    start_record_tests();
    vorbis_setup_tests();
    audio_review_fixes_tests();

    std::printf("Loop turned off at the boundary:\n");
    {
        Rig rig(44100);
        const int L = 3073;  // after 3 blocks the cursor sits on the last frame, the wrap fetched
        auto c = ramp_clip("c", L, 44100, 0);
        Source s;
        s.clip = c;
        s.loop = true;
        rig.mixer.play(s);
        rig.run(3072);
        rig.mixer.set_loop(s, false);
        rig.run(2048);
        check(rig.l(3072) == s16(3073) && rig.l(3073) == 0 && rig.l(3500) == 0 && !rig.mixer.is_playing(s),
              "1:1: the last frame plays, then the voice ends instead of another pass");
        // Resampled (pitch 0.5: two output frames per clip frame): the half-way sample after the
        // last frame must interpolate toward silence, not toward the next pass's first frame.
        Rig r2(44100);
        const int L2 = 1537;  // output 3072 = clip frame 1536 = the last; the wrap was fetched
        auto c2 = ramp_clip("c2", L2, 44100, 100);
        Source s2;
        s2.clip = c2;
        s2.loop = true;
        s2.pitch = 0.5f;
        r2.mixer.play(s2);
        r2.run(3072);
        r2.mixer.set_loop(s2, false);
        r2.run(1024);
        const float last = s16((L2 - 1 + 100) % 30000 + 1);
        check(r2.l(3072) == last && std::fabs(r2.l(3073) - 0.5f * last) < 1e-6f && r2.l(3074) == 0,
              "pitch 0.5: interpolates from the last frame down to silence, then ends");
        // Turned back on before the end: the pass continues seamlessly.
        Rig r3(44100);
        auto c3 = ramp_clip("c3", L, 44100, 0);
        Source s3;
        s3.clip = c3;
        s3.loop = true;
        r3.mixer.play(s3);
        r3.run(3072);
        r3.mixer.set_loop(s3, false);
        r3.mixer.set_loop(s3, true);
        r3.run(1024);
        check(r3.l(3072) == s16(3073) && r3.l(3073) == s16(1) && r3.l(3074) == s16(2), "loop off and on again: wraps normally");
    }

    std::printf("Voice stealing by audibility:\n");
    {
        Rig rig(44100, 2, 2);
        auto c = ramp_clip("c", 20000, 44100, 0);
        Source muted, quiet1, quiet2;
        for (Source* s : {&muted, &quiet1, &quiet2}) s->clip = c;
        muted.loop = true;
        muted.mute = true;
        muted.volume = 1.0f;
        quiet1.volume = quiet2.volume = 0.5f;
        rig.mixer.play(muted);
        rig.mixer.play(quiet1);
        rig.mixer.play(quiet2);
        rig.run(1024);
        check(std::fabs(rig.l(100) - s16(101)) < 1e-6f, "two audible voices at 0.5 get the 2 real voices (sum = the clip)");
        check(!rig.mixer.is_playing(muted) && rig.mixer.is_playing(quiet1) && rig.mixer.is_playing(quiet2),
              "past the voice limit the muted loop is the one stopped, not an audible voice");
    }

    std::printf("AudioListener.pause (Unity: dspTime frozen, scheduled sounds frozen, ignoreListenerPause plays):\n");
    {
        Rig rig(44100);
        auto c = ramp_clip("c", 20000, 44100, 0);
        Source paused_src, menu, later;
        paused_src.clip = menu.clip = later.clip = c;
        menu.ignore_listener_pause = true;
        rig.mixer.play(paused_src);
        rig.run(1024);
        const double t0 = rig.mixer.dsp_time();
        rig.mixer.play(later, Mixer::When::AtDsp, t0 + 2048.0 / 44100);  // due 2048 frames from now
        rig.mixer.set_listener_pause(true);
        rig.mixer.play(menu);
        rig.run(4096);
        check(rig.mixer.dsp_time() == t0, "dspTime does not move while paused");
        check(rig.l(1024 + 100) == s16(101), "the ignoreListenerPause source plays (alone)");
        rig.mixer.set_listener_pause(false);
        rig.run(4096);
        const int64_t back = 1024 + 4096;
        check(rig.l(back) == s16(1025) + s16(4097), "the paused source resumes where it stopped (with the menu sound)");
        check(rig.l(back + 2047) == s16(1024 + 2047 + 1) + s16(4096 + 2047 + 1) &&
                  rig.l(back + 2048) == s16(1024 + 2048 + 1) + s16(4096 + 2048 + 1) + s16(1),
              "the scheduled sound starts 2048 frames of unpaused time later, as Unity documents");
    }

    std::printf("Device loss (fake WASAPI port):\n");
    for (auto fail : {FakePort::Padding, FakePort::GetBuffer, FakePort::ReleaseBuffer, FakePort::NoEvents}) {
        static const char* names[] = {"", "GetCurrentPadding", "GetBuffer", "ReleaseBuffer", "no device events"};
        MixerConfig cfg;
        cfg.rate = 44100;
        cfg.frame_driven = false;
        Mixer m(cfg);
        FakePort port;
        port.fail = fail;
        std::atomic<bool> quit{false};
        bool fell_back = false;
        std::thread t([&] { fell_back = run_device_loop(m, quit, port); });
        std::this_thread::sleep_for(std::chrono::milliseconds(fail == FakePort::NoEvents ? 800 : 300));
        const int calls = port.calls.load();
        const int64_t c1 = m.dsp_frames();
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        const int64_t c2 = m.dsp_frames();
        quit = true;
        t.join();
        check(fell_back && port.calls.load() == calls && c2 - c1 > 44100 / 10,
              "%s fails: the loop falls back to the wall clock and dspTime keeps advancing (+%lld frames in 200 ms)",
              names[fail], (long long)(c2 - c1));
    }
}

int mixtest() {
    std::printf("PlayScheduled intro then loop, as T2D's Audio.playIntroLoopChannels:\n");
    for (int rate : {44100, 48000}) {
        const int clip_rate = 44100;
        const int64_t L = 100003, Lloop = 50021;
        Rig rig(rate);
        rig.run(4096);  // the clock is somewhere
        auto intro = ramp_clip("intro", int(L), clip_rate, 0);
        auto loop = ramp_clip("loop", int(Lloop), clip_rate, 7);
        auto intro_s = sine_clip("intro sine", 0, L, clip_rate, 441.3);
        auto loop_s = sine_clip("loop sine", L, Lloop, clip_rate, 441.3);
        const bool exact = rate == clip_rate;
        Source a, b;
        a.clip = exact ? intro : intro_s;
        b.clip = exact ? loop : loop_s;
        b.loop = true;
        const double dsp = rig.mixer.dsp_time();
        const float length = float(double(L) / clip_rate);  // AudioClip.length is a float
        rig.mixer.play(a, Mixer::When::AtDsp, dsp + 0.5);
        rig.mixer.play(b, Mixer::When::AtDsp, double(length) + (dsp + 0.5));
        check(rig.mixer.is_playing(a) && rig.mixer.is_playing(b), "%d Hz: isPlaying is true for scheduled sources", rate);
        const int64_t base = int64_t(rig.out.size() / 2);
        const int64_t s0 = std::llround((dsp + 0.5) * rate);
        const int64_t join = std::llround((double(length) + dsp + 0.5) * rate);
        rig.run(int64_t(double(L + 2 * Lloop) * rate / clip_rate) + rate);
        (void)base;
        if (exact) {
            int64_t bad = 0;
            for (int64_t i = 0; i < L; i++)
                if (rig.l(s0 + i) != s16((int(i) % 30000) + 1) || rig.r(s0 + i) != -s16((int(i) % 30000) + 1)) bad++;
            check(bad == 0 && rig.l(s0 - 1) == 0, "44100 Hz: intro starts at dsp frame %lld exactly, all %lld frames bit-exact",
                  (long long)s0, (long long)L);
            check(join == s0 + L, "44100 Hz: loop scheduled at frame %lld = intro start + %lld", (long long)join,
                  (long long)(join - s0));
            for (int64_t i = 0; i < 2 * Lloop; i++)
                if (rig.l(join + i) != s16(int((i % Lloop + 7) % 30000) + 1)) bad++;
            check(bad == 0, "44100 Hz: loop follows with no gap or overlap, and wraps bit-exactly twice");
        } else {
            // Resampled: compare with the ideal continuous sine at the output rate.
            double worst = 0;
            int64_t span = int64_t(double(L + Lloop) * rate / clip_rate) - 4;
            for (int64_t i = 4; i < span; i++) {
                double t = double(i) / rate;
                double ideal = std::sin(2 * kPi * 441.3 * t) * 16000.0 / 32768.0;
                worst = std::max(worst, std::fabs(double(rig.l(s0 + i)) - ideal));
            }
            double at_join = 0;
            for (int64_t i = join - s0 - 8; i < join - s0 + 8; i++) {
                double ideal = std::sin(2 * kPi * 441.3 * double(i) / rate) * 16000.0 / 32768.0;
                at_join = std::max(at_join, std::fabs(double(rig.l(s0 + i)) - ideal));
            }
            check(worst < 0.01 && at_join < 0.01,
                  "48000 Hz: intro+loop match one continuous sine within %.4f (%.4f around the join at +%lld)", worst,
                  at_join, (long long)(join - s0));
        }
        check(!rig.mixer.is_playing(a) && rig.mixer.is_playing(b), "%d Hz: intro ended (isPlaying false), loop plays", rate);
    }

    std::printf("Play, isPlaying, Stop, time:\n");
    {
        Rig rig(44100);
        auto c = ramp_clip("c", 5000, 44100, 100);
        Source s;
        s.clip = c;
        check(!rig.mixer.is_playing(s), "not playing before Play");
        rig.mixer.play(s);
        check(rig.mixer.is_playing(s), "isPlaying right after Play, before any mixing");
        rig.run(1024);
        check(rig.l(0) == s16(101) && rig.l(1023) == s16(1124), "Play starts on the next block, first sample exact");
        rig.run(4096);
        check(!rig.mixer.is_playing(s), "isPlaying false after the clip ended");
        check(rig.l(4999) == s16(5100) && rig.l(5000) == 0, "last sample at frame 4999, silence after");
        rig.mixer.set_position(s, 2000);  // time while stopped: where the next Play starts
        rig.mixer.play(s);
        rig.run(1024);
        check(rig.l(5120) == s16(2101), "time set before Play: starts at frame 2000");
        rig.mixer.stop(s);
        check(!rig.mixer.is_playing(s), "isPlaying false right after Stop");
        rig.run(1024);
        check(rig.l(6144) == 0 && rig.l(7167) == 0, "Stop silences from the next block");
    }

    std::printf("PlayOneShot:\n");
    {
        Rig rig(44100);
        auto c = ramp_clip("c", 3000, 44100, 0);
        Source s;
        rig.mixer.play_one_shot(s, c, 0.5f);
        check(rig.mixer.is_playing(s), "isPlaying true for a queued one-shot");
        rig.mixer.play_one_shot(s, c, 0.5f);
        rig.run(1024);
        check(std::fabs(rig.l(10) - s16(11)) < 1e-6f, "two one-shots at 0.5 sum to the clip");
        check(rig.mixer.is_playing(s), "isPlaying true while one-shots play");
        rig.mixer.stop(s);
        check(!rig.mixer.is_playing(s), "Stop() stops one-shots (isPlaying false at once)");
        rig.run(1024);
        check(rig.l(1100) == 0, "and silences them");
        rig.mixer.play_one_shot(s, c, 1.0f);
        rig.run(4096);
        check(!rig.mixer.is_playing(s), "isPlaying false after a one-shot ends");
    }

    std::printf("Pause, loop, volume, pan, listener, scheduled end, PlayDelayed:\n");
    {
        Rig rig(44100);
        auto c = ramp_clip("c", 1000, 44100, 0);
        Source s;
        s.clip = c;
        s.loop = true;
        rig.mixer.play(s);
        rig.run(1024);
        check(rig.l(999) == s16(1000) && rig.l(1000) == s16(1), "loop wraps from the last frame to the first");
        rig.mixer.pause(s);
        check(!rig.mixer.is_playing(s), "isPlaying false while paused");
        rig.run(1024);
        check(rig.l(1500) == 0, "paused: silent");
        rig.mixer.unpause(s);
        rig.run(1024);
        check(rig.l(2048) == s16(25), "unpause resumes where it paused (frame 24 of the loop)");
        s.volume = 0.5f;
        s.pan = 1.0f;
        rig.mixer.update_params(s);
        rig.run(1024);
        check(rig.l(3072 + 100) == 0 && std::fabs(rig.r(3072 + 100) + 0.5f * s16((3072 + 100 - 1024) % 1000 + 1)) < 1e-6f,
              "pan 1 silences the left, volume 0.5 halves the right (after the ramp)");
        rig.mixer.set_listener_volume(0.0f);
        rig.run(1024);
        check(rig.r(4096 + 200) == 0, "AudioListener.volume 0 silences the mix");
        rig.mixer.set_listener_volume(1.0f);
        rig.mixer.set_scheduled_end(s, double(6000) / 44100);
        rig.run(4096);
        check(rig.r(5999) != 0 && rig.r(6000) == 0 && !rig.mixer.is_playing(s),
              "SetScheduledEndTime stops at the exact frame, isPlaying false");
        Source d;
        d.clip = c;
        const int64_t now = rig.mixer.dsp_frames();
        rig.mixer.play(d, Mixer::When::AfterSeconds, 0.01);
        rig.run(2048);
        const int64_t at = now + 441;
        check(rig.l(at - 1) == 0 && rig.l(at) == s16(1), "PlayDelayed(0.01) starts 441 frames after the call");
    }

    std::printf("Voice limits:\n");
    {
        Rig rig(44100, 4, 6);
        auto c = ramp_clip("c", 20000, 44100, 0);
        std::vector<Source> s(8);
        for (int i = 0; i < 8; i++) {
            s[i].clip = c;
            s[i].priority = i < 2 ? 0 : 128;
            rig.mixer.play(s[i]);
        }
        rig.run(1024);
        check(std::fabs(rig.l(100) - 4 * s16(101)) < 1e-5f, "4 real voices sound, the rest are virtual");
        int playing = 0;
        for (auto& x : s) playing += rig.mixer.is_playing(x);
        check(playing == 6, "past 6 virtual voices the lowest stop: %d of 8 still playing", playing);
        check(rig.mixer.is_playing(s[0]) && rig.mixer.is_playing(s[1]), "priority 0 voices kept");
    }

    std::printf("Streams fed by a decoder thread (real-time mode):\n");
    {
        MixerConfig cfg;
        cfg.rate = 44100;
        cfg.frame_driven = false;
        Mixer m(cfg);
        auto c = ramp_clip("c", 200000, 44100, 3);
        Source s;
        s.clip = c;
        m.play(s);
        // The streamer opens the voice's stream (a Play reads nothing itself): once it has, the mixer fills it.
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        std::vector<float> out(200000 * 2 + 4096);
        for (int at = 0; at < 200000; at += 512) m.render(&out[size_t(at) * 2], 512);
        int64_t bad = 0;
        for (int64_t i = 0; i < 199000; i++)
            if (out[size_t(2 * i)] != s16(int((i + 3) % 30000) + 1)) bad++;
        check(bad == 0, "in-memory clip plays bit-exactly with the mixer filling its own stream");
    }
    review_tests();
    std::printf("%s: %d failure(s)\n", g_failures ? "FAILED" : "passed", g_failures);
    return g_failures ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    Args a;
    if (argc < 2) {
        std::fprintf(stderr, "usage: radical-audio census|list|decode|ogg|seektest|mixtest [<data dir>] [options]\n");
        return 2;
    }
    a.cmd = argv[1];
    int i = 2;
    if (a.cmd != "mixtest") {
        if (argc < 3) return 2;
        a.data_dir = argv[2];
        i = 3;
    }
    for (; i < argc; i++) {
        std::string k = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (k == "--schemas") a.schemas = next();
        else if (k == "--clip") a.clip = next();
        else if (k == "--out") a.out = next();
        else if (k == "--from") a.from = std::atoll(next().c_str());
        else if (k == "--load-type") a.load_type = std::atoi(next().c_str());
        else {
            std::fprintf(stderr, "unknown option %s\n", k.c_str());
            return 2;
        }
    }
    if (a.cmd == "mixtest") return mixtest();
    Data d;
    if (!d.open(a)) return 1;
    if (a.cmd == "census") return census(d);
    if (a.cmd == "list") return list(d);
    if (a.cmd == "decode") return decode(d, a);
    if (a.cmd == "ogg") return ogg(d, a);
    if (a.cmd == "seektest") return seektest(d, a);
    if (a.cmd == "streamtest") return streamtest(d, a);
    std::fprintf(stderr, "unknown command %s\n", a.cmd.c_str());
    return 2;
}
