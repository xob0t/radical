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
#include <cstdint>
#include <vector>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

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

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
// Converts 4 floats to clamped, rounded int16_t samples using ARMv7 NEON, accumulating per-lane clip
// counts into clip_acc. ARMv7 NEON lacks vcvtnq_s32_f32, so adding copysign(0.5f, clamped) before
// truncating vcvtq_s32_f32 rounds half-away-from-zero (vs std::lrintf's round-half-to-even, <=1 LSB
// at exact half-integers). NaNs convert to 0 (safe silence) via ARMv7 VCVT.S32.F32, +/-inf and
// out-of-range values clamp to [-32768, 32767], and vqmovn_s32 guarantees int16_t never wraps around.
inline int16x4_t float4_to_s16x4(float32x4_t sample, uint32x4_t& clip_acc) {
    const float32x4_t vscale = vdupq_n_f32(32767.0f);
    const float32x4_t vclip_hi = vdupq_n_f32(32767.5f);
    const float32x4_t vclip_lo = vdupq_n_f32(-32768.5f);
    const float32x4_t vmax_val = vdupq_n_f32(32767.0f);
    const float32x4_t vmin_val = vdupq_n_f32(-32768.0f);
    const float32x4_t vhalf = vdupq_n_f32(0.5f);
    const uint32x4_t vsign_mask = vdupq_n_u32(0x80000000u);

    const float32x4_t raw = vmulq_f32(sample, vscale);
    const uint32x4_t clipped = vorrq_u32(vcgtq_f32(raw, vclip_hi), vcltq_f32(raw, vclip_lo));
    clip_acc = vsubq_u32(clip_acc, clipped);
    const float32x4_t clamped = vminq_f32(vmax_val, vmaxq_f32(vmin_val, raw));
    const float32x4_t rounded = vaddq_f32(clamped, vbslq_f32(vsign_mask, clamped, vhalf));
    return vqmovn_s32(vcvtq_s32_f32(rounded));
}
#endif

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
        // Gaps (output.h, VitaGapTracker): detect grains handed over after the port genuinely ran dry,
        // filtering out stale sceAudioOutGetRestSample() readings where sceAudioOutOutput() still blocks
        // waiting on already-queued audio.
        VitaGapTracker tracker(hw_grain, kHardwareRate);
        while (!quit.load(std::memory_order_relaxed)) {
            const SceUInt64 t_mix = sceKernelGetProcessTimeWide();
            mixer.render(mix.data(), mix_frames);
            note_mix(double(sceKernelGetProcessTimeWide() - t_mix) / 1e6);
            int16_t* o = out[which].data();
            if (silent_) {
                std::fill(o, o + hw_grain * 2, int16_t(0));
            } else if (upsample2x_) {
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
                int i = 0;
                uint32x4_t clip_acc = vdupq_n_u32(0);
                const float prev_init[4] = {0.0f, 0.0f, prev_l, prev_r};
                float32x4_t prev_vec = vld1q_f32(prev_init);
                for (; i + 4 <= mix_frames; i += 4) {
                    const float* src = mix.data() + size_t(i) * 2;
                    const float32x4_t cur0 = vld1q_f32(src);
                    const float32x4_t cur1 = vld1q_f32(src + 4);
                    const float32x4_t p0 = vextq_f32(prev_vec, cur0, 2);
                    const float32x4_t p1 = vextq_f32(cur0, cur1, 2);
                    prev_vec = cur1;
                    const float32x4_t mid0 = vmulq_n_f32(vaddq_f32(p0, cur0), 0.5f);
                    const float32x4_t mid1 = vmulq_n_f32(vaddq_f32(p1, cur1), 0.5f);
                    const float32x4_t out0 = vcombine_f32(vget_low_f32(mid0), vget_low_f32(cur0));
                    const float32x4_t out1 = vcombine_f32(vget_high_f32(mid0), vget_high_f32(cur0));
                    const float32x4_t out2 = vcombine_f32(vget_low_f32(mid1), vget_low_f32(cur1));
                    const float32x4_t out3 = vcombine_f32(vget_high_f32(mid1), vget_high_f32(cur1));
                    int16_t* dst = o + size_t(i) * 4;
                    vst1q_s16(dst, vcombine_s16(float4_to_s16x4(out0, clip_acc), float4_to_s16x4(out1, clip_acc)));
                    vst1q_s16(dst + 8, vcombine_s16(float4_to_s16x4(out2, clip_acc), float4_to_s16x4(out3, clip_acc)));
                }
                if (i > 0) {
                    prev_l = mix[size_t(i - 1) * 2];
                    prev_r = mix[size_t(i - 1) * 2 + 1];
                }
                uint32_t clip_lanes[4];
                vst1q_u32(clip_lanes, clip_acc);
                clipped_ += uint64_t(clip_lanes[0]) + uint64_t(clip_lanes[1]) + uint64_t(clip_lanes[2]) +
                            uint64_t(clip_lanes[3]);
                for (; i < mix_frames; i++) {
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
#else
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
#endif
            } else {
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
                const int total = hw_grain * 2;
                int i = 0;
                uint32x4_t clip_acc = vdupq_n_u32(0);
                for (; i + 8 <= total; i += 8) {
                    const int16x4_t lo = float4_to_s16x4(vld1q_f32(mix.data() + i), clip_acc);
                    const int16x4_t hi = float4_to_s16x4(vld1q_f32(mix.data() + i + 4), clip_acc);
                    vst1q_s16(o + i, vcombine_s16(lo, hi));
                }
                uint32_t clip_lanes[4];
                vst1q_u32(clip_lanes, clip_acc);
                clipped_ += uint64_t(clip_lanes[0]) + uint64_t(clip_lanes[1]) + uint64_t(clip_lanes[2]) +
                            uint64_t(clip_lanes[3]);
                for (; i < total; i++) {
                    o[i] = float_to_s16(mix[size_t(i)], clipped_);
                }
#else
                for (int i = 0; i < hw_grain * 2; i++) {
                    o[i] = float_to_s16(mix[size_t(i)], clipped_);
                }
#endif
            }
            const SceUInt64 t_before = sceKernelGetProcessTimeWide();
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
                tracker.reset();
                if (!reopened) {
                    RERROR_NOWAIT("audio", "sceAudioOut is gone: mixing on the wall clock (no sound) from now on");
                    make_null_output()->run(mixer, quit);
                    return;
                }
                continue;  // this grain is lost; the next one goes to the new port
            }
            const SceUInt64 t_after = sceKernelGetProcessTimeWide();
            const int rest = sceAudioOutGetRestSample(port_);
            const VitaGapTracker::GrainResult gr = tracker.on_output(t_before, t_after, rest, kHardwareRate);
            if (gr.has_prev) {
                note_grain(gr.grain_interval_seconds);
                if (gr.is_gap) {
                    gaps_++;
                    note_gap(gr.gap_seconds);
                }
            }
            stale_rest_ = tracker.stale_rest_events;
            min_stale_rest_ = tracker.min_stale_rest_samples;
            which ^= 1;
            frames_ += uint64_t(hw_grain);
        }
        if (port_ >= 0) sceAudioOutOutput(port_, nullptr);  // waits for what's queued
    }

    void close() override {
        if (port_ < 0) return;
        sceAudioOutReleasePort(port_);
        if (stale_rest_ > 0) {
            RLOG_NOWAIT("audio",
                        "sceAudioOut: %llu frames played, %llu samples clamped to 16 bits, %llu grains after the port "
                        "ran dry (%llu stale rest readings, min %llu samples)",
                        (unsigned long long)frames_, (unsigned long long)clipped_, (unsigned long long)gaps_,
                        (unsigned long long)stale_rest_, (unsigned long long)min_stale_rest_);
        } else {
            RLOG_NOWAIT("audio",
                        "sceAudioOut: %llu frames played, %llu samples clamped to 16 bits, %llu grains after the port "
                        "ran dry",
                        (unsigned long long)frames_, (unsigned long long)clipped_, (unsigned long long)gaps_);
        }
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
    uint64_t frames_ = 0, clipped_ = 0, gaps_ = 0, stale_rest_ = 0, min_stale_rest_ = UINT64_MAX;
};

}  // namespace

std::unique_ptr<Output> make_device_output(bool silent, int block) { return std::make_unique<VitaOutput>(silent, block); }

}  // namespace radical::audio
