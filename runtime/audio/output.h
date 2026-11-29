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

// A device a pull loop feeds: WASAPI on Windows, fakes in tests. Lost means the device is gone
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

std::unique_ptr<Output> make_null_output();
std::unique_ptr<Output> make_wav_output(const std::string& path);
// Windows: WASAPI shared mode on the default render device. `silent` (a test mode) mutes the
// session before it starts and writes zeros, so nothing can be heard. Null elsewhere.
std::unique_ptr<Output> make_device_output(bool silent);

}  // namespace radical::audio
