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
// no constant for it), as il2cpp-vita/host/main.cpp's probe thread uses.
constexpr int kDefaultPriority = 0x10000100;

int entry(SceSize, void* argp) {
    // sceKernelStartThread copied the pointer onto the new thread's stack.
    NativeThread::Body* body = *static_cast<NativeThread::Body**>(argp);
    // pthread-embedded's waits check for cancellation through per-thread data that only its own
    // pthread_create makes; with cancellation off they are plain semaphore waits.
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, nullptr);
    body->run();
    delete body;
    return 0;
}

}  // namespace

bool NativeThread::start_body(const char* name, std::unique_ptr<Body> body, size_t stack_bytes) {
    if (stack_bytes < 64 * 1024) stack_bytes = 64 * 1024;
    stack_bytes = (stack_bytes + 4095) & ~size_t(4095);
    // Ordinary attributes: no SCE_KERNEL_THREAD_ATTR_VM (native_thread.h). The process's default
    // priority and any core, as pthread-embedded's threads get.
    const SceUID uid = __real_sceKernelCreateThread(name && *name ? name : "radical", entry, kDefaultPriority,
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

bool NativeThread::start_body(const char*, std::unique_ptr<Body> body, size_t) {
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
