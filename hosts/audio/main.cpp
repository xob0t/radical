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
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>
#include <chrono>
#include <thread>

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
        std::vector<float> out(200000 * 2 + 4096);
        for (int at = 0; at < 200000; at += 512) m.render(&out[size_t(at) * 2], 512);
        int64_t bad = 0;
        for (int64_t i = 0; i < 199000; i++)
            if (out[size_t(2 * i)] != s16(int((i + 3) % 30000) + 1)) bad++;
        check(bad == 0, "in-memory clip plays bit-exactly with the mixer filling its own stream");
    }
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
