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

}  // namespace

bool run_device_loop(Mixer& mixer, const std::atomic<bool>& quit, DevicePort& port) {
    std::vector<float> mix;
    int silent_waits = 0, retries = 0;
    auto fall_back = [&](const char* why) {
        RERROR_NOWAIT("audio", "device lost: %s; mixing on the wall clock instead", why);
        make_null_output()->run(mixer, quit);
        return true;
    };
    while (!quit.load()) {
        if (!port.wait(100)) {
            // A device that stops asking would stop the clock with it.
            if (++silent_waits >= 5) return fall_back("no request for 500 ms");
            continue;
        }
        silent_waits = 0;
        uint32_t frames = 0;
        if (port.free_frames(frames) == DevicePort::Status::Lost) return fall_back(port.last_error());
        if (frames == 0) continue;
        void* buffer = nullptr;
        const DevicePort::Status got = port.begin(frames, buffer);
        if (got == DevicePort::Status::Lost) return fall_back(port.last_error());
        if (got == DevicePort::Status::Retry) {
            if (++retries >= 50) return fall_back("the buffer kept failing");
            continue;
        }
        retries = 0;
        mix.resize(size_t(frames) * 2);
        mixer.render(mix.data(), int(frames));
        port.convert(mix.data(), buffer, frames);
        if (port.end(frames) == DevicePort::Status::Lost) return fall_back(port.last_error());
    }
    return false;
}

namespace {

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
        if (!header()) {
            RERROR("audio", "cannot write %s", path_.c_str());
            std::fclose(f_);
            f_ = nullptr;
            return false;
        }
        return true;
    }
    void run(Mixer& mixer, const std::atomic<bool>& quit) override {
        run_paced(mixer, quit, [this](const float* p, int n) { write(p, n); });
    }
    void write(const float* frames, int count) override {
        if (!f_ || failed_ || count <= 0) return;
        const size_t wrote = std::fwrite(frames, sizeof(float) * 2, size_t(count), f_);
        frames_ += uint64_t(wrote);  // only what reached the file
        if (wrote != size_t(count)) return capture_failed("short write");
        // Keep the header current about once a second, so a run that dies leaves a valid file.
        if (frames_ - last_header_ >= uint64_t(rate_)) {
            last_header_ = frames_;
            if (!header() || std::fseek(f_, 0, SEEK_END) != 0) return capture_failed("cannot update the header");
        }
    }
    void close() override {
        if (!f_) return;
        const bool ok = !failed_ && header() && std::fflush(f_) == 0;
        if (std::fclose(f_) != 0 || !ok) {
            if (!failed_) capture_failed("cannot finish the file");
        }
        f_ = nullptr;
        if (failed_)
            RERROR("audio", "wav: capture to %s FAILED (%s) after %llu frames; the file is incomplete", path_.c_str(),
                   reason_.c_str(), (unsigned long long)frames_);
        else
            RLOG("audio", "wav: wrote %s, %llu frames (%.3f s) at %d Hz, stereo float32", path_.c_str(),
                 (unsigned long long)frames_, double(frames_) / rate_, rate_);
    }
    const char* name() const override { return "wav"; }

private:
    // The capture stops on the first error; the mixer and its clock go on.
    void capture_failed(const char* why) {
        if (failed_) return;
        failed_ = true;
        reason_ = why;
        RERROR_NOWAIT("audio", "wav: %s on %s after %llu frames; capture stopped, mixing goes on", why, path_.c_str(),
               (unsigned long long)frames_);
    }

    bool header() {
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
        return std::fseek(f_, 0, SEEK_SET) == 0 && std::fwrite(h, 1, sizeof(h), f_) == sizeof(h);
    }

    std::string path_;
    std::FILE* f_ = nullptr;
    int rate_ = 48000;
    uint64_t frames_ = 0, last_header_ = 0;
    bool failed_ = false;
    std::string reason_;
};

}  // namespace

std::unique_ptr<Output> make_null_output() { return std::make_unique<NullOutput>(); }
std::unique_ptr<Output> make_wav_output(const std::string& path) { return std::make_unique<WavOutput>(path); }

#if !defined(_WIN32) && !defined(__vita__)
std::unique_ptr<Output> make_device_output(bool) { return nullptr; }
#endif

}  // namespace radical::audio
