// Engine threads that never run managed code and never touch the garbage collector: the audio
// output, the mixer's streamer and loader, the texture pack's loader, and the log's writer and
// console threads (radical_log, radical_console). One class for every platform.
//
// PC: a std::thread.
//
// PS Vita: a kernel thread made with sceKernelCreateThread directly, with ordinary attributes and
// the stack asked for. A game build links the GC's wrap of sceKernelCreateThread
// (runtime/dn2cpp/gc/vita_platform.inc), which adds SCE_KERNEL_THREAD_ATTR_VM to every thread made
// through it, so the collector can suspend the thread and read its registers. These threads don't
// need that: they hold no managed references, are never registered with the collector, and it never
// stops them. So they skip the wrap (__real_sceKernelCreateThread; every Vita link that has this
// file wraps that call: hosts/vita/vita.cmake, runtime/dn2cpp/dn2cpp_vita.cmake) and keep working wherever
// the kernel refuses or limits VM threads. They take their creator's priority (the game thread's,
// as std::threads on pthreads did) and any core. Managed threads still go through pthreads and the wrap.
//
// The body may use platform::Mutex, platform::CondVar (core/cond_var.h), and WakeSignal (below), never
// std::condition_variable::wait_for (broken clock conversion on vitasdk). It starts with
// cancellation turned off for its implicit pthread handle, so pthread-embedded's waits don't look for
// the per-thread data only its own pthread_create sets up. Calling pthread_setcancelstate allocates
// an implicit pte_thread_t and its cancellation mutex's kernel semaphore, which vitasdk's
// pthread-embedded cannot free for a non-pthread kernel thread (pte_thread_detach_np calls
// pte_osThreadDelete, which dereferences null vitasdk_get_pthread_data and deletes the running
// thread). Because that per-thread handle cannot be reclaimed, NativeThreads must be long-lived
// singletons (started once per subsystem, never churned in a loop).
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include "core/mutex.h"
#include "core/cond_var.h"

#ifndef __vita__
#include <condition_variable>
#include <mutex>
#include <thread>
#endif

namespace radical::platform {

// A worker's wake-up: notify() from any thread; wait() or wait_for() returns once notified, or after the timeout. A
// notify made while nobody waits is kept (once: several count as one), so a worker that looks for work, finds none
// and then waits can't miss what was queued in between.
//
// PS Vita: a kernel semaphore (count 0 or 1), so a wait is one sceKernelWaitSema whose timeout the kernel keeps. A
// std::condition_variable::wait_for goes through libstdc++'s clock conversion and pthread-embedded's emulated
// condition variable; on a console an audio worker's 4 ms waits there each took their 4 ms with the thread running
// the whole time, and at a priority above the game thread's that kept the game off its core (0.2 to 6 s frames).
class WakeSignal {
public:
    WakeSignal();
    ~WakeSignal();
    WakeSignal(const WakeSignal&) = delete;
    WakeSignal& operator=(const WakeSignal&) = delete;

    void notify();
    // Non-blocking notify safe for real-time audio threads: returns true if signalled immediately,
    // false if the PC lock was contended (Vita's kernel semaphore always succeeds without blocking).
    bool try_notify();
    // Until notified. True if notified (false only if the signal couldn't be made).
    bool wait();
    // Until notified or `seconds` passed (a value <= 0 only takes a pending notify). True if notified.
    bool wait_for(double seconds);

private:
#ifdef __vita__
    int sema_ = -1;
#else
    platform::Mutex mutex_;
    platform::CondVar cv_;
    bool set_ = false;
#endif
};

// The process's threads, for reports of where the CPU went (PS Vita: kernel thread UIDs). NativeThread notes its
// own; a host notes its main thread, and the GC's sceKernelCreateThread wrap notes every other one
// (radical_note_thread, a weak C symbol there). Any thread; at most kMaxNotedThreads are kept, and a
// full table reuses the slots of threads that have ended. Elsewhere a no-op.
constexpr size_t kMaxNotedThreads = 64;
void note_thread(int uid);
// One line: the noted threads that ran the most since the last call (or since they started), the CPU time of each,
// its priority, the core it last ran on and what it waits for; and the wall time since the last call. Empty on
// platforms without per-thread CPU time. Call it from one thread only.
std::string thread_report(size_t top = 6);

// Cooperatively yields the current thread's time slice to other runnable threads of equal priority.
// PS Vita: sceKernelDelayThread(1) (1 us delay so the kernel schedules equal-priority READY threads;
// sceKernelDelayThread(0) returns SCE_KERNEL_ERROR_INVALID_ARGUMENT and does not yield, and PSP's
// sceKernelRotateThreadReadyQueue is not available on Vita).
// PC/Linux: std::this_thread::yield().
void yield_thread();

class NativeThread {
public:
    // At least what the engine's threads were given before (the Vita hosts' wraps raised every
    // thread to 256 KiB): Vorbis decoding on the streamer is the deepest.
    static constexpr size_t kDefaultStack = size_t(256) << 10;

    NativeThread() = default;
    ~NativeThread() { join(); }
    NativeThread(const NativeThread&) = delete;
    NativeThread& operator=(const NativeThread&) = delete;

    // Relative to the creating thread's priority on the PS Vita (PC: ignored). Realtime is above High, for the one
    // thread that feeds a device on its own clock (the audio output): nothing the engine's other threads do, a
    // decoder's work included, may hold it off its core.
    enum class Priority : uint8_t { Low, Normal, High, Realtime };

    // PS Vita user-core affinity placement (PC: ignored). Core 0 is dedicated to the main gameplay/render thread
    // (hosts/vita/game_main.cpp).
    enum class Affinity : uint8_t { Default, Core1, Core2, Cores12 };

    // PS Vita kernel CPU affinity mask constants (matching SCE_KERNEL_CPU_MASK_USER_0/1/2 in threadmgr.h).
    static constexpr int kVitaCpuMaskUser0 = 0x10000;
    static constexpr int kVitaCpuMaskUser1 = 0x20000;
    static constexpr int kVitaCpuMaskUser2 = 0x40000;

    // Resolves the PS Vita CPU affinity mask for a NativeThread.
    // - Priority::Realtime (audio output) is isolated on Core 1.
    // - Priority::Low (background malloc-calling workers: audio stream/mem/load, texture-pack preloader,
    //   first-use, frame writer) defaults to Core 2 so prio-143 Realtime audio output on Core 1 can never
    //   preempt a Low worker holding vitasdk newlib's global non-PI __malloc_lock (which would stall Core 0).
    // - Priority::Normal / High default to Cores 1|2 (e.g., pre-gameplay shader compiler workers).
    // - Explicit Core1 / Core2 / Cores12 overrides let utility threads whose steady-state loops are
    //   allocation-free (log, console, resume; thread exit deletes the callable during teardown) stay on
    //   Core 1 so they never priority-preempt equal-priority Low workers on Core 2.
    static constexpr int vita_affinity_mask(Priority priority, Affinity affinity = Affinity::Default) noexcept {
        switch (affinity) {
            case Affinity::Core1: return kVitaCpuMaskUser1;
            case Affinity::Core2: return kVitaCpuMaskUser2;
            case Affinity::Cores12: return kVitaCpuMaskUser1 | kVitaCpuMaskUser2;
            case Affinity::Default:
                if (priority == Priority::Realtime) return kVitaCpuMaskUser1;
                if (priority == Priority::Low) return kVitaCpuMaskUser2;
                return kVitaCpuMaskUser1 | kVitaCpuMaskUser2;
        }
        return kVitaCpuMaskUser1 | kVitaCpuMaskUser2;
    }

    // Starts `body` on a new thread. name: the kernel's name for it (Vita, at most 31 characters).
    // stack_bytes: its stack on the Vita (PC: the system's default). False if it couldn't be made.
    // A thread already started must be joined first.
    template <class F>
    bool start(const char* name, F&& body, size_t stack_bytes = kDefaultStack, Priority priority = Priority::Normal,
               Affinity affinity = Affinity::Default) {
        if (joinable()) return false;
        std::unique_ptr<Body> b;
        try {
            b.reset(new BodyOf<std::decay_t<F>>(std::forward<F>(body)));
        } catch (...) {
            return false;
        }
        return start_body(name, std::move(b), stack_bytes, priority, affinity);
    }
    // Waits for the body to return. Safe to call when nothing was started, or twice.
    void join();
    bool joinable() const;

    struct Body {
        virtual ~Body() = default;
        virtual void run() = 0;
    };

private:
    template <class F>
    struct BodyOf final : Body {
        explicit BodyOf(F&& f) : f_(std::move(f)) {}
        explicit BodyOf(const F& f) : f_(f) {}
        void run() override { f_(); }
        F f_;
    };
    bool start_body(const char* name, std::unique_ptr<Body> body, size_t stack_bytes, Priority priority,
                    Affinity affinity);

#ifdef __vita__
    int uid_ = -1;
#else
    std::thread thread_;
#endif
};

}  // namespace radical::platform
