// Reads the frame is waiting for, as a hint to the threads that read ahead of need.
//
// On a PS Vita every thread reads the same memory card, and a read the main thread needs now waits behind any
// other in progress. A read the frame waits for (a texture page it draws now) is marked with a ForegroundRead
// scope; a thread whose reads can wait (the audio loader's primes, mixer.h) checks foreground_reading() before it
// starts one, and gives way. It is only a hint: nothing waits for the reads already started, and the threads that
// must keep up (the audio streamer's refills of the voices that play) don't look at it. Any thread.
#pragma once

#include <atomic>

namespace radical::io {

inline std::atomic<int> g_foreground_reads{0};

inline bool foreground_reading() { return g_foreground_reads.load(std::memory_order_acquire) > 0; }

struct ForegroundRead {
    ForegroundRead() { g_foreground_reads.fetch_add(1, std::memory_order_acq_rel); }
    ~ForegroundRead() { g_foreground_reads.fetch_sub(1, std::memory_order_acq_rel); }
    ForegroundRead(const ForegroundRead&) = delete;
    ForegroundRead& operator=(const ForegroundRead&) = delete;
};

}  // namespace radical::io
