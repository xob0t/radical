// Engine threads outside the garbage collector (native_thread.h).
#include "core/native_thread.h"

#ifdef __vita__
#include <pthread.h>
#include <psp2/kernel/threadmgr.h>

// The kernel's own call, past the link's wrap (native_thread.h). Every Vita link with this file has
// --wrap=sceKernelCreateThread, so the linker gives this name the stub's sceKernelCreateThread.
extern "C" SceUID __real_sceKernelCreateThread(const char* name, SceKernelThreadEntry entry, int priority, SceSize stack,
                                               SceUInt attr, int affinity, const SceKernelThreadOptParam* option);
#endif

namespace radical::platform {

#ifdef __vita__

namespace {

// The process's default priority (SCE_KERNEL_DEFAULT_PRIORITY_USER in Sony's headers; vitasdk names
// no constant for it), for a creator whose priority can't be read.
constexpr int kDefaultPriority = 0x10000100;

// noexcept so an exception escaping body->run() calls std::terminate rather than unwinding into
// the kernel thread trampoline.
int entry(SceSize, void* argp) noexcept {
    // sceKernelStartThread copied the pointer onto the new thread's stack.
    NativeThread::Body* body = *static_cast<NativeThread::Body**>(argp);
    // pthread-embedded's waits check for cancellation through per-thread data that only its own
    // pthread_create makes; with cancellation off they are plain semaphore waits. This creates an
    // implicit pte_thread_t that pthread-embedded cannot free for a raw kernel thread (see
    // native_thread.h), so NativeThreads must be long-lived singletons.
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, nullptr);
    body->run();
    delete body;
    return 0;
}

}  // namespace

bool NativeThread::start_body(const char* name, std::unique_ptr<Body> body, size_t stack_bytes, Priority priority) {
    if (stack_bytes < 64 * 1024) stack_bytes = 64 * 1024;
    stack_bytes = (stack_bytes + 4095) & ~size_t(4095);
    // Ordinary attributes: no SCE_KERNEL_THREAD_ATTR_VM (native_thread.h). The creating thread's
    // priority (or nudged higher/lower for real-time audio / background writers), and any core.
    // On Vita, lower numeric values are higher priority (valid user range 64..191).
    const int current = sceKernelGetThreadCurrentPriority();
    int prio = current > 0 ? current : kDefaultPriority;
    if (current >= 64 && current <= 191) {
        if (priority == Priority::High) prio = current - 8 < 64 ? 64 : current - 8;
        else if (priority == Priority::Low) prio = current + 8 > 191 ? 191 : current + 8;
    }
    const SceUID uid = __real_sceKernelCreateThread(name && *name ? name : "radical", entry, prio,
                                                    SceSize(stack_bytes), 0, SCE_KERNEL_THREAD_CPU_AFFINITY_MASK_DEFAULT,
                                                    nullptr);
    if (uid < 0) return false;
    Body* raw = body.release();  // the thread deletes it, and may be done before the start call returns
    if (sceKernelStartThread(uid, sizeof raw, &raw) < 0) {
        delete raw;
        sceKernelDeleteThread(uid);
        return false;
    }
    uid_ = uid;
    return true;
}

void NativeThread::join() {
    if (uid_ < 0) return;
    int status = 0;
    sceKernelWaitThreadEnd(uid_, &status, nullptr);
    sceKernelDeleteThread(uid_);
    uid_ = -1;
}

bool NativeThread::joinable() const { return uid_ >= 0; }

#else

bool NativeThread::start_body(const char*, std::unique_ptr<Body> body, size_t, Priority) {
    Body* raw = body.release();  // the thread deletes it, and may be done before the constructor returns
    try {
        thread_ = std::thread([raw] {
            std::unique_ptr<Body> owned(raw);
            owned->run();
        });
    } catch (...) {
        delete raw;  // no thread was made
        return false;
    }
    return true;
}

void NativeThread::join() {
    if (thread_.joinable()) thread_.join();
}

bool NativeThread::joinable() const { return thread_.joinable(); }

#endif

}  // namespace radical::platform
