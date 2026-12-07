#pragma once

// Fixed fork-join worker pool for deterministic engine jobs (particles, animators, culling/sorting).
// Workers are platform::NativeThread instances (unregistered from Boehm GC on PS Vita and never run
// managed code). The calling (main) thread always participates as lane 0; background workers occupy
// lanes 1..worker_count(). Configure with RADICAL_WORKER_THREADS=0..8 (0 disables workers completely).

#include <cstdint>

namespace radical::jobs {

constexpr uint32_t kMaxWorkers = 8;
constexpr uint32_t kMaxLanes = kMaxWorkers + 1;

using RangeFn = void (*)(uint32_t begin, uint32_t end, uint32_t lane, void* ctx);

// Default background worker count when RADICAL_WORKER_THREADS is unset.
uint32_t default_worker_count();

// Configured worker count (respecting RADICAL_WORKER_THREADS or configure_for_tests).
uint32_t configured_worker_count();

// Lazily starts the pool on first use and returns the active background worker count (0..kMaxWorkers).
uint32_t worker_count();

// Active parallel lanes (calling thread lane 0 + background workers 1..worker_count()).
inline uint32_t lane_count() { return worker_count() + 1; }

// True when called from inside a running worker job (prevents nested deadlocks).
bool in_worker_job();

// Executes fn(begin, end, lane, ctx) over [0, count) in chunks of size `grain` (at least 1).
// Falls back inline on lane 0 when workers == 0, count <= grain, or called re-entrantly.
void parallel_for_raw(uint32_t count, uint32_t grain, RangeFn fn, void* ctx);

template <class Fn>
inline void parallel_for(uint32_t count, uint32_t grain, Fn&& fn) {
    if (count == 0) return;
    struct Box {
        Fn& f;
    };
    Box box{fn};
    parallel_for_raw(
        count, grain,
        [](uint32_t begin, uint32_t end, uint32_t lane, void* p) {
            static_cast<Box*>(p)->f(begin, end, lane);
        },
        &box);
}

// Cleanly stops and joins all worker threads. Safe to call repeatedly.
void shutdown();

// Test hook: shuts down any existing pool and sets an explicit worker count (-1 restores env/default).
void configure_for_tests(int workers);

}  // namespace radical::jobs
