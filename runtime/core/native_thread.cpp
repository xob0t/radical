// Engine threads outside the garbage collector (native_thread.h).
#include "core/native_thread.h"
#include "core/mutex.h"
#include "core/cond_var.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <vector>

#ifdef __vita__
#include <pthread.h>
#include <psp2/kernel/processmgr.h>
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
    // Raw kernel threads return straight to the kernel without running pthread TLS destructors;
    // explicitly release any CondVar kernel semaphore cached in this thread's TLS.
    release_thread_cond_var();
    return 0;
}

}  // namespace

bool NativeThread::start_body(const char* name, std::unique_ptr<Body> body, size_t stack_bytes, Priority priority,
                              Affinity affinity_hint) {
    static_assert(kVitaCpuMaskUser0 == SCE_KERNEL_CPU_MASK_USER_0, "Vita CPU mask User 0 mismatch");
    static_assert(kVitaCpuMaskUser1 == SCE_KERNEL_CPU_MASK_USER_1, "Vita CPU mask User 1 mismatch");
    static_assert(kVitaCpuMaskUser2 == SCE_KERNEL_CPU_MASK_USER_2, "Vita CPU mask User 2 mismatch");
    if (stack_bytes < 64 * 1024) stack_bytes = 64 * 1024;
    stack_bytes = (stack_bytes + 4095) & ~size_t(4095);
    // Ordinary attributes: no SCE_KERNEL_THREAD_ATTR_VM (native_thread.h). The creating thread's
    // priority (or nudged higher/lower for real-time audio / background writers).
    // On Vita, lower numeric values are higher priority (valid user range 64..191).
    const int current = sceKernelGetThreadCurrentPriority();
    int prio = current > 0 ? current : kDefaultPriority;
    if (current >= 64 && current <= 191) {
        if (priority == Priority::Realtime) prio = current - 16 < 64 ? 64 : current - 16;
        else if (priority == Priority::High) prio = current - 8 < 64 ? 64 : current - 8;
        else if (priority == Priority::Low) prio = current + 8 > 191 ? 191 : current + 8;
    }
    // Isolate engine worker threads onto user Cores 1–2 so real-time audio mixing and background
    // decode/stream/load/log bursts never preempt the main gameplay/render thread pinned to Core 0
    // (hosts/vita/game_main.cpp). Realtime threads (audio output) get Core 1 and Low workers get Core 2
    // so prio-143 audio output never preempts a prio-167 worker holding newlib's global non-PI
    // __malloc_lock. Fall back to default affinity if the environment rejects it.
    const int affinity = vita_affinity_mask(priority, affinity_hint);
    SceUID uid = __real_sceKernelCreateThread(name && *name ? name : "radical", entry, prio,
                                              SceSize(stack_bytes), 0, affinity, nullptr);
    if (uid < 0 && affinity != SCE_KERNEL_THREAD_CPU_AFFINITY_MASK_DEFAULT) {
        uid = __real_sceKernelCreateThread(name && *name ? name : "radical", entry, prio,
                                           SceSize(stack_bytes), 0, SCE_KERNEL_THREAD_CPU_AFFINITY_MASK_DEFAULT,
                                           nullptr);
    }
    if (uid < 0) return false;
    note_thread(uid);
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

bool NativeThread::start_body(const char*, std::unique_ptr<Body> body, size_t, Priority, Affinity) {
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

void yield_thread() {
#ifdef __vita__
    // 1 us delay via Vita's microsecond timer so the kernel schedules equal-priority READY threads
    // (sceKernelDelayThread(0) returns SCE_KERNEL_ERROR_INVALID_ARGUMENT; PSP's
    // sceKernelRotateThreadReadyQueue does not exist in Vita/vitasdk userland).
    sceKernelDelayThread(1);
#else
    std::this_thread::yield();
#endif
}

#ifdef __vita__

WakeSignal::WakeSignal() : sema_(sceKernelCreateSema("radical_wake", 0, 0, 1, nullptr)) {}

WakeSignal::~WakeSignal() {
    if (sema_ >= 0) sceKernelDeleteSema(sema_);
}

void WakeSignal::notify() {
    if (sema_ >= 0) sceKernelSignalSema(sema_, 1);  // already signalled: the kernel refuses a second count, as meant
}

bool WakeSignal::try_notify() {
    if (sema_ >= 0) sceKernelSignalSema(sema_, 1);
    return true;
}

bool WakeSignal::wait() {
    if (sema_ < 0) {
        sceKernelDelayThread(1000);  // no semaphore: poll, never spin
        return false;
    }
    return sceKernelWaitSema(sema_, 1, nullptr) >= 0;
}

bool WakeSignal::wait_for(double seconds) {
    if (sema_ < 0) {
        if (seconds > 0) sceKernelDelayThread(SceUInt(std::min(seconds, 1.0) * 1e6));
        return false;
    }
    if (!(seconds > 0)) return sceKernelPollSema(sema_, 1) >= 0;
    SceUInt timeout = SceUInt(std::min(seconds, 3600.0) * 1e6);
    if (timeout == 0) timeout = 1;
    return sceKernelWaitSema(sema_, 1, &timeout) >= 0;
}

#else

WakeSignal::WakeSignal() = default;
WakeSignal::~WakeSignal() = default;

void WakeSignal::notify() {
    {
        std::lock_guard<platform::Mutex> lock(mutex_);
        set_ = true;
    }
    cv_.notify_one();
}

bool WakeSignal::try_notify() {
    std::unique_lock<platform::Mutex> lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock()) return false;
    set_ = true;
    lock.unlock();
    cv_.notify_one();
    return true;
}

bool WakeSignal::wait() {
    std::unique_lock<platform::Mutex> lock(mutex_);
    cv_.wait(lock, [this] { return set_; });
    set_ = false;
    return true;
}

bool WakeSignal::wait_for(double seconds) {
    std::unique_lock<platform::Mutex> lock(mutex_);
    if (seconds > 0)
        cv_.wait_for(lock, std::chrono::duration<double>(std::min(seconds, 3600.0)), [this] { return set_; });
    const bool was = set_;
    set_ = false;
    return was;
}

#endif

namespace {
std::atomic<int> g_noted[kMaxNotedThreads];
std::atomic<size_t> g_noted_count{0};
}  // namespace

void note_thread(int uid) {
#ifdef __vita__
    if (uid <= 0) return;
    const size_t n = std::min(g_noted_count.load(std::memory_order_acquire), kMaxNotedThreads);
    for (size_t i = 0; i < n; i++)
        if (g_noted[i].load(std::memory_order_relaxed) == uid) return;
    if (g_noted_count.load(std::memory_order_acquire) < kMaxNotedThreads) {
        const size_t at = g_noted_count.fetch_add(1, std::memory_order_acq_rel);
        if (at < kMaxNotedThreads) {
            g_noted[at].store(uid, std::memory_order_release);
            return;
        }
    }
    // Full: reuse the slot of a thread that has ended, so short-lived threads don't crowd out later ones.
    for (size_t i = 0; i < kMaxNotedThreads; i++) {
        int old = g_noted[i].load(std::memory_order_acquire);
        if (old <= 0) continue;
        SceKernelThreadInfo info{};
        info.size = sizeof info;
        if (sceKernelGetThreadInfo(old, &info) >= 0) continue;
        if (g_noted[i].compare_exchange_strong(old, uid, std::memory_order_acq_rel)) return;
    }
#else
    (void)uid;
#endif
}

#ifdef __vita__

std::string thread_report(size_t top) {
    struct Seen {
        int uid;
        uint64_t clocks;
    };
    struct Row {
        int uid;
        uint64_t ran;
        SceKernelThreadInfo info;
    };
    static std::vector<Seen> last;  // the caller's thread only
    static uint64_t last_wall = 0;
    const uint64_t wall = sceKernelGetProcessTimeWide();
    const size_t n = std::min(g_noted_count.load(std::memory_order_acquire), kMaxNotedThreads);
    std::vector<Row> rows;
    std::vector<Seen> now;
    rows.reserve(n);
    now.reserve(n);
    uint64_t total = 0;
    for (size_t i = 0; i < n; i++) {
        const int uid = g_noted[i].load(std::memory_order_acquire);
        if (uid <= 0) continue;  // a slot taken whose store isn't seen yet
        Row r{};
        r.uid = uid;
        r.info.size = sizeof r.info;
        if (sceKernelGetThreadInfo(uid, &r.info) < 0) continue;  // ended
        const uint64_t clocks = uint64_t(r.info.runClocks);  // microseconds
        uint64_t before = 0;
        for (const Seen& s : last)
            if (s.uid == uid) before = s.clocks;
        r.ran = clocks >= before ? clocks - before : clocks;
        total += r.ran;
        now.push_back({uid, clocks});
        rows.push_back(r);
    }
    const uint64_t span = last_wall ? wall - last_wall : wall;
    last = std::move(now);
    last_wall = wall;
    if (rows.empty()) return std::string();
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.ran > b.ran; });
    const SceUID self = sceKernelGetThreadId();
    char buf[160];
    std::snprintf(buf, sizeof buf, "CPU by thread over %.1f ms wall (%.1f ms in %u threads):", span / 1000.0,
                  total / 1000.0, unsigned(rows.size()));
    std::string out = buf;
    for (size_t i = 0; i < rows.size() && i < top; i++) {
        const SceKernelThreadInfo& t = rows[i].info;
        char name[sizeof t.name + 1];
        std::memcpy(name, t.name, sizeof t.name);
        name[sizeof t.name] = 0;
        // The reporting thread is marked. status: 1 running, 2 ready, 4 waiting (waitType, waitId), 8 suspended, 16 dormant, 32 dead.
        std::snprintf(buf, sizeof buf, " %s%s %.1f ms (prio %d, cpu %d of mask 0x%x, status %u, wait %u/0x%x)", name,
                      rows[i].uid == self ? " (this one)" : "", rows[i].ran / 1000.0,
                      int(t.currentPriority), int(t.lastExecutedCpuId), unsigned(t.currentCpuAffinityMask),
                      unsigned(t.status), unsigned(t.waitType), unsigned(t.waitId));
        out += buf;
        if (i + 1 < rows.size() && i + 1 < top) out += ";";
    }
    return out;
}

#else

std::string thread_report(size_t) { return std::string(); }

#endif

}  // namespace radical::platform

#ifdef __vita__
// The GC's sceKernelCreateThread wrap (C) notes every thread it makes through this.
extern "C" void radical_note_thread(int uid) { radical::platform::note_thread(uid); }
#endif
