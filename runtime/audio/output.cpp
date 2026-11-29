#include "audio/output.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include "audio/mixer.h"
#include "core/log.h"

namespace radical::audio {

namespace {

// Mixes on the wall clock: keeps one block ahead of real time, like a device would ask.
template <class Sink>
void run_paced(Mixer& mixer, const std::atomic<bool>& quit, Sink&& sink) {
    const int block = mixer.config().block;
    const int rate = mixer.rate();
    std::vector<float> buf(size_t(block) * 2);
    const auto start = std::chrono::steady_clock::now();
    int64_t rendered = 0;
    while (!quit.load()) {
        const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        const int64_t due = int64_t(elapsed * rate) + block;
        while (rendered < due && !quit.load()) {
            mixer.render(buf.data(), block);
            sink(buf.data(), block);
            rendered += block;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

class NullOutput : public Output {
public:
    bool open(int&) override { return true; }
    void run(Mixer& mixer, const std::atomic<bool>& quit) override {
        run_paced(mixer, quit, [](const float*, int) {});
    }
    const char* name() const override { return "null"; }
};

class WavOutput : public Output {
public:
    explicit WavOutput(std::string path) : path_(std::move(path)) {}
    ~WavOutput() override { close(); }

    bool open(int& rate) override {
        f_ = std::fopen(path_.c_str(), "wb");
        if (!f_) {
            RERROR("audio", "cannot write %s", path_.c_str());
            return false;
        }
        rate_ = rate;
        header();
        return true;
    }
    void run(Mixer& mixer, const std::atomic<bool>& quit) override {
        run_paced(mixer, quit, [this](const float* p, int n) { write(p, n); });
    }
    void write(const float* frames, int count) override {
        if (!f_ || count <= 0) return;
        std::fwrite(frames, sizeof(float) * 2, size_t(count), f_);
        frames_ += uint64_t(count);
        // Keep the header current about once a second, so a run that dies leaves a valid file.
        if (frames_ - last_header_ >= uint64_t(rate_)) {
            last_header_ = frames_;
            header();
            std::fseek(f_, 0, SEEK_END);
        }
    }
    void close() override {
        if (!f_) return;
        header();
        std::fclose(f_);
        f_ = nullptr;
        RLOG("audio", "wav: wrote %s, %llu frames (%.3f s) at %d Hz, stereo float32", path_.c_str(),
             (unsigned long long)frames_, double(frames_) / rate_, rate_);
    }
    const char* name() const override { return "wav"; }

private:
    void header() {
        auto u32 = [](uint8_t* p, uint32_t v) { std::memcpy(p, &v, 4); };
        auto u16 = [](uint8_t* p, uint16_t v) { std::memcpy(p, &v, 2); };
        uint8_t h[58] = {};
        const uint32_t data = uint32_t(frames_ * 8);
        std::memcpy(h, "RIFF", 4);
        u32(h + 4, 50 + data);
        std::memcpy(h + 8, "WAVEfmt ", 8);
        u32(h + 16, 18);
        u16(h + 20, 3);  // WAVE_FORMAT_IEEE_FLOAT
        u16(h + 22, 2);
        u32(h + 24, uint32_t(rate_));
        u32(h + 28, uint32_t(rate_) * 8);
        u16(h + 32, 8);
        u16(h + 34, 32);
        u16(h + 36, 0);  // cbSize
        std::memcpy(h + 38, "fact", 4);
        u32(h + 42, 4);
        u32(h + 46, uint32_t(frames_));
        std::memcpy(h + 50, "data", 4);
        u32(h + 54, data);
        std::fseek(f_, 0, SEEK_SET);
        std::fwrite(h, 1, sizeof(h), f_);
    }

    std::string path_;
    std::FILE* f_ = nullptr;
    int rate_ = 48000;
    uint64_t frames_ = 0, last_header_ = 0;
};

}  // namespace

std::unique_ptr<Output> make_null_output() { return std::make_unique<NullOutput>(); }
std::unique_ptr<Output> make_wav_output(const std::string& path) { return std::make_unique<WavOutput>(path); }

#ifndef _WIN32
std::unique_ptr<Output> make_device_output(bool) { return nullptr; }
#endif

}  // namespace radical::audio
