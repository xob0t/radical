#include "core/log.h"

#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>

#include "core/native_thread.h"

#ifdef __vita__
#include <psp2/io/fcntl.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#else
#include <chrono>
#include <thread>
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
using ThreadToken = int;
ThreadToken this_thread() { return sceKernelGetThreadId(); }
const ThreadToken kNoThread = -1;
#else
double now_seconds() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
using ThreadToken = std::thread::id;
ThreadToken this_thread() { return std::this_thread::get_id(); }
const ThreadToken kNoThread{};
#endif

// The log file. On the Vita it is written with sceIo directly: no newlib FILE, so the writer takes
// none of newlib's locks (a thread the GC stopped may hold one) and each write reaches the device.
class File {
public:
    bool open(const char* path) {
        close();
#ifdef __vita__
        fd_ = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
        return fd_ >= 0;
#else
        f_ = std::fopen(path, "wb");
        return f_ != nullptr;
#endif
    }
    bool is_open() const {
#ifdef __vita__
        return fd_ >= 0;
#else
        return f_ != nullptr;
#endif
    }
    // Writes and flushes; false if the device took less than all of it.
    bool write(const char* data, size_t n) {
        if (!is_open() || !n) return true;
#ifdef __vita__
        while (n) {
            const int w = sceIoWrite(fd_, data, SceSize(n));
            if (w <= 0) return false;
            data += w;
            n -= size_t(w);
        }
        return true;
#else
        const bool ok = std::fwrite(data, 1, n, f_) == n;
        return std::fflush(f_) == 0 && ok;
#endif
    }
    void close() {
#ifdef __vita__
        if (fd_ >= 0) sceIoClose(fd_);
        fd_ = -1;
#else
        if (f_) std::fclose(f_);
        f_ = nullptr;
#endif
    }

private:
#ifdef __vita__
    SceUID fd_ = -1;
#else
    std::FILE* f_ = nullptr;
#endif
};

// The console: stderr, or sceClibPrintf (the emulator's log, a console's debug output). `text` is
// whole lines and has a writable byte past its end.
void to_console(char* text, size_t n) {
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

// Lock order: q before io. The writer holds one at a time.
struct Log {
    // Writes that bypass the queue (no writer, RADICAL_LOG_SYNC, the leftovers at close), and the
    // writer's own writes: one at a time, so lines are never interleaved.
    std::mutex io;
    File file;
    bool write_failed = false;

    // The queue: a ring of whole lines.
    std::mutex q;
    std::condition_variable wake;      // the writer: something queued, or stop
    std::condition_variable progress;  // callers: room freed, lines written
    std::unique_ptr<char[]> ring;
    size_t cap = 0, read = 0, used = 0;
    uint64_t queued = 0, written = 0;  // bytes ever queued, and of them written and flushed
    bool async = false;                // a writer takes the queue
    bool stop = false, writer_idle = false, held = false;
    ThreadToken writer = kNoThread;
    platform::NativeThread thread;
    std::unique_ptr<char[]> batch;     // the writer's copy of what it takes (cap + 1 bytes)

    // For log_close's summary.
    uint64_t lines = 0, bytes = 0, writes = 0, waits = 0;
    double wait_seconds = 0, longest_write = 0;
    bool atexit_set = false;
};

Log& g() {
    static Log* log = new Log();  // never destroyed: a line may be logged during static destruction
    return *log;
}

// Takes everything queued into `out` (the caller holds q). Returns its size.
size_t take_locked(Log& s, char* out) {
    const size_t n = s.used;
    const size_t first = std::min(n, s.cap - s.read);
    std::memcpy(out, s.ring.get() + s.read, first);
    std::memcpy(out + first, s.ring.get(), n - first);
    s.read = (s.read + n) % s.cap;
    s.used = 0;
    return n;
}

// Writes whole lines to the console and the file, flushed (the caller holds io).
void write_out(Log& s, char* text, size_t n) {
    to_console(text, n);
    if (s.file.is_open() && !s.file.write(text, n)) s.write_failed = true;
}

void writer_main(Log& s) {
    {
        std::lock_guard<std::mutex> lock(s.q);
        s.writer = this_thread();
    }
    for (;;) {
        std::unique_lock<std::mutex> lock(s.q);
        while ((s.used == 0 || s.held) && !s.stop) {
            s.writer_idle = true;
            s.wake.wait(lock);
        }
        s.writer_idle = false;
        if (s.used == 0) break;  // stopping, and nothing is left
        const size_t n = take_locked(s, s.batch.get());
        s.progress.notify_all();  // room
        lock.unlock();
        // No other thread writes directly while the writer runs (write_through is for when there is none, or for the
        // writer itself), so taking and writing needn't be one step under io.
        const double t0 = now_seconds();
        {
            std::lock_guard<std::mutex> io(s.io);
            write_out(s, s.batch.get(), n);
        }
        const double dt = now_seconds() - t0;
        lock.lock();
        s.written += n;
        s.writes++;
        if (dt > s.longest_write) s.longest_write = dt;
        s.progress.notify_all();  // written
    }
}

// Writes the queue and then `line` directly, on this thread (no writer, or the writer itself).
void write_through(Log& s, char* line, size_t n) {
    std::unique_lock<std::mutex> lock(s.q);
    std::lock_guard<std::mutex> io(s.io);
    if (s.used) {
        std::unique_ptr<char[]> rest(new (std::nothrow) char[s.used + 1]);
        if (rest) {
            const size_t m = take_locked(s, rest.get());
            s.written += m;
            write_out(s, rest.get(), m);
        }
    }
    lock.unlock();
    if (n) write_out(s, line, n);
}

void flush_locked(Log& s, std::unique_lock<std::mutex>& lock) {
    const uint64_t target = s.queued;
    if (s.writer_idle && s.used) s.wake.notify_one();
    while (s.async && s.written < target) s.progress.wait(lock);
}

void close_at_exit() { log_close(); }

}  // namespace

void log_open(const char* path) {
    Log& s = g();
    log_close();
    {
        std::lock_guard<std::mutex> io(s.io);
        s.write_failed = false;
        if (!s.file.open(path)) return;
    }
    const char* sync = std::getenv("RADICAL_LOG_SYNC");
    if (sync && std::strcmp(sync, "1") == 0) return;
    if (!s.ring) {
        s.ring.reset(new (std::nothrow) char[kLogQueueBytes]);
        s.batch.reset(new (std::nothrow) char[kLogQueueBytes + 1]);
        if (!s.ring || !s.batch) {
            s.ring.reset();
            s.batch.reset();
            return;
        }
        s.cap = kLogQueueBytes;
    }
    {
        std::lock_guard<std::mutex> lock(s.q);
        s.read = s.used = 0;
        s.queued = s.written = 0;
        s.lines = s.bytes = s.writes = s.waits = 0;
        s.wait_seconds = s.longest_write = 0;
        s.stop = false;
        s.writer_idle = false;
        s.held = false;
        s.writer = kNoThread;
    }
    if (!s.thread.start("radical_log", [&s] { writer_main(s); }, size_t(64) << 10)) return;  // lines stay synchronous
    {
        std::lock_guard<std::mutex> lock(s.q);
        s.async = true;
    }
    if (!s.atexit_set) {
        s.atexit_set = true;
        std::atexit(close_at_exit);  // a host that returns from main without log_close
    }
}

void log_flush() {
    Log& s = g();
    std::unique_lock<std::mutex> lock(s.q);
    if (!s.async) return;
    if (this_thread() == s.writer) {
        lock.unlock();
        write_through(s, nullptr, 0);
        return;
    }
    flush_locked(s, lock);
}

void log_hold_writer_for_test(bool hold) {
    Log& s = g();
    std::lock_guard<std::mutex> lock(s.q);
    s.held = hold;
    s.wake.notify_one();
}

void log_close() {
    Log& s = g();
    bool had_writer;
    {
        std::unique_lock<std::mutex> lock(s.q);
        had_writer = s.async;
        if (had_writer && this_thread() == s.writer) {
            // A crash handler on the writer thread: it can't wait for itself. Write what is queued and leave the
            // thread be; the process is ending.
            s.async = false;
            lock.unlock();
            write_through(s, nullptr, 0);
            std::lock_guard<std::mutex> io(s.io);
            s.file.close();
            return;
        }
        s.stop = true;
        s.wake.notify_one();
    }
    if (had_writer) s.thread.join();
    uint64_t lines, bytes, writes, waits;
    double wait_seconds, longest;
    {
        // Lines queued after the writer's last look are written here; from now on every line is written on its caller's
        // thread.
        std::unique_lock<std::mutex> lock(s.q);
        s.async = false;
        s.stop = false;
        lines = s.lines;
        bytes = s.bytes;
        writes = s.writes;
        waits = s.waits;
        wait_seconds = s.wait_seconds;
        longest = s.longest_write;
        s.lines = 0;
        s.progress.notify_all();
    }
    write_through(s, nullptr, 0);
    if (had_writer && lines) {
        char line[320];
        const int n = std::snprintf(line, sizeof line,
                                    "I %-8s %llu lines (%.1f KiB) written by the log's thread in %llu writes, the longest "
                                    "%.1f ms; callers waited for room %llu times, %.1f ms in all%s\n",
                                    "log", (unsigned long long)lines, double(bytes) / 1024.0, (unsigned long long)writes,
                                    longest * 1000.0, (unsigned long long)waits, wait_seconds * 1000.0,
                                    s.write_failed ? "; a write to the file failed" : "");
        if (n > 0) {
            std::lock_guard<std::mutex> io(s.io);
            write_out(s, line, std::min(size_t(n), sizeof line - 1));
        }
    }
    std::lock_guard<std::mutex> io(s.io);
    s.file.close();
}

void logf(LogLevel level, const char* tag, const char* fmt, ...) {
    // The line as it is written, with a byte to spare for the console's terminator.
    char line[4096 + 32];
    const char* prefix = level == LogLevel::Error ? "E" : level == LogLevel::Warn ? "W" : "I";
    int head = std::snprintf(line, 32, "%s %-8s ", prefix, tag);
    if (head < 0) head = 0;
    if (head > 31) head = 31;
    va_list args;
    va_start(args, fmt);
#ifdef __vita__
    char portable[1024];
    fmt = portable_format(fmt, portable, sizeof portable);
#endif
    // As before: the message is cut at 4095 bytes.
    int body = std::vsnprintf(line + head, 4096, fmt, args);
    va_end(args);
    if (body < 0) body = 0;
    if (body > 4095) body = 4095;
    const bool result = std::strncmp(line + head, "RESULT", 6) == 0;
    size_t n = size_t(head) + size_t(body);
    line[n++] = '\n';
    line[n] = 0;

    Log& s = g();
    std::unique_lock<std::mutex> lock(s.q);
    if (!s.async) {
        lock.unlock();
        std::lock_guard<std::mutex> io(s.io);
        write_out(s, line, n);
        return;
    }
    if (this_thread() == s.writer) {  // only from a crash handler on the writer thread
        lock.unlock();
        write_through(s, line, n);
        return;
    }
    if (s.cap - s.used < n) {
        const double t0 = now_seconds();
        s.waits++;
        if (s.writer_idle) s.wake.notify_one();
        while (s.async && s.cap - s.used < n) s.progress.wait(lock);
        s.wait_seconds += now_seconds() - t0;
        if (!s.async) {  // closed meanwhile
            lock.unlock();
            write_through(s, line, n);
            return;
        }
    }
    const size_t at = (s.read + s.used) % s.cap;
    const size_t first = std::min(n, s.cap - at);
    std::memcpy(s.ring.get() + at, line, first);
    std::memcpy(s.ring.get(), line + first, n - first);
    s.used += n;
    s.queued += n;
    s.lines++;
    s.bytes += n;
    if (level == LogLevel::Error || result) {
        flush_locked(s, lock);
        return;
    }
    if (s.writer_idle) s.wake.notify_one();
}

}  // namespace radical
