// A fork-join pool of worker threads for the engine's pure, per-object work: particle simulation and Animator
// evaluation. The main thread hands out a range of independent items, takes part in it itself, and returns once
// every item is done; nothing in the pool runs managed code or touches the garbage collector.
//
// Determinism. A batch's items must be independent: each writes only its own object's state (and per-item output
// slots), and reads nothing another item of the batch writes. Which thread runs an item then changes nothing it
// computes. Effects on shared state (lists, queues, callbacks) are recorded per item and applied by the caller on
// the main thread afterwards, in the items' order, which is the single-threaded order. So a run's results are the
// same with any worker count, including none.
//
// Workers are platform::NativeThreads (core/native_thread.h): started once, kept for the process, outside the
// collector. They wait on a WakeSignal (a kernel semaphore on the PS Vita), never on
// std::condition_variable::wait_for. The main thread never waits for a worker that hasn't started an item: items
// are claimed one chunk at a time, and the main thread waits only for chunks a worker has already claimed. A worker
// that a busier thread keeps off its core costs the main thread nothing but the chunk it holds.
//
// RADICAL_WORKER_THREADS=<n>: workers next to the main thread (0 turns the pool off, at most kMaxWorkers).
// RADICAL_WORKER_PRIORITY=low|normal|high|realtime: their priority against the main thread's (PS Vita; see
// NativeThread::Priority).
#pragma once

#include <cstdint>
#include <type_traits>

namespace radical::jobs {

constexpr uint32_t kMaxWorkers = 4;
constexpr uint32_t kMaxLanes = kMaxWorkers + 1;

// fn(begin, end, lane, ctx) over items [begin, end). lane: 0 on the main thread, 1..worker_count() on a worker; a
// stable index for per-thread scratch.
using RangeFn = void (*)(uint32_t begin, uint32_t end, uint32_t lane, void* ctx);

// Workers the pool runs (starts them on first call). 0: every batch runs on the calling thread.
uint32_t worker_count();
inline uint32_t lane_count() { return worker_count() + 1; }

// True on a thread inside a batch (a worker, or the main thread running its share): a nested batch runs inline.
bool in_job();

// Runs fn over [0, count) in chunks of `grain` items. Returns once all are done. Inline (one call, lane 0) when the
// pool is off, the batch is one chunk, or the caller is already inside a batch.
void parallel_for_raw(uint32_t count, uint32_t grain, RangeFn fn, void* ctx);

template <class Fn>
inline void parallel_for(uint32_t count, uint32_t grain, Fn&& fn) {
    if (count == 0) return;
    using F = typename std::remove_reference<Fn>::type;
    parallel_for_raw(
        count, grain, [](uint32_t b, uint32_t e, uint32_t lane, void* p) { (*static_cast<F*>(p))(b, e, lane); },
        const_cast<void*>(static_cast<const void*>(&fn)));
}

// What the pool did since the start (for the end-of-run log line and tests).
struct Stats {
    uint64_t batches = 0;         // batches handed to workers
    uint64_t inline_batches = 0;  // batches run on the caller alone
    uint64_t chunks = 0;          // chunks of the handed-out batches
    uint64_t worker_chunks = 0;   // of those, run by a worker
    double wait_ms = 0;           // main thread's time waiting for workers' chunks to finish
};
Stats stats();
// One log line with stats(), if the pool ran any batch.
void log_stats(const char* when);

// Test hook: the worker count from here on (-1: back to the environment). Starts or adds workers as needed; workers
// are never stopped (NativeThreads are long-lived), extra ones just aren't used.
void set_worker_count_for_tests(int workers);

}  // namespace radical::jobs
