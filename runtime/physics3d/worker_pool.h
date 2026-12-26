// Multi-threaded task queue and worker pool for Physics3D (PhysX PxCpuDispatcher backend).
//
// Uses platform::Mutex and platform::CondVar (Vita-safe: zero std::mutex / pthread semaphore leaks)
// and spawns Vita kernel threads pinned to Core 2 first (keeping Core 1 isolated for Realtime audio
// output and allocation-free utilities; skipping the GC's VM-thread wrap when linked with
// --wrap=sceKernelCreateThread) or std::thread on PC/Linux.
//
// When worker_count == 0, submit() executes tasks inline on the calling thread with zero locking.
// When worker_count > 0, the main thread also helps drain the queue during help_until_step_done()
// so all available cores participate without deadlock even under deeply nested sub-task fan-out.
#pragma once

#include "core/cond_var.h"
#include "core/mutex.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <vector>

#ifdef __vita__
#include <pthread.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

extern "C" SceUID __real_sceKernelCreateThread(const char* name, SceKernelThreadEntry entry, int priority, SceSize stack,
                                               SceUInt attr, int affinity, const SceKernelThreadOptParam* option)
    __attribute__((weak));
extern "C" void radical_note_thread(int uid) __attribute__((weak));
#else
#include <thread>
#endif

namespace radical::physics3d {

class WorkerPool {
public:
    using RunFn = void (*)(void*);

    static constexpr uint32_t kDefaultStackBytes = 256u * 1024u;
    static constexpr int kVitaDefaultPriority = 0x10000100;
    // PS Vita user-core affinity mask constants (matching SCE_KERNEL_CPU_MASK_USER_1/2 in threadmgr.h).
    static constexpr int kVitaCpuMaskUser1 = 0x20000;
    static constexpr int kVitaCpuMaskUser2 = 0x40000;
    // Place worker 0 on Core 2 so Core 1 stays isolated for Priority::Realtime radical_audio_out
    // and allocation-free utilities (preventing __malloc_lock preemption and audio-grain stalls).
    // Note: RADICAL_PHYSICS_WORKERS=2 spills worker 1 onto Core 1 (benchmarking/debug only;
    // sacrifices Core 1 audio isolation).
    static constexpr int vita_worker_affinity(uint32_t index) noexcept {
        return (index & 1u) == 0 ? kVitaCpuMaskUser2 : kVitaCpuMaskUser1;
    }
    // Match NativeThread::Priority::Low (current + 8, clamped to [64, 191]) so radical_px0 shares
    // Core 2 FIFO with Priority::Low audio/preload workers and can never preempt a worker holding
    // vitasdk newlib's global non-PI __malloc_lock.
    static constexpr int vita_worker_priority(int current) noexcept {
        if (current >= 64 && current <= 191) {
            return current + 8 > 191 ? 191 : current + 8;
        }
        return current > 0 ? current : kVitaDefaultPriority;
    }
#ifdef __vita__
    static constexpr uint32_t kMaxWorkers = 2u;
    // 1 Core 2 worker + cooperative Core 0 main thread gives 2-core PhysX parallelism while keeping
    // Core 1 completely free for Priority::Realtime audio output.
    static constexpr uint32_t kPlatformDefaultWorkers = 1u;
#else
    static constexpr uint32_t kMaxWorkers = 8u;
    static constexpr uint32_t kPlatformDefaultWorkers = 0u;
#endif

    static uint32_t resolve_worker_count(int requested = -1) {
        if (requested >= 0) {
            return uint32_t(std::min<int>(requested, int(kMaxWorkers)));
        }
        if (const char* env = std::getenv("RADICAL_PHYSICS_WORKERS"); env && *env) {
            char* end = nullptr;
            const long parsed = std::strtol(env, &end, 10);
            if (end != env && parsed >= 0) {
                return uint32_t(std::min<long>(parsed, long(kMaxWorkers)));
            }
        }
        return kPlatformDefaultWorkers;
    }

    WorkerPool() = default;
    ~WorkerPool() { shutdown(); }
    WorkerPool(const WorkerPool&) = delete;
    WorkerPool& operator=(const WorkerPool&) = delete;

    uint32_t start(uint32_t requested) {
        shutdown();
        const uint32_t count = std::min(requested, kMaxWorkers);
        if (count == 0) return 0;

        {
            std::lock_guard<platform::Mutex> lk(mu_);
            stop_ = false;
            step_done_ = true;
            head_ = 0;
            tail_ = 0;
            idle_workers_ = 0;
            main_waiting_ = false;
            if (ring_.size() < 256) ring_.assign(256, TaskEntry{});
        }

#ifdef __vita__
        static_assert(kVitaCpuMaskUser1 == SCE_KERNEL_CPU_MASK_USER_1, "Vita CPU mask User 1 mismatch");
        static_assert(kVitaCpuMaskUser2 == SCE_KERNEL_CPU_MASK_USER_2, "Vita CPU mask User 2 mismatch");
        const int prio = vita_worker_priority(sceKernelGetThreadCurrentPriority());
        auto create_fn = __real_sceKernelCreateThread ? __real_sceKernelCreateThread : sceKernelCreateThread;
        workers_.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            char name[32];
            std::snprintf(name, sizeof name, "radical_px%u", unsigned(i));
            const int affinity = vita_worker_affinity(i);
            SceUID uid = create_fn(name, &WorkerPool::vita_entry, prio, SceSize(kDefaultStackBytes), 0, affinity,
                                   nullptr);
            if (uid < 0 && affinity != SCE_KERNEL_THREAD_CPU_AFFINITY_MASK_DEFAULT) {
                uid = create_fn(name, &WorkerPool::vita_entry, prio, SceSize(kDefaultStackBytes), 0,
                                SCE_KERNEL_THREAD_CPU_AFFINITY_MASK_DEFAULT, nullptr);
            }
            if (uid < 0) break;
            if (radical_note_thread) radical_note_thread(uid);
            WorkerPool* self = this;
            if (sceKernelStartThread(uid, sizeof self, &self) < 0) {
                sceKernelDeleteThread(uid);
                break;
            }
            workers_.push_back(uid);
        }
        worker_count_ = uint32_t(workers_.size());
#else
        workers_.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            try {
                workers_.emplace_back([this] { worker_loop(); });
            } catch (...) {
                break;
            }
        }
        worker_count_ = uint32_t(workers_.size());
#endif
        return worker_count_;
    }

    void shutdown() {
        if (workers_.empty()) {
            worker_count_ = 0;
            return;
        }
        {
            std::lock_guard<platform::Mutex> lk(mu_);
            stop_ = true;
            step_done_ = true;
            worker_cv_.notify_all();
            if (main_waiting_) main_cv_.notify_one();
        }
#ifdef __vita__
        for (SceUID uid : workers_) {
            if (uid < 0) continue;
            int status = 0;
            sceKernelWaitThreadEnd(uid, &status, nullptr);
            sceKernelDeleteThread(uid);
        }
#else
        for (auto& t : workers_) {
            if (t.joinable()) t.join();
        }
#endif
        workers_.clear();
        worker_count_ = 0;
        {
            std::lock_guard<platform::Mutex> lk(mu_);
            head_ = 0;
            tail_ = 0;
            idle_workers_ = 0;
            main_waiting_ = false;
            stop_ = false;
        }
    }

    uint32_t worker_count() const noexcept { return worker_count_; }

    void submit(void* task, RunFn fn) {
        if (worker_count_ == 0) {
            fn(task);
            return;
        }
        std::lock_guard<platform::Mutex> lk(mu_);
        push_locked({task, fn});
        const size_t queued = queue_size_locked();
        if (idle_workers_ > 0) worker_cv_.notify_one();
        if (main_waiting_ && queued > idle_workers_) main_cv_.notify_one();
    }

    void begin_step() {
        std::lock_guard<platform::Mutex> lk(mu_);
        step_done_ = false;
    }

    void signal_step_done() {
        std::lock_guard<platform::Mutex> lk(mu_);
        step_done_ = true;
        if (main_waiting_) main_cv_.notify_one();
    }

    // Main-thread cooperative drain: runs queued tasks alongside workers until signal_step_done()
    // is invoked. Returns immediately when worker_count == 0.
    void help_until_step_done() {
        if (worker_count_ == 0) return;
        for (;;) {
            TaskEntry item{};
            {
                std::unique_lock<platform::Mutex> lk(mu_);
                for (;;) {
                    if (!empty_locked()) {
                        item = pop_locked();
                        break;
                    }
                    if (step_done_ || stop_) return;
                    main_waiting_ = true;
                    main_cv_.wait(lk);
                    main_waiting_ = false;
                }
            }
            item.fn(item.task);
        }
    }

private:
    struct TaskEntry {
        void* task = nullptr;
        RunFn fn = nullptr;
    };

    bool empty_locked() const noexcept { return head_ == tail_; }
    size_t queue_size_locked() const noexcept { return (tail_ - head_) & (ring_.size() - 1); }

    void push_locked(TaskEntry entry) {
        const size_t cap = ring_.size();
        const size_t mask = cap - 1;
        if (((tail_ + 1) & mask) == head_) {
            const size_t new_cap = cap ? cap * 2 : 256;
            std::vector<TaskEntry> next(new_cap);
            size_t n = 0;
            while (head_ != tail_) {
                next[n++] = ring_[head_];
                head_ = (head_ + 1) & mask;
            }
            ring_.swap(next);
            head_ = 0;
            tail_ = n;
        }
        ring_[tail_] = entry;
        tail_ = (tail_ + 1) & (ring_.size() - 1);
    }

    TaskEntry pop_locked() noexcept {
        TaskEntry entry = ring_[head_];
        head_ = (head_ + 1) & (ring_.size() - 1);
        return entry;
    }

    void worker_loop() {
        for (;;) {
            TaskEntry item{};
            {
                std::unique_lock<platform::Mutex> lk(mu_);
                while (empty_locked() && !stop_) {
                    ++idle_workers_;
                    worker_cv_.wait(lk);
                    --idle_workers_;
                }
                if (empty_locked()) {
                    if (stop_) return;
                    continue;
                }
                item = pop_locked();
            }
            item.fn(item.task);
        }
    }

#ifdef __vita__
    static int vita_entry(SceSize, void* argp) noexcept {
        WorkerPool* pool = *static_cast<WorkerPool**>(argp);
        pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, nullptr);
        pool->worker_loop();
        platform::release_thread_cond_var();
        return 0;
    }
    std::vector<SceUID> workers_;
#else
    std::vector<std::thread> workers_;
#endif

    uint32_t worker_count_ = 0;
    platform::Mutex mu_;
    platform::CondVar worker_cv_;
    platform::CondVar main_cv_;
    std::vector<TaskEntry> ring_;
    size_t head_ = 0;
    size_t tail_ = 0;
    uint32_t idle_workers_ = 0;
    bool main_waiting_ = false;
    bool stop_ = false;
    bool step_done_ = true;
};

}  // namespace radical::physics3d
