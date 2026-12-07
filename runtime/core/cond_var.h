// Condition variable safe for timed waits on PS Vita as well as PC/Linux.
//
// On PS Vita (vitasdk), std::condition_variable::wait_for / wait_until go through libstdc++'s
// system_clock::now() (gettimeofday -> sceKernelLibcGettimeofday), while pthread-embedded's
// pte_relmillisecs() compares the deadline against ftime() -> clock_gettime(CLOCK_REALTIME)
// -> sceRtcGetCurrentClock(&dt, 0). When those clocks disagree (e.g. local time vs UTC), the
// deadline is already in the past, pte_relmillisecs() returns 0 ms, and timed waits spin at
// 100% CPU instead of sleeping — starving lower-priority threads. In addition, pthread-embedded's
// cancellable wait polls every 500 us on pthread_create threads even for untimed waits.
//
// On PS Vita, platform::CondVar lazily creates a kernel semaphore (sceKernelCreateSema) on the
// first actual wait and sleeps directly via sceKernelWaitSema with relative microsecond timeouts
// (sliced at <= 1000 s to avoid 32-bit SceUInt overflow) and a leaf mutex protecting its waiter
// count. notify_one() and notify_all() are safe whether or not the caller holds its own mutex,
// with zero lost wakeups, zero clock conversions, and zero kernel semaphore allocation for
// unwaited instances (important for GC-allocated primitives such as dn2cpp's Dn2CppWaitCondition).
// On non-Vita targets it is a thin wrapper around std::condition_variable; the semaphore state
// machine (detail::SemaCondVar) is exposed as a template so host-side unit tests verify its waiter
// accounting against a fake semaphore.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <mutex>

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

// Waiter-accounting condition variable built on a counting semaphore `Sema` with relative
// microsecond timeouts. Lock order: caller's mutex -> state_mu_ (leaf lock, never acquires
// caller's mutex). Invariant while state_mu_ is held:
//   waiters_ + sema_tokens == threads_in_or_entering_wait + timed_out_threads_pending_cleanup
// Because every notify moves count from waiters_ into sema_tokens, a timed-out thread that sees
// waiters_ == 0 under state_mu_ is guaranteed a leftover token in sema_ to reclaim via poll().
template <class Sema>
class SemaCondVar {
public:
    static constexpr uint32_t kMaxSemaSliceUs = 1000000000u;  // 1000 s (< UINT32_MAX us)

    template <class... Args>
    explicit SemaCondVar(Args&&... args) : sema_(static_cast<Args&&>(args)...) {}
    ~SemaCondVar() = default;
    SemaCondVar(const SemaCondVar&) = delete;
    SemaCondVar& operator=(const SemaCondVar&) = delete;

    void notify_one() {
        std::lock_guard<std::mutex> guard(state_mu_);
        if (waiters_ > 0) {
            waiters_--;
            if (sema_.valid()) sema_.signal(1);
        }
    }

    void notify_all() {
        std::lock_guard<std::mutex> guard(state_mu_);
        if (waiters_ > 0) {
            const int n = waiters_;
            waiters_ = 0;
            if (sema_.valid()) sema_.signal(n);
        }
    }

    void wait(std::unique_lock<std::mutex>& lock) {
        bool ready = false;
        {
            std::lock_guard<std::mutex> guard(state_mu_);
            ready = sema_.ensure_created();
            if (ready) waiters_++;
        }
        if (!ready) {
            lock.unlock();
            sema_.delay_us(1000u);
            lock.lock();
            return;
        }
        lock.unlock();
        const bool signalled = sema_.wait();
        if (!signalled) {
            std::lock_guard<std::mutex> guard(state_mu_);
            if (waiters_ > 0) waiters_--;
            else sema_.poll();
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
        bool ready = false;
        {
            std::lock_guard<std::mutex> guard(state_mu_);
            ready = sema_.ensure_created();
            if (ready) waiters_++;
        }
        if (!ready) {
            lock.unlock();
            sema_.delay_us(slice_us);
            lock.lock();
            return sliced;
        }
        lock.unlock();
        const bool signalled = sema_.wait_for_us(slice_us);
        if (!signalled) {
            std::lock_guard<std::mutex> guard(state_mu_);
            if (waiters_ > 0) waiters_--;
            else sema_.poll();
        }
        lock.lock();
        return signalled || sliced;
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
        const uint64_t start_us = sema_.now_us();
        const uint64_t dur_us = uint64_t(timeout_ms) * 1000u;
        const uint64_t end_us = (UINT64_MAX - start_us > dur_us) ? (start_us + dur_us) : UINT64_MAX;
        while (!pred()) {
            const uint64_t cur_us = sema_.now_us();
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
        const uint64_t start_us = sema_.now_us();
        const uint64_t end_us = (UINT64_MAX - start_us > dur_us) ? (start_us + dur_us) : UINT64_MAX;
        while (!pred()) {
            const uint64_t cur_us = sema_.now_us();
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

    // For host-side tests inspecting the underlying fake semaphore and waiter count.
    Sema& sema_for_test() { return sema_; }
    int waiters_for_test() {
        std::lock_guard<std::mutex> guard(state_mu_);
        return waiters_;
    }

private:
    std::mutex state_mu_;
    Sema sema_;
    int waiters_ = 0;  // protected by state_mu_
};

#ifdef __vita__
class VitaSema {
public:
    VitaSema() = default;
    ~VitaSema() {
        if (sema_ >= 0) sceKernelDeleteSema(sema_);
    }
    VitaSema(const VitaSema&) = delete;
    VitaSema& operator=(const VitaSema&) = delete;

    bool valid() const { return sema_ >= 0; }
    bool ensure_created() {
        if (sema_ >= 0) return true;
        sema_ = sceKernelCreateSema("radical_cv", 0, 0, 0x7fff, nullptr);
        return sema_ >= 0;
    }
    void signal(int count) { sceKernelSignalSema(sema_, count); }
    bool wait() { return sceKernelWaitSema(sema_, 1, nullptr) >= 0; }
    bool wait_for_us(uint32_t timeout_us) {
        SceUInt t = SceUInt(timeout_us);
        return sceKernelWaitSema(sema_, 1, &t) >= 0;
    }
    bool poll() { return sceKernelPollSema(sema_, 1) >= 0; }
    uint64_t now_us() const { return uint64_t(sceKernelGetProcessTimeWide()); }
    void delay_us(uint32_t us) { sceKernelDelayThread(SceUInt(us)); }

private:
    SceUID sema_ = -1;
};
#endif

}  // namespace detail

#ifdef __vita__
using CondVar = detail::SemaCondVar<detail::VitaSema>;
#else
class CondVar {
public:
    void notify_one() { cv_.notify_one(); }
    void notify_all() { cv_.notify_all(); }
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
