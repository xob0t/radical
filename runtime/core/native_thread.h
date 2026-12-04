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
// The body may use std::mutex and std::condition_variable (pthread-embedded's). It starts with
// cancellation turned off for its implicit pthread handle, so pthread-embedded's waits don't look for
// the per-thread data only its own pthread_create sets up. Calling pthread_setcancelstate allocates
// an implicit pte_thread_t and its cancellation mutex's kernel semaphore, which vitasdk's
// pthread-embedded cannot free for a non-pthread kernel thread (pte_thread_detach_np calls
// pte_osThreadDelete, which dereferences null vitasdk_get_pthread_data and deletes the running
// thread). Because that per-thread handle cannot be reclaimed, NativeThreads must be long-lived
// singletons (started once per subsystem, never churned in a loop).
#pragma once

#include <cstddef>
#include <memory>
#include <type_traits>
#include <utility>

#ifndef __vita__
#include <thread>
#endif

namespace radical::platform {

class NativeThread {
public:
    // At least what the engine's threads were given before (the Vita hosts' wraps raised every
    // thread to 256 KiB): Vorbis decoding on the streamer is the deepest.
    static constexpr size_t kDefaultStack = size_t(256) << 10;

    NativeThread() = default;
    ~NativeThread() { join(); }
    NativeThread(const NativeThread&) = delete;
    NativeThread& operator=(const NativeThread&) = delete;

    enum class Priority : uint8_t { Low, Normal, High };

    // Starts `body` on a new thread. name: the kernel's name for it (Vita, at most 31 characters).
    // stack_bytes: its stack on the Vita (PC: the system's default). False if it couldn't be made.
    // A thread already started must be joined first.
    template <class F>
    bool start(const char* name, F&& body, size_t stack_bytes = kDefaultStack, Priority priority = Priority::Normal) {
        if (joinable()) return false;
        std::unique_ptr<Body> b;
        try {
            b.reset(new BodyOf<std::decay_t<F>>(std::forward<F>(body)));
        } catch (...) {
            return false;
        }
        return start_body(name, std::move(b), stack_bytes, priority);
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
    bool start_body(const char* name, std::unique_ptr<Body> body, size_t stack_bytes, Priority priority);

#ifdef __vita__
    int uid_ = -1;
#else
    std::thread thread_;
#endif
};

}  // namespace radical::platform
