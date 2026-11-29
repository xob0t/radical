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

std::unique_ptr<Output> make_null_output();
std::unique_ptr<Output> make_wav_output(const std::string& path);
// Windows: WASAPI shared mode on the default render device. `silent` (a test mode) mutes the
// session before it starts and writes zeros, so nothing can be heard. Null elsewhere.
std::unique_ptr<Output> make_device_output(bool silent);

}  // namespace radical::audio
