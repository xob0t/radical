// Counts of the work a frame did that makes a frame slow when it comes in a burst, for frames.tsv (player/stats.h):
// FixedUpdate steps (a catch-up after a slow frame), objects instantiated, and objects loaded from the data (first
// uses). Always on and cheap (a relaxed atomic add), so every record can tell a spike's kind without a profiled run.
#pragma once

#include <atomic>
#include <cstdint>

namespace radical::frame_counts {

enum Kind : int {
    FixedSteps,     // FixedUpdate steps the frame ran
    Instantiated,   // Object.Instantiate calls (each clone of a hierarchy counts once)
    ObjectsLoaded,  // objects read from the data's serialized files (scenes, assets, their dependencies)
    kKinds
};

inline std::atomic<uint32_t> g_counts[kKinds];

inline void add(Kind k, uint32_t n = 1) { g_counts[k].fetch_add(n, std::memory_order_relaxed); }

// The counts since the last take, and starts them again.
inline void take(uint32_t (&out)[kKinds]) {
    for (int k = 0; k < kKinds; k++) out[k] = g_counts[k].exchange(0, std::memory_order_relaxed);
}

}  // namespace radical::frame_counts
