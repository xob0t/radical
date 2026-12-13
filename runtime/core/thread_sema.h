// Per-thread kernel semaphores and the tiny spinlock that the Vita's wait queues (platform::Mutex in core/mutex.h,
// platform::CondVar in core/cond_var.h) are built from.
//
// A waiting thread parks on its own semaphore (VitaThreadSema, one per thread, made at the thread's first wait and
// freed when it ends), so a mutex or a condition variable holds no kernel object of its own: on vitasdk a std::mutex
// makes a kernel semaphore at its first lock and never frees it (libstdc++ gives it no destructor there), and
// pthread-embedded doesn't check that the semaphore was made.
#pragma once

#include <atomic>
#include <cstdint>
#include <thread>

#ifdef __vita__
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#endif

namespace radical::platform {

namespace detail {

// Lightweight spinlock with priority-inversion-safe sleep backoff on Vita. Holds zero kernel
// objects and guards only short O(1) pointer manipulations (never syscalls or allocations).
// Constant-initialized (constexpr constructor), so a static one works before static constructors run.
struct QueueLock {
    std::atomic<bool> flag{false};

    void lock() noexcept {
        for (int spins = 0; flag.exchange(true, std::memory_order_acquire); ++spins) {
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

    void unlock() noexcept { flag.store(false, std::memory_order_release); }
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
    // A value unique to the calling thread while it runs (RecursiveMutex's owner); makes no semaphore.
    static uintptr_t self_token() noexcept { return reinterpret_cast<uintptr_t>(&slot()); }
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

}  // namespace radical::platform
