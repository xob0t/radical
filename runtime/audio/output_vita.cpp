// The Vita's audio device: one sceAudioOut main port, 48 kHz stereo, 16-bit.
//
// sceAudioOutOutput blocks until the port can take the next grain, so the output's thread is
// paced by the hardware, as WASAPI's event is on PC. The mixer's float output is clamped to
// 16 bits: T2D's mix peaks at 1.1 to 2.3 times full scale (xob0t/t2d-radical: docs/coverage.md), and without the
// clamp those samples would wrap around instead of clipping.
#include <psp2/audioout.h>
#include <psp2/kernel/threadmgr.h>

#include <algorithm>
#include <cmath>
#include <vector>

#include "audio/mixer.h"
#include "audio/output.h"
#include "core/log.h"

namespace radical::audio {

namespace {

constexpr int kRate = 48000;
constexpr int kGrain = 256;  // frames per output call: 5.3 ms

class VitaOutput : public Output {
public:
    explicit VitaOutput(bool silent) : silent_(silent) {}
    ~VitaOutput() override { close(); }

    bool open(int& rate) override {
        if (!open_port()) return false;
        rate = kRate;
        RLOG("audio", "sceAudioOut main port %d: %d Hz stereo, %d-frame grain (%.1f ms)%s", port_, kRate, kGrain,
             kGrain * 1000.0 / kRate, silent_ ? ", silent" : "");
        return true;
    }

    void run(Mixer& mixer, const std::atomic<bool>& quit) override {
        std::vector<float> mix(size_t(kGrain) * 2);
        std::vector<int16_t> out[2] = {std::vector<int16_t>(size_t(kGrain) * 2), std::vector<int16_t>(size_t(kGrain) * 2)};
        int which = 0;
        while (!quit.load(std::memory_order_relaxed)) {
            mixer.render(mix.data(), kGrain);
            int16_t* o = out[which].data();
            if (silent_) {
                std::fill(o, o + kGrain * 2, int16_t(0));
            } else {
                for (int i = 0; i < kGrain * 2; i++) {
                    float v = mix[size_t(i)] * 32767.0f;
                    v = std::min(32767.0f, std::max(-32768.0f, v));
                    o[i] = int16_t(std::lrintf(v));
                    if (v >= 32767.0f || v <= -32768.0f) clipped_++;
                }
            }
            // Two buffers: the port may still read the one queued last.
            int r = sceAudioOutOutput(port_, o);
            if (r < 0) {
                // The port is reopened (a few tries); if that fails, the mix goes on on the wall
                // clock, as the null output, so the mixer and dspTime never stop.
                RERROR_NOWAIT("audio", "sceAudioOutOutput failed: 0x%08x; reopening the port", unsigned(r));
                close();
                bool reopened = false;
                for (int tries = 0; tries < 3 && !reopened && !quit.load(std::memory_order_relaxed); tries++) {
                    sceKernelDelayThread(20000);
                    reopened = open_port();
                }
                if (!reopened) {
                    RERROR_NOWAIT("audio", "sceAudioOut is gone: mixing on the wall clock (no sound) from now on");
                    make_null_output()->run(mixer, quit);
                    return;
                }
                continue;  // this grain is lost; the next one goes to the new port
            }
            which ^= 1;
            frames_ += kGrain;
        }
        if (port_ >= 0) sceAudioOutOutput(port_, nullptr);  // waits for what's queued
    }

    void close() override {
        if (port_ < 0) return;
        sceAudioOutReleasePort(port_);
        RLOG_NOWAIT("audio", "sceAudioOut: %llu frames played, %llu samples clamped to 16 bits", (unsigned long long)frames_,
             (unsigned long long)clipped_);
        port_ = -1;
    }

    const char* name() const override { return "sceAudioOut"; }

private:
    bool open_port() {
        port_ = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, kGrain, kRate, SCE_AUDIO_OUT_MODE_STEREO);
        if (port_ < 0) {
            RERROR_NOWAIT("audio", "sceAudioOutOpenPort failed: 0x%08x", unsigned(port_));
            port_ = -1;
            return false;
        }
        int vol[2] = {SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB};
        sceAudioOutSetVolume(port_, SceAudioOutChannelFlag(SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH), vol);
        return true;
    }

    bool silent_;
    int port_ = -1;
    uint64_t frames_ = 0, clipped_ = 0;
};

}  // namespace

std::unique_ptr<Output> make_device_output(bool silent) { return std::make_unique<VitaOutput>(silent); }

}  // namespace radical::audio
