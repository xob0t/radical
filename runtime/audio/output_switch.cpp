// libnx audout takes page-aligned signed 16-bit stereo. Keep two pages in flight so the
// next one plays while the mixer refills the one the service just released.
#include <switch.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "audio/output.h"
#include "core/log.h"

namespace radical::audio {
namespace {

constexpr uint32_t kFrames = 1024;  // one 4 KiB page, 21.3 ms at 48 kHz

class SwitchOutput final : public Output, private DevicePort {
public:
    explicit SwitchOutput(bool silent) : silent_(silent) {}
    ~SwitchOutput() override { close(); }

    bool open(int& rate) override {
        Result rc = audoutInitialize();
        if (R_FAILED(rc)) {
            RWARN("audio", "audoutInitialize failed (0x%x)", unsigned(rc));
            return false;
        }
        initialized_ = true;
        if (audoutGetSampleRate() != 48000 || audoutGetChannelCount() != 2 || audoutGetPcmFormat() != PcmFormat_Int16) {
            RWARN("audio", "audout requires 48000 Hz stereo PCM16");
            close();
            return false;
        }
        for (unsigned i = 0; i < 2; ++i) {
            pages_[i] = {};
            pages_[i].buffer = samples_[i];
            pages_[i].buffer_size = pages_[i].data_size = sizeof samples_[i];
        }
        rc = audoutStartAudioOut();
        if (R_FAILED(rc)) {
            RWARN("audio", "audoutStartAudioOut failed (0x%x)", unsigned(rc));
            close();
            return false;
        }
        started_ = true;
        submitted_ = 0;
        rate = 48000;
        return true;
    }

    void run(Mixer& mixer, const std::atomic<bool>& quit) override { run_device_loop(mixer, quit, *this); }

    void close() override {
        if (started_) audoutStopAudioOut();
        if (initialized_) audoutExit();
        started_ = initialized_ = false;
    }

    const char* name() const override { return silent_ ? "audout-silent" : "audout"; }

private:
    bool wait(int timeout_ms) override {
        if (submitted_ < 2) {
            next_ = &pages_[submitted_++];
            return true;
        }
        next_ = nullptr;
        uint32_t count = 0;
        // libnx gives GetReleasedAudioOutBuffer one pointer-sized output slot.
        // It checks for another ready page before waiting on the next call.
        const Result rc = audoutWaitPlayFinish(&next_, &count, uint64_t(timeout_ms) * 1000000);
        if (rc == KERNELRESULT(TimedOut)) return false;
        if (R_FAILED(rc)) {
            std::snprintf(error_, sizeof error_, "audoutWaitPlayFinish (0x%x)", unsigned(rc));
            next_ = nullptr;  // report device loss through free_frames
            return true;
        }
        if (!count) return false;
        if (next_ != &pages_[0] && next_ != &pages_[1]) {
            std::snprintf(error_, sizeof error_, "audout released an unknown buffer");
            next_ = nullptr;
        }
        return true;
    }

    Status free_frames(uint32_t& frames) override {
        frames = kFrames;
        return next_ ? Status::Ok : Status::Lost;
    }

    Status begin(uint32_t, void*& buffer) override {
        buffer = next_->buffer;
        return Status::Ok;
    }

    void convert(const float* stereo, void* buffer, uint32_t frames) override {
        auto* out = static_cast<int16_t*>(buffer);
        if (silent_) {
            std::memset(out, 0, frames * 2 * sizeof(*out));
            return;
        }
        for (uint32_t i = 0; i < frames * 2; ++i) {
            const float v = std::clamp(stereo[i] * 32767.0f, -32768.0f, 32767.0f);
            out[i] = std::isnan(v) ? 0 : int16_t(std::lrintf(v));
        }
    }

    Status end(uint32_t) override {
        const Result rc = audoutAppendAudioOutBuffer(next_);
        if (R_SUCCEEDED(rc)) return Status::Ok;
        std::snprintf(error_, sizeof error_, "audoutAppendAudioOutBuffer (0x%x)", unsigned(rc));
        return Status::Lost;
    }

    const char* last_error() const override { return error_; }

    bool silent_, initialized_ = false, started_ = false;
    unsigned submitted_ = 0;
    char error_[80]{};
    AudioOutBuffer pages_[2]{};
    AudioOutBuffer* next_ = nullptr;
    alignas(0x1000) int16_t samples_[2][kFrames * 2];
};

}  // namespace

std::unique_ptr<Output> make_device_output(bool silent, int) { return std::make_unique<SwitchOutput>(silent); }

}  // namespace radical::audio
