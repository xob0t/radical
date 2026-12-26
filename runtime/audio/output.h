// Audio outputs: where the mixer's stereo float frames go.
//
//   device  the real device (WASAPI shared mode on Windows), pulled by its own thread
//   null    mixed and discarded, paced by the wall clock so dspTime runs as on a device
//   wav     written to a WAV file (32-bit float, stereo), paced by the wall clock or fed by
//           the frame loop (frame-driven: as fast as frames go, the same file every run)
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

namespace radical::audio {

class Mixer;

class Output {
public:
    virtual ~Output() = default;
    // Opens the output. `rate` comes in as the preferred rate and goes out as the one used.
    // Called on the thread that will run() it.
    virtual bool open(int& rate) = 0;
    // Real-time outputs: mixes and plays until quit is set. On the output's thread.
    virtual void run(Mixer& mixer, const std::atomic<bool>& quit) = 0;
    // Frame-driven outputs: takes mixed frames (interleaved stereo).
    virtual void write(const float* frames, int count) {}
    virtual void close() {}
    virtual const char* name() const = 0;
};

// A device a pull loop feeds: WASAPI on Windows, audout on Switch, fakes in tests. Lost means the device is gone
// (invalidated, removed, the service stopped); Retry means try again next period.
class DevicePort {
public:
    enum class Status { Ok, Retry, Lost };
    virtual ~DevicePort() = default;
    virtual bool wait(int timeout_ms) = 0;  // true when the device asked for more
    virtual Status free_frames(uint32_t& frames) = 0;
    virtual Status begin(uint32_t frames, void*& buffer) = 0;  // GetBuffer
    virtual void convert(const float* stereo, void* buffer, uint32_t frames) = 0;
    virtual Status end(uint32_t frames) = 0;  // ReleaseBuffer
    virtual const char* last_error() const { return ""; }
};

// Feeds `port` from the mixer until quit. If the device is lost, keeps retrying for too long, or
// stops asking for half a second, logs it and goes on mixing on the wall clock (as null), so
// dspTime never stalls. Returns true if it fell back.
bool run_device_loop(Mixer& mixer, const std::atomic<bool>& quit, DevicePort& port);

// What the real-time output thread met, for frames.tsv (audio::take_frame) and the shutdown line. Every
// real-time output times its mixer calls (note_mix). A device output that can see its queue also notes each
// gap (note_gap): the next grain came after what was queued would have played out (the queue as the device
// reported it when the last grain was taken), so the listener heard silence. The PS Vita's does
// (sceAudioOutGetRestSample); WASAPI's doesn't yet. The output thread notes; any thread takes.
struct OutputFigures {
    uint64_t grains = 0;            // device grains handed over (Vita)
    uint64_t gaps = 0;              // grains that came after the device ran dry
    double gap_seconds = 0;         // the silence those gaps made, estimated from the queue's drain time
    double mix_max_seconds = 0;     // the longest single mixer call (Mixer::render)
    uint64_t mixes = 0;             // mixer calls timed, and their time: the mean cost of a block
    double mix_seconds = 0;
    double interval_max_seconds = 0;  // the longest time between two grains handed over (Vita)
};
void note_mix(double seconds);
void note_grain(double interval_seconds);
void note_gap(double seconds);
// Since the last call (the maxima are the window's); and over the run.
OutputFigures take_output_figures();
OutputFigures output_totals();

// Classifies Vita sceAudioOut grain submission timing to distinguish real hardware underruns from
// stale sceAudioOutGetRestSample() readings taken before the hardware audio thread swaps from an
// expiring active buffer to the newly queued grain.
//
// When sceAudioOutOutput(port, o) submits a grain (e.g. 1024 frames = 21.33 ms), querying
// sceAudioOutGetRestSample() immediately after it returns can occasionally report only the expiring
// buffer's final 1..5 64-sample ticks (<= grain_frames / 2, e.g. 64..320 samples = 1.33..6.67 ms)
// even though the new grain is already queued behind it. On the next grain, a normal 3..7 ms mix
// passes that stale drained_at timestamp, yet sceAudioOutOutput() still blocks waiting for the
// queued grain to play out so `work_us + wait_us` stays locked to `~grain_us` (~21.33 ms).
//
// A stale reading is therefore filtered ONLY when all four hold:
//   1. `0 <= last_rest_samples <= grain_frames / 2` (genuinely in the expiring-buffer tail, not near a full grain),
//   2. `work_us < grain_us` (work between grains was shorter than one grain),
//   3. `wait_us >= blocking_wait_us` (sceAudioOutOutput() blocked for >= 2 hardware ticks), and
//   4. `work_us + wait_us >= grain_us - tick_us` (total cadence stayed paced by a full queued grain).
// Negative `rest_samples` (SDK errors) invalidate the queue estimate instead of fabricating a zero-duration queue.
struct VitaGapTracker {
    static constexpr uint64_t kHardwareTickSamples = 64;
    // Two 64-sample hardware ticks (2.67 ms @ 48 kHz): minimum blocking wait inside sceAudioOutOutput()
    // required alongside full-grain cadence to corroborate a stale pre-swap rest reading.
    static constexpr uint64_t kBlockingWaitTicks = 2;

    int grain_frames = 0;
    uint64_t grain_us = 0;
    uint64_t tick_us = 0;
    uint64_t blocking_wait_us = 0;
    uint64_t last_return = 0;
    uint64_t drained_at = 0;
    bool have_drained = false;
    uint64_t gaps = 0;
    uint64_t stale_rest_events = 0;
    uint64_t min_stale_rest_samples = UINT64_MAX;
    int last_rest_samples = -1;

    VitaGapTracker(int grain_frames_in, int hardware_rate) : grain_frames(grain_frames_in) {
        if (grain_frames_in > 0 && hardware_rate > 0) {
            grain_us = uint64_t(grain_frames_in) * 1000000u / uint64_t(hardware_rate);
            tick_us = kHardwareTickSamples * 1000000u / uint64_t(hardware_rate);
            blocking_wait_us = (kHardwareTickSamples * kBlockingWaitTicks) * 1000000u / uint64_t(hardware_rate);
        }
    }

    void reset() {
        last_return = 0;
        drained_at = 0;
        have_drained = false;
        last_rest_samples = -1;
    }

    struct GrainResult {
        bool has_prev = false;
        double grain_interval_seconds = 0.0;
        bool is_gap = false;
        double gap_seconds = 0.0;
        bool stale_rest = false;
    };

    GrainResult on_output(uint64_t t_before, uint64_t t_after, int rest_samples, int hardware_rate) {
        GrainResult res;
        if (last_return != 0) {
            res.has_prev = true;
            const uint64_t work_us = t_before >= last_return ? (t_before - last_return) : 0;
            const uint64_t wait_us = t_after >= t_before ? (t_after - t_before) : 0;
            res.grain_interval_seconds = double(work_us) / 1e6;
            if (have_drained && t_before > drained_at) {
                const uint64_t period_us = work_us + wait_us;
                const uint64_t min_cadence_us = grain_us > tick_us ? (grain_us - tick_us) : 0;
                const bool stale_tail =
                    grain_frames > 0 && last_rest_samples >= 0 && last_rest_samples <= grain_frames / 2;
                const bool blocked_on_queue = grain_us > 0 && stale_tail && work_us < grain_us &&
                                              wait_us >= blocking_wait_us && period_us >= min_cadence_us;
                if (blocked_on_queue) {
                    res.stale_rest = true;
                    stale_rest_events++;
                    if (uint64_t(last_rest_samples) < min_stale_rest_samples)
                        min_stale_rest_samples = uint64_t(last_rest_samples);
                } else {
                    res.is_gap = true;
                    res.gap_seconds = double(t_before - drained_at) / 1e6;
                    gaps++;
                }
            }
        }
        last_return = t_after;
        if (rest_samples >= 0 && hardware_rate > 0) {
            last_rest_samples = rest_samples;
            const uint64_t rest_us = uint64_t(rest_samples) * 1000000u / uint64_t(hardware_rate);
            drained_at = last_return + rest_us;
            have_drained = true;
        } else {
            last_rest_samples = -1;
            drained_at = 0;
            have_drained = false;
        }
        return res;
    }
};

std::unique_ptr<Output> make_null_output();
std::unique_ptr<Output> make_wav_output(const std::string& path);
// Windows: WASAPI shared mode on the default render device. `silent` (a test mode) mutes the
// session before it starts and writes zeros, so nothing can be heard. PS Vita: sceAudioOut, in grains of
// `block` frames (the mixer's DSP block, output_vita.cpp). Switch: libnx audout. Null elsewhere.
std::unique_ptr<Output> make_device_output(bool silent, int block);

}  // namespace radical::audio
