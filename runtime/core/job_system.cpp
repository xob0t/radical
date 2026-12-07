// Fixed fork-join worker pool (core/job_system.h).
#include "core/job_system.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

#include "core/native_thread.h"

namespace radical::jobs {

namespace {

thread_local bool t_in_job = false;

struct WorkerSlot {
    platform::NativeThread thread;
    platform::WakeSignal wake;
    std::atomic<uint64_t> target_gen{0};
    bool started = false;
};

struct Pool {
    std::mutex init_mu;
    bool initialized = false;
    bool atexit_registered = false;
    int test_override = -1;  // -1: read env/default
    uint32_t active_workers = 0;

    WorkerSlot workers[kMaxWorkers];
    platform::WakeSignal main_done;

    std::atomic<bool> stop{false};
    uint64_t current_gen = 0;

    // Active fork-join batch (immutable while remaining_workers > 0).
    RangeFn fn = nullptr;
    void* ctx = nullptr;
    uint32_t count = 0;
    uint32_t grain = 1;
    std::atomic<uint32_t> next_idx{0};
    std::atomic<uint32_t> remaining_workers{0};

    void run_chunks(uint32_t lane) {
        const uint32_t n = count;
        const uint32_t g = grain;
        const RangeFn f = fn;
        void* const c = ctx;
        const bool prev = t_in_job;
        t_in_job = true;
        for (;;) {
            const uint32_t begin = next_idx.fetch_add(g, std::memory_order_relaxed);
            if (begin >= n) break;
            const uint32_t end = (n - begin < g) ? n : (begin + g);
            f(begin, end, lane, c);
        }
        t_in_job = prev;
    }

    void worker_loop(uint32_t idx) {
        uint64_t seen = 0;
        WorkerSlot& slot = workers[idx];
        for (;;) {
            const uint64_t tg = slot.target_gen.load(std::memory_order_acquire);
            if (tg != seen) {
                seen = tg;
                run_chunks(idx + 1);
                if (remaining_workers.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                    main_done.notify();
                }
                continue;
            }
            if (stop.load(std::memory_order_acquire)) return;
            slot.wake.wait();
        }
    }

    uint32_t resolve_count_locked() const {
        if (test_override >= 0) return std::min<uint32_t>(uint32_t(test_override), kMaxWorkers);
        if (const char* env = std::getenv("RADICAL_WORKER_THREADS")) {
            if (*env) {
                char* end = nullptr;
                long v = std::strtol(env, &end, 10);
                if (end && end != env && v >= 0) {
                    return std::min<uint32_t>(uint32_t(v), kMaxWorkers);
                }
            }
        }
        return default_worker_count();
    }

    uint32_t ensure_started() {
        if (initialized) return active_workers;
        std::lock_guard<std::mutex> lock(init_mu);
        if (initialized) return active_workers;
        stop.store(false, std::memory_order_release);
        current_gen = 0;
        const uint32_t want = resolve_count_locked();
        uint32_t started = 0;
        for (uint32_t i = 0; i < want; i++) {
            workers[i].target_gen.store(0, std::memory_order_relaxed);
            char name[24];
            std::snprintf(name, sizeof name, "radical_worker%u", i);
            if (workers[i].thread.start(name, [this, i] { worker_loop(i); })) {
                workers[i].started = true;
                started++;
            } else {
                break;
            }
        }
        active_workers = started;
        initialized = true;
        if (started > 0 && !atexit_registered) {
            atexit_registered = true;
            std::atexit(shutdown);
        }
        return active_workers;
    }

    void stop_all() {
        std::lock_guard<std::mutex> lock(init_mu);
        if (!initialized) return;
        stop.store(true, std::memory_order_release);
        for (uint32_t i = 0; i < active_workers; i++) {
            if (workers[i].started) workers[i].wake.notify();
        }
        for (uint32_t i = 0; i < active_workers; i++) {
            if (workers[i].started) {
                workers[i].thread.join();
                workers[i].started = false;
            }
        }
        active_workers = 0;
        initialized = false;
    }
};

Pool& pool() {
    static Pool p;
    return p;
}

}  // namespace

uint32_t default_worker_count() {
#ifdef __vita__
    // PS Vita exposes 3 app ARM cores: main + 1 worker (2 cores) leaves the 3rd core for the render thread
    // and audio output without oversubscribing. Overridable via RADICAL_WORKER_THREADS=0/1/2.
    return 1;
#else
    const unsigned hw = std::thread::hardware_concurrency();
    if (hw <= 1) return 0;
    return std::min<uint32_t>(hw - 1, 4u);
#endif
}

uint32_t configured_worker_count() {
    Pool& p = pool();
    std::lock_guard<std::mutex> lock(p.init_mu);
    return p.resolve_count_locked();
}

uint32_t worker_count() { return pool().ensure_started(); }

bool in_worker_job() { return t_in_job; }

void parallel_for_raw(uint32_t count, uint32_t grain, RangeFn fn, void* ctx) {
    if (count == 0 || !fn) return;
    if (grain == 0) grain = 1;
    Pool& p = pool();
    const uint32_t nworkers = p.ensure_started();
    if (nworkers == 0 || t_in_job || count <= grain) {
        const bool prev = t_in_job;
        t_in_job = true;
        fn(0, count, 0, ctx);
        t_in_job = prev;
        return;
    }

    const uint32_t chunks = (count + grain - 1) / grain;
    const uint32_t wake_n = std::min(nworkers, chunks - 1);
    if (wake_n == 0) {
        const bool prev = t_in_job;
        t_in_job = true;
        fn(0, count, 0, ctx);
        t_in_job = prev;
        return;
    }

    p.fn = fn;
    p.ctx = ctx;
    p.count = count;
    p.grain = grain;
    p.next_idx.store(0, std::memory_order_relaxed);
    p.remaining_workers.store(wake_n, std::memory_order_relaxed);
    const uint64_t gen = ++p.current_gen;
    std::atomic_thread_fence(std::memory_order_release);

    for (uint32_t i = 0; i < wake_n; i++) {
        p.workers[i].target_gen.store(gen, std::memory_order_release);
        p.workers[i].wake.notify();
    }

    // Main thread participates as lane 0 while workers steal remaining chunks.
    p.run_chunks(0);

    // Brief spin before kernel wait so short batches avoid semaphore/CV round-trip latency.
    for (int spin = 0; spin < 256 && p.remaining_workers.load(std::memory_order_acquire) != 0; spin++) {
#if defined(__arm__) || defined(__aarch64__)
        __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
        __asm__ volatile("pause" ::: "memory");
#endif
    }
    while (p.remaining_workers.load(std::memory_order_acquire) != 0) {
        p.main_done.wait();
    }
}

void shutdown() { pool().stop_all(); }

void configure_for_tests(int workers) {
    Pool& p = pool();
    p.stop_all();
    std::lock_guard<std::mutex> lock(p.init_mu);
    p.test_override = workers;
}

}  // namespace radical::jobs
