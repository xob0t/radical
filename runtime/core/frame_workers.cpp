#include "core/frame_workers.h"

#include <algorithm>
#include <atomic>
#include <optional>

#include "core/native_thread.h"

namespace radical {
namespace {

class Pool {
    using Thread = platform::NativeThread;
    struct Worker {
        platform::WakeSignal wake;
        std::atomic<bool> requested{false};
        Thread thread;
    };
    Worker workers_[FrameWorkers::max_workers];
    platform::WakeSignal done_;
    std::atomic<unsigned> remaining_{0};
    static_assert(std::atomic<uint32_t>::is_always_lock_free);
    std::atomic<uint32_t> next_{0};
    bool stopping_ = false;  // Published by requested, only set between batches.
    unsigned count_ = 0;

    size_t work_count_ = 0;
    FrameWorkers::Task execute_ = nullptr;
    void* work_ = nullptr;

    void claim(uint32_t worker_id) {
        for (;;) {
            const uint32_t i = next_.fetch_add(1, std::memory_order_relaxed);
            if (i >= work_count_) return;
            execute_(work_, i, worker_id);
        }
    }

    void run(Worker& worker, uint32_t id) {
        for (;;) {
            while (!worker.requested.exchange(false, std::memory_order_acquire)) worker.wake.wait();
            if (stopping_) return;
            claim(id);
            // The last worker publishes every worker's stores before dispatch returns.
            if (remaining_.fetch_sub(1, std::memory_order_acq_rel) == 1) done_.notify();
        }
    }

    void wake_all() {
        for (unsigned i = 0; i < count_; ++i) {
            workers_[i].requested.store(true, std::memory_order_release);
            workers_[i].wake.notify();
        }
    }

public:
    unsigned count() const { return count_; }

    Pool() {
        unsigned limit = FrameWorkers::max_workers;
#ifndef __vita__
        const unsigned cores = std::thread::hardware_concurrency();
        limit = cores > 1 ? std::min(limit, cores - 1) : 0;
#endif
        for (unsigned i = 0; i < limit; ++i) {
            Worker& w = workers_[i];
            if (!w.thread.start(i ? "radical_frame2" : "radical_frame1", [this, &w, i] { run(w, i + 1); },
                                Thread::kDefaultStack, Thread::Priority::Normal,
                                i ? Thread::Affinity::Core2 : Thread::Affinity::Core1)) break;
            ++count_;
        }
    }

    ~Pool() {
        stopping_ = true;
        wake_all();
        for (unsigned i = 0; i < count_; ++i) workers_[i].thread.join();
    }

    void dispatch(void* work, size_t count, FrameWorkers::Task execute) {
        work_ = work;
        work_count_ = count;
        execute_ = execute;
        next_.store(0, std::memory_order_relaxed);
        remaining_.store(count_, std::memory_order_relaxed);
        wake_all();
        claim(0);
        while (remaining_.load(std::memory_order_acquire)) done_.wait();
    }
};

std::optional<Pool> pool;
}  // namespace

bool FrameWorkers::available() {
    if (!pool) pool.emplace();
    return pool->count() != 0;
}

unsigned FrameWorkers::count() { return pool ? pool->count() : 0; }

void FrameWorkers::dispatch(void* work, size_t count, Task execute) {
    if (!pool) pool.emplace();
    pool->dispatch(work, count, execute);
}

void FrameWorkers::shutdown() { pool.reset(); }

}  // namespace radical
