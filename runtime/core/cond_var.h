// Condition variable safe for timed and untimed waits on PS Vita as well as PC/Linux.
//
// On PS Vita (vitasdk), std::condition_variable::wait_for / wait_until go through libstdc++'s
// system_clock::now() (gettimeofday -> sceKernelLibcGettimeofday), while pthread-embedded's
// pte_relmillisecs() compares the deadline against ftime() -> clock_gettime(CLOCK_REALTIME)
// -> sceRtcGetCurrentClock(&dt, 0). When those clocks disagree (e.g. local time vs UTC), the
// deadline is already in the past, pte_relmillisecs() returns 0 ms, and timed waits spin at
// 100% CPU instead of sleeping — starving lower-priority threads. In addition, pthread-embedded's
// cancellable wait polls every 500 us on pthread_create threads even for untimed waits.
//
// On PS Vita, platform::CondVar maintains an intrusive FIFO waiter list guarded by a tiny
// atomic_flag spinlock (with sceKernelDelayThread(100) backoff so a lower-priority holder can
// never be starved) and an atomic waiter count. Each waiting thread parks on its own cached
// thread_local kernel semaphore (VitaThreadSema) with relative microsecond timeouts (sliced at
// <= 1000 s to avoid 32-bit SceUInt overflow):
//   - notify_one() / notify_all() detach exact currently-queued waiter nodes under queue_lock_
//     (splicing the intrusive list with zero heap allocations, noexcept) and signal their private
//     semaphores outside queue_lock_, so a waiter arriving after notify_all() can never steal a
//     wakeup meant for an earlier waiter (critical for shared CVs such as object.cpp's
//     SpinRwWaitBucket / g_snapshot_cv, texture_pack_preload's io_cv_, and dn2cpp's shared CVs).
//   - CondVar itself holds zero kernel semaphores and zero std::mutex (on vitasdk, std::mutex
//     lazily allocates a kernel semaphore on first lock). Unwaited notify_one()/notify_all()
//     returns immediately on an atomic waiters_ == 0 check — safe for GC-allocated primitives
//     whose destructors never run.
//   - On timeout racing a concurrent notify, the waiter sees w.signaled == true and waits on its
//     private semaphore for the notifier's guaranteed signal(), keeping the thread semaphore at
//     0 tokens, guaranteeing both the Waiter node and thread semaphore outlive signal(), and
//     never dropping a notify_one().
//   - On pthreads, ~VitaThreadSema() frees the cached semaphore via pthread TLS cleanup. Raw
//     Vita kernel threads (NativeThread) call release_thread_cond_var() before exiting.
//   - VitaThreadSema verifies owner_ == sceKernelGetThreadId() on every wait so an accidental
//     plain -lpthread link (which collapses GCC emutls to process-global storage) fails loudly
//     instead of silently sharing one semaphore across threads.
//
// On non-Vita targets platform::CondVar is a thin wrapper around std::condition_variable; the
// FIFO waiter-queue state machine (detail::WaitQueueCondVar) is exposed as a template so
// host-side unit tests verify its wakeup isolation, zero-allocation broadcast, timeout races,
// and stress behavior against a fake per-thread semaphore.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <thread>

#ifdef __vita__
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#else
#include <condition_variable>
#endif

namespace radical::platform {

namespace detail {

// Converts a positive std::chrono::duration to ceiling microseconds (at least 1 us), or 0 if <= 0.
// Clamps absurdly huge durations (e.g. time_point::max() - now) to avoid signed overflow.
template <class Rep, class Period>
inline uint64_t duration_to_ceil_us(const std::chrono::duration<Rep, Period>& rel_time) {
    if (rel_time <= std::chrono::duration<Rep, Period>::zero()) return 0;
    constexpr auto kMaxSafeSec = std::chrono::seconds(int64_t(100) * 365 * 24 * 3600);
    if (rel_time >= kMaxSafeSec) return uint64_t(kMaxSafeSec.count()) * 1000000u;
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(rel_time);
    const uint64_t whole_us = uint64_t(us.count());
    return (us < rel_time) ? (whole_us + 1u) : whole_us;
}

// Lightweight spinlock with priority-inversion-safe sleep backoff on Vita. Holds zero kernel
// objects and guards only short O(1) pointer manipulations (never syscalls or allocations).
struct QueueLock {
    std::atomic_flag flag = ATOMIC_FLAG_INIT;

    void lock() noexcept {
        for (int spins = 0; flag.test_and_set(std::memory_order_acquire); ++spins) {
            if (spins < 16) {
                std::this_thread::yield();
            } else {
#ifdef __vita__
                sceKernelDelayThread(100);  // lets a lower-priority holder run and release
#else
                std::this_thread::yield();
#endif
            }
        }
    }

    void unlock() noexcept { flag.clear(std::memory_order_release); }
};

// Intrusive FIFO condition variable where every waiting thread blocks on its own per-thread
// semaphore `ThreadSema::current()`. Lock order: caller's mutex -> queue_lock_ (leaf lock;
// `signal()` is always called after releasing `queue_lock_`, with zero heap allocation).
template <class ThreadSema>
class WaitQueueCondVar {
public:
    static constexpr uint32_t kMaxSemaSliceUs = 1000000000u;  // 1000 s (< UINT32_MAX us)

    WaitQueueCondVar() = default;
    ~WaitQueueCondVar() = default;
    WaitQueueCondVar(const WaitQueueCondVar&) = delete;
    WaitQueueCondVar& operator=(const WaitQueueCondVar&) = delete;

    void notify_one() noexcept {
        if (waiters_.load(std::memory_order_seq_cst) == 0) return;
        ThreadSema* target = nullptr;
        {
            LockGuard guard(queue_lock_);
            if (Waiter* w = head_) {
                unlink_locked(w);
                w->signaled = true;
                target = w->sema;
            }
        }
        if (target) target->signal();
    }

    void notify_all() noexcept {
        if (waiters_.load(std::memory_order_seq_cst) == 0) return;
        Waiter* batch = nullptr;
        {
            LockGuard guard(queue_lock_);
            batch = head_;
            head_ = nullptr;
            tail_ = nullptr;
            waiters_.store(0, std::memory_order_release);
            // Keep w->next intact as a detached singly-linked list. Every detached waiter is
            // proven to remain blocked in wait()/wait_for_us() (keeping both `w` and `w->sema`
            // alive) until its own `s->signal()` executes below.
            for (Waiter* w = batch; w; w = w->next) {
                w->prev = nullptr;
                w->queued = false;
                w->signaled = true;
            }
        }
        for (Waiter* w = batch; w;) {
            Waiter* next = w->next;
            ThreadSema* s = w->sema;
            w->next = nullptr;
            s->signal();
            w = next;
        }
    }

    void wait(std::unique_lock<std::mutex>& lock) {
        ThreadSema& sema = ThreadSema::current();
        if (!sema.valid()) {
            lock.unlock();
            ThreadSema::delay_us(1000u);
            lock.lock();
            return;
        }
        Waiter w{&sema, nullptr, nullptr, false, false};
        {
            LockGuard guard(queue_lock_);
            push_locked(&w);
        }
        lock.unlock();
        const bool woken = sema.wait();
        if (!woken) {
            bool must_drain = false;
            {
                LockGuard guard(queue_lock_);
                if (w.queued) {
                    unlink_locked(&w);
                } else if (w.signaled) {
                    must_drain = true;
                }
            }
            if (must_drain) sema.wait();
        }
        lock.lock();
    }

    template <class Pred>
    void wait(std::unique_lock<std::mutex>& lock, Pred pred) {
        while (!pred()) wait(lock);
    }

    // Sleeps until notified or min(timeout_us, kMaxSemaSliceUs) elapses. Returns true if woken by
    // notify (or at a slice boundary so the caller re-checks its predicate under `lock`), false on
    // timeout. Slicing avoids 32-bit SceUInt overflow and eliminates any missed-notify window
    // between slices.
    bool wait_for_us(std::unique_lock<std::mutex>& lock, uint64_t timeout_us) {
        if (timeout_us == 0) return false;
        const bool sliced = timeout_us > kMaxSemaSliceUs;
        const uint32_t slice_us = sliced ? kMaxSemaSliceUs : uint32_t(timeout_us);
        ThreadSema& sema = ThreadSema::current();
        if (!sema.valid()) {
            lock.unlock();
            ThreadSema::delay_us(slice_us);
            lock.lock();
            return sliced;
        }
        Waiter w{&sema, nullptr, nullptr, false, false};
        {
            LockGuard guard(queue_lock_);
            push_locked(&w);
        }
        lock.unlock();
        bool woken = sema.wait_for_us(slice_us);
        if (!woken) {
            bool must_drain = false;
            {
                LockGuard guard(queue_lock_);
                if (w.queued) {
                    unlink_locked(&w);
                } else if (w.signaled) {
                    must_drain = true;
                }
            }
            if (must_drain) {
                // Notifier already unlinked `w` and will call `sema.signal()` outside queue_lock_.
                // Wait for that guaranteed token so `sema` stays at 0 and both `w` and `sema`
                // outlive `signal()`, and report woken=true so a notify_one() is never dropped.
                sema.wait();
                woken = true;
            }
        }
        lock.lock();
        return woken || sliced;
    }

    // Sleeps until notified or `timeout_ms` elapses. Returns true if woken by notify, false on timeout.
    bool wait_for_ms(std::unique_lock<std::mutex>& lock, int timeout_ms) {
        if (timeout_ms <= 0) return false;
        return wait_for_us(lock, uint64_t(timeout_ms) * 1000u);
    }

    template <class Pred>
    bool wait_for_ms(std::unique_lock<std::mutex>& lock, int timeout_ms, Pred pred) {
        if (pred()) return true;
        if (timeout_ms <= 0) return false;
        const uint64_t start_us = ThreadSema::now_us();
        const uint64_t dur_us = uint64_t(timeout_ms) * 1000u;
        const uint64_t end_us = (UINT64_MAX - start_us > dur_us) ? (start_us + dur_us) : UINT64_MAX;
        while (!pred()) {
            const uint64_t cur_us = ThreadSema::now_us();
            if (cur_us >= end_us) return pred();
            wait_for_us(lock, end_us - cur_us);
        }
        return true;
    }

    template <class Rep, class Period>
    bool wait_for(std::unique_lock<std::mutex>& lock, const std::chrono::duration<Rep, Period>& rel_time) {
        const uint64_t us = duration_to_ceil_us(rel_time);
        return us > 0 && wait_for_us(lock, us);
    }

    template <class Rep, class Period, class Pred>
    bool wait_for(std::unique_lock<std::mutex>& lock, const std::chrono::duration<Rep, Period>& rel_time, Pred pred) {
        if (pred()) return true;
        const uint64_t dur_us = duration_to_ceil_us(rel_time);
        if (dur_us == 0) return false;
        const uint64_t start_us = ThreadSema::now_us();
        const uint64_t end_us = (UINT64_MAX - start_us > dur_us) ? (start_us + dur_us) : UINT64_MAX;
        while (!pred()) {
            const uint64_t cur_us = ThreadSema::now_us();
            if (cur_us >= end_us) return pred();
            wait_for_us(lock, end_us - cur_us);
        }
        return true;
    }

    // Computes relative duration using the caller's own Clock::now() (same clock, no cross-clock
    // mismatch) and sleeps via wait_for_us().
    template <class Clock, class Duration>
    bool wait_until(std::unique_lock<std::mutex>& lock, const std::chrono::time_point<Clock, Duration>& abs_time) {
        const auto now = Clock::now();
        if (abs_time <= now) return false;
        const uint64_t us = duration_to_ceil_us(abs_time - now);
        return us > 0 && wait_for_us(lock, us);
    }

    template <class Clock, class Duration, class Pred>
    bool wait_until(std::unique_lock<std::mutex>& lock, const std::chrono::time_point<Clock, Duration>& abs_time,
                    Pred pred) {
        while (!pred()) {
            const auto now = Clock::now();
            if (abs_time <= now) return pred();
            const uint64_t us = duration_to_ceil_us(abs_time - now);
            if (us == 0) return pred();
            wait_for_us(lock, us);
        }
        return true;
    }

    int waiters_for_test() const noexcept { return waiters_.load(std::memory_order_acquire); }

private:
    struct Waiter {
        ThreadSema* sema;
        Waiter* prev;
        Waiter* next;
        bool queued;
        bool signaled;
    };

    struct LockGuard {
        QueueLock& lock;
        explicit LockGuard(QueueLock& l) noexcept : lock(l) { lock.lock(); }
        ~LockGuard() { lock.unlock(); }
        LockGuard(const LockGuard&) = delete;
        LockGuard& operator=(const LockGuard&) = delete;
    };

    void push_locked(Waiter* w) noexcept {
        w->prev = tail_;
        w->next = nullptr;
        if (tail_) tail_->next = w;
        else head_ = w;
        tail_ = w;
        w->queued = true;
        w->signaled = false;
        waiters_.fetch_add(1, std::memory_order_seq_cst);
    }

    void unlink_locked(Waiter* w) noexcept {
        if (w->prev) w->prev->next = w->next;
        else head_ = w->next;
        if (w->next) w->next->prev = w->prev;
        else tail_ = w->prev;
        w->prev = nullptr;
        w->next = nullptr;
        w->queued = false;
        waiters_.fetch_sub(1, std::memory_order_release);
    }

    QueueLock queue_lock_;
    Waiter* head_ = nullptr;
    Waiter* tail_ = nullptr;
    std::atomic<int> waiters_{0};
};

#ifdef __vita__
class VitaThreadSema {
public:
    VitaThreadSema() = default;
    ~VitaThreadSema() { release(); }
    VitaThreadSema(const VitaThreadSema&) = delete;
    VitaThreadSema& operator=(const VitaThreadSema&) = delete;

    static VitaThreadSema& current() noexcept {
        VitaThreadSema& s = slot();
        const SceUID self = sceKernelGetThreadId();
        // Catch broken emutls (missing -Wl,--whole-archive pthread causes GCC's weak pthread_cancel
        // check to fall back to process-global storage, which would share one semaphore across threads).
        if (s.owner_ != 0 && s.owner_ != self) __builtin_trap();
        if (s.sema_ < 0) {
            s.sema_ = sceKernelCreateSema("radical_cv_t", 0, 0, 0x7fff, nullptr);
            if (s.sema_ >= 0) s.owner_ = self;
        }
        return s;
    }

    // Explicitly frees the calling thread's cached semaphore if created; safe and zero-syscall if
    // the thread never waited, and idempotent with ~VitaThreadSema().
    static void release_current() noexcept { slot().release(); }

    void release() noexcept {
        if (sema_ >= 0) {
            sceKernelDeleteSema(sema_);
            sema_ = -1;
        }
        owner_ = 0;
    }

    bool valid() const noexcept { return sema_ >= 0; }
    void signal() noexcept {
        const SceUID id = sema_;
        if (id >= 0) sceKernelSignalSema(id, 1);
    }
    bool wait() noexcept { return sema_ >= 0 && sceKernelWaitSema(sema_, 1, nullptr) >= 0; }
    bool wait_for_us(uint32_t timeout_us) noexcept {
        if (sema_ < 0) return false;
        SceUInt t = SceUInt(timeout_us);
        return sceKernelWaitSema(sema_, 1, &t) >= 0;
    }
    static uint64_t now_us() noexcept { return uint64_t(sceKernelGetProcessTimeWide()); }
    static void delay_us(uint32_t us) noexcept { sceKernelDelayThread(SceUInt(us)); }

private:
    static VitaThreadSema& slot() noexcept {
        static thread_local VitaThreadSema tls;
        return tls;
    }

    SceUID sema_ = -1;
    SceUID owner_ = 0;
};
#endif

}  // namespace detail

// Frees any kernel semaphore cached in the calling thread's TLS by platform::CondVar.
// Safe to call when the thread never waited on a CondVar and idempotent with pthread TLS cleanup.
// Raw Vita kernel threads (NativeThread) call this before returning to the kernel.
inline void release_thread_cond_var() noexcept {
#ifdef __vita__
    detail::VitaThreadSema::release_current();
#endif
}

#ifdef __vita__
using CondVar = detail::WaitQueueCondVar<detail::VitaThreadSema>;
#else
class CondVar {
public:
    void notify_one() noexcept { cv_.notify_one(); }
    void notify_all() noexcept { cv_.notify_all(); }
    void wait(std::unique_lock<std::mutex>& lock) { cv_.wait(lock); }

    template <class Pred>
    void wait(std::unique_lock<std::mutex>& lock, Pred pred) {
        cv_.wait(lock, pred);
    }

    bool wait_for_ms(std::unique_lock<std::mutex>& lock, int timeout_ms) {
        if (timeout_ms <= 0) return false;
        return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms)) == std::cv_status::no_timeout;
    }

    template <class Pred>
    bool wait_for_ms(std::unique_lock<std::mutex>& lock, int timeout_ms, Pred pred) {
        if (pred()) return true;
        if (timeout_ms <= 0) return false;
        return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), pred);
    }

    template <class Rep, class Period>
    bool wait_for(std::unique_lock<std::mutex>& lock, const std::chrono::duration<Rep, Period>& rel_time) {
        if (rel_time <= std::chrono::duration<Rep, Period>::zero()) return false;
        return cv_.wait_for(lock, rel_time) == std::cv_status::no_timeout;
    }

    template <class Rep, class Period, class Pred>
    bool wait_for(std::unique_lock<std::mutex>& lock, const std::chrono::duration<Rep, Period>& rel_time, Pred pred) {
        if (pred()) return true;
        if (rel_time <= std::chrono::duration<Rep, Period>::zero()) return false;
        return cv_.wait_for(lock, rel_time, pred);
    }

    template <class Clock, class Duration>
    bool wait_until(std::unique_lock<std::mutex>& lock, const std::chrono::time_point<Clock, Duration>& abs_time) {
        return cv_.wait_until(lock, abs_time) == std::cv_status::no_timeout;
    }

    template <class Clock, class Duration, class Pred>
    bool wait_until(std::unique_lock<std::mutex>& lock, const std::chrono::time_point<Clock, Duration>& abs_time,
                    Pred pred) {
        return cv_.wait_until(lock, abs_time, pred);
    }

private:
    std::condition_variable cv_;
};
#endif

}  // namespace radical::platform
