// The engine's fork-join worker pool (core/job_system.h).
#include "core/job_system.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "core/log.h"
#include "core/native_thread.h"
#include "core/platform.h"

namespace radical::jobs {

namespace {

thread_local bool t_in_job = false;

// The batch being handed out, as one word so a claim checks all of it at once: a generation (16 bits, so a claim
// can't land in a later batch that happens to have the same position), the next chunk to hand out (24 bits) and the
// batch's chunk count (24 bits). A claim is a compare-exchange that moves `next` on by one; the batch's function and
// sizes are read only after a claim succeeds. While a claimed chunk isn't done, the main thread can't start another
// batch, so they are the claimed batch's.
constexpr uint64_t kChunkBits = 24;
constexpr uint64_t kChunkMask = (uint64_t(1) << kChunkBits) - 1;
constexpr uint32_t kMaxChunks = uint32_t(kChunkMask);

inline uint64_t pack(uint64_t gen, uint64_t next, uint64_t chunks) {
    return (gen << (2 * kChunkBits)) | (next << kChunkBits) | chunks;
}
inline uint32_t next_of(uint64_t w) { return uint32_t((w >> kChunkBits) & kChunkMask); }
inline uint32_t chunks_of(uint64_t w) { return uint32_t(w & kChunkMask); }

struct Pool {
    std::mutex start_mu;  // starting workers
    std::atomic<uint32_t> started{0};
    std::atomic<int> wanted{-1};  // -1: not read yet
    int test_override = -1;
    platform::NativeThread threads[kMaxWorkers];
    platform::WakeSignal wake[kMaxWorkers];
    platform::WakeSignal main_done;

    std::atomic<uint64_t> claim{0};
    std::atomic<RangeFn> fn{nullptr};
    std::atomic<void*> ctx{nullptr};
    std::atomic<uint32_t> count{0};
    std::atomic<uint32_t> grain{1};
    std::atomic<uint32_t> done{0};
    uint16_t gen = 0;
    std::atomic<bool> busy{false};  // a batch is being handed out (only one caller at a time)

    // Stats. worker_chunks is the only one a worker writes.
    uint64_t batches = 0, inline_batches = 0, chunks = 0;
    std::atomic<uint64_t> worker_chunks{0};
    double wait_ms = 0;

    // Claims the next chunk of the current batch. False when none is left.
    bool claim_chunk(uint32_t& chunk, uint32_t& nchunks) {
        uint64_t w = claim.load(std::memory_order_acquire);
        for (;;) {
            const uint32_t next = next_of(w), n = chunks_of(w);
            if (next >= n) return false;
            if (claim.compare_exchange_weak(w, w + (uint64_t(1) << kChunkBits), std::memory_order_acq_rel,
                                            std::memory_order_acquire)) {
                chunk = next;
                nchunks = n;
                return true;
            }
        }
    }

    // Runs chunks of the current batch until none is left. Returns how many this thread ran.
    uint32_t run_chunks(uint32_t lane) {
        uint32_t ran = 0, chunk = 0, nchunks = 0;
        const bool prev = t_in_job;
        t_in_job = true;
        while (claim_chunk(chunk, nchunks)) {
            const RangeFn f = fn.load(std::memory_order_relaxed);
            void* const c = ctx.load(std::memory_order_relaxed);
            const uint32_t n = count.load(std::memory_order_relaxed);
            const uint32_t g = grain.load(std::memory_order_relaxed);
            const uint32_t begin = chunk * g;
            const uint32_t end = std::min(n, begin + g);
            f(begin, end, lane, c);
            ran++;
            // The chunk that completes the batch wakes the main thread (if it is the main thread's own, nobody waits).
            if (done.fetch_add(1, std::memory_order_acq_rel) + 1 == nchunks && lane != 0) main_done.notify();
        }
        t_in_job = prev;
        return ran;
    }

    void worker_loop(uint32_t index) {
        const uint32_t lane = index + 1;
        for (;;) {
            wake[index].wait();
            const uint32_t ran = run_chunks(lane);
            if (ran) worker_chunks.fetch_add(ran, std::memory_order_relaxed);
        }
    }

    static int parse_priority(const char* s) {
        using P = platform::NativeThread::Priority;
        if (!s || !*s) return int(P::Normal);
        if (!std::strcmp(s, "low")) return int(P::Low);
        if (!std::strcmp(s, "high")) return int(P::High);
        if (!std::strcmp(s, "realtime")) return int(P::Realtime);
        return int(P::Normal);
    }

    uint32_t want_locked() {
        if (test_override >= 0) return std::min<uint32_t>(uint32_t(test_override), kMaxWorkers);
        long v = 0;
        if (const char* e = std::getenv("RADICAL_WORKER_THREADS"); e && *e) {
            char* end = nullptr;
            v = std::strtol(e, &end, 10);
            if (end == e || v < 0) v = 0;
        }
        return std::min<uint32_t>(uint32_t(v), kMaxWorkers);
    }

    uint32_t ensure() {
        const int w = wanted.load(std::memory_order_acquire);
        if (w >= 0) return uint32_t(w);
        std::lock_guard<std::mutex> lock(start_mu);
        if (const int again = wanted.load(std::memory_order_relaxed); again >= 0) return uint32_t(again);
        const uint32_t want = want_locked();
        const auto prio = platform::NativeThread::Priority(parse_priority(std::getenv("RADICAL_WORKER_PRIORITY")));
        uint32_t have = started.load(std::memory_order_relaxed);
        while (have < want) {
            char name[24];
            std::snprintf(name, sizeof name, "radical_worker%u", unsigned(have));
            const uint32_t index = have;
            if (!threads[index].start(name, [this, index] { worker_loop(index); },
                                      platform::NativeThread::kDefaultStack, prio))
                break;
            have++;
        }
        started.store(have, std::memory_order_release);
        const uint32_t use = std::min(want, have);
        if (use) RLOG("jobs", "%u worker thread%s next to the main thread", unsigned(use), use == 1 ? "" : "s");
        wanted.store(int(use), std::memory_order_release);
        return use;
    }
};

// Never destroyed: a worker may still be waiting on its signal when the process exits.
Pool& pool() {
    static Pool* p = new Pool();
    return *p;
}

void run_inline(Pool& p, uint32_t count, RangeFn fn, void* ctx) {
    p.inline_batches++;
    const bool prev = t_in_job;
    t_in_job = true;
    fn(0, count, 0, ctx);
    t_in_job = prev;
}

}  // namespace

uint32_t worker_count() { return pool().ensure(); }

bool in_job() { return t_in_job; }

void parallel_for_raw(uint32_t count, uint32_t grain, RangeFn fn, void* ctx) {
    if (count == 0 || !fn) return;
    if (grain == 0) grain = 1;
    Pool& p = pool();
    const uint32_t workers = p.ensure();
    const uint32_t nchunks = uint32_t((uint64_t(count) + grain - 1) / grain);
    if (workers == 0 || t_in_job || nchunks <= 1 || nchunks > kMaxChunks) {
        if (!t_in_job) run_inline(p, count, fn, ctx);
        else fn(0, count, 0, ctx);
        return;
    }
    bool expected = false;
    if (!p.busy.compare_exchange_strong(expected, true, std::memory_order_acquire)) {
        run_inline(p, count, fn, ctx);  // another thread is handing out a batch
        return;
    }

    p.fn.store(fn, std::memory_order_relaxed);
    p.ctx.store(ctx, std::memory_order_relaxed);
    p.count.store(count, std::memory_order_relaxed);
    p.grain.store(grain, std::memory_order_relaxed);
    p.done.store(0, std::memory_order_relaxed);
    p.gen++;
    p.claim.store(pack(p.gen, 0, nchunks), std::memory_order_release);
    const uint32_t wake_n = std::min(workers, nchunks - 1);
    for (uint32_t i = 0; i < wake_n; i++) p.wake[i].notify();
    p.batches++;
    p.chunks += nchunks;

    p.run_chunks(0);

    if (p.done.load(std::memory_order_acquire) != nchunks) {
        // A worker still runs a chunk it claimed: spin a little (chunks are short), then sleep until it signals.
        const double t0 = platform::now();
        for (int spin = 0; spin < 2000 && p.done.load(std::memory_order_acquire) != nchunks; spin++) {
#if defined(__arm__) || defined(__aarch64__)
            __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
            __asm__ volatile("pause" ::: "memory");
#endif
        }
        while (p.done.load(std::memory_order_acquire) != nchunks) p.main_done.wait();
        p.wait_ms += (platform::now() - t0) * 1e3;
    }
    p.busy.store(false, std::memory_order_release);
}

Stats stats() {
    Pool& p = pool();
    Stats s;
    s.batches = p.batches;
    s.inline_batches = p.inline_batches;
    s.chunks = p.chunks;
    s.worker_chunks = p.worker_chunks.load(std::memory_order_relaxed);
    s.wait_ms = p.wait_ms;
    return s;
}

void log_stats(const char* when) {
    Pool& p = pool();
    if (p.wanted.load(std::memory_order_acquire) <= 0 || p.batches + p.inline_batches == 0) return;
    const Stats s = stats();
    RLOG("jobs", "%s: %llu batches handed out (%llu chunks, %llu run by workers, %.1f%%), %llu run inline; main "
          "thread waited %.1f ms for workers",
          when, (unsigned long long)s.batches, (unsigned long long)s.chunks, (unsigned long long)s.worker_chunks,
          s.chunks ? 100.0 * double(s.worker_chunks) / double(s.chunks) : 0.0, (unsigned long long)s.inline_batches,
          s.wait_ms);
}

void set_worker_count_for_tests(int workers) {
    Pool& p = pool();
    std::lock_guard<std::mutex> lock(p.start_mu);
    p.test_override = workers;
    p.wanted.store(-1, std::memory_order_release);
}

}  // namespace radical::jobs
