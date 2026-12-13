// Counts the kernel objects the process makes and frees (core/kernel_objects.h): link-time wraps
// (-Wl,--wrap=..., set on radical_runtime's Vita link interface in CMakeLists.txt) of the kernel's create and delete
// calls that the engine, pthread-embedded and libstdc++ make, and of the pthread calls that make them, so a log line
// can say what holds the semaphores. The first refusal is logged with the code addresses on the failing thread's
// stack (an offset into the eboot's text segment, for addr2line against the unstripped ELF).
//
// The wraps only count: every call goes on to the kernel or to pthread-embedded unchanged. (Running pthread mutexes
// through core/mutex.h's word lock at link time was tried and dropped: pthread-embedded's own TLS bookkeeping locks
// are statically initialized mutexes too, and a word lock's waiter needs C++ TLS to park, so a new thread could recurse
// into its own TLS set-up.)
//
// Built without LTO: --wrap works on the symbols of real object files.
#include "core/kernel_objects.h"

#include <atomic>
#include <mutex>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <semaphore.h>

#include <psp2/kernel/error.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/threadmgr.h>

#include "core/log.h"
#include "core/mutex.h"
#include "core/native_thread.h"

namespace {

struct Counter {
    std::atomic<int32_t> live{0};
    std::atomic<int32_t> made{0};
    std::atomic<int32_t> failed{0};
    std::atomic<int32_t> peak{0};

    void add() {
        made.fetch_add(1, std::memory_order_relaxed);
        const int32_t n = live.fetch_add(1, std::memory_order_relaxed) + 1;
        int32_t p = peak.load(std::memory_order_relaxed);
        while (n > p && !peak.compare_exchange_weak(p, n, std::memory_order_relaxed)) {
        }
    }
    void remove() { live.fetch_sub(1, std::memory_order_relaxed); }
};

Counter g_sema, g_mutex, g_event_flag;
Counter g_pthread_mutex, g_pthread_cond, g_sem;  // pthread-embedded's objects
std::atomic<bool> g_failure_logged{false};
thread_local bool t_in_report = false;

std::atomic<int32_t> g_sema_limit{0};  // RADICAL_VITA_SEMA_LIMIT, from configure_kernel_objects()

// The eboot's text segment: the module that holds this function.
bool text_segment(uintptr_t& base, uintptr_t& size) {
    const uintptr_t self = reinterpret_cast<uintptr_t>(&text_segment) & ~uintptr_t(1);
    SceUID modules[64];
    SceSize count = sizeof modules / sizeof modules[0];
    if (sceKernelGetModuleList(0xFF, modules, &count) < 0) return false;
    for (SceSize i = 0; i < count; i++) {
        SceKernelModuleInfo info;
        std::memset(&info, 0, sizeof info);
        info.size = sizeof info;
        if (sceKernelGetModuleInfo(modules[i], &info) < 0) continue;
        const uintptr_t b = reinterpret_cast<uintptr_t>(info.segments[0].vaddr), s = info.segments[0].memsz;
        if (b && s && self >= b && self < b + s) {
            base = b;
            size = s;
            return true;
        }
    }
    return false;
}

// Logs the first refused create once: what, the error, the counts, and the code addresses on this thread's stack.
__attribute__((noinline)) void report_failure(const char* what, const char* name, int error, uintptr_t caller) {
    if (t_in_report || g_failure_logged.exchange(true)) return;
    t_in_report = true;
    uintptr_t base = 0, size = 0;
    text_segment(base, size);
    const auto off = [&](uintptr_t a) { return a >= base && a < base + size ? unsigned(a - base) : 0u; };
    char trace[1024];
    int n = 0;
    SceKernelThreadInfo ti;
    std::memset(&ti, 0, sizeof ti);
    ti.size = sizeof ti;
    uintptr_t sp = 0;
    asm volatile("mov %0, sp" : "=r"(sp));
    if (base && sceKernelGetThreadInfo(sceKernelGetThreadId(), &ti) >= 0 && ti.stack) {
        const uintptr_t lo = reinterpret_cast<uintptr_t>(ti.stack), hi = lo + uintptr_t(ti.stackSize);
        int shown = 0;
        for (uintptr_t p = sp & ~uintptr_t(3); p >= lo && p + 4 <= hi && p < sp + 4096 * 4 && shown < 40; p += 4) {
            const uint32_t v = *reinterpret_cast<const uint32_t*>(p) & ~1u;
            if (!off(v)) continue;
            const int w = std::snprintf(trace + n, sizeof trace - size_t(n), " 0x%X", off(v));
            if (w < 0 || n + w >= int(sizeof trace)) break;
            n += w;
            shown++;
        }
    }
    trace[n] = 0;
    RERROR("kernel", "%s('%s') refused: 0x%08X, from text+0x%X on thread '%s' (0x%08X); %s; code addresses on the "
           "stack (text+):%s",
           what, name ? name : "", unsigned(error), off(caller & ~uintptr_t(1)), ti.name, unsigned(sceKernelGetThreadId()),
           radical::platform::kernel_object_summary().c_str(), n ? trace : " (none found)");
    t_in_report = false;
}

}  // namespace

extern "C" {

SceUID __real_sceKernelCreateSema(const char* name, SceUInt attr, int init, int max, SceKernelSemaOptParam* opt);
int __real_sceKernelDeleteSema(SceUID id);
SceUID __real_sceKernelCreateMutex(const char* name, SceUInt attr, int init, SceKernelMutexOptParam* opt);
int __real_sceKernelDeleteMutex(SceUID id);
SceUID __real_sceKernelCreateEventFlag(const char* name, int attr, int bits, SceKernelEventFlagOptParam* opt);
int __real_sceKernelDeleteEventFlag(int id);
int __real_pthread_mutex_init(pthread_mutex_t* m, const pthread_mutexattr_t* a);
int __real_pthread_mutex_destroy(pthread_mutex_t* m);
int __real_pthread_cond_init(pthread_cond_t* c, const pthread_condattr_t* a);
int __real_pthread_cond_destroy(pthread_cond_t* c);
int __real_sem_init(sem_t* s, int pshared, unsigned value);
int __real_sem_destroy(sem_t* s);

__attribute__((noinline)) SceUID __wrap_sceKernelCreateSema(const char* name, SceUInt attr, int init, int max,
                                                            SceKernelSemaOptParam* opt) {
    const uintptr_t caller = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
    const int32_t limit = g_sema_limit.load(std::memory_order_relaxed);
    SceUID id = limit > 0 && g_sema.live.load(std::memory_order_relaxed) >= limit
                    ? SceUID(SCE_KERNEL_ERROR_UID_RL_OVERFLOW)
                    : __real_sceKernelCreateSema(name, attr, init, max, opt);
    if (id >= 0) {
        g_sema.add();
    } else {
        g_sema.failed.fetch_add(1, std::memory_order_relaxed);
        report_failure("sceKernelCreateSema", name, id, caller);
    }
    return id;
}

int __wrap_sceKernelDeleteSema(SceUID id) {
    const int r = __real_sceKernelDeleteSema(id);
    if (r >= 0) g_sema.remove();
    return r;
}

__attribute__((noinline)) SceUID __wrap_sceKernelCreateMutex(const char* name, SceUInt attr, int init,
                                                             SceKernelMutexOptParam* opt) {
    const uintptr_t caller = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
    const SceUID id = __real_sceKernelCreateMutex(name, attr, init, opt);
    if (id >= 0) {
        g_mutex.add();
    } else {
        g_mutex.failed.fetch_add(1, std::memory_order_relaxed);
        report_failure("sceKernelCreateMutex", name, id, caller);
    }
    return id;
}

int __wrap_sceKernelDeleteMutex(SceUID id) {
    const int r = __real_sceKernelDeleteMutex(id);
    if (r >= 0) g_mutex.remove();
    return r;
}

__attribute__((noinline)) SceUID __wrap_sceKernelCreateEventFlag(const char* name, int attr, int bits,
                                                                 SceKernelEventFlagOptParam* opt) {
    const uintptr_t caller = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
    const SceUID id = __real_sceKernelCreateEventFlag(name, attr, bits, opt);
    if (id >= 0) {
        g_event_flag.add();
    } else {
        g_event_flag.failed.fetch_add(1, std::memory_order_relaxed);
        report_failure("sceKernelCreateEventFlag", name, id, caller);
    }
    return id;
}

int __wrap_sceKernelDeleteEventFlag(int id) {
    const int r = __real_sceKernelDeleteEventFlag(id);
    if (r >= 0) g_event_flag.remove();
    return r;
}

// pthread-embedded's pthread_mutex_init makes one semaphore (and returns 0 even when that fails); its sem_init a
// pthread mutex and a semaphore; its pthread_cond_init two sem_t and a pthread mutex: five semaphores.
int __wrap_pthread_mutex_init(pthread_mutex_t* m, const pthread_mutexattr_t* a) {
    const int r = __real_pthread_mutex_init(m, a);
    if (r == 0) g_pthread_mutex.add();
    return r;
}

int __wrap_pthread_mutex_destroy(pthread_mutex_t* m) {
    // A statically initialized mutex never locked (PTHREAD_*_MUTEX_INITIALIZER: -1, -2, -3) holds nothing.
    const bool real = m && *m && reinterpret_cast<uintptr_t>(*m) < uintptr_t(-3);
    const int r = __real_pthread_mutex_destroy(m);
    if (r == 0 && real) g_pthread_mutex.remove();
    return r;
}

int __wrap_pthread_cond_init(pthread_cond_t* c, const pthread_condattr_t* a) {
    const int r = __real_pthread_cond_init(c, a);
    if (r == 0) g_pthread_cond.add();
    return r;
}

int __wrap_pthread_cond_destroy(pthread_cond_t* c) {
    const bool real = c && *c && reinterpret_cast<uintptr_t>(*c) != uintptr_t(-1);
    const int r = __real_pthread_cond_destroy(c);
    if (r == 0 && real) g_pthread_cond.remove();
    return r;
}

int __wrap_sem_init(sem_t* s, int pshared, unsigned value) {
    const int r = __real_sem_init(s, pshared, value);
    if (r == 0) g_sem.add();
    return r;
}

int __wrap_sem_destroy(sem_t* s) {
    const int r = __real_sem_destroy(s);
    if (r == 0) g_sem.remove();
    return r;
}

}  // extern "C"

namespace radical::platform {

std::string kernel_object_summary() {
    const auto c = [](const Counter& k) { return k.live.load(std::memory_order_relaxed); };
    char buf[384];
    std::snprintf(buf, sizeof buf,
                  "kernel objects: semaphores %d live (peak %d, made %d, refused %d), mutexes %d, event flags %d; "
                  "pthread-embedded's: mutexes %d, condition variables %d, sem_t %d",
                  c(g_sema), g_sema.peak.load(std::memory_order_relaxed), g_sema.made.load(std::memory_order_relaxed),
                  g_sema.failed.load(std::memory_order_relaxed), c(g_mutex), c(g_event_flag), c(g_pthread_mutex),
                  c(g_pthread_cond), c(g_sem));
    return buf;
}

void configure_kernel_objects() {
    const char* limit = std::getenv("RADICAL_VITA_SEMA_LIMIT");
    g_sema_limit.store(limit && *limit ? int32_t(std::atoi(limit)) : 0, std::memory_order_relaxed);
}

namespace {

template <class M>
double uncontended_ns(M& m, int iters) {
    const uint64_t t0 = sceKernelGetProcessTimeWide();
    for (int i = 0; i < iters; i++) {
        m.lock();
        asm volatile("" ::: "memory");
        m.unlock();
    }
    return double(sceKernelGetProcessTimeWide() - t0) * 1000.0 / iters;
}

// Two threads increment one counter under m: ns per increment.
template <class M>
double contended_ns(M& m, int iters) {
    volatile int counter = 0;
    std::atomic<int> ready{0};
    auto body = [&] {
        ready.fetch_add(1);
        while (ready.load() < 2) {
        }
        for (int i = 0; i < iters; i++) {
            m.lock();
            counter = counter + 1;
            m.unlock();
        }
    };
    NativeThread other;
    const uint64_t t0 = sceKernelGetProcessTimeWide();
    if (!other.start("radical_mutex_bench", body)) return -1;
    body();
    other.join();
    const uint64_t t1 = sceKernelGetProcessTimeWide();
    return counter == 2 * iters ? double(t1 - t0) * 1000.0 / (2.0 * iters) : -2;
}

}  // namespace

void log_mutex_bench() {
    const char* e = std::getenv("RADICAL_VITA_MUTEX_BENCH");
    if (!e || !*e || std::strcmp(e, "0") == 0) return;
    constexpr int kUncontended = 1000000, kContended = 100000;
    Mutex ours;
    std::mutex theirs;  // vitasdk's, for comparison (core/mutex.h)
    const double a = uncontended_ns(ours, kUncontended), b = uncontended_ns(theirs, kUncontended);
    const double c = contended_ns(ours, kContended), d = contended_ns(theirs, kContended);
    RLOG("kernel", "mutex bench: lock+unlock alone %.1f ns (platform::Mutex) vs %.1f ns (std::mutex); two threads "
         "taking turns %.1f ns vs %.1f ns per lock",
         a, b, c, d);
}

}  // namespace radical::platform
