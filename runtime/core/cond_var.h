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
// On PS Vita, platform::CondVar sleeps directly on a kernel semaphore (sceKernelWaitSema) with
// a relative microsecond timeout and a leaf mutex protecting its waiter count, so notify_one()
// and notify_all() are safe whether or not the caller holds its own mutex, with zero lost
// wakeups and zero clock conversions. On non-Vita targets it is a thin wrapper around
// std::condition_variable; the semaphore state machine (detail::SemaCondVar) is exposed as a
// template so host-side unit tests verify its waiter accounting against a fake semaphore.
#pragma once

#include <algorithm>
#include <cstdint>
#include <mutex>

#ifdef __vita__
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#else
#include <chrono>
#include <condition_variable>
#endif

namespace radical::platform {

namespace detail {

// Waiter-accounting condition variable built on a counting semaphore `Sema` with relative
// microsecond timeouts. Lock order: caller's mutex -> state_mu_ (leaf lock, never acquires
// caller's mutex). Invariant while state_mu_ is held:
//   waiters_ + sema_tokens == threads_in_or_entering_wait + timed_out_threads_pending_cleanup
// Because every notify moves count from waiters_ into sema_tokens, a timed-out thread that sees
// waiters_ == 0 under state_mu_ is guaranteed a leftover token in sema_ to reclaim via poll().
template <class Sema>
class SemaCondVar {
public:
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
        if (!sema_.valid()) {
            lock.unlock();
            sema_.delay_us(1000u);
            lock.lock();
            return;
        }
        {
            std::lock_guard<std::mutex> guard(state_mu_);
            waiters_++;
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

    // Sleeps until notified or `timeout_ms` elapses. Returns true if woken by notify, false on timeout.
    bool wait_for_ms(std::unique_lock<std::mutex>& lock, int timeout_ms) {
        if (timeout_ms <= 0) return false;
        const int clamped_ms = std::min(timeout_ms, 3600 * 1000);
        const uint32_t timeout_us = uint32_t(clamped_ms) * 1000u;
        if (!sema_.valid()) {
            lock.unlock();
            sema_.delay_us(timeout_us);
            lock.lock();
            return false;
        }
        {
            std::lock_guard<std::mutex> guard(state_mu_);
            waiters_++;
        }
        lock.unlock();
        const bool signalled = sema_.wait_for_us(timeout_us);
        if (!signalled) {
            std::lock_guard<std::mutex> guard(state_mu_);
            if (waiters_ > 0) waiters_--;
            else sema_.poll();
        }
        lock.lock();
        return signalled;
    }

    template <class Pred>
    bool wait_for_ms(std::unique_lock<std::mutex>& lock, int timeout_ms, Pred pred) {
        if (pred()) return true;
        if (timeout_ms <= 0) return false;
        const uint64_t end_us = sema_.now_us() + uint64_t(std::min(timeout_ms, 3600 * 1000)) * 1000u;
        while (!pred()) {
            const uint64_t cur_us = sema_.now_us();
            if (cur_us >= end_us) return pred();
            const uint64_t left_us = end_us - cur_us;
            const int left_ms = int((left_us + 999u) / 1000u);
            wait_for_ms(lock, left_ms);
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
    VitaSema() : sema_(sceKernelCreateSema("radical_cv", 0, 0, 0x7fff, nullptr)) {}
    ~VitaSema() {
        if (sema_ >= 0) sceKernelDeleteSema(sema_);
    }
    VitaSema(const VitaSema&) = delete;
    VitaSema& operator=(const VitaSema&) = delete;

    bool valid() const { return sema_ >= 0; }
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

private:
    std::condition_variable cv_;
};
#endif

}  // namespace radical::platform
