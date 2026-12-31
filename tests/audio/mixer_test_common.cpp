// Shared test fixture implementations and thread-local heap-allocation tracking for audio tests.
#include "mixer_test_common.h"

namespace radical::audio_test {

int g_failures = 0;
thread_local bool g_track_heap = false;
thread_local uint64_t g_heap_allocs = 0;
thread_local uint64_t g_heap_frees = 0;

void check(bool ok, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::printf("%s ", ok ? "  ok  " : "  FAIL");
    std::vprintf(fmt, ap);
    std::printf("\n");
    va_end(ap);
    if (!ok) g_failures++;
}

int finish_suite(const char* name) {
    std::printf("%s: %s (%d failure(s))\n", name, g_failures ? "FAILED" : "passed", g_failures);
    return g_failures ? 1 : 0;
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

std::vector<uint8_t> make_bank(const BankSpec& b, std::vector<int16_t>* pcm_out) {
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
    static std::mutex cache_mu;
    static std::map<std::pair<int64_t, int64_t>, std::vector<uint8_t>> cache;
    {
        std::lock_guard<std::mutex> lock(cache_mu);
        auto it = cache.find({samples, loud});
        if (it != cache.end()) {
            if (samples_out) *samples_out = samples;
            return it->second;
        }
    }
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
    {
        std::lock_guard<std::mutex> lock(cache_mu);
        cache.emplace(std::make_pair(samples, loud), bank);
    }
    if (samples_out) *samples_out = samples;
    return bank;
}

bool parses(const std::vector<uint8_t>& bank, std::string* why) {
    Fsb5Sound s;
    std::string err;
    bool ok = parse_fsb5(bank.data(), bank.size(), bank.size(), s, &err);
    if (why) *why = ok ? "ok" : err;
    return ok;
}

// Waits (up to 5 s, wall-clock steady_clock deadline) until `done`, for the worker threads.
// Yields briefly before sleeping so fast worker completions return immediately without hitting OS timer ticks.
bool wait_for(const std::function<bool()>& done) {
    const auto start = std::chrono::steady_clock::now();
    const auto spin_until = start + std::chrono::milliseconds(4);
    const auto deadline = start + std::chrono::seconds(5);
    while (!done()) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) return false;
        if (now < spin_until)
            std::this_thread::yield();
        else
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

// Renders in real time (a block of 1024 frames at 44.1 kHz every ~23 ms) as a device would.
void run_realtime(RtRig& rig, int64_t frames) {
    auto next = std::chrono::steady_clock::now();
    for (int64_t k = 0; k < frames; k += 1024) {
        size_t at = rig.out.size();
        rig.out.resize(at + 1024 * 2);
        rig.mixer.render(&rig.out[at], 1024);
        rig.mixer.collect();
        const auto now = std::chrono::steady_clock::now();
        next += std::chrono::microseconds(23220);
        // If OS scheduling stalled this thread, do not burst-drain the ring buffer to catch up.
        if (next < now) next = now + std::chrono::microseconds(23220);
        std::this_thread::sleep_until(next);
    }
}

// Renders one block now, then keeps the real-time pace (a block of 1024 frames at 44.1 kHz every ~23 ms).
void render_block(RtRig& rig) {
    size_t at = rig.out.size();
    rig.out.resize(at + 1024 * 2);
    rig.mixer.render(&rig.out[at], 1024);
    rig.mixer.collect();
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

}  // namespace radical::audio_test

__attribute__((noinline)) void* operator new(size_t n) {
    if (radical::audio_test::g_track_heap) radical::audio_test::g_heap_allocs++;
    void* p = std::malloc(n ? n : 1);
    if (!p) throw std::bad_alloc();
    return p;
}
__attribute__((noinline)) void* operator new[](size_t n) {
    if (radical::audio_test::g_track_heap) radical::audio_test::g_heap_allocs++;
    void* p = std::malloc(n ? n : 1);
    if (!p) throw std::bad_alloc();
    return p;
}
__attribute__((noinline)) void operator delete(void* p) noexcept {
    if (p && radical::audio_test::g_track_heap) radical::audio_test::g_heap_frees++;
    std::free(p);
}
__attribute__((noinline)) void operator delete(void* p, size_t) noexcept {
    if (p && radical::audio_test::g_track_heap) radical::audio_test::g_heap_frees++;
    std::free(p);
}
__attribute__((noinline)) void operator delete[](void* p) noexcept {
    if (p && radical::audio_test::g_track_heap) radical::audio_test::g_heap_frees++;
    std::free(p);
}
__attribute__((noinline)) void operator delete[](void* p, size_t) noexcept {
    if (p && radical::audio_test::g_track_heap) radical::audio_test::g_heap_frees++;
    std::free(p);
}
