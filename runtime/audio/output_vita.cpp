// The Vita's audio device: one sceAudioOut main port, 48 kHz stereo, 16-bit.
//
// sceAudioOutOutput blocks until the port can take the next grain, so the output's thread is
// paced by the hardware, as WASAPI's event is on PC. The port holds one grain besides the one playing, so a grain
// is all the slack the thread has. The grain is therefore the mixer's DSP block (AudioManager's; 1024 frames,
// 21.3 ms, by default): each grain is one mix_block, and a block that is slow to mix, or a thread that runs late,
// has a whole block's time before the device runs dry. The mixer's float output is clamped to
// 16 bits: T2D's mix peaks at 1.1 to 2.3 times full scale (xob0t/t2d-radical: docs/coverage.md), and without the
// clamp those samples would wrap around instead of clipping.
#include <psp2/audioout.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#include <algorithm>
#include <cmath>
#include <vector>

#include "audio/mixer.h"
#include "audio/output.h"
#include "core/log.h"

namespace radical::audio {

namespace {

constexpr int kHardwareRate = 48000;
constexpr int kMinGrain = 256, kMaxGrain = 4096;  // frames per output call; sceAudioOut wants multiples of 64

int grain_for(int block) {
    const int g = std::min(kMaxGrain, std::max(kMinGrain, block));
    return g / 64 * 64;
}

inline int16_t float_to_s16(float sample, uint64_t& clipped) {
    const float raw = sample * 32767.0f;
    // A clip is a sample that would round outside s16; the output limiter's ceiling (1.0 -> 32767) is not one.
    if (raw > 32767.5f || raw < -32768.5f) clipped++;
    const float v = std::min(32767.0f, std::max(-32768.0f, raw));
    return int16_t(std::lrintf(v));
}

class VitaOutput : public Output {
public:
    VitaOutput(bool silent, int block) : silent_(silent), grain_(grain_for(block)) {}
    ~VitaOutput() override { close(); }

    bool open(int& rate) override {
        // SCE_AUDIO_OUT_PORT_TYPE_MAIN requires 48000 Hz on PS Vita hardware (other rates fail with
        // SCE_AUDIO_OUT_ERROR_INVALID_SAMPLE_FREQ = 0x80260008). When the caller asks for <= 24 kHz
        // (e.g. RADICAL_AUDIO_RATE=24000), mix at 24 kHz and 2x linear-upsample into the 48 kHz
        // main port to halve mixer DSP CPU without losing main-port routing.
        upsample2x_ = (rate > 0 && rate <= kHardwareRate / 2);
        mix_rate_ = upsample2x_ ? (kHardwareRate / 2) : kHardwareRate;
        if (!open_port()) return false;
        rate = mix_rate_;
        RLOG("audio", "sceAudioOut main port %d: %d Hz stereo%s, %d-frame grain (%.1f ms)%s", port_, kHardwareRate,
             upsample2x_ ? " (mixing 24000 Hz, 2x upsample)" : "", grain_, grain_ * 1000.0 / kHardwareRate,
             silent_ ? ", silent" : "");
        return true;
    }

    void run(Mixer& mixer, const std::atomic<bool>& quit) override {
        const int hw_grain = grain_;
        const int mix_frames = upsample2x_ ? (hw_grain / 2) : hw_grain;
        std::vector<float> mix(size_t(mix_frames) * 2);
        std::vector<int16_t> out[2] = {std::vector<int16_t>(size_t(hw_grain) * 2),
                                       std::vector<int16_t>(size_t(hw_grain) * 2)};
        int which = 0;
        float prev_l = 0.0f, prev_r = 0.0f;
        // Gaps (output.h, note_gap): a grain handed over after the port's queue, as it stood when the last one was
        // taken (sceAudioOutGetRestSample then), would have played out. The listener heard silence for that long.
        // (The rest read again just before a grain says nothing: on a console it reads 0 for most grains that come
        // in time.)
        SceUInt64 last_return = 0, drained_at = 0;
        while (!quit.load(std::memory_order_relaxed)) {
            const SceUInt64 t_mix = sceKernelGetProcessTimeWide();
            mixer.render(mix.data(), mix_frames);
            note_mix(double(sceKernelGetProcessTimeWide() - t_mix) / 1e6);
            int16_t* o = out[which].data();
            if (silent_) {
                std::fill(o, o + hw_grain * 2, int16_t(0));
            } else if (upsample2x_) {
                for (int i = 0; i < mix_frames; i++) {
                    const float cur_l = mix[size_t(i) * 2];
                    const float cur_r = mix[size_t(i) * 2 + 1];
                    const size_t dst = size_t(i) * 4;
                    o[dst] = float_to_s16(0.5f * (prev_l + cur_l), clipped_);
                    o[dst + 1] = float_to_s16(0.5f * (prev_r + cur_r), clipped_);
                    o[dst + 2] = float_to_s16(cur_l, clipped_);
                    o[dst + 3] = float_to_s16(cur_r, clipped_);
                    prev_l = cur_l;
                    prev_r = cur_r;
                }
            } else {
                for (int i = 0; i < hw_grain * 2; i++) {
                    o[i] = float_to_s16(mix[size_t(i)], clipped_);
                }
            }
            if (last_return != 0) {
                const SceUInt64 t = sceKernelGetProcessTimeWide();
                note_grain(double(t - last_return) / 1e6);
                if (t > drained_at) {
                    gaps_++;
                    note_gap(double(t - drained_at) / 1e6);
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
                last_return = 0;
                if (!reopened) {
                    RERROR_NOWAIT("audio", "sceAudioOut is gone: mixing on the wall clock (no sound) from now on");
                    make_null_output()->run(mixer, quit);
                    return;
                }
                continue;  // this grain is lost; the next one goes to the new port
            }
            last_return = sceKernelGetProcessTimeWide();
            const int rest = sceAudioOutGetRestSample(port_);
            drained_at = last_return + SceUInt64(rest > 0 ? rest : 0) * 1000000u / kHardwareRate;
            which ^= 1;
            frames_ += uint64_t(hw_grain);
        }
        if (port_ >= 0) sceAudioOutOutput(port_, nullptr);  // waits for what's queued
    }

    void close() override {
        if (port_ < 0) return;
        sceAudioOutReleasePort(port_);
        RLOG_NOWAIT("audio", "sceAudioOut: %llu frames played, %llu samples clamped to 16 bits, %llu grains after the port ran dry",
                    (unsigned long long)frames_, (unsigned long long)clipped_, (unsigned long long)gaps_);
        port_ = -1;
    }

    const char* name() const override { return "sceAudioOut"; }

private:
    bool open_port() {
        port_ = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, grain_, kHardwareRate, SCE_AUDIO_OUT_MODE_STEREO);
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
    bool upsample2x_ = false;
    int grain_;
    int mix_rate_ = kHardwareRate;
    int port_ = -1;
    uint64_t frames_ = 0, clipped_ = 0, gaps_ = 0;
};

}  // namespace

std::unique_ptr<Output> make_device_output(bool silent, int block) { return std::make_unique<VitaOutput>(silent, block); }

}  // namespace radical::audio
