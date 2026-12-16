// The bus reverb (reverb.h).
#include "audio/reverb.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

namespace radical::audio {
namespace {

constexpr float kPi = 3.14159265358979323846f;
// The FDN's line lengths at full density (ms), chosen so their lengths in frames share no small factors at 48 kHz.
constexpr float kLineMs[Reverb::kLines] = {29.71f, 37.11f, 41.13f, 43.73f, 47.93f, 53.29f, 59.87f, 67.07f};
// Input diffusers (allpasses, ms).
constexpr float kDiffuseMs[4] = {4.77f, 3.59f, 12.73f, 9.31f};
// Early reflections: offsets after the early delay (ms) and gains (left, right).
constexpr float kTapMs[6] = {0.0f, 3.1f, 7.3f, 11.9f, 17.3f, 23.9f};
constexpr float kTapL[6] = {0.62f, 0.0f, 0.42f, 0.30f, 0.0f, 0.22f};
constexpr float kTapR[6] = {0.0f, 0.50f, 0.36f, 0.0f, 0.28f, 0.20f};
// Each line's sign when the input is written into it and when it is read out to the left and right.
constexpr float kInSign[Reverb::kLines] = {1, -1, 1, -1, 1, 1, -1, -1};
// The late reverb's and the early reflections' levels: the FDN's and the taps' output scales, matched to FMOD's SFX
// Reverb DSP on its own (the game's fmodstudio.dll, the same noise burst through both, early/late mix at 0 and 100%):
// the late tail within about 1 dB from 0.3 s on for decays of 1.5-4.5 s and densities of 50-100%, the early
// reflections within about 1 dB per octave.
constexpr float kLateLevel = 1.1f;
constexpr float kEarlyLevel = 1.6f;
// A Unity stereo impulse spreads about half the early energy over the first 30 ms and the rest
// over the next 80 ms. Approximate the measured envelope with a sparse set of decorrelated taps.
constexpr float kRoomMs[6] = {0.0f, 5.0f, 18.0f, 36.0f, 55.0f, 88.0f};
constexpr float kRoomL[6] = {0.28f, 0.0f, 0.44f, 0.4f, 0.0f, 0.42f};
constexpr float kRoomR[6] = {0.0f, 0.28f, 0.44f, 0.0f, 0.4f, 0.42f};

std::atomic<size_t> g_live_bytes{0};  // Reverb::live_bytes

float clampf(float v, float lo, float hi, float fallback) { return std::isfinite(v) ? std::clamp(v, lo, hi) : fallback; }

float db_to_lin(float db) { return db <= -80.0f ? 0.0f : std::pow(10.0f, db / 20.0f); }

// One-pole low-pass coefficient (the pole) for a -3 dB corner at `hz`.
float lowpass_pole(float hz, int rate) {
    const float w = 2.0f * kPi * std::min(hz, 0.45f * float(rate)) / float(rate);
    const float c = 2.0f - std::cos(w);
    return c - std::sqrt(c * c - 1.0f);
}

// The pole of a one-pole low-pass (1 - b) / (1 - b z^-1) whose gain at angular frequency `w` is `r` (0 < r < 1).
float damping_pole(float r, float w) {
    if (!(r < 0.9999f)) return 0.0f;
    r = std::max(r, 1e-4f);
    const float r2 = r * r;
    const float b = 1.0f - r2 * std::cos(w);
    const float disc = b * b - (1.0f - r2) * (1.0f - r2);
    return std::clamp((b - std::sqrt(std::max(0.0f, disc))) / (1.0f - r2), 0.0f, 0.999f);
}

int frames_of(float ms, int rate) { return std::max(1, int(std::lround(ms * 0.001f * float(rate)))); }

}  // namespace

int Reverb::pre_capacity_for(int rate, const ReverbParams& p, bool off) {
    if (off) return 0;  // no delays
    if (rate <= 0) rate = 48000;
    // Unity exposes both delays to snapshots and SetFloat. Reserve their whole range to keep a live tail on edits.
    if (p.independent_levels) return frames_of(400.0f, rate) + 1;
    const float pre_ms = clampf(p.early_delay_ms, 0.0f, 300.0f, 20.0f) + clampf(p.late_delay_ms, 0.0f, 100.0f, 40.0f);
    return std::max(frames_of(pre_ms + kTapMs[kTaps - 1] + 30.0f, rate) + 1, frames_of(50.0f, rate));
}

Reverb::Reverb(int rate, const ReverbParams& p, bool off) : off_(off), rate_(rate > 0 ? rate : 48000) {
    if (off_) {
        configure(p);
        return;
    }
    pre_len_ = pre_capacity_for(rate_, p);
    pre_.reset(new float[size_t(pre_len_)]());
    int total = 0;
    for (int i = 0; i < kLines; i++) {
        line_cap_[i] = frames_of(kLineMs[i], rate_) + 1;
        total += line_cap_[i];
    }
    lines_.reset(new float[size_t(total)]());
    float* at = lines_.get();
    for (int i = 0; i < kLines; i++) {
        line_[i] = at;
        at += line_cap_[i];
        line_len_[i] = line_cap_[i] - 1;
    }
    int diffuse_total = 0;
    for (float ms : kDiffuseMs) diffuse_total += frames_of(ms, rate_);
    diffuse_.reset(new float[size_t(diffuse_total)]());
    float* d = diffuse_.get();
    for (int i = 0; i < 4; i++) {
        ap_[i].buf = d;
        ap_[i].len = frames_of(kDiffuseMs[i], rate_);
        d += ap_[i].len;
    }
    configure(p);
    g_live_bytes.fetch_add(delay_bytes(), std::memory_order_relaxed);
}

Reverb::~Reverb() {
    if (!off_) g_live_bytes.fetch_sub(delay_bytes(), std::memory_order_relaxed);
}

size_t Reverb::live_bytes() { return g_live_bytes.load(std::memory_order_relaxed); }

size_t Reverb::delay_bytes() const {
    size_t n = size_t(pre_len_);
    for (int i = 0; i < kLines; i++) n += size_t(line_cap_[i]);
    for (const Allpass& a : ap_) n += size_t(a.len);
    return n * sizeof(float);
}

void Reverb::configure(const ReverbParams& p) {
    // Unity still passes a signal at -10000 mB. The port DSP uses -80 dB as a silence sentinel.
    silence_ = p.independent_levels ? 1e-7f : 1e-5f;
    auto level = [](float db) { return std::pow(10.0f, clampf(db, -100.0f, 20.0f, 0.0f) / 20.0f); };
    wet_ = p.independent_levels ? level(p.wet_db) : db_to_lin(clampf(p.wet_db, -80.0f, 20.0f, -6.0f));
    dry_ = p.independent_levels ? level(p.dry_db) : db_to_lin(clampf(p.dry_db, -80.0f, 20.0f, 0.0f));
    if (off_) return;
    const float decay_s = clampf(p.decay_ms, 100.0f, 20000.0f, 1500.0f) * 0.001f;
    const float hf_ratio = clampf(p.hf_decay_ratio, 10.0f, 100.0f, 50.0f) * 0.01f;
    const float hf_ref = clampf(p.hf_reference_hz, 20.0f, 20000.0f, 5000.0f);
    const float density = clampf(p.density, 10.0f, 100.0f, 100.0f) * 0.01f;
    const float diffusion = clampf(p.diffusion, 10.0f, 100.0f, 100.0f) * 0.01f;
    const float w_ref = 2.0f * kPi * std::min(hf_ref, 0.45f * float(rate_)) / float(rate_);
    // Lower modal density: shorter lines (fewer modes); never below 55% of their full length.
    const float scale = 0.55f + 0.45f * density;
    for (int i = 0; i < kLines; i++) {
        line_len_[i] = std::clamp(int(std::lround(float(line_cap_[i] - 1) * scale)), 1, line_cap_[i] - 1);
        if (line_pos_[i] >= line_len_[i]) line_pos_[i] = 0;
        const float secs = float(line_len_[i]) / float(rate_);
        fb_[i] = std::pow(10.0f, -3.0f * secs / decay_s);
        const float g_hf = std::pow(10.0f, -3.0f * secs / (decay_s * hf_ratio));
        damp_[i].a = damping_pole(g_hf / fb_[i], w_ref);
    }
    ap_g_ = 0.7f * diffusion;

    const float high_cut = clampf(p.high_cut_hz, 20.0f, 20000.0f, 20000.0f);
    high_cut_on_ = high_cut < 0.45f * float(rate_) && high_cut < 19999.0f;
    // One pole, as FMOD's (6 dB an octave: its early reflections match per octave up to 16 kHz).
    high_cut_.a = high_cut_on_ ? lowpass_pole(high_cut, rate_) : 0.0f;
    // A second-order low shelf, as FMOD's: the full gain an octave below the corner (a first-order one reached only
    // about -8 dB of a -19 dB shelf there, where FMOD's has nearly all of it). Fitted per octave against FMOD's: a
    // boost's half-gain point is at the set frequency, a cut's an octave above it (Rubinite's -19 dB at 250 Hz and
    // +8.5 dB at 250 Hz, within 2 dB from 60 Hz to 16 kHz).
    const float shelf_db = clampf(p.low_shelf_gain_db, -36.0f, 12.0f, 0.0f);
    const float shelf_k = shelf_db < 0.0f ? 2.0f : 1.0f;
    shelf_on_ = std::fabs(shelf_db) > 0.01f;
    if (shelf_on_) {
        const float A = std::pow(10.0f, shelf_db / 40.0f);
        const float hz = shelf_k * clampf(p.low_shelf_hz, 20.0f, 1000.0f, 250.0f);
        const float w0 = 2.0f * kPi * std::min(hz, 0.45f * float(rate_)) / float(rate_);
        const float c = std::cos(w0), sa = std::sqrt(A) * std::sin(w0) * 0.70710678f * 2.0f;  // 2 sqrt(A) alpha, S = 1
        const float a0 = (A + 1) + (A - 1) * c + sa;
        shelf_.b0 = A * ((A + 1) - (A - 1) * c + sa) / a0;
        shelf_.b1 = 2 * A * ((A - 1) - (A + 1) * c) / a0;
        shelf_.b2 = A * ((A + 1) - (A - 1) * c - sa) / a0;
        shelf_.a1 = -2 * ((A - 1) + (A + 1) * c) / a0;
        shelf_.a2 = ((A + 1) + (A - 1) * c - sa) / a0;
    }

    const int early = frames_of(clampf(p.early_delay_ms, 0.0f, 300.0f, 20.0f), rate_) - 1;
    // The late delay is to the late reverb's first output, as in FMOD: the FDN's shortest line delays it already.
    int shortest = line_len_[0];
    for (int i = 1; i < kLines; i++) shortest = std::min(shortest, line_len_[i]);
    const int late_ms = frames_of(clampf(p.late_delay_ms, 0.0f, 100.0f, 40.0f), rate_) - 1;
    const int late = std::max(early, early + late_ms - shortest);
    early_at_ = std::clamp(early, 0, pre_len_ - 1);
    late_at_ = std::clamp(late, 0, pre_len_ - 1);
    for (int k = 0; k < kTaps; k++) {
        const float ms = p.independent_levels ? kRoomMs[k] : kTapMs[k];
        tap_at_[k] = std::clamp(early_at_ + frames_of(ms, rate_) - 1, 0, pre_len_ - 1);
        tap_l_[k] = p.independent_levels ? kRoomL[k] : kTapL[k];
        tap_r_[k] = p.independent_levels ? kRoomR[k] : kTapR[k];
    }
    if (p.independent_levels) {
        // Unity 2020 AudioRenderer: each path alone at 0 mB has +3 dB impulse energy per channel, including
        // short decays. Normalize the taps and approximate the FDN energy by its mean round-trip power q.
        // Each channel reads half the lines, starting after one trip: q / (2 * (1 - q)) before HF damping.
        float taps = 0.0f, q = 0.0f;
        for (int k = 0; k < kTaps; k++) taps += 0.5f * (tap_l_[k] * tap_l_[k] + tap_r_[k] * tap_r_[k]);
        for (float gain : fb_) q += gain * gain / kLines;
        early_gain_ = level(p.reflections_db) * std::sqrt(2.0f / taps);
        late_gain_ = level(p.late_db) * std::sqrt(4.0f * (1.0f - q) / q);
        return;
    }
    // FMOD's early/late mix keeps each part at full level until the other has three quarters of the mix, then fades
    // it linearly (measured: at 50% each is 2-3 dB down, at 25% the smaller one is about 9 dB down).
    const float mix = clampf(p.early_late_mix, 0.0f, 100.0f, 50.0f) * 0.01f;
    early_gain_ = std::min(1.0f, (1.0f - mix) * (4.0f / 3.0f)) * kEarlyLevel;
    late_gain_ = std::min(1.0f, mix * (4.0f / 3.0f)) * kLateLevel;
}

void Reverb::clear() {
    if (off_) return;
    std::memset(pre_.get(), 0, size_t(pre_len_) * sizeof(float));
    for (int i = 0; i < kLines; i++) {
        std::memset(line_[i], 0, size_t(line_cap_[i]) * sizeof(float));
        line_pos_[i] = 0;
        damp_[i].z = 0.0f;
    }
    for (Allpass& a : ap_) {
        std::memset(a.buf, 0, size_t(a.len) * sizeof(float));
        a.pos = 0;
    }
    high_cut_.z = shelf_.z1 = shelf_.z2 = 0.0f;
    pre_pos_ = 0;
    out_peak_ = 0.0f;
    quiet_frames_ = INT64_MAX / 2;
}

bool Reverb::ringing() const {
    if (off_) return false;
    int longest = 0;
    for (int i = 0; i < kLines; i++) longest = std::max(longest, line_len_[i]);
    return out_peak_ > silence_ || quiet_frames_ < int64_t(pre_len_) + longest + rate_ / 20;
}

void Reverb::step(float x, float& wl, float& wr) {
    const float inv_sqrt8 = 0.35355339f;
    // The wet path's filters, on its input (one channel).
    if (high_cut_on_) x = high_cut_.run(x);
    if (shelf_on_) x = shelf_.run(x);
    pre_[pre_pos_] = x;
    auto back = [&](int k) {
        int at = pre_pos_ - k;
        if (at < 0) at += pre_len_;
        return pre_[at];
    };
    float er_l = 0.0f, er_r = 0.0f;
    for (int k = 0; k < kTaps; k++) {
        const float v = back(tap_at_[k]);
        er_l += tap_l_[k] * v;
        er_r += tap_r_[k] * v;
    }
    float in = back(late_at_);
    if (++pre_pos_ == pre_len_) pre_pos_ = 0;
    for (Allpass& a : ap_) in = a.run(in, ap_g_);

    float y[kLines];
    for (int j = 0; j < kLines; j++) y[j] = damp_[j].run(line_[j][line_pos_[j]]) * fb_[j];
    const float late_l = y[0] - y[2] + y[4] - y[6];
    const float late_r = y[1] - y[3] + y[5] - y[7];
    // Fast Hadamard transform (8 points), normalized: the feedback matrix is orthogonal.
    float h[kLines];
    for (int j = 0; j < kLines; j += 2) {
        h[j] = y[j] + y[j + 1];
        h[j + 1] = y[j] - y[j + 1];
    }
    for (int j = 0; j < kLines; j += 4) {
        const float a0 = h[j], a1 = h[j + 1], a2 = h[j + 2], a3 = h[j + 3];
        h[j] = a0 + a2;
        h[j + 1] = a1 + a3;
        h[j + 2] = a0 - a2;
        h[j + 3] = a1 - a3;
    }
    for (int j = 0; j < 4; j++) {
        const float a = h[j], b = h[j + 4];
        h[j] = a + b;
        h[j + 4] = a - b;
    }
    for (int j = 0; j < kLines; j++) {
        line_[j][line_pos_[j]] = h[j] * inv_sqrt8 + in * kInSign[j] * inv_sqrt8;
        if (++line_pos_[j] >= line_len_[j]) line_pos_[j] = 0;
    }
    wl = early_gain_ * er_l + late_gain_ * late_l;
    wr = early_gain_ * er_r + late_gain_ * late_r;
}

void Reverb::process(float* stereo, int n) {
    if (off_) {
        // Off: the dry path alone, at its level, so the mix is as loud as with the reverb, less its tail.
        if (dry_ != 1.0f)
            for (int i = 0; i < 2 * n; i++) stereo[i] *= dry_;
        return;
    }
    float peak = 0.0f;
    // With the wet level off (a snapshot can do that) the tank still runs, so the tail is where it would be when the
    // level comes back.
    for (int i = 0; i < n; i++) {
        const float l = stereo[2 * i], r = stereo[2 * i + 1];
        float x = 0.5f * (l + r);
        if (!std::isfinite(x)) x = 0.0f;
        if (std::fabs(x) > 1e-7f) quiet_frames_ = 0;
        else quiet_frames_++;
        float wl, wr;
        step(x, wl, wr);
        peak = std::max(peak, std::max(std::fabs(wl), std::fabs(wr)));
        stereo[2 * i] = dry_ * l + wet_ * wl;
        stereo[2 * i + 1] = dry_ * r + wet_ * wr;
    }
    out_peak_ = peak;
    // The recursive filters' states decay towards subnormals once their input goes quiet; on a CPU that doesn't flush
    // them (the mixer sets flush-to-zero on x86, mixer.cpp) they would cost far more per sample. Far below audibility,
    // set them to zero.
    auto flush = [](OnePole& f) {
        if (std::fabs(f.z) < 1e-20f) f.z = 0.0f;
    };
    for (OnePole& f : damp_) flush(f);
    flush(high_cut_);
    if (std::fabs(shelf_.z1) < 1e-20f) shelf_.z1 = 0.0f;
    if (std::fabs(shelf_.z2) < 1e-20f) shelf_.z2 = 0.0f;
}

}  // namespace radical::audio
