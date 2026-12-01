#include "core/log.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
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

// The emergency route's console write: no C library lock, no terminator needed.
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
    if (h && h != INVALID_HANDLE_VALUE) WriteFile(h, text, DWORD(n), &w, nullptr);
#else
    ssize_t w = ::write(2, text, n);
    (void)w;
#endif
}

// The console's own thread and buffer. The writer hands it what the file has taken; when the console
// can't keep up and the buffer is full, those lines are dropped from the console (and counted), so a
// slow or stuck console never holds up the file. Made at the first log_open and kept to the end.
struct Console {
    static constexpr size_t kCap = size_t(128) << 10;
    std::mutex m;
    std::condition_variable cv;    // the console thread: something to write
    std::condition_variable idle;  // waiters: everything written
    std::unique_ptr<char[]> ring, out;
    size_t read = 0, used = 0;
    bool busy = false;
    bool stop_req = false;
    std::atomic<bool> writing{false};  // in a console write (the emergency route skips the console then)
    uint64_t dropped_lines = 0, dropped_unreported = 0;
    std::atomic<bool> started{false};
    platform::NativeThread thread;

    void run() {
        std::unique_lock<std::mutex> lock(m);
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
            std::lock_guard<std::mutex> lock(m);
            stop_req = false;
        }
        if (!thread.start("radical_console", [this] { run(); }, size_t(16) << 10)) return false;
        started.store(true);
        return true;
    }
    void stop() {
        if (!started.load()) return;
        {
            std::lock_guard<std::mutex> lock(m);
            stop_req = true;
            cv.notify_one();
        }
        thread.join();
        {
            std::lock_guard<std::mutex> lock(m);
            stop_req = false;
            started.store(false);
        }
    }
    // Copies whole lines in; never waits for the console itself. The lines that don't fit are dropped.
    void give(const char* text, size_t n) {
        std::lock_guard<std::mutex> lock(m);
        give_locked(text, n);
    }
    // A direct write's lines (no writer): written on the caller's thread when nothing is ahead of them,
    // else after what is (never waiting for a console that is stuck).
    void direct(char* text, size_t n) {
        std::unique_lock<std::mutex> lock(m);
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
        std::unique_lock<std::mutex> lock(m);
        if (!started.load()) return true;
        const double end = now_seconds() + seconds;
        while (used || busy || dropped_unreported) {
            const double left = end - now_seconds();
            if (left <= 0) return false;
            idle.wait_for(lock, std::chrono::microseconds(int64_t(left * 1e6) + 1));
        }
        return true;
    }
};

// Lock order: close_mutex, then io, then q; the console's lock is taken alone, or last.
struct Log {
    // Serializes log_open and normal log_close so two threads never join the writer thread concurrently.
    std::mutex close_mutex;
    // Direct writes (no writer: before log_open, after log_close, RADICAL_LOG_SYNC): one at a time,
    // so lines are never interleaved.
    std::mutex io;
    File file;  // the writer and the emergency route write it without io
    bool sync_failed = false;

    // The queue: a ring of whole lines, and one sequence for admission and writing.
    std::mutex q;
    std::atomic<ThreadToken> q_owner{kNoThread};  // q's holder, so the emergency route never takes it twice
    std::condition_variable wake;      // the writer: something queued, or stop
    std::condition_variable progress;  // callers: room freed, their turn, lines written
    std::unique_ptr<char[]> ring;
    size_t cap = 0, read = 0, used = 0;
    // Stream positions: bytes admitted, and of them processed by the writer (written, or lost).
    uint64_t queued = 0, done = 0;
    // Admission tickets: a caller takes `next_ticket` and goes in when `serving` reaches it.
    uint64_t next_ticket = 0, serving = 0;
    // Stream ranges the file didn't take (merged when they touch).
    std::vector<std::pair<uint64_t, uint64_t>> lost;
    std::atomic<bool> async{false};  // a writer takes the queue; cleared by the writer at its last empty check
    bool stop = false, writer_idle = false, held = false;
    std::atomic<ThreadToken> writer{kNoThread};
    std::atomic<bool> writer_exited{true};
    std::atomic<bool> thread_joined{true};
    platform::NativeThread thread;

    // The writer's batch, and how far its write has got (read by the emergency route without q).
    std::unique_ptr<char[]> batch;  // kLogBatchBytes + 1 bytes
    std::atomic<size_t> batch_n{0}, batch_done{0};
    std::atomic<int> inflight{0};  // 0 none, 1 the writer is writing the batch, 2 the emergency route took it over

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

// q with its holder recorded. Waits on a condition variable clear and set it around the wait.
struct QLock {
    Log& s;
    std::unique_lock<std::mutex> lock;
    explicit QLock(Log& log, bool block = true) : s(log), lock(log.q, std::defer_lock) {
        if (block) {
            lock.lock();
            s.q_owner.store(this_thread());
        } else if (lock.try_lock()) {
            s.q_owner.store(this_thread());
        }
    }
    ~QLock() {
        if (lock.owns_lock()) s.q_owner.store(kNoThread);
    }
    bool owns_lock() const { return lock.owns_lock(); }
    void unlock() {
        s.q_owner.store(kNoThread);
        lock.unlock();
    }
    void wait(std::condition_variable& cv) {
        s.q_owner.store(kNoThread);
        cv.wait(lock);
        s.q_owner.store(this_thread());
    }
};

bool overlaps_lost(const Log& s, uint64_t begin, uint64_t end) {
    for (const auto& r : s.lost)
        if (r.first < end && begin < r.second) return true;
    return false;
}

void add_lost(Log& s, uint64_t begin, uint64_t end) {
    if (begin >= end) return;
    s.lost_bytes += end - begin;
    if (!s.lost.empty() && s.lost.back().second >= begin) s.lost.back().second = std::max(s.lost.back().second, end);
    else s.lost.emplace_back(begin, end);
}

// The emergency route's write of whole lines: the file, then the console unless a console write is in
// progress (it may be stuck on a full pipe). Takes no lock.
bool raw_out(Log& s, const char* text, size_t n) {
    const bool ok = !s.file.is_open() || write_all(s.file, text, n, 2, 0) == n;
    if (!ok) s.file_failed.store(true);
    if (!s.console.writing.load()) console_raw(text, n);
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
            if (s.emergency.load()) break;
            if (s.used && !s.held) break;
            // The last empty check closes admission in the same step, so no caller can queue a line no one writes.
            if (s.stop && !s.used && s.next_ticket == s.serving) break;
            s.writer_idle = true;
            lock.wait(s.wake);
        }
        s.writer_idle = false;
        if (s.emergency.load() || !s.used) {
            s.async.store(false);
            s.progress.notify_all();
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
        const uint64_t at = s.done;
        s.batch_n.store(n);
        s.batch_done.store(0);
        s.inflight.store(1);
        s.progress.notify_all();  // room
        lock.unlock();

        const double t0 = now_seconds();
        size_t off = 0;
        int failures = 0;
        while (off < n && s.inflight.load() == 1) {
            const long w = s.file.write_some(b + off, n - off);
            if (w > 0) {
                off += size_t(w);
                s.batch_done.store(off);
                failures = 0;
                continue;
            }
            if (++failures > 3) break;  // a hard failure: these lines are lost from the file
            sleep_ms(10);
        }
        const double dt = now_seconds() - t0;
        int expected = 1;
        const bool mine = s.inflight.compare_exchange_strong(expected, 0);  // else the emergency route took it over
        if (mine) s.console.give(b, n);

        lock.lock.lock();
        s.q_owner.store(this_thread());
        if (mine && off < n) {
            add_lost(s, at + off, at + n);
            s.file_failed.store(true);
        }
        s.done = std::max(s.done, at + n);  // the emergency route may have marked more done
        s.writes++;
        if (dt > s.longest_write) s.longest_write = dt;
        s.progress.notify_all();  // written
    }
    s.writer_exited.store(true);
}

// The emergency route's first entry: writes the batch the writer is in (when this is the writer's thread,
// re-entered during its write) and what is queued, if the queue's lock comes free.
void emergency_drain(Log& s) {
    const ThreadToken me = this_thread();
    if (s.writer.load() == me) {
        int expected = 1;
        if (s.inflight.compare_exchange_strong(expected, 2)) {
            const size_t n = s.batch_n.load(), at = s.batch_done.load();
            if (at < n) raw_out(s, s.batch.get() + at, n - at);
        }
    } else {
        // Another thread: let the writer's in-flight batch finish (console batches take 651-821 ms) so lines
        // stay in order; if it still hasn't finished, claim inflight so the writer stops issuing further writes.
        for (int i = 0; i < 1500 && s.inflight.load() == 1; i++) sleep_ms(1);
        int expected = 1;
        s.inflight.compare_exchange_strong(expected, 2);
    }
    bool locked = false;
    if (s.q_owner.load() != me) {
        for (int i = 0; i < 50 && !locked; i++) {
            locked = s.q.try_lock();
            if (!locked) sleep_ms(1);
        }
    }
    if (locked) {
        s.q_owner.store(me);
        if (s.used && s.ring) {
            const size_t first = std::min(s.used, s.cap - s.read);
            raw_out(s, s.ring.get() + s.read, first);
            raw_out(s, s.ring.get(), s.used - first);
            s.read = (s.read + s.used) % s.cap;
            s.used = 0;
        }
        s.done = s.queued;
        s.q_owner.store(kNoThread);
        s.q.unlock();
    } else if (s.async.load()) {
        char line[200];
        const int n = std::snprintf(line, sizeof line,
                                    "E %-8s the log's queue is held by a thread that can't run on: lines queued before this "
                                    "one are lost\n",
                                    "log");
        if (n > 0) raw_out(s, line, std::min(size_t(n), sizeof line - 1));
    }
    // Waiters wake and take the emergency route; notify needs no lock.
    s.progress.notify_all();
    s.wake.notify_all();
}

bool enter_emergency(Log& s) {
    if (s.emergency.exchange(true)) return false;
    emergency_drain(s);
    return true;
}

void close_at_exit() { log_close(); }

bool submit(LogLevel level, char* line, size_t n, bool result, bool may_wait) {
    Log& s = g();
    if (s.emergency.load()) return raw_out(s, line, n);
    // A line from the writer's own thread (a handler that runs there): it can't wait for itself.
    if (s.writer.load() == this_thread()) return raw_out(s, line, n);
    QLock lock(s, may_wait);
    if (!lock.owns_lock()) {
        s.dropped.fetch_add(1);
        return false;
    }
    if (s.emergency.load()) {  // entered while this caller waited for the lock: the queue is no longer written
        lock.unlock();
        return raw_out(s, line, n);
    }
    if (!s.async.load()) {
        lock.unlock();
        std::unique_lock<std::mutex> io(s.io, std::defer_lock);
        if (may_wait) {
            io.lock();
        } else if (!io.try_lock()) {
            s.dropped.fetch_add(1);
            return false;
        }
        return direct_out(s, line, n);
    }
    if (!may_wait) {
        if (s.next_ticket != s.serving || s.cap - s.used < n) {
            s.dropped.fetch_add(1);
            return false;
        }
    } else {
        const uint64_t ticket = s.next_ticket++;
        if (s.serving != ticket || s.cap - s.used < n) {
            const double t0 = now_seconds();
            s.waits++;
            while (!s.emergency.load() && s.async.load() && (s.serving != ticket || s.cap - s.used < n)) {
                if (s.writer_idle) s.wake.notify_one();
                lock.wait(s.progress);
            }
            s.wait_seconds += now_seconds() - t0;
            if (s.emergency.load()) {
                lock.unlock();
                return raw_out(s, line, n);
            }
        }
        s.serving++;
    }
    if (!may_wait) {  // the ticket taken and served at once
        s.next_ticket++;
        s.serving++;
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
    if (s.writer_idle) s.wake.notify_one();
    s.progress.notify_all();  // the next caller's turn
    if (!may_wait || (level != LogLevel::Error && !result)) return true;
    const uint64_t end = s.queued;
    while (!s.emergency.load() && s.async.load() && s.done < end) lock.wait(s.progress);
    if (s.emergency.load()) return true;  // written by the emergency route, or lost with a note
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
    for (int i = 0; i < 1000 && !s.writer_exited.load(); i++) sleep_ms(1);
    if (s.writer_exited.load() && !s.thread_joined.exchange(true)) {
        s.thread.join();
        s.writer.store(kNoThread);
    }
    return !s.file_failed.load();
}

// Under s.close_mutex (non-emergency path).
bool close_locked(Log& s) {
    if (s.emergency.load()) return close_emergency(s);
    bool had_writer = false;
    {
        QLock lock(s);
        had_writer = s.async.load();
        s.stop = true;
        s.wake.notify_one();
    }
    if (had_writer && !s.thread_joined.exchange(true)) {
        s.thread.join();  // it has written every line admitted, and closed admission
        s.writer.store(kNoThread);
    }
    uint64_t lines, bytes, writes, waits, lost_bytes;
    double wait_seconds, longest;
    {
        QLock lock(s);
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
    std::lock_guard<std::mutex> io(s.io);
    const uint64_t dropped = s.dropped.exchange(0);
    const bool failed = s.file_failed.load();
    if (had_writer) {
        // The console's lines before the summary (a console that doesn't keep up isn't waited for long).
        s.console.wait_idle(2.0);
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
    // Stop and join the console thread once it drains, unless stderr is stuck on an unread pipe.
    if (s.console.started.load() && s.console.wait_idle(2.0)) s.console.stop();
    s.file.close();
    return !failed;
}

}  // namespace

void log_open(const char* path) {
    Log& s = g();
    std::lock_guard<std::mutex> cl(s.close_mutex);
    close_locked(s);
    {
        std::lock_guard<std::mutex> io(s.io);
        s.sync_failed = false;
        s.file_failed.store(false);
        s.dropped.store(0);
        // A writer an emergency left running keeps the old route: from here, lines are written directly.
        if (s.writer_exited.load()) s.emergency.store(false);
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
        s.read = s.used = 0;
        s.queued = s.done = 0;
        s.next_ticket = s.serving = 0;
        s.lost.clear();
        s.lines = s.bytes = s.writes = s.waits = s.lost_bytes = 0;
        s.wait_seconds = s.longest_write = 0;
        s.stop = false;
        s.writer_idle = false;
        s.held = false;
        s.inflight.store(0);
        s.writer.store(kNoThread);
        s.writer_exited.store(false);
        const bool started = !g_fail_writer_start.load() &&
                             s.thread.start("radical_log", [&s] { writer_main(s); }, size_t(64) << 10);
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
    if (s.emergency.load() || s.writer.load() == this_thread()) return;
    QLock lock(s);
    if (!s.async.load()) return;
    const uint64_t target = s.queued;
    if (s.writer_idle && s.used) s.wake.notify_one();
    while (!s.emergency.load() && s.async.load() && s.done < target) lock.wait(s.progress);
}

void log_hold_writer_for_test(bool hold) {
    Log& s = g();
    QLock lock(s);
    s.held = hold;
    s.wake.notify_one();
}

void log_hold_queue_lock_for_test(bool hold) {
    Log& s = g();
    if (hold) {
        s.q.lock();
        s.q_owner.store(this_thread());
    } else {
        s.q_owner.store(kNoThread);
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

bool log_close() {
    Log& s = g();
    if (s.writer.load() == this_thread()) {
        // A crash handler on the writer thread: it can't wait for itself. The process is ending.
        enter_emergency(s);
        return !s.file_failed.load();
    }
    if (s.emergency.load()) return close_emergency(s);
    std::lock_guard<std::mutex> cl(s.close_mutex);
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

}  // namespace radical
