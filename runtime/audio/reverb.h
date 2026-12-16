// A bus reverb with the parameters of FMOD's SFX Reverb DSP, which Unity's AudioMixer "SFX Reverb" effect also has
// (Unity's mixer runs on FMOD): early reflections from a tapped pre-delay, a late reverb from an 8-line feedback delay
// network (FDN) with frequency-dependent decay, and the effect's wet filters (low shelf, high cut).
//
// It is not FMOD's algorithm, whose code isn't public: it follows the parameters' documented meaning (decay time to
// -60 dB, the high-frequency decay ratio at the HF reference, early/late delays and mix, diffusion and density, wet
// and dry levels). Its levels, mix law, wet filters and late delay were matched against FMOD's SFX Reverb DSP on its
// own (the same noise burst through both, reverb.cpp) on a stereo bus; FMOD's on a 5.1 bus gives about 3 dB less once
// downmixed to stereo, which a port with 5.1 buses accounts for in the wet level.
//
// Memory is allocated when a Reverb is made (the main thread); configure, clear and process allocate nothing and run
// on the mixer thread. Portable C++.
#pragma once

#include <cstdint>
#include <memory>

namespace radical::audio {

struct ReverbParams {
    float decay_ms = 1500.0f;          // [100, 20000] ms to -60 dB (at low frequencies)
    float early_delay_ms = 20.0f;      // [0, 300] ms from the input to the first early reflection
    float late_delay_ms = 40.0f;       // [0, 100] ms from the first early reflection to the late reverb
    float hf_reference_hz = 5000.0f;   // [20, 20000] Hz the HF decay ratio applies at
    float hf_decay_ratio = 50.0f;      // [10, 100] % of decay_ms the high frequencies take
    float diffusion = 100.0f;          // [10, 100] % echo density in the late reverb
    float density = 100.0f;            // [10, 100] % modal density in the late reverb
    float low_shelf_hz = 250.0f;       // [20, 1000] Hz corner of the wet low shelf
    float low_shelf_gain_db = 0.0f;    // [-36, 12] dB
    float high_cut_hz = 20000.0f;      // [20, 20000] Hz cutoff of the wet low-pass
    float early_late_mix = 50.0f;      // [0, 100] %: 0 = early reflections only, 100 = late reverb only
    float wet_db = -6.0f;              // [-80, 20] dB
    float dry_db = 0.0f;               // [-80, 20] dB

    // Unity's mixer has independent levels instead of early_late_mix. The default keeps the port DSP mix law.
    bool independent_levels = false;
    float reflections_db = 0.0f;
    float late_db = 0.0f;
};

class Reverb {
public:
    static constexpr int kLines = 8;

    // Sizes its delays for `rate` and for pre-delays up to the larger of `p`'s and 50 ms. Allocates. `off`: no tank,
    // only the dry level (nothing allocated, no tail), the mixer's choice for slow CPUs (MixerConfig::reverbs_off).
    Reverb(int rate, const ReverbParams& p, bool off = false);
    ~Reverb();
    Reverb(const Reverb&) = delete;
    Reverb& operator=(const Reverb&) = delete;

    // New parameters; the delay lines keep what they hold (a snapshot changing the wet level doesn't cut the tail).
    void configure(const ReverbParams& p);
    // Empties the delay lines and filters.
    void clear();
    // In place on `n` interleaved stereo frames: dry * input + wet * reverb(input).
    void process(float* stereo, int n);
    // The tank still sounds: the input was non-silent within the pre-delay and the longest line, or the last output
    // was above -100 dB (-140 dB with Unity automation). A bus with a ringing reverb is processed even when nothing plays into it, for its tail.
    bool ringing() const;
    // The pre-delay it was sized for, in frames; and what a Reverb made for `p` at `rate` would be sized for.
    int pre_capacity() const { return pre_len_; }
    static int pre_capacity_for(int rate, const ReverbParams& p, bool off = false);
    // Bytes its delays hold.
    size_t bytes() const { return off_ ? 0 : delay_bytes(); }
    // Bytes the delays of every Reverb alive hold (any thread).
    static size_t live_bytes();

private:
    struct OnePole {
        float a = 0.0f, z = 0.0f;  // y = x + a * (z - x), i.e. b0 = 1 - a, pole a
        float run(float x) {
            z = x + a * (z - x);
            return z;
        }
    };
    struct Allpass {
        float* buf = nullptr;
        int len = 0, pos = 0;
        float run(float x, float g) {
            const float d = buf[pos];
            const float w = x + g * d;
            buf[pos] = w;
            if (++pos == len) pos = 0;
            return d - g * w;
        }
    };

    void step(float x, float& wl, float& wr);  // one tank frame: its input, its wet output
    size_t delay_bytes() const;

    bool off_ = false;
    int rate_;
    // Mono pre-delay: early taps and the late reverb's input are read from it.
    std::unique_ptr<float[]> pre_;
    int pre_len_ = 0, pre_pos_ = 0;
    // The FDN's lines (one allocation), their capacity and current length.
    std::unique_ptr<float[]> lines_;
    float* line_[kLines] = {};
    int line_cap_[kLines] = {}, line_len_[kLines] = {}, line_pos_[kLines] = {};
    std::unique_ptr<float[]> diffuse_;
    Allpass ap_[4];
    OnePole damp_[kLines];
    float fb_[kLines] = {};
    struct Biquad {
        float b0 = 1.0f, b1 = 0.0f, b2 = 0.0f, a1 = 0.0f, a2 = 0.0f, z1 = 0.0f, z2 = 0.0f;  // transposed direct form II
        float run(float x) {
            const float y = b0 * x + z1;
            z1 = b1 * x - a1 * y + z2;
            z2 = b2 * x - a2 * y;
            return y;
        }
    };
    OnePole high_cut_;
    Biquad shelf_;  // second-order low shelf (RBJ, slope 1)
    bool high_cut_on_ = false;
    bool shelf_on_ = false;
    float ap_g_ = 0.5f;
    int early_at_ = 0, late_at_ = 0;  // frames back into the pre-delay
    static constexpr int kTaps = 6;
    int tap_at_[kTaps] = {};
    float tap_l_[kTaps] = {}, tap_r_[kTaps] = {};
    float early_gain_ = 0.5f, late_gain_ = 0.5f, wet_ = 0.0f, dry_ = 1.0f;
    float out_peak_ = 0.0f, silence_ = 1e-5f;
    int64_t quiet_frames_ = INT64_MAX / 2;  // frames since the input last carried sound
};

}  // namespace radical::audio
