// Reads the frame is waiting for, as a hint to the threads that read ahead of need.
//
// On a PS Vita every thread reads the same memory card, and a read the main thread needs now waits behind any
// other in progress. A read the frame waits for (a texture page it draws now) is marked with a ForegroundRead
// scope. A thread whose reads can wait (the audio loader's primes, audio/mixer.h) checks foreground_recent()
// before it starts one, and gives way: such reads come in bursts (a scene's first frames draw several pages, one
// after another), so it waits for a quiet spell, not just the end of the read in progress. It is only a hint:
// nothing waits for the reads already started, and the threads that must keep up (the audio streamer's refills of
// the voices that play) don't look at it. Any thread.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

namespace radical::io {

inline std::atomic<int> g_foreground_reads{0};
inline std::atomic<int64_t> g_foreground_last_end{INT64_MIN / 2};  // steady clock, ns

inline int64_t foreground_clock_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

inline bool foreground_reading() { return g_foreground_reads.load(std::memory_order_acquire) > 0; }

// A foreground read is in progress, or one ended less than `seconds` ago.
inline bool foreground_recent(double seconds) {
    if (foreground_reading()) return true;
    return foreground_clock_ns() - g_foreground_last_end.load(std::memory_order_acquire) < int64_t(seconds * 1e9);
}

struct ForegroundRead {
    ForegroundRead() { g_foreground_reads.fetch_add(1, std::memory_order_acq_rel); }
    ~ForegroundRead() {
        g_foreground_last_end.store(foreground_clock_ns(), std::memory_order_release);
        g_foreground_reads.fetch_sub(1, std::memory_order_acq_rel);
    }
    ForegroundRead(const ForegroundRead&) = delete;
    ForegroundRead& operator=(const ForegroundRead&) = delete;
};

}  // namespace radical::io
