// radical-audio: CLI inspection and decoding checks for the audio engine (runtime/audio).
// Writes nothing outside the paths it is given; point those at work/.
// (Unit and regression tests for the mixer, streamer, and priming live under tests/audio/ in ctest.)
//
//   radical-audio census <data dir> [--schemas <dir>]
//       every AudioClip in the asset files (resources.assets, sharedassets*): codec, load type, channels,
//       rate, Vorbis setup CRCs
//   radical-audio list <data dir> [--schemas <dir>]
//       one line per clip: <file>:<path id>, name, codec, load type, channels, rate, samples, m_Length
//
// --clip takes a clip's name or path id, or either qualified by its file (`sharedassets3.assets:Footstep`,
// `resources.assets:1234`). Path ids and names repeat across files: a bare one that matches clips in more than
// one place is refused with the qualified names to choose from.
//   radical-audio decode <data dir> --clip <name> --out <file.f32> [--from <frame>] [--load-type <n>]
//       decodes a clip (as the engine loads it) to raw interleaved float32
//   radical-audio ogg <data dir> --clip <name> --out <file.ogg>
//       rewraps a Vorbis clip as Ogg Vorbis with the rebuilt headers, for an independent decoder
//   radical-audio seektest <data dir> --clip <name>
//       decodes from every Vorbis seek point and from other frames, compared with a full decode
//   radical-audio streamtest <data dir> --clip <name>
//       plays a clip through the real-time mixer and its streamer thread; the mix must equal the decode
#include <vorbis/codec.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "audio/clip.h"
#include "audio/decoder.h"
#include "audio/fsb5.h"
#include "audio/mixer.h"
#include "core/log.h"
#include "serialize/asset_db.h"
#include "serialize/classes.h"
#include "serialize/io.h"

using namespace radical;
using namespace radical::audio;
namespace ser = radical::serialize;
namespace u = radical::serialize::unity;

namespace {

struct Args {
    std::string cmd, data_dir, schemas = "work/typetrees", clip, out;
    int64_t from = 0;
    int load_type = -1;
};

struct ClipInfo {
    std::string file;  // the serialized file it is in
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
        // The asset files (resources.assets, every scene's sharedassets and their externals), not the scenes.
        if (db->discover_shared() == 0) {
            std::fprintf(stderr, "cannot open the asset files in %s\n", a.data_dir.c_str());
            return false;
        }
        for (ser::SerializedFile* f : db->files()) {
            for (const ser::ObjectInfo& o : f->objects()) {
                if (f->object_class_id(o) != u::AudioClip::kClassId) continue;
                ClipInfo ci{f->name(), o.path_id, {}};
                if (db->load_into(ser::ObjectHandle{f, &o}, u::AudioClip::kFields, &ci.clip)) clips.push_back(ci);
            }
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

    // A clip by name or path id, optionally "<file>:" first; null (with the reason on stderr) when there is none,
    // or when a bare name or id matches more than one clip.
    const ClipInfo* find(const std::string& key) const {
        auto matches = [](const ClipInfo& c, const std::string& k) {
            return c.clip.name == k || std::to_string(c.path_id) == k;
        };
        std::vector<const ClipInfo*> found;
        const size_t colon = key.find(':');
        if (colon != std::string::npos) {
            const std::string file = key.substr(0, colon), rest = key.substr(colon + 1);
            for (const ClipInfo& c : clips)
                if (c.file == file && matches(c, rest)) found.push_back(&c);
        }
        if (found.empty())  // unqualified, or a name that itself has a colon
            for (const ClipInfo& c : clips)
                if (matches(c, key)) found.push_back(&c);
        if (found.empty()) {
            std::fprintf(stderr, "no AudioClip '%s'\n", key.c_str());
            return nullptr;
        }
        if (found.size() > 1) {
            std::fprintf(stderr, "'%s' is ambiguous; qualify it with its file:\n", key.c_str());
            for (const ClipInfo* c : found)
                std::fprintf(stderr, "  %s:%lld (%s)\n", c->file.c_str(), (long long)c->path_id, c->clip.name.c_str());
            return nullptr;
        }
        return found[0];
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
        std::printf("%s:%lld\t%s\t%s\t%s\t%d\t%d\t%lld\t%.9g\t%08x\n", c.file.c_str(), (long long)c.path_id,
                    c.clip.name.c_str(),
                    ok ? codec_name(s.codec) : "?", load_type_name(c.clip.load_type), ok ? s.channels : 0,
                    ok ? s.rate : 0, ok ? (long long)s.samples : -1LL, double(c.clip.length), s.vorbis_crc);
    }
    return 0;
}

std::shared_ptr<ClipAudio> load_clip(Data& d, const Args& a, const ClipInfo** info = nullptr) {
    const ClipInfo* c = d.find(a.clip);
    if (!c) return nullptr;  // find said why
    if (info) *info = c;
    std::string err;
    auto bank = d.bank(c->clip);
    LoadType lt = LoadType(a.load_type >= 0 ? a.load_type : c->clip.load_type);
    auto clip = bank ? ClipAudio::load(c->clip.name, bank, lt, &err) : nullptr;
    if (!clip) std::fprintf(stderr, "cannot load '%s': %s\n", a.clip.c_str(), err.c_str());
    return clip;
}

int decode(Data& d, const Args& a) {
    if (a.out.empty()) {
        std::fprintf(stderr, "decode requires --out <file>\n");
        return 2;
    }
    auto clip = load_clip(d, a);
    if (!clip) return 1;
    auto dec = clip->open(a.from);
    if (!dec) return 1;
    std::FILE* f = std::fopen(a.out.c_str(), "wb");
    if (!f) {
        std::fprintf(stderr, "cannot open %s for writing\n", a.out.c_str());
        return 1;
    }
    std::vector<float> buf(4096 * size_t(clip->channels()));
    int64_t total = 0;
    bool write_ok = true;
    for (int64_t n; (n = dec->read(buf.data(), 4096)) > 0; total += n) {
        if (std::fwrite(buf.data(), sizeof(float) * size_t(clip->channels()), size_t(n), f) != size_t(n)) {
            write_ok = false;
            break;
        }
    }
    if (std::fclose(f) != 0) write_ok = false;
    if (!write_ok) {
        std::fprintf(stderr, "failed to write %s\n", a.out.c_str());
        return 1;
    }
    std::printf("%s: %s %s, %d ch, %d Hz, %lld frames decoded from %lld (length %lld)%s\n", clip->name().c_str(),
                codec_name(clip->codec()), load_type_name(int(clip->load_type())), clip->channels(), clip->rate(),
                (long long)total, (long long)a.from, (long long)clip->length(), dec->failed() ? " DECODE ERROR" : "");
    return dec->failed() ? 1 : 0;
}

int ogg(Data& d, const Args& a) {
    if (a.out.empty()) {
        std::fprintf(stderr, "ogg requires --out <file>\n");
        return 2;
    }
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
    if (!bank) return 1;
    std::vector<uint8_t> data(size_t(s.data_size));
    if (!bank->read(s.data_offset, data.data(), data.size())) return 1;

    std::FILE* f = std::fopen(a.out.c_str(), "wb");
    if (!f) {
        std::fprintf(stderr, "cannot open %s for writing\n", a.out.c_str());
        return 1;
    }
    vorbis_info vi;
    vorbis_comment vc;
    ogg_stream_state os;
    vorbis_info_init(&vi);
    vorbis_comment_init(&vc);
    ogg_stream_init(&os, 1);
    struct OggGuard {
        std::FILE* f;
        ogg_stream_state* os;
        vorbis_comment* vc;
        vorbis_info* vi;
        ~OggGuard() {
            if (f) std::fclose(f);
            ogg_stream_clear(os);
            vorbis_comment_clear(vc);
            vorbis_info_clear(vi);
        }
    } guard{f, &os, &vc, &vi};

    bool write_ok = true;
    auto flush = [&](bool force) {
        ogg_page og;
        while (force ? ogg_stream_flush(&os, &og) : ogg_stream_pageout(&os, &og)) {
            if (std::fwrite(og.header, 1, size_t(og.header_len), guard.f) != size_t(og.header_len) ||
                std::fwrite(og.body, 1, size_t(og.body_len), guard.f) != size_t(og.body_len)) {
                write_ok = false;
            }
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
    std::FILE* to_close = guard.f;
    guard.f = nullptr;
    if (std::fclose(to_close) != 0) write_ok = false;
    if (!write_ok) {
        std::fprintf(stderr, "failed to write %s\n", a.out.c_str());
        return 1;
    }
    std::printf("%s: %zu packets, granule %lld, header samples %lld, setup at quality %.2f\n", c->clip.name.c_str(),
                packets.size(), (long long)granule, (long long)s.samples, double(h->quality));
    return 0;
}

bool decode_all(const ClipAudio& clip, int64_t from, std::vector<float>& out) {
    out.clear();
    const int ch = clip.channels();
    if (ch <= 0 || from < 0) return false;
    auto d = clip.open(from);
    if (!d) return false;
    std::vector<float> buf(4096 * size_t(ch));
    for (;;) {
        const int64_t n = d->read(buf.data(), 4096);
        if (n < 0 || d->failed()) return false;
        if (n == 0) break;
        out.insert(out.end(), buf.begin(), buf.begin() + n * ch);
    }
    return !d->failed();
}

// Matches Mixer::Voice::pull() stereo mapping / ITU-R BS.775 downmix.
void downmix_frame_to_stereo(const float* f, int ch, float& l, float& r) {
    constexpr float kInvSqrt2 = 0.7071067811865475f;
    switch (ch) {
        case 1:
            l = f[0];
            r = f[0];
            break;
        case 2:
            l = f[0];
            r = f[1];
            break;
        case 3:
            l = f[0] + kInvSqrt2 * f[2];
            r = f[1] + kInvSqrt2 * f[2];
            break;
        case 4:
            l = f[0] + kInvSqrt2 * f[2];
            r = f[1] + kInvSqrt2 * f[3];
            break;
        case 5:
            l = f[0] + kInvSqrt2 * (f[2] + f[3]);
            r = f[1] + kInvSqrt2 * (f[2] + f[4]);
            break;
        case 6:
            l = f[0] + kInvSqrt2 * (f[2] + f[4]);
            r = f[1] + kInvSqrt2 * (f[2] + f[5]);
            break;
        case 7:
            l = f[0] + kInvSqrt2 * (f[2] + f[4] + f[5]);
            r = f[1] + kInvSqrt2 * (f[2] + f[4] + f[6]);
            break;
        case 8:
            l = f[0] + kInvSqrt2 * (f[2] + f[4] + f[6]);
            r = f[1] + kInvSqrt2 * (f[2] + f[5] + f[7]);
            break;
        default:
            l = f[0];
            r = ch >= 2 ? f[1] : f[0];
            break;
    }
}

int seektest(Data& d, const Args& a) {
    const ClipInfo* ci = nullptr;
    auto clip = load_clip(d, a, &ci);
    if (!clip || !ci) return 1;
    Fsb5Sound s;
    d.header(ci->clip, s);
    const int ch = clip->channels();
    if (ch <= 0 || clip->length() < 0) {
        std::fprintf(stderr, "invalid format (%d ch, %lld frames) for '%s'\n", ch, (long long)clip->length(),
                     a.clip.c_str());
        return 1;
    }
    std::vector<float> full;
    if (!decode_all(*clip, 0, full)) {
        std::fprintf(stderr, "full decode failed for '%s'\n", a.clip.c_str());
        return 1;
    }
    const int64_t total_frames = int64_t(full.size() / size_t(ch));
    if (total_frames != clip->length()) {
        std::fprintf(stderr, "full decode returned %lld frames for '%s' (expected %lld)\n", (long long)total_frames,
                     a.clip.c_str(), (long long)clip->length());
        return 1;
    }
    std::vector<int64_t> points;
    for (const auto& e : s.vorbis_seek) points.push_back(e.sample), points.push_back(e.sample + 777);
    for (int i = 1; i < 8; i++) points.push_back(clip->length() * i / 8 + 13);
    int bad = 0;
    double worst = 0;
    for (int64_t p : points) {
        if (p < 0 || p >= clip->length()) continue;
        if (p >= total_frames) {
            std::fprintf(stderr, "'%s': seek point %lld past decoded length %lld\n", a.clip.c_str(), (long long)p,
                         (long long)total_frames);
            bad++;
            continue;
        }
        const int64_t expected = std::min<int64_t>(2048, total_frames - p);
        auto dec = clip->open(p);
        if (!dec) {
            std::fprintf(stderr, "cannot open '%s' at frame %lld\n", a.clip.c_str(), (long long)p);
            bad++;
            continue;
        }
        std::vector<float> buf(size_t(expected) * size_t(ch));
        int64_t got = 0;
        while (got < expected) {
            const int64_t n = dec->read(buf.data() + size_t(got) * size_t(ch), expected - got);
            if (n <= 0 || dec->failed()) break;
            got += n;
        }
        if (dec->failed() || got != expected) {
            std::fprintf(stderr, "'%s' at frame %lld: decoded %lld of %lld expected frames%s\n", a.clip.c_str(),
                         (long long)p, (long long)got, (long long)expected, dec->failed() ? " (decode error)" : "");
            bad++;
            continue;
        }
        double diff = 0;
        for (int64_t i = 0; i < got * ch; i++) {
            const size_t idx = size_t(p) * size_t(ch) + size_t(i);
            diff = std::max(diff, double(std::fabs(buf[size_t(i)] - full[idx])));
        }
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
    const int ch = clip->channels();
    const int64_t frames = clip->length();
    if (ch <= 0 || frames < 0) {
        std::fprintf(stderr, "invalid format (%d ch, %lld frames) for '%s'\n", ch, (long long)frames, a.clip.c_str());
        return 1;
    }
    std::vector<float> full;
    if (!decode_all(*clip, 0, full) || (frames > 0 && full.empty())) {
        std::fprintf(stderr, "cannot decode '%s'\n", a.clip.c_str());
        return 1;
    }
    MixerConfig cfg;
    cfg.rate = clip->rate();
    cfg.frame_driven = false;
    Mixer m(cfg);
    Source s;
    s.clip = clip;
    m.play(s);
    if (!s.stream) {
        std::fprintf(stderr, "streamtest: '%s' did not create a stream\n", a.clip.c_str());
        return 1;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    bool is_opened = false, is_failed = false;
    for (;;) {
        s.stream->state_snapshot(is_opened, is_failed);
        if (is_opened || is_failed) break;
        if (std::chrono::steady_clock::now() >= deadline) {
            std::fprintf(stderr, "streamtest: timed out waiting for '%s' to open\n", a.clip.c_str());
            std::fflush(stdout);
            std::fflush(stderr);
            std::_Exit(1);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (is_failed || !is_opened) {
        std::fprintf(stderr, "streamtest: failed to open '%s'\n", a.clip.c_str());
        return 1;
    }
    std::vector<float> out(size_t(frames + 4096) * 2);
    for (int64_t at = 0; at < frames; at += 1024) {
        m.render(&out[size_t(at) * 2], 1024);
        std::this_thread::sleep_for(std::chrono::microseconds(5000));
    }
    const size_t decoded_samples = std::min<size_t>(full.size(), size_t(frames) * size_t(ch));
    const int64_t decoded_frames = int64_t(decoded_samples / size_t(ch));
    std::vector<float> expected(size_t(frames) * 2, 0.0f);
    for (int64_t f = 0; f < frames; f++) {
        if (f < decoded_frames)
            downmix_frame_to_stereo(&full[size_t(f) * size_t(ch)], ch, expected[size_t(f) * 2],
                                    expected[size_t(f) * 2 + 1]);
    }
    // Apply the same 0 dBFS stereo-linked output peak limiter as Mixer::mix_block so loud surround clips match.
    float limiter_attenuation = 0.0f;
    const float limiter_release = cfg.rate > 0 ? std::exp(-1.0f / (0.100f * float(cfg.rate))) : 0.0f;
    for (int64_t at = 0; at < frames;) {
        const int chunk = int(std::min<int64_t>(frames - at, 1024));
        apply_output_limiter(&expected[size_t(at) * 2], chunk, limiter_attenuation, limiter_release);
        at += chunk;
    }
    double worst = 0;
    for (int64_t i = 0; i < frames * 2; i++) {
        worst = std::max(worst, double(std::fabs(out[size_t(i)] - expected[size_t(i)])));
    }
    const auto& st = m.stats();
    std::printf("%s: streamed %lld frames (%d ch) from %s in real time: %llu underruns, max |mix - decode| %.3g, isPlaying after %d\n",
                clip->name().c_str(), (long long)frames, ch, clip->in_memory() ? "memory" : "the file",
                (unsigned long long)st.underruns.load(), worst, int(m.is_playing(s)));
    return worst == 0 && st.underruns.load() == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    Args a;
    if (argc < 3) {
        std::fprintf(stderr, "usage: radical-audio census|list|decode|ogg|seektest|streamtest <data dir> [options]\n");
        return 2;
    }
    a.cmd = argv[1];
    a.data_dir = argv[2];
    for (int i = 3; i < argc; i++) {
        std::string k = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "option %s requires a value\n", k.c_str());
                std::exit(2);
            }
            return argv[++i];
        };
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
    if (a.cmd != "census" && a.cmd != "list" && a.cmd != "decode" && a.cmd != "ogg" && a.cmd != "seektest" &&
        a.cmd != "streamtest") {
        std::fprintf(stderr, "unknown command %s\n", a.cmd.c_str());
        return 2;
    }
    if ((a.cmd == "decode" || a.cmd == "ogg") && a.out.empty()) {
        std::fprintf(stderr, "%s requires --out <file>\n", a.cmd.c_str());
        return 2;
    }
    Data d;
    if (!d.open(a)) return 1;
    if (a.cmd == "census") return census(d);
    if (a.cmd == "list") return list(d);
    if (a.cmd == "decode") return decode(d, a);
    if (a.cmd == "ogg") return ogg(d, a);
    if (a.cmd == "seektest") return seektest(d, a);
    return streamtest(d, a);
}
