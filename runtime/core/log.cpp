#include "core/log.h"
#include "core/mutex.h"
#include "core/cond_var.h"

#include <algorithm>
#include <atomic>
#ifndef __vita__
#include <chrono>
#endif
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "core/native_thread.h"

#ifdef __vita__
#include <psp2/io/fcntl.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#else
#include <thread>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#endif

namespace radical {

namespace {

#ifdef __vita__
// vitasdk's newlib printf has no C99 length modifiers: "%zu" prints "zu" and shifts the
// arguments after it. size_t and ptrdiff_t are 32-bit here, so 'z' and 't' are dropped, and
// 'j' (64-bit intmax_t) becomes "ll".
const char* portable_format(const char* fmt, char* buf, size_t size) {
    size_t o = 0;
    bool spec = false;
    for (const char* p = fmt; *p && o + 3 < size; p++) {
        char c = *p;
        if (!spec) {
            buf[o++] = c;
            if (c == '%') spec = true;
            continue;
        }
        if (c == 'z' || c == 't') continue;
        if (c == 'j') {
            buf[o++] = 'l';
            buf[o++] = 'l';
            continue;
        }
        buf[o++] = c;
        // A conversion ends at its type letter; "%%" ends at once.
        if ((c >= 'a' && c <= 'z' && c != 'h' && c != 'l' && c != 'q' && c != 'L') || (c >= 'A' && c <= 'Z' && c != 'L') ||
            c == '%')
            spec = false;
    }
    buf[o] = 0;
    return buf;
}

double now_seconds() { return double(sceKernelGetProcessTimeWide()) * 1e-6; }
void sleep_ms(int ms) { sceKernelDelayThread(SceUInt(ms) * 1000); }
using ThreadToken = int;
ThreadToken this_thread() { return sceKernelGetThreadId(); }
const ThreadToken kNoThread = -1;
#else
double now_seconds() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
using ThreadToken = std::thread::id;
ThreadToken this_thread() { return std::this_thread::get_id(); }
const ThreadToken kNoThread{};
#endif

std::atomic<LogDeviceHookForTest> g_device_hook{nullptr};
std::atomic<bool> g_fail_writer_start{false};
std::atomic<LogCvNotifyHookForTest> g_cv_notify_hook{nullptr};
std::atomic<LogInflightHookForTest> g_inflight_hook{nullptr};
std::atomic<uint32_t> g_once_epoch{1};
std::atomic<int> g_coalesce_ms{0};

struct OnceKeyTable {
    platform::Mutex mu;
    uint32_t epoch = 0;
    bool cap_notified = false;
    std::unordered_set<uint64_t> u64_keys;
    std::unordered_set<std::string> str_keys;
};

OnceKeyTable& once_key_table(LogOnceKeySite& site) {
    void* p = site.state.load(std::memory_order_acquire);
    if (!p) {
        auto* fresh = new OnceKeyTable();  // never destroyed: safe during static destruction
        if (site.state.compare_exchange_strong(p, fresh, std::memory_order_acq_rel, std::memory_order_acquire)) {
            p = fresh;
        } else {
            delete fresh;
        }
    }
    return *static_cast<OnceKeyTable*>(p);
}

void notify_cv(platform::CondVar& cv, bool all) {
    if (LogCvNotifyHookForTest hook = g_cv_notify_hook.load(std::memory_order_acquire)) hook(&cv);
    if (all) cv.notify_all();
    else cv.notify_one();
}

// The log file, written with the system's own call (sceIoWrite, WriteFile): no FILE and no C library
// lock, so the emergency route can write to it from any thread, a crashing one included, and each
// write that returns is in the system's hands.
class File {
public:
    bool open(const char* path) {
        close();
#ifdef __vita__
        fd_ = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
        return fd_ >= 0;
#elif defined(_WIN32)
        // The hosts' paths are UTF-8.
        const int n = MultiByteToWideChar(CP_UTF8, 0, path, -1, nullptr, 0);
        if (n <= 0) return false;
        std::vector<wchar_t> wide(static_cast<size_t>(n), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, path, -1, wide.data(), n);
        HANDLE h = CreateFileW(wide.data(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        h_ = h;
        return true;
#else
        fd_ = ::open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        return fd_ >= 0;
#endif
    }
    bool is_open() const {
#ifdef _WIN32
        return h_ != nullptr;
#else
        return fd_ >= 0;
#endif
    }
    // One write: the bytes the device took, or a value <= 0 if it took none.
    long write_some(const char* data, size_t n) {
        if (!is_open()) return -1;
        if (LogDeviceHookForTest hook = g_device_hook.load()) {
            const long take = hook(n);
            if (take <= 0) return -1;
            n = std::min(n, size_t(take));
        }
#ifdef __vita__
        return sceIoWrite(fd_, data, SceSize(n));
#elif defined(_WIN32)
        DWORD w = 0;
        if (!WriteFile(static_cast<HANDLE>(h_), data, DWORD(n), &w, nullptr) && !w) return -1;
        return long(w);
#else
        const ssize_t w = ::write(fd_, data, n);
        return w > 0 ? long(w) : -1;
#endif
    }
    void close() {
#ifdef __vita__
        if (fd_ >= 0) sceIoClose(fd_);
        fd_ = -1;
#elif defined(_WIN32)
        if (h_) CloseHandle(static_cast<HANDLE>(h_));
        h_ = nullptr;
#else
        if (fd_ >= 0) ::close(fd_);
        fd_ = -1;
#endif
    }

private:
#ifdef __vita__
    SceUID fd_ = -1;
#elif defined(_WIN32)
    void* h_ = nullptr;
#else
    int fd_ = -1;
#endif
};

// Writes all of `data`: a short write is retried for the rest, a failed one (nothing taken) up to
// `retries` more times, `pause_ms` apart. Returns how many bytes the file took.
size_t write_all(File& f, const char* data, size_t n, int retries, int pause_ms) {
    size_t off = 0;
    int failures = 0;
    while (off < n) {
        const long w = f.write_some(data + off, n - off);
        if (w > 0) {
            off += size_t(w);
            failures = 0;
            continue;
        }
        if (++failures > retries) break;
        if (pause_ms) sleep_ms(pause_ms);
    }
    return off;
}

// The console, written directly: stderr, or sceClibPrintf (the emulator's log, a console's debug
// output). `text` is whole lines and has a writable byte past its end.
void console_write(char* text, size_t n) {
#ifdef __vita__
    // One line a call: the kernel's printf may cut a long string.
    char* end = text + n;
    for (char* p = text; p < end;) {
        char* nl = static_cast<char*>(std::memchr(p, '\n', size_t(end - p)));
        char* next = nl ? nl + 1 : end;
        const char saved = *next;
        *next = 0;
        sceClibPrintf("%s", p);
        *next = saved;
        p = next;
    }
#else
    std::fwrite(text, 1, n, stderr);
#endif
}

void cpu_relax() {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__arm__) || defined(__aarch64__)
    asm volatile("yield" ::: "memory");
#endif
}

// The emergency route's console write: no C library lock, no terminator needed.
// On PC, skips pipes (a full stderr pipe would block WriteFile/write synchronously).
void console_raw(const char* text, size_t n) {
#ifdef __vita__
    char chunk[256];
    while (n) {
        const size_t m = std::min(n, sizeof chunk - 1);
        std::memcpy(chunk, text, m);
        chunk[m] = 0;
        sceClibPrintf("%s", chunk);
        text += m;
        n -= m;
    }
#elif defined(_WIN32)
    HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
    DWORD w = 0;
    if (h && h != INVALID_HANDLE_VALUE && GetFileType(h) != FILE_TYPE_PIPE) WriteFile(h, text, DWORD(n), &w, nullptr);
#else
    struct stat st;
    if (fstat(2, &st) == 0 && S_ISFIFO(st.st_mode)) return;
    ssize_t w = ::write(2, text, n);
    (void)w;
#endif
}

// The console's own thread and buffer. The writer hands it what the file has taken; when the console
// can't keep up and the buffer is full, those lines are dropped from the console (and counted), so a
// slow or stuck console never holds up the file. Made at the first log_open and kept to the end.
struct Console {
    static constexpr size_t kCap = size_t(128) << 10;
    platform::Mutex m;
    platform::CondVar cv;    // the console thread: something to write
    platform::CondVar idle;  // waiters: everything written
    std::unique_ptr<char[]> ring, out;
    size_t read = 0, used = 0;
    bool busy = false;
    bool stop_req = false;
    std::atomic<bool> writing{false};  // in a console write (the emergency route skips the console then)
    uint64_t dropped_lines = 0, dropped_unreported = 0;
    std::atomic<bool> started{false};
    platform::NativeThread thread;

    void run() {
        std::unique_lock<platform::Mutex> lock(m);
        for (;;) {
            while ((!used && !dropped_unreported && !stop_req) || busy) cv.wait(lock);
            if (stop_req && !used && !dropped_unreported) break;
            size_t n = 0;
            if (dropped_unreported) {
                n = size_t(std::snprintf(out.get(), 160, "I %-8s %llu lines weren't shown here: the console was too slow\n",
                                         "log", (unsigned long long)dropped_unreported));
                dropped_unreported = 0;
            } else {
                // Whole lines, at most a batch.
                n = std::min(used, kLogBatchBytes);
                const size_t first = std::min(n, kCap - read);
                std::memcpy(out.get(), ring.get() + read, first);
                std::memcpy(out.get() + first, ring.get(), n - first);
                if (n < used)
                    while (n > 0 && out[n - 1] != '\n') n--;
                read = (read + n) % kCap;
                used -= n;
            }
            busy = true;
            writing.store(true);
            lock.unlock();
            console_write(out.get(), n);
            lock.lock();
            writing.store(false);
            busy = false;
            if (!used && !dropped_unreported) idle.notify_all();
        }
    }
    bool start() {
        if (started.load()) return true;
        ring.reset(new (std::nothrow) char[kCap]);
        out.reset(new (std::nothrow) char[kLogBatchBytes + 1]);
        if (!ring || !out) return false;
        {
            std::lock_guard<platform::Mutex> lock(m);
            stop_req = false;
        }
        if (!thread.start("radical_console", [this] { run(); }, size_t(16) << 10,
                          platform::NativeThread::Priority::Low, platform::NativeThread::Affinity::Core1)) return false;
        started.store(true);
        return true;
    }
    void stop() {
        if (!started.load()) return;
        {
            std::lock_guard<platform::Mutex> lock(m);
            stop_req = true;
            cv.notify_one();
        }
        thread.join();
        {
            std::lock_guard<platform::Mutex> lock(m);
            stop_req = false;
            started.store(false);
        }
    }
    // Copies whole lines in; never waits for the console itself. The lines that don't fit are dropped.
    void give(const char* text, size_t n) {
        std::lock_guard<platform::Mutex> lock(m);
        give_locked(text, n);
    }
    // A direct write's lines (no writer): written on the caller's thread when nothing is ahead of them,
    // else after what is (never waiting for a console that is stuck).
    void direct(char* text, size_t n) {
        std::unique_lock<platform::Mutex> lock(m);
        if (used || busy || dropped_unreported) {
            give_locked(text, n);
            return;
        }
        busy = true;
        writing.store(true);
        lock.unlock();
        console_write(text, n);
        lock.lock();
        writing.store(false);
        busy = false;
        if (used || dropped_unreported) cv.notify_one();
        else idle.notify_all();
    }
    void give_locked(const char* text, size_t n) {
        if (kCap - used < n) {
            uint64_t lines = 0;
            for (size_t i = 0; i < n; i++) lines += text[i] == '\n';
            dropped_lines += lines;
            dropped_unreported += lines;
            cv.notify_one();
            return;
        }
        const size_t at = (read + used) % kCap;
        const size_t first = std::min(n, kCap - at);
        std::memcpy(ring.get() + at, text, first);
        std::memcpy(ring.get(), text + first, n - first);
        used += n;
        cv.notify_one();
    }
    bool wait_idle(double seconds) {
        std::unique_lock<platform::Mutex> lock(m);
        if (!started.load()) return true;
        const double end = now_seconds() + seconds;
        while (used || busy || dropped_unreported) {
            const double left = end - now_seconds();
            if (left <= 0) return false;
            const int ms = std::max(1, int(std::min(left, 3600.0) * 1000.0) + 1);
            idle.wait_for_ms(lock, ms);
        }
        return true;
    }
};

// Lock order: close_mutex, then io, then q; the console's lock is taken alone, or last.
struct Log {
    // Serializes log_open and normal log_close so two threads never join the writer thread concurrently.
    platform::Mutex close_mutex;
    // Direct writes (no writer: before log_open, after log_close, RADICAL_LOG_SYNC): one at a time,
    // so lines are never interleaved.
    platform::Mutex io;
    File file;  // the writer and the emergency route write it without io
    bool sync_failed = false;

    // The queue: a ring of whole lines, and one sequence for admission and writing.
    platform::Mutex q;
    std::atomic<ThreadToken> q_owner{kNoThread};  // q's holder, so the emergency route never claims its own ring
    // Atomic ring-ownership state so emergency_drain() never touches platform::Mutex q:
    //   0 = free, 1 = normal holder inside QLock, 2 = claimed by emergency_drain() (until next log_open).
    std::atomic<int> q_state{0};
    platform::CondVar wake;      // the writer: something queued, or stop
    platform::CondVar progress;  // callers: room freed, their turn, lines written
    std::unique_ptr<char[]> ring;
    size_t cap = 0, read = 0, used = 0;
    // Stream positions: bytes admitted, and of them processed by the writer (written, or lost).
    uint64_t queued = 0, done = 0;
    // Write-coalescing state (under q): flush_target marks bytes that must hit disk immediately
    // (Error/RESULT lines, log_flush()); oldest_queued_at tracks the oldest buffered byte's age.
    int coalesce_ms = 0;
    std::atomic<int> active_coalesce_ms{0};
    uint64_t flush_target = 0;
    double oldest_queued_at = 0.0;
    bool has_oldest = false;
    // Admission tickets: a caller takes `next_ticket` and goes in when `serving` reaches it.
    uint64_t next_ticket = 0, serving = 0;
    // Stream ranges the file didn't take (merged when they touch; fixed-capacity so writer_main never
    // allocates on Core 1 even after repeated write failures). Overflow ranges coalesce into the last slot.
    static constexpr size_t kMaxLostRanges = 64;
    std::pair<uint64_t, uint64_t> lost[kMaxLostRanges]{};
    size_t lost_count = 0;
    std::atomic<bool> async{false};  // a writer takes the queue; cleared by the writer at its last empty check
    bool stop = false, writer_idle = false, held = false;
    std::atomic<ThreadToken> writer{kNoThread};
    std::atomic<bool> writer_exited{true};
    std::atomic<bool> thread_joined{true};
    platform::NativeThread thread;

    // The writer's batch, and how far its write has got (read by the emergency route without q).
    std::unique_ptr<char[]> batch;  // kLogBatchBytes + 1 bytes
    std::atomic<size_t> batch_n{0}, batch_done{0};
    // 0 = none, 1 = writer owns batch between writes, 3 = writer inside write_some(), 2 = emergency claimed batch.
    std::atomic<int> inflight{0};

    std::atomic<bool> emergency{false};
    std::atomic<bool> file_failed{false};

    Console console;

    // For log_close's summary.
    uint64_t lines = 0, bytes = 0, writes = 0, waits = 0, lost_bytes = 0;
    std::atomic<uint64_t> dropped{0};
    double wait_seconds = 0, longest_write = 0;
    bool atexit_set = false;
};

Log& g() {
    static Log* log = new Log();  // never destroyed: a line may be logged during static destruction
    return *log;
}

// q with its holder and atomic q_state recorded. Waits on a condition variable clear and re-acquire
// both around a short timed wait so threads poll s.emergency without emergency_drain calling CV notify.
struct QLock {
    Log& s;
    std::unique_lock<platform::Mutex> lock;
    bool owns_q_state = false;
    static constexpr int kNoWaitSpinAttempts = 64;

    explicit QLock(Log& log, bool block = true) : s(log), lock(log.q, std::defer_lock) {
        if (block) {
            lock.lock();
            acquire_q_state();
        } else {
            for (int i = 0; i < kNoWaitSpinAttempts; i++) {
                if (lock.try_lock()) {
                    if (!acquire_q_state()) lock.unlock();
                    return;
                }
                if (s.emergency.load(std::memory_order_acquire)) return;
                cpu_relax();
            }
        }
    }
    ~QLock() {
        release_q_state();
    }
    bool acquire_q_state() {
        if (s.emergency.load(std::memory_order_acquire)) {
            owns_q_state = false;
            return false;
        }
        int expected = 0;
        if (s.q_state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
            if (s.emergency.load(std::memory_order_acquire)) {
                s.q_state.store(0, std::memory_order_release);
                owns_q_state = false;
                return false;
            }
            owns_q_state = true;
            s.q_owner.store(this_thread(), std::memory_order_release);
            return true;
        }
        owns_q_state = false;
        return false;
    }
    void release_q_state() {
        if (owns_q_state) {
            s.q_owner.store(kNoThread, std::memory_order_release);
            s.q_state.store(0, std::memory_order_release);
            owns_q_state = false;
        }
    }
    bool owns_lock() const { return lock.owns_lock(); }
    void unlock() {
        release_q_state();
        lock.unlock();
    }
    void wait(platform::CondVar& cv, int timeout_ms = 50) {
        release_q_state();
        cv.wait_for_ms(lock, timeout_ms);
        acquire_q_state();
    }
};

bool overlaps_lost(const Log& s, uint64_t begin, uint64_t end) {
    for (size_t i = 0; i < s.lost_count; i++)
        if (s.lost[i].first < end && begin < s.lost[i].second) return true;
    return false;
}

void add_lost(Log& s, uint64_t begin, uint64_t end) {
    if (begin >= end) return;
    s.lost_bytes += end - begin;
    if (s.lost_count > 0 && s.lost[s.lost_count - 1].second >= begin) {
        s.lost[s.lost_count - 1].second = std::max(s.lost[s.lost_count - 1].second, end);
    } else if (s.lost_count < Log::kMaxLostRanges) {
        s.lost[s.lost_count++] = {begin, end};
    } else {
        // Coalesce overflow into the last slot without allocating: callers in [last.first, end) may
        // conservatively retry a direct write rather than missing a lost range.
        s.lost[Log::kMaxLostRanges - 1].second = std::max(s.lost[Log::kMaxLostRanges - 1].second, end);
    }
}

// The emergency route's write of whole lines: direct OS file write; takes no lock and no CV notify.
// On Vita, also writes to sceClibPrintf unless a console write is in progress. On PC, skips stderr
// when a log file is open (and skips pipes when no file is open) so a full stderr pipe never blocks.
bool raw_out(Log& s, const char* text, size_t n) {
    const bool ok = !s.file.is_open() || write_all(s.file, text, n, 2, 0) == n;
    if (!ok) s.file_failed.store(true);
#ifdef __vita__
    if (!s.console.writing.load(std::memory_order_acquire)) console_raw(text, n);
#else
    if (!s.file.is_open() && !s.console.writing.load(std::memory_order_acquire)) console_raw(text, n);
#endif
    return ok;
}

// A direct write (no writer): the file, then the console.
bool direct_out(Log& s, char* text, size_t n) {
    bool ok = true;
    if (s.file.is_open() && write_all(s.file, text, n, 3, 10) != n) {
        ok = false;
        s.sync_failed = true;
        s.file_failed.store(true);
    }
    if (s.console.started.load()) {
        s.console.direct(text, n);  // the console's order kept, and a stuck console not waited for
    } else {
        console_write(text, n);
    }
    return ok;
}

void writer_main(Log& s) {
    {
        QLock lock(s);
        s.writer.store(this_thread());
    }
    for (;;) {
        QLock lock(s);
        for (;;) {
            if (s.emergency.load(std::memory_order_acquire) || !lock.owns_q_state) break;
            int wait_ms = 250;
            if (s.used && !s.held) {
                const int coal = s.coalesce_ms;
                const bool urgent = coal <= 0 || s.stop || s.done < s.flush_target ||
                                    s.used >= kLogBatchBytes || s.used >= s.cap / 2 ||
                                    s.next_ticket != s.serving;
                if (urgent) break;
                const double elapsed_ms =
                    s.has_oldest ? (now_seconds() - s.oldest_queued_at) * 1000.0 : double(coal);
                if (elapsed_ms >= double(coal)) break;
                const double rem_ms = double(coal) - elapsed_ms;
                wait_ms = std::clamp(int(rem_ms) + 1, 1, 250);
            } else if (s.stop && !s.used && s.next_ticket == s.serving) {
                // The last empty check closes admission in the same step, so no caller can queue a line no one writes.
                break;
            }
            s.writer_idle = true;
            lock.wait(s.wake, wait_ms);
        }
        if (s.emergency.load(std::memory_order_acquire) || !lock.owns_q_state) {
            s.async.store(false, std::memory_order_release);
            break;
        }
        s.writer_idle = false;
        if (!s.used) {
            s.async.store(false, std::memory_order_release);
            if (!s.emergency.load(std::memory_order_acquire)) notify_cv(s.progress, true);
            break;
        }
        // Whole lines, at most a batch.
        size_t n = std::min(s.used, kLogBatchBytes);
        char* b = s.batch.get();
        const size_t first = std::min(n, s.cap - s.read);
        std::memcpy(b, s.ring.get() + s.read, first);
        std::memcpy(b + first, s.ring.get(), n - first);
        if (n < s.used)
            while (n > 0 && b[n - 1] != '\n') n--;
        s.read = (s.read + n) % s.cap;
        s.used -= n;
        if (s.used == 0) s.has_oldest = false;
        const uint64_t at = s.done;
        s.batch_n.store(n, std::memory_order_release);
        s.batch_done.store(0, std::memory_order_release);
        s.inflight.store(1, std::memory_order_release);
        if (!s.emergency.load(std::memory_order_acquire)) notify_cv(s.progress, true);  // room
        lock.unlock();

        const double t0 = now_seconds();
        size_t off = 0;
        int failures = 0;
        while (off < n) {
            // Re-check ownership atomically right before each write_some() (1 -> 3). If emergency_drain()
            // already claimed the batch (2), stop without issuing stale bytes. A write_some() already
            // blocked inside the kernel cannot be stopped from user space; once it returns, the 3 -> 1
            // CAS fails and no further writes are issued.
            int expected = 1;
            if (!s.inflight.compare_exchange_strong(expected, 3, std::memory_order_acq_rel)) break;
            const long w = s.file.write_some(b + off, n - off);
            if (w > 0) {
                off += size_t(w);
                // Store batch_done BEFORE the 3 -> 1 transition so emergency_drain() observing prev == 1
                // always reads the exact byte offset already written.
                s.batch_done.store(off, std::memory_order_release);
                failures = 0;
            }
            int active = 3;
            const bool still_mine = s.inflight.compare_exchange_strong(active, 1, std::memory_order_acq_rel);
            if (!still_mine) break;
            if (w > 0) {
                if (off < n) {
                    if (LogInflightHookForTest hook = g_inflight_hook.load(std::memory_order_acquire)) hook();
                }
                continue;
            }
            if (++failures > 3) break;  // a hard failure: these lines are lost from the file
            sleep_ms(10);
        }
        const double dt = now_seconds() - t0;
        int expected = 1;
        const bool mine = s.inflight.compare_exchange_strong(expected, 0, std::memory_order_acq_rel);
        if (mine && !s.emergency.load(std::memory_order_acquire)) s.console.give(b, n);

        if (s.emergency.load(std::memory_order_acquire)) {
            s.async.store(false, std::memory_order_release);
            break;
        }
        lock.lock.lock();
        if (s.emergency.load(std::memory_order_acquire) || !lock.acquire_q_state()) {
            // Emergency started or claimed the ring while we wrote; exit without touching queue state or CVs.
            s.async.store(false, std::memory_order_release);
            break;
        }
        if (mine && off < n) {
            add_lost(s, at + off, at + n);
            s.file_failed.store(true);
        }
        s.done = std::max(s.done, at + n);  // the emergency route may have marked more done
        s.writes++;
        if (dt > s.longest_write) s.longest_write = dt;
        if (!s.emergency.load(std::memory_order_acquire)) notify_cv(s.progress, true);  // written
    }
    s.writer_exited.store(true, std::memory_order_release);
}

// The emergency route's first entry: uses ONLY atomics and direct OS writes (no mutex lock/try_lock/unlock
// and no condition_variable notify, because Vita's pthread_cond_broadcast locks an internal mutex that a
// GC-suspended thread may hold). The writer and waiting callers observe s.emergency on their short poll timeout.
void emergency_drain(Log& s) {
    const ThreadToken me = this_thread();
    if (s.writer.load(std::memory_order_acquire) == me) {
        const int prev = s.inflight.exchange(2, std::memory_order_acq_rel);
        if (prev == 1 || prev == 3) {
            const size_t n = s.batch_n.load(std::memory_order_acquire);
            const size_t at = s.batch_done.load(std::memory_order_acquire);
            if (at < n) raw_out(s, s.batch.get() + at, n - at);
        }
    } else {
        // Another thread: let the writer's in-flight batch finish (console batches take 651-821 ms) so lines
        // stay in order; if it still hasn't finished, claim inflight (2) so the writer stops before its next
        // write_some(). A write_some() already blocked in the kernel cannot be cancelled from user space.
        const double inflight_deadline = now_seconds() + 1.5;
        for (int i = 0; i < 1500 && now_seconds() < inflight_deadline; i++) {
            const int st = s.inflight.load(std::memory_order_acquire);
            if (st != 1 && st != 3) break;
            sleep_ms(1);
        }
        const int prev = s.inflight.exchange(2, std::memory_order_acq_rel);
        if (prev == 1) {
            // Writer is not inside write_some() and cannot enter again (inflight == 2), and batch_done was
            // stored before its 3 -> 1 transition: write the exact remaining batch bytes directly.
            const size_t n = s.batch_n.load(std::memory_order_acquire);
            const size_t at = s.batch_done.load(std::memory_order_acquire);
            if (at < n) raw_out(s, s.batch.get() + at, n - at);
        } else if (prev == 3) {
            // Writer is still blocked inside write_some(); do not duplicate its bytes, but note the loss.
            const size_t n = s.batch_n.load(std::memory_order_acquire);
            const size_t at = s.batch_done.load(std::memory_order_acquire);
            if (at < n) {
                char line[200];
                const int m = std::snprintf(line, sizeof line,
                                            "E %-8s the log's writer is still in a write: up to %llu in-flight bytes may be lost\n",
                                            "log", (unsigned long long)(n - at));
                if (m > 0) raw_out(s, line, std::min(size_t(m), sizeof line - 1));
            }
        }
    }
    // Claim ring ownership purely atomically (0 -> 2): never touch platform::Mutex q.
    bool claimed_ring = false;
    if (s.q_owner.load(std::memory_order_acquire) != me) {
        const double ring_deadline = now_seconds() + 0.05;
        for (int i = 0; i < 50 && !claimed_ring; i++) {
            int expected = 0;
            if (s.q_state.compare_exchange_strong(expected, 2, std::memory_order_acq_rel)) {
                claimed_ring = true;
            } else {
                if (now_seconds() >= ring_deadline) break;
                sleep_ms(1);
            }
        }
    }
    if (claimed_ring) {
        if (s.used && s.ring) {
            const size_t first = std::min(s.used, s.cap - s.read);
            raw_out(s, s.ring.get() + s.read, first);
            raw_out(s, s.ring.get(), s.used - first);
            s.read = (s.read + s.used) % s.cap;
            s.used = 0;
        }
        s.done = s.queued;
    } else if (s.async.load(std::memory_order_acquire)) {
        char line[200];
        const int n = std::snprintf(line, sizeof line,
                                    "E %-8s the log's queue is held by a thread that can't run on: lines queued before this "
                                    "one are lost\n",
                                    "log");
        if (n > 0) raw_out(s, line, std::min(size_t(n), sizeof line - 1));
    }
}

bool enter_emergency(Log& s) {
    if (s.emergency.exchange(true)) return false;
    emergency_drain(s);
    return true;
}

void close_at_exit() { log_close(); }

bool submit(LogLevel level, char* line, size_t n, bool result, bool may_wait) {
    Log& s = g();
    if (s.emergency.load(std::memory_order_acquire)) {
        if (!may_wait) {
            s.dropped.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        return raw_out(s, line, n);
    }
    // A line from the writer's own thread (a handler that runs there): it can't wait for itself.
    if (s.writer.load(std::memory_order_acquire) == this_thread()) {
        if (!may_wait) {
            s.dropped.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        return raw_out(s, line, n);
    }
    QLock lock(s, may_wait);
    if (!lock.owns_lock()) {
        s.dropped.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (s.emergency.load(std::memory_order_acquire) || !lock.owns_q_state) {
        lock.unlock();
        if (!may_wait) {
            s.dropped.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        return raw_out(s, line, n);
    }
    if (!s.async.load(std::memory_order_acquire)) {
        lock.unlock();
        if (!may_wait) {
            // Synchronous mode (RADICAL_LOG_SYNC=1 or no writer): the line goes straight to the file (and on the
            // Vita to the console) through the emergency route's write, which allocates nothing, takes no C library
            // lock and never writes to a stderr pipe. Not through direct_out: its io mutex may be held, and its
            // stderr fwrite can block. A direct write in progress is given a short spin to finish, so lines aren't
            // interleaved; if it doesn't, the line is written anyway (whole, in one write when the device takes it).
            std::unique_lock<platform::Mutex> io(s.io, std::defer_lock);
            for (int i = 0; i < QLock::kNoWaitSpinAttempts && !io.try_lock(); i++) cpu_relax();
            return raw_out(s, line, n);
        }
        std::lock_guard<platform::Mutex> io(s.io);
        return direct_out(s, line, n);
    }
    if (!may_wait) {
        if (s.next_ticket != s.serving || s.cap - s.used < n) {
            s.dropped.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    } else {
        const uint64_t ticket = s.next_ticket++;
        if (s.serving != ticket || s.cap - s.used < n) {
            const double t0 = now_seconds();
            s.waits++;
            while (!s.emergency.load(std::memory_order_acquire) && lock.owns_q_state &&
                   s.async.load(std::memory_order_acquire) && (s.serving != ticket || s.cap - s.used < n)) {
                if (s.writer_idle) notify_cv(s.wake, false);
                lock.wait(s.progress);
            }
            if (s.emergency.load(std::memory_order_acquire) || !lock.owns_q_state) {
                lock.unlock();
                return raw_out(s, line, n);
            }
            s.wait_seconds += now_seconds() - t0;
        }
        s.serving++;
    }
    if (!may_wait) {  // the ticket taken and served at once
        s.next_ticket++;
        s.serving++;
    }
    const bool was_empty = s.used == 0;
    if (was_empty) {
        s.oldest_queued_at = now_seconds();
        s.has_oldest = true;
    }
    const size_t at = (s.read + s.used) % s.cap;
    const size_t first = std::min(n, s.cap - at);
    std::memcpy(s.ring.get() + at, line, first);
    std::memcpy(s.ring.get(), line + first, n - first);
    const uint64_t begin = s.queued;
    s.used += n;
    s.queued += n;
    s.lines++;
    s.bytes += n;
    if (level == LogLevel::Error || result) s.flush_target = std::max(s.flush_target, s.queued);
    const bool wake_writer = s.coalesce_ms <= 0 || was_empty || s.done < s.flush_target ||
                             s.used >= kLogBatchBytes || s.used >= s.cap / 2 || s.next_ticket != s.serving;
    if (s.writer_idle && wake_writer) notify_cv(s.wake, false);
    notify_cv(s.progress, true);  // the next caller's turn
    if (!may_wait || (level != LogLevel::Error && !result)) return true;
    const uint64_t end = s.queued;
    while (!s.emergency.load(std::memory_order_acquire) && lock.owns_q_state &&
           s.async.load(std::memory_order_acquire) && s.done < end)
        lock.wait(s.progress);
    if (s.emergency.load(std::memory_order_acquire) || !lock.owns_q_state) return true;  // written by emergency or lost with note
    if (!overlaps_lost(s, begin, end)) return true;
    // The file didn't take it: written again directly (the device may take it now).
    lock.unlock();
    return raw_out(s, line, n);
}

// Formats a line as it is written, with a byte to spare for the console's terminator. Returns its length.
size_t format_line(char* line, LogLevel level, const char* tag, const char* fmt, va_list args, bool& result) {
    const char* prefix = level == LogLevel::Error ? "E" : level == LogLevel::Warn ? "W" : "I";
    int head = std::snprintf(line, 32, "%s %-8s ", prefix, tag);
    if (head < 0) head = 0;
    if (head > 31) head = 31;
#ifdef __vita__
    char portable[1024];
    fmt = portable_format(fmt, portable, sizeof portable);
#endif
    // As before: the message is cut at 4095 bytes.
    int body = std::vsnprintf(line + head, 4096, fmt, args);
    if (body < 0) body = 0;
    if (body > 4095) body = 4095;
    result = std::strncmp(line + head, "RESULT", 6) == 0;
    size_t n = size_t(head) + size_t(body);
    line[n++] = '\n';
    line[n] = 0;
    return n;
}

bool close_emergency(Log& s) {
    // No lock is taken: a thread that can't run on may hold one. The writer stops at its next look (the
    // emergency woke it); one stuck in a write is left be, and the file stays open for the emergency route.
    const double deadline = now_seconds() + 1.0;
    for (int i = 0; i < 1000 && !s.writer_exited.load() && now_seconds() < deadline; i++) sleep_ms(1);
    if (s.writer_exited.load() && !s.thread_joined.exchange(true)) {
        s.thread.join();
        s.writer.store(kNoThread);
    }
    return !s.file_failed.load();
}

// Under s.close_mutex (non-emergency path).
bool close_locked(Log& s) {
    if (s.emergency.load(std::memory_order_acquire)) return close_emergency(s);
    bool had_writer = false;
    {
        QLock lock(s);
        if (s.emergency.load(std::memory_order_acquire) || !lock.owns_q_state) {
            lock.unlock();
            return close_emergency(s);
        }
        had_writer = s.async.load(std::memory_order_acquire);
        s.stop = true;
        notify_cv(s.wake, false);
    }
    if (had_writer && !s.thread_joined.exchange(true)) {
        s.thread.join();  // it has written every line admitted, and closed admission
        s.writer.store(kNoThread);
    }
    if (s.emergency.load(std::memory_order_acquire)) return close_emergency(s);
    uint64_t lines = 0, bytes = 0, writes = 0, waits = 0, lost_bytes = 0;
    double wait_seconds = 0, longest = 0;
    {
        QLock lock(s);
        if (s.emergency.load(std::memory_order_acquire) || !lock.owns_q_state) {
            lock.unlock();
            return close_emergency(s);
        }
        s.stop = false;
        lines = s.lines;
        bytes = s.bytes;
        writes = s.writes;
        waits = s.waits;
        lost_bytes = s.lost_bytes;
        wait_seconds = s.wait_seconds;
        longest = s.longest_write;
        s.lines = 0;
    }
    std::lock_guard<platform::Mutex> io(s.io);
    if (s.emergency.load(std::memory_order_acquire)) return close_emergency(s);
    const uint64_t dropped = s.dropped.exchange(0);
    const bool failed = s.file_failed.load();
    if (had_writer) {
        // The console's lines before the summary (a console that doesn't keep up isn't waited for long).
        s.console.wait_idle(2.0);
        if (s.emergency.load(std::memory_order_acquire)) return close_emergency(s);
        char line[512];
        int n = std::snprintf(line, sizeof line,
                              "I %-8s %llu lines (%.1f KiB) written by the log's thread in %llu writes, the longest %.1f ms; "
                              "callers waited for room %llu times, %.1f ms in all",
                              "log", (unsigned long long)lines, double(bytes) / 1024.0, (unsigned long long)writes,
                              longest * 1000.0, (unsigned long long)waits, wait_seconds * 1000.0);
        if (n > 0 && dropped && size_t(n) < sizeof line)
            n += std::snprintf(line + n, sizeof line - size_t(n), "; %llu lines dropped (no room, no wait)",
                               (unsigned long long)dropped);
        if (n > 0 && failed && size_t(n) < sizeof line)
            n += std::snprintf(line + n, sizeof line - size_t(n), "; the file didn't take %llu bytes",
                               (unsigned long long)lost_bytes);
        if (n > 0) {
            size_t m = std::min(size_t(n), sizeof line - 2);
            line[m++] = '\n';
            line[m] = 0;
            direct_out(s, line, m);
        }
    }
    if (s.emergency.load(std::memory_order_acquire)) return close_emergency(s);
    // Stop and join the console thread once it drains, unless stderr is stuck on an unread pipe.
    if (s.console.started.load() && s.console.wait_idle(2.0)) s.console.stop();
    if (s.emergency.load(std::memory_order_acquire)) return close_emergency(s);
    s.file.close();
    return !failed;
}

}  // namespace

void log_open(const char* path) {
    Log& s = g();
    std::lock_guard<platform::Mutex> cl(s.close_mutex);
    close_locked(s);
    {
        std::lock_guard<platform::Mutex> io(s.io);
        s.sync_failed = false;
        s.file_failed.store(false);
        s.dropped.store(0);
        // A writer an emergency left running keeps the old route: from here, lines are written directly.
        if (s.writer_exited.load(std::memory_order_acquire)) {
            s.emergency.store(false, std::memory_order_release);
            s.q_state.store(0, std::memory_order_release);
        }
        if (!s.file.open(path)) return;
    }
    const char* sync = std::getenv("RADICAL_LOG_SYNC");
    if (sync && std::strcmp(sync, "1") == 0) return;
    if (s.emergency.load() || !s.writer_exited.load()) return;
    if (!s.ring) {
        s.ring.reset(new (std::nothrow) char[kLogQueueBytes]);
        s.batch.reset(new (std::nothrow) char[kLogBatchBytes + 1]);
        if (!s.ring || !s.batch) {
            s.ring.reset();
            s.batch.reset();
            return;
        }
        s.cap = kLogQueueBytes;
    }
    if (!s.console.start()) return;  // lines stay synchronous
    {
        // Hold q across thread.start so async is never observed true if starting the writer fails.
        QLock lock(s);
        if (s.emergency.load(std::memory_order_acquire) || !lock.owns_q_state) return;
        s.read = s.used = 0;
        s.queued = s.done = 0;
        s.flush_target = 0;
        s.oldest_queued_at = 0.0;
        s.has_oldest = false;
        int coalesce_ms = g_coalesce_ms.load(std::memory_order_acquire);
        if (const char* ce = std::getenv("RADICAL_LOG_COALESCE_MS"); ce && *ce) {
            char* end = nullptr;
            const long v = std::strtol(ce, &end, 10);
            if (end != ce && *end == '\0' && v >= 0) coalesce_ms = int(std::min<long>(v, 600000));
        }
        s.coalesce_ms = coalesce_ms;
        s.active_coalesce_ms.store(coalesce_ms, std::memory_order_release);
        s.next_ticket = s.serving = 0;
        s.lost_count = 0;
        s.lines = s.bytes = s.writes = s.waits = s.lost_bytes = 0;
        s.wait_seconds = s.longest_write = 0;
        s.stop = false;
        s.writer_idle = false;
        s.held = false;
        s.inflight.store(0);
        s.writer.store(kNoThread);
        s.writer_exited.store(false);
        const bool started = !g_fail_writer_start.load() &&
                             s.thread.start("radical_log", [&s] { writer_main(s); }, size_t(64) << 10,
                                            platform::NativeThread::Priority::Normal,
                                            platform::NativeThread::Affinity::Core1);
        if (!started) {
            s.async.store(false);
            s.writer_exited.store(true);
            s.thread_joined.store(true);
            return;
        }
        s.thread_joined.store(false);
        s.async.store(true);
    }
    if (!s.atexit_set) {
        s.atexit_set = true;
        std::atexit(close_at_exit);  // a host that returns from main without log_close
    }
}

void log_enter_emergency() { enter_emergency(g()); }

bool log_had_failure() { return g().file_failed.load(); }

void log_flush() {
    Log& s = g();
    if (s.emergency.load(std::memory_order_acquire) || s.writer.load(std::memory_order_acquire) == this_thread()) return;
    QLock lock(s);
    if (s.emergency.load(std::memory_order_acquire) || !lock.owns_q_state || !s.async.load(std::memory_order_acquire)) return;
    const uint64_t target = s.queued;
    if (target > s.flush_target) s.flush_target = target;
    if (s.writer_idle && s.used) notify_cv(s.wake, false);
    while (!s.emergency.load(std::memory_order_acquire) && lock.owns_q_state &&
           s.async.load(std::memory_order_acquire) && s.done < target)
        lock.wait(s.progress);
}

void log_set_write_coalesce_ms(int ms) {
    const int clamped = std::clamp(ms, 0, 600000);
    g_coalesce_ms.store(clamped, std::memory_order_release);
    Log& s = g();
    if (s.emergency.load(std::memory_order_acquire) || s.writer.load(std::memory_order_acquire) == this_thread()) return;
    QLock lock(s);
    if (s.emergency.load(std::memory_order_acquire) || !lock.owns_q_state) return;
    s.coalesce_ms = clamped;
    s.active_coalesce_ms.store(clamped, std::memory_order_release);
    if (s.async.load(std::memory_order_acquire) && s.writer_idle && s.used) notify_cv(s.wake, false);
}

int log_write_coalesce_ms() {
    Log& s = g();
    return s.async.load(std::memory_order_acquire) ? s.active_coalesce_ms.load(std::memory_order_acquire)
                                                   : g_coalesce_ms.load(std::memory_order_acquire);
}

void log_hold_writer_for_test(bool hold) {
    Log& s = g();
    QLock lock(s);
    if (!lock.owns_q_state) return;
    s.held = hold;
    notify_cv(s.wake, false);
}

void log_hold_queue_lock_for_test(bool hold) {
    Log& s = g();
    if (hold) {
        s.q.lock();
        s.q_state.store(1, std::memory_order_release);
        s.q_owner.store(this_thread(), std::memory_order_release);
    } else {
        s.q_owner.store(kNoThread, std::memory_order_release);
        int expected = 1;
        s.q_state.compare_exchange_strong(expected, 0, std::memory_order_acq_rel);
        s.q.unlock();
    }
}

void log_set_device_hook_for_test(LogDeviceHookForTest hook) { g_device_hook.store(hook); }

bool log_console_idle_for_test(double seconds) {
    Log& s = g();
    return s.console.wait_idle(seconds);
}

bool log_console_running_for_test() { return g().console.started.load(); }

void log_fail_writer_start_for_test(bool fail) { g_fail_writer_start.store(fail); }
void log_set_cv_notify_hook_for_test(LogCvNotifyHookForTest hook) { g_cv_notify_hook.store(hook, std::memory_order_release); }
unsigned long long log_dropped_for_test() { return g().dropped.load(std::memory_order_relaxed); }
unsigned long long log_room_waits_for_test() {
    Log& s = g();
    QLock lock(s);
    return s.waits;
}
void log_set_inflight_hook_for_test(LogInflightHookForTest hook) { g_inflight_hook.store(hook, std::memory_order_release); }

bool log_close() {
    Log& s = g();
    if (s.writer.load() == this_thread()) {
        // A crash handler on the writer thread: it can't wait for itself. The process is ending.
        enter_emergency(s);
        return !s.file_failed.load();
    }
    if (s.emergency.load()) return close_emergency(s);
    std::lock_guard<platform::Mutex> cl(s.close_mutex);
    return close_locked(s);
}

bool logf(LogLevel level, const char* tag, const char* fmt, ...) {
    char line[4096 + 32];
    bool result = false;
    va_list args;
    va_start(args, fmt);
    const size_t n = format_line(line, level, tag, fmt, args, result);
    va_end(args);
    return submit(level, line, n, result, true);
}

bool logf_nowait(LogLevel level, const char* tag, const char* fmt, ...) {
    char line[4096 + 32];
    bool result = false;
    va_list args;
    va_start(args, fmt);
    const size_t n = format_line(line, level, tag, fmt, args, result);
    va_end(args);
    return submit(level, line, n, result, false);
}

uint32_t log_once_epoch() { return g_once_epoch.load(std::memory_order_acquire); }

void log_reset_once_for_test() {
    uint32_t cur = g_once_epoch.load(std::memory_order_acquire);
    for (;;) {
        const uint32_t next = (cur + 1 == 0) ? 1u : cur + 1;
        if (g_once_epoch.compare_exchange_weak(cur, next, std::memory_order_acq_rel, std::memory_order_acquire))
            return;
    }
}

bool log_once_claim(LogOnceFlag& flag) {
    const uint32_t cur = g_once_epoch.load(std::memory_order_acquire);
    if (flag.epoch.load(std::memory_order_acquire) == cur) return false;
    return flag.epoch.exchange(cur, std::memory_order_acq_rel) != cur;
}

static void emit_key_cap_notice(const char* tag, size_t cap) {
    const char* tname = (tag && *tag) ? tag : "log";
    logf(LogLevel::Warn, tname, "more than %zu distinct keys at this site; further ones not logged", cap);
}

bool log_once_claim_key(LogOnceKeySite& site, uint64_t key, const char* tag, size_t cap) {
    if (cap == 0) return false;
    OnceKeyTable& t = once_key_table(site);
    bool notify_cap = false;
    {
        std::lock_guard<platform::Mutex> lock(t.mu);
        const uint32_t cur = g_once_epoch.load(std::memory_order_acquire);
        if (t.epoch != cur) {
            t.u64_keys.clear();
            t.str_keys.clear();
            t.cap_notified = false;
            t.epoch = cur;
        }
        if (t.u64_keys.find(key) != t.u64_keys.end()) return false;
        if (t.u64_keys.size() + t.str_keys.size() >= cap) {
            if (!t.cap_notified) {
                t.cap_notified = true;
                notify_cap = true;
            }
        } else {
            t.u64_keys.insert(key);
            return true;
        }
    }
    if (notify_cap) emit_key_cap_notice(tag, cap);
    return false;
}

bool log_once_claim_key(LogOnceKeySite& site, const char* key, size_t key_len, const char* tag, size_t cap) {
    if (cap == 0) return false;
    OnceKeyTable& t = once_key_table(site);
    bool notify_cap = false;
    {
        std::lock_guard<platform::Mutex> lock(t.mu);
        const uint32_t cur = g_once_epoch.load(std::memory_order_acquire);
        if (t.epoch != cur) {
            t.u64_keys.clear();
            t.str_keys.clear();
            t.cap_notified = false;
            t.epoch = cur;
        }
        std::string s = key ? std::string(key, key_len) : std::string();
        if (t.str_keys.find(s) != t.str_keys.end()) return false;
        if (t.u64_keys.size() + t.str_keys.size() >= cap) {
            if (!t.cap_notified) {
                t.cap_notified = true;
                notify_cap = true;
            }
        } else {
            t.str_keys.insert(std::move(s));
            return true;
        }
    }
    if (notify_cap) emit_key_cap_notice(tag, cap);
    return false;
}

bool log_once_claim_key(LogOnceKeySite& site, const char* key, const char* tag, size_t cap) {
    return log_once_claim_key(site, key, key ? std::strlen(key) : 0, tag, cap);
}

bool log_once_key(LogOnceKeySite& site, LogLevel level, const char* tag, uint64_t key, const char* fmt, ...) {
    if (!log_once_claim_key(site, key, tag)) return false;
    char line[4096 + 32];
    bool result = false;
    va_list args;
    va_start(args, fmt);
    const size_t n = format_line(line, level, tag, fmt, args, result);
    va_end(args);
    submit(level, line, n, result, true);
    return true;
}

bool log_once_key(LogOnceKeySite& site, LogLevel level, const char* tag, const char* key, const char* fmt, ...) {
    if (!log_once_claim_key(site, key, tag)) return false;
    char line[4096 + 32];
    bool result = false;
    va_list args;
    va_start(args, fmt);
    const size_t n = format_line(line, level, tag, fmt, args, result);
    va_end(args);
    submit(level, line, n, result, true);
    return true;
}

uint32_t log_once_take(LogOnceLimit& site, uint32_t limit) {
    if (limit == 0) return 0;
    const uint32_t cur = g_once_epoch.load(std::memory_order_acquire);
    uint64_t prev = site.packed.load(std::memory_order_acquire);
    for (;;) {
        const uint32_t prev_epoch = uint32_t(prev >> 32);
        const uint32_t prev_count = prev_epoch == cur ? uint32_t(prev & 0xffffffffu) : 0u;
        if (prev_count >= limit) return limit;
        const uint64_t next = (uint64_t(cur) << 32) | uint64_t(prev_count + 1);
        if (site.packed.compare_exchange_weak(prev, next, std::memory_order_acq_rel, std::memory_order_acquire))
            return prev_count;
    }
}

}  // namespace radical
