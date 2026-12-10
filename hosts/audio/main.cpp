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
