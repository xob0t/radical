// Unit tests of the log (core/log.h): with a file open, lines go through the writer thread and still
// arrive whole, each thread's in its order; a full queue makes the caller wait, no line is lost, and
// callers go in in turn (a short line doesn't pass a long one that came first); Error and RESULT
// lines and log_flush return only once the file holds them, through log_close too; a device that
// takes part of a write gets the rest, and one that fails is reported to the caller; the emergency
// route works re-entered on the writer thread during its write and with the queue's lock held by a
// thread that can't run on; *_NOWAIT lines never wait; a console nobody reads (Windows: a stderr pipe)
// holds up neither the file nor RESULT; RADICAL_LOG_SYNC=1 writes each line before the call returns.
// Writes under the build folder (ctest's working directory). The lines also go to stderr, which
// ctest keeps.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <ctime>
#endif

#include "core/log.h"
#include "test_runner.h"

namespace {

int g_failed = 0, g_passed = 0;

void expect(bool ok, const std::string& what) {
    if (ok) {
        g_passed++;
    } else {
        g_failed++;
        std::printf("FAILED: %s\n", what.c_str());
        std::fflush(stdout);
    }
}

std::vector<std::string> lines_of(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::vector<std::string> out;
    for (std::string l; std::getline(f, l);) out.push_back(l);
    return out;
}

bool contains(const std::vector<std::string>& lines, const std::string& text) {
    for (const std::string& l : lines)
        if (l.find(text) != std::string::npos) return true;
    return false;
}

int index_of(const std::vector<std::string>& lines, const std::string& text) {
    for (size_t i = 0; i < lines.size(); i++)
        if (lines[i].find(text) != std::string::npos) return int(i);
    return -1;
}

void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// Waits until `done` (polled every ms), at most `seconds`: for a state another thread reaches, which a loaded machine
// (parallel ctest, a 2-vCPU VM) can delay far past any fixed sleep. A step that never gets there fails, not hangs.
template <class F>
bool wait_until(F done, double seconds = 30.0) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    while (!done()) {
        if (std::chrono::steady_clock::now() >= end) return false;
        sleep_ms(1);
    }
    return true;
}

// Until `n` callers have waited for room since log_open: each is in its RLOG, holding its turn in the queue.
bool wait_room_waiters(unsigned long long n) {
    return wait_until([n] { return radical::log_room_waits_for_test() >= n; });
}

double thread_cpu_seconds() {
#ifdef _WIN32
    FILETIME ct{}, et{}, kt{}, ut{};
    if (!GetThreadTimes(GetCurrentThread(), &ct, &et, &kt, &ut)) return -1.0;
    const auto to_u64 = [](const FILETIME& ft) -> uint64_t {
        return (uint64_t(ft.dwHighDateTime) << 32) | uint64_t(ft.dwLowDateTime);
    };
    return double(to_u64(kt) + to_u64(ut)) * 1e-7;
#elif defined(CLOCK_THREAD_CPUTIME_ID)
    struct timespec ts {};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) return -1.0;
    return double(ts.tv_sec) + double(ts.tv_nsec) * 1e-9;
#else
    return -1.0;
#endif
}

// Ends the test if a step hangs (a deadlock is what some of these look for).
class Watchdog {
public:
    // A hang detector, not a timing check: each step gets 4x its stated seconds and at least a minute, which a
    // deadlock never reaches and a starved run (a loaded machine runs this test 5x slower) always does.
    Watchdog(int seconds, std::string what) : what_(std::move(what)) {
        seconds = std::max(seconds * 4, 60);
        thread_ = std::thread([this, seconds] {
            for (int i = 0; i < seconds * 100; i++) {
                if (done_.load()) return;
                sleep_ms(10);
            }
            std::printf("FAILED: hung: %s\n", what_.c_str());
            std::fflush(stdout);
            std::_Exit(1);
        });
    }
    ~Watchdog() {
        done_.store(true);
        thread_.join();
    }

private:
    std::string what_;
    std::atomic<bool> done_{false};
    std::thread thread_;
};

// The test device (log_set_device_hook_for_test).
std::atomic<long> g_device_max{0};      // > 0: the most a write takes
std::atomic<int> g_device_fail{0};      // writes left to fail
std::atomic<bool> g_device_reenter{false};
std::atomic<int> g_device_delay_ms{0};  // delay before one write (tests slow in-flight batch)
std::atomic<bool> g_device_in_delay{false};
long test_device(size_t n) {
    if (const int delay = g_device_delay_ms.exchange(0); delay > 0) {
        g_device_in_delay.store(true);
        sleep_ms(delay);
        g_device_in_delay.store(false);
    }
    if (g_device_reenter.exchange(false)) {
        // A handler that runs on the writer thread during its write: the write never finishes.
        radical::log_enter_emergency();
        RERROR("test", "re-entered on the writer thread");
        return 0;
    }
    if (g_device_fail.load() > 0) {
        g_device_fail.fetch_sub(1);
        return 0;
    }
    const long max = g_device_max.load();
    return max > 0 && long(n) > max ? max : long(n);
}

}  // namespace

RADICAL_TEST_MAIN() {
    const std::string path = "log_test.log";

    // Several threads at once: every line whole, each thread's lines in its order.
    {
        radical::log_open(path.c_str());
        constexpr int kThreads = 4, kLines = 2000;
        std::vector<std::thread> threads;
        for (int t = 0; t < kThreads; t++)
            threads.emplace_back([t] {
                for (int i = 0; i < kLines; i++)
                    RLOG("test", "thread %d line %d %s", t, i, std::string(size_t(i % 97), char('a' + t)).c_str());
            });
        for (std::thread& th : threads) th.join();
        radical::log_close();
        const std::vector<std::string> lines = lines_of(path);
        int next[kThreads] = {};
        bool whole = true, ordered = true;
        for (const std::string& l : lines) {
            int t = -1, i = -1;
            if (std::sscanf(l.c_str(), "I test     thread %d line %d", &t, &i) != 2) continue;
            if (t < 0 || t >= kThreads) continue;
            const std::string tail(size_t(i % 97), char('a' + t));
            const std::string want = "I test     thread " + std::to_string(t) + " line " + std::to_string(i) + " " + tail;
            if (l != want) whole = false;
            if (i != next[t]) ordered = false;
            next[t] = i + 1;
        }
        bool all = true;
        for (int t = 0; t < kThreads; t++) all = all && next[t] == kLines;
        expect(whole, "every line arrives whole");
        expect(ordered, "each thread's lines arrive in its order");
        expect(all, "every line arrives");
        expect(contains(lines, "written by the log's thread"), "log_close reports the writer's figures");
    }

    // Far more than the queue holds, from one thread: the caller waits for room and nothing is lost.
    {
        radical::log_open(path.c_str());
        const int n = int(radical::kLogQueueBytes / 1000) * 8;
        radical::log_hold_writer_for_test(true);
        std::atomic<int> logged{0};
        std::thread filler([&] {
            const std::string body(990, 'x');
            for (int i = 0; i < n; i++) {
                RLOG("fill", "%06d %s", i, body.c_str());
                logged++;
            }
        });
        // Until the filler waits for room (not a fixed 200 ms: under load it may not have logged a line by then).
        const bool waited = wait_room_waiters(1);
        const int while_held = logged.load();
        expect(waited && while_held > 0 && while_held <= int(radical::kLogQueueBytes / 1000) + 1,
               "a full queue makes the caller wait (" + std::to_string(while_held) + " lines queued while the writer was held)");
        radical::log_hold_writer_for_test(false);
        filler.join();
        radical::log_close();
        const std::vector<std::string> lines = lines_of(path);
        int seen = 0;
        bool ordered = true;
        for (const std::string& l : lines) {
            int i = -1;
            if (std::sscanf(l.c_str(), "I fill     %d", &i) != 1) continue;
            if (i != seen) ordered = false;
            seen++;
        }
        for (const std::string& l : lines)
            if (l.find("written by the log's thread") != std::string::npos) std::printf("full queue: %s\n", l.c_str());
        expect(seen == n && ordered, "a full queue loses and reorders nothing (" + std::to_string(seen) + " of " +
                                         std::to_string(n) + ")");
    }

    // Error and RESULT lines, and log_flush, are in the file when the call returns; log_close writes the rest.
    {
        radical::log_open(path.c_str());
        RLOG("test", "before the error");
        RERROR("test", "an error");
        std::vector<std::string> lines = lines_of(path);
        expect(contains(lines, "before the error") && contains(lines, "E test     an error"),
               "an Error line and the lines before it are written when RERROR returns");
        RLOG("host", "RESULT exit 0");
        lines = lines_of(path);
        expect(contains(lines, "I host     RESULT exit 0"), "a RESULT line is written when it returns");
        RLOG("test", "flushed");
        radical::log_flush();
        expect(contains(lines_of(path), "I test     flushed"), "log_flush writes what was logged before it");
        for (int i = 0; i < 100; i++) RLOG("test", "queued %d", i);
        radical::log_close();
        lines = lines_of(path);
        expect(contains(lines, "I test     queued 99"), "log_close writes what is queued");
        RLOG("test", "after close");  // stderr only: no file, no writer
        expect(!contains(lines_of(path), "after close"), "a line after log_close goes to no file");
    }

    // Callers go in in turn: with the queue full, a short line logged after a long one that is waiting for room
    // waits behind it, and the file has them in that order.
    {
        radical::log_open(path.c_str());
        radical::log_hold_writer_for_test(true);
        const std::string fill(990, 'x');
        const int fills = int(radical::kLogQueueBytes / 1009);  // "I fill     000000 " + 990 + '\n'
        for (int i = 0; i < fills; i++) RLOG("fill", "%06d %s", i, fill.c_str());
        std::atomic<bool> long_done{false}, short_done{false};
        std::thread long_line([&] {
            RLOG("order", "long %s", std::string(3900, 'L').c_str());
            long_done.store(true);
        });
        // The long line holds its turn before the short one is logged (a fixed sleep let a delayed long thread come
        // second under load, and the order check then failed).
        const bool long_waits = wait_room_waiters(1);
        std::thread short_line([&] {
            RLOG("order", "short");
            short_done.store(true);
        });
        const bool short_waits = wait_room_waiters(2);
        sleep_ms(50);  // were the short line let through, it would be done by now
        expect(long_waits && short_waits && !long_done.load() && !short_done.load(),
               "with no room for the first, the second waits too");
        radical::log_hold_writer_for_test(false);
        long_line.join();
        short_line.join();
        radical::log_close();
        const std::vector<std::string> lines = lines_of(path);
        const int l = index_of(lines, "I order    long "), sh = index_of(lines, "I order    short");
        expect(l >= 0 && sh > l, "the long line, first in, is written first (" + std::to_string(l) + ", " +
                                     std::to_string(sh) + ")");
    }

    // An Error line logged before log_close is acknowledged only once written, though the close begins before
    // the writer gets to it.
    {
        radical::log_open(path.c_str());
        radical::log_hold_writer_for_test(true);
        std::atomic<bool> returned{false}, in_file_at_return{false};
        std::thread producer([&] {
            RERROR("close", "acknowledged");
            in_file_at_return.store(contains(lines_of(path), "E close    acknowledged"));
            returned.store(true);
        });
        sleep_ms(100);
        std::thread closer([] { radical::log_close(); });
        sleep_ms(100);
        expect(!returned.load(), "an Error line isn't acknowledged before it is written, close or not");
        radical::log_hold_writer_for_test(false);
        producer.join();
        closer.join();
        expect(in_file_at_return.load(), "an Error line is in the file when its call returns, through log_close");
    }

    // Threads logging while the log closes, many times: each thread's lines in the file are its first ones, whole,
    // in order, with no gap, and every line acknowledged before the close began is among them.
    {
        bool ordered = true, acknowledged_in_file = true;
        for (int round = 0; round < 20; round++) {
            radical::log_open(path.c_str());
            constexpr int kThreads = 4;
            std::atomic<bool> closing{false};
            std::atomic<bool> stop{false};
            int acked[kThreads];
            std::vector<std::thread> threads;
            for (int t = 0; t < kThreads; t++) {
                acked[t] = -1;
                threads.emplace_back([&, t] {
                    for (int i = 0; !stop.load(); i++) {
                        const bool before = !closing.load();
                        if (i % 2) RERROR("churn", "t%d i%d", t, i);
                        else RLOG("churn", "t%d i%d", t, i);
                        if (before && !closing.load()) acked[t] = i;
                    }
                });
            }
            sleep_ms(5 + round % 5);
            closing.store(true);
            radical::log_close();
            stop.store(true);
            for (std::thread& th : threads) th.join();
            int next[kThreads] = {};
            for (const std::string& l : lines_of(path)) {
                int t = -1, i = -1;
                if (l.size() < 2 || std::sscanf(l.c_str() + 2, "churn    t%d i%d", &t, &i) != 2 || t < 0 || t >= kThreads)
                    continue;
                if (i != next[t]) ordered = false;
                next[t] = i + 1;
            }
            for (int t = 0; t < kThreads; t++)
                if (next[t] <= acked[t]) acknowledged_in_file = false;
        }
        expect(ordered, "lines logged during log_close: each thread's in order, none missing between them");
        expect(acknowledged_in_file, "every line acknowledged before log_close began is in the file");
    }

    // A device that takes 7 bytes a write: the rest of each write is written, every line arrives whole, in order.
    {
        radical::log_set_device_hook_for_test(test_device);
        g_device_max.store(7);
        radical::log_open(path.c_str());
        for (int i = 0; i < 200; i++) RLOG("part", "%d %s", i, std::string(size_t(i % 50), 'p').c_str());
        const bool result = RLOG("host", "RESULT exit 0");
        const bool closed = radical::log_close();
        g_device_max.store(0);
        radical::log_set_device_hook_for_test(nullptr);
        const std::vector<std::string> lines = lines_of(path);
        int seen = 0;
        bool whole = true;
        for (const std::string& l : lines) {
            int i = -1;
            if (std::sscanf(l.c_str(), "I part     %d", &i) != 1) continue;
            if (i != seen || l != "I part     " + std::to_string(i) + " " + std::string(size_t(i % 50), 'p')) whole = false;
            seen++;
        }
        expect(seen == 200 && whole, "partial writes: every line whole and in order (" + std::to_string(seen) + ")");
        expect(result && closed && contains(lines, "I host     RESULT exit 0"), "partial writes: RESULT written, reported");
    }

    // A device that fails for a while: the writer gives the batch up, and the RESULT line in it is written again
    // directly; the caller hears it was written, log_close that the file lost bytes.
    {
        radical::log_set_device_hook_for_test(test_device);
        radical::log_open(path.c_str());
        RLOG("test", "before the failure");
        radical::log_flush();
        g_device_fail.store(4);  // the writer's write and its three retries
        const bool result = RLOG("host", "RESULT exit 0");
        expect(result && contains(lines_of(path), "I host     RESULT exit 0"),
               "a failed write: the RESULT line is written directly and its caller told so");
        const bool closed = radical::log_close();
        expect(!closed, "a failed write: log_close says the file lost lines");
        expect(contains(lines_of(path), "the file didn't take"), "a failed write: the summary says so");
        radical::log_set_device_hook_for_test(nullptr);
    }

    // A device that fails for good: the RESULT line isn't written, and its caller and log_close say so.
    {
        radical::log_set_device_hook_for_test(test_device);
        radical::log_open(path.c_str());
        RLOG("test", "before the failure");
        radical::log_flush();
        g_device_fail.store(1 << 30);
        bool result = true;
        {
            Watchdog dog(10, "a device that fails for good");
            result = RLOG("host", "RESULT exit 0");
        }
        g_device_fail.store(0);
        const bool closed = radical::log_close();
        radical::log_set_device_hook_for_test(nullptr);
        const std::vector<std::string> lines = lines_of(path);
        expect(!result && !closed && !contains(lines, "RESULT exit 0") && contains(lines, "before the failure"),
               "a device that fails: RESULT not written, and its caller and log_close told so");
    }

    // The emergency route re-entered on the writer thread during its write: no deadlock; the batch it was writing,
    // the queue and the handler's line all reach the file, in that order.
    {
        radical::log_set_device_hook_for_test(test_device);
        radical::log_open(path.c_str());
        for (int i = 0; i < 50; i++) RLOG("test", "before %d", i);
        radical::log_flush();
        Watchdog dog(10, "the emergency route re-entered on the writer thread");
        g_device_reenter.store(true);
        RLOG("test", "being written");
        std::vector<std::string> lines;
        for (int i = 0; i < 300 && !contains(lines, "re-entered on the writer thread"); i++) {
            sleep_ms(10);
            lines = lines_of(path);
        }
        RERROR("test", "after the emergency, from another thread");
        lines = lines_of(path);
        const int b = index_of(lines, "before 49"), w = index_of(lines, "being written"),
                  r = index_of(lines, "re-entered on the writer thread"), a = index_of(lines, "after the emergency");
        expect(b >= 0 && w > b && r > w && a > r, "re-entry on the writer: every line written, in order (" +
                                                       std::to_string(b) + ", " + std::to_string(w) + ", " +
                                                       std::to_string(r) + ", " + std::to_string(a) + ")");
        radical::log_close();
        radical::log_set_device_hook_for_test(nullptr);
    }

    // The emergency route with the queue's lock held by a thread that can't run on (as one the GC stopped): it
    // doesn't wait for it, says the queued lines are lost, and writes its own.
    {
        radical::log_open(path.c_str());
        radical::log_hold_writer_for_test(true);
        RLOG("test", "queued behind the stopped thread");
        std::atomic<bool> holding{false}, release{false};
        std::thread stopped([&] {
            radical::log_hold_queue_lock_for_test(true);
            holding.store(true);
            while (!release.load()) sleep_ms(1);
            radical::log_hold_queue_lock_for_test(false);
        });
        while (!holding.load()) sleep_ms(1);
        {
            Watchdog dog(10, "the emergency route with the queue's lock held");
            radical::log_enter_emergency();
            RERROR("gc", "GC abort: while the queue's lock is held");
        }
        const std::vector<std::string> lines = lines_of(path);
        expect(contains(lines, "E gc       GC abort: while the queue's lock is held"),
               "the queue's lock held elsewhere: the emergency line is written");
        expect(contains(lines, "held by a thread that can't run on"), "the queue's lock held elsewhere: a line says so");
        release.store(true);
        stopped.join();
        radical::log_close();
    }

    // The emergency route entered by the thread that holds the queue's lock itself (a fault in the middle of
    // logging): no deadlock.
    {
        radical::log_open(path.c_str());
        radical::log_hold_queue_lock_for_test(true);
        {
            Watchdog dog(10, "the emergency route on the thread that holds the queue's lock");
            radical::log_enter_emergency();
            RERROR("native", "abort() while holding the queue's lock");
        }
        expect(contains(lines_of(path), "E native   abort() while holding the queue's lock"),
               "the queue's lock held by this thread: the emergency line is written");
        radical::log_hold_queue_lock_for_test(false);
        radical::log_close();
    }

    // *_NOWAIT lines never wait: with the queue full they are dropped and counted.
    {
        radical::log_open(path.c_str());
        radical::log_hold_writer_for_test(true);
        int queued = 0;
        bool dropped = false;
        {
            Watchdog dog(10, "RERROR_NOWAIT with the queue full");
            for (int i = 0; i < 10000 && !dropped; i++) {
                if (RERROR_NOWAIT("audio", "device lost %d %s", i, std::string(200, 'a').c_str())) queued++;
                else dropped = true;
            }
        }
        radical::log_hold_writer_for_test(false);
        radical::log_close();
        expect(dropped && queued > 0, "a NOWAIT line finds the queue full and is dropped, not waited for (" +
                                          std::to_string(queued) + " queued)");
        expect(contains(lines_of(path), "lines dropped (no room, no wait)"), "log_close counts the dropped lines");
    }

#ifdef _WIN32
    // A console nobody reads: stderr is a pipe with a 4 KiB buffer and no reader. The file and RESULT go on.
    {
        HANDLE read_end = nullptr, write_end = nullptr;
        CreatePipe(&read_end, &write_end, nullptr, 4096);
        std::fflush(stderr);
        const int saved_fd = _dup(2);
        const HANDLE saved_handle = GetStdHandle(STD_ERROR_HANDLE);
        const int pipe_fd = _open_osfhandle(intptr_t(write_end), _O_BINARY);
        _dup2(pipe_fd, 2);
        SetStdHandle(STD_ERROR_HANDLE, write_end);
        radical::log_open(path.c_str());
        bool result = false;
        {
            Watchdog dog(20, "RESULT with a console nobody reads");
            for (int i = 0; i < 3000; i++) RLOG("pipe", "%d %s", i, std::string(100, 'c').c_str());
            result = RLOG("host", "RESULT exit 0");
        }
        const std::vector<std::string> lines = lines_of(path);
        int seen = 0;
        for (const std::string& l : lines) seen += l.rfind("I pipe     ", 0) == 0;
        expect(result && contains(lines, "I host     RESULT exit 0") && seen == 3000,
               "a stuck console: every line and RESULT reach the file (" + std::to_string(seen) + ")");
        std::thread reader([read_end] {
            char buf[4096];
            DWORD n = 0;
            while (ReadFile(read_end, buf, sizeof buf, &n, nullptr) && n) {
            }
        });
        // Returns once the console is idle: the bound only has to outlast a starved run.
        expect(radical::log_console_idle_for_test(60), "a console read again catches up");
        radical::log_close();
        radical::log_console_idle_for_test(10);
        std::fflush(stderr);
        _dup2(saved_fd, 2);
        SetStdHandle(STD_ERROR_HANDLE, saved_handle);
        _close(saved_fd);
        _close(pipe_fd);
        reader.join();
        CloseHandle(read_end);
    }
#endif

    // RADICAL_LOG_SYNC=1: every line is in the file when the call returns.
    {
#ifdef _WIN32
        _putenv_s("RADICAL_LOG_SYNC", "1");
#else
        setenv("RADICAL_LOG_SYNC", "1", 1);
#endif
        radical::log_open(path.c_str());
        RLOG("test", "synchronous");
        expect(contains(lines_of(path), "I test     synchronous"), "RADICAL_LOG_SYNC=1 writes each line at once");
        radical::log_close();
        expect(!contains(lines_of(path), "written by the log's thread"), "no writer under RADICAL_LOG_SYNC=1");
#ifdef _WIN32
        _putenv_s("RADICAL_LOG_SYNC", "");
#else
        unsetenv("RADICAL_LOG_SYNC");
#endif
    }

    // *_NOWAIT lines never wait: with the queue's lock held on another thread, they drop without blocking.
    {
        radical::log_open(path.c_str());
        std::atomic<bool> holding{false}, release{false};
        std::thread holder([&] {
            radical::log_hold_queue_lock_for_test(true);
            holding.store(true);
            while (!release.load()) sleep_ms(1);
            radical::log_hold_queue_lock_for_test(false);
        });
        while (!holding.load()) sleep_ms(1);
        bool ok_info = true, ok_err = true;
        {
            Watchdog dog(5, "NOWAIT with queue lock held");
            ok_info = RLOG_NOWAIT("audio", "dropped while queue lock held");
            ok_err = RERROR_NOWAIT("audio", "error dropped while queue lock held");
        }
        release.store(true);
        holder.join();
        radical::log_close();
        expect(!ok_info && !ok_err, "NOWAIT lines drop without blocking when the queue lock is held");
        expect(contains(lines_of(path), "2 lines dropped (no room, no wait)"),
               "NOWAIT lines dropped on contended queue lock are counted");
    }

    // log_had_failure() reports an earlier write failure before the final RESULT line and log_close().
    {
        radical::log_set_device_hook_for_test(test_device);
        radical::log_open(path.c_str());
        expect(!radical::log_had_failure(), "log_had_failure is false initially");
        g_device_fail.store(4);  // fail the writer's write and its three retries
        RLOG("test", "this write fails");
        radical::log_flush();
        expect(radical::log_had_failure(), "log_had_failure is true after a failed write, before log_close");
        RLOG("host", "RESULT exit %d", radical::log_had_failure() ? 1 : 0);
        const bool closed = radical::log_close();
        radical::log_set_device_hook_for_test(nullptr);
        expect(!closed && contains(lines_of(path), "I host     RESULT exit 1"),
               "checking log_had_failure before RESULT lets the log itself say exit 1");
    }

    // Concurrent log_close() calls: only one thread joins the writer, no crash or double-join.
    {
        bool ok = true;
        for (int round = 0; round < 10; round++) {
            radical::log_open(path.c_str());
            for (int i = 0; i < 50; i++) RLOG("close", "round %d line %d", round, i);
            std::atomic<int> ready{0};
            std::vector<std::thread> closers;
            for (int t = 0; t < 4; t++) {
                closers.emplace_back([&] {
                    ready.fetch_add(1);
                    while (ready.load() < 4) {}
                    if (!radical::log_close()) ok = false;
                });
            }
            for (std::thread& th : closers) th.join();
            if (!contains(lines_of(path), "round " + std::to_string(round) + " line 49")) ok = false;
        }
        expect(ok, "concurrent log_close calls are safe and lose no lines");
    }

    // Writer thread start failure in log_open: falls back to synchronous writes without hanging callers.
    {
        radical::log_fail_writer_start_for_test(true);
        radical::log_open(path.c_str());
        bool err_ok = false, res_ok = false;
        {
            Watchdog dog(5, "logging after writer thread start failure");
            err_ok = RERROR("test", "sync fallback error");
            res_ok = RLOG("host", "RESULT exit 0");
        }
        radical::log_fail_writer_start_for_test(false);
        const bool closed = radical::log_close();
        const std::vector<std::string> lines = lines_of(path);
        expect(err_ok && res_ok && closed && contains(lines, "E test     sync fallback error") &&
                   contains(lines, "I host     RESULT exit 0"),
               "failed writer start falls back to synchronous logging without hanging");
    }

    // Console thread stops and is joined on log_close().
    {
        radical::log_open(path.c_str());
        const bool running_open = radical::log_console_running_for_test();
        RLOG("test", "console lifecycle");
        radical::log_close();
        const bool running_closed = radical::log_console_running_for_test();
        expect(running_open && !running_closed, "console thread runs while open and stops on log_close");
    }

    // Emergency drain waits longer than 250 ms for a slow in-flight batch (console batches take 651-821 ms)
    // so the in-flight batch lands in order before emergency lines.
    {
        radical::log_set_device_hook_for_test(test_device);
        radical::log_open(path.c_str());
        g_device_delay_ms.store(400);
        RLOG("slow", "in-flight batch line");
        while (!g_device_in_delay.load()) sleep_ms(1);
        {
            Watchdog dog(10, "emergency_drain waiting for 400 ms in-flight batch");
            radical::log_enter_emergency();
            RERROR("slow", "emergency after slow batch");
        }
        const std::vector<std::string> lines = lines_of(path);
        const int a = index_of(lines, "in-flight batch line"), b = index_of(lines, "emergency after slow batch");
        expect(a >= 0 && b > a, "emergency_drain waits for a 400 ms in-flight batch (" + std::to_string(a) + ", " +
                                    std::to_string(b) + ")");
        radical::log_close();
        radical::log_set_device_hook_for_test(nullptr);
    }

    // Emergency drain while another thread is held inside a condition variable notify (simulating Vita's
    // pthread_cond_broadcast internal mutex held by a GC-suspended thread): emergency_drain must not touch CVs.
    {
        static std::atomic<void*> g_held_cv{nullptr};
        static std::atomic<bool> g_in_notify{false};
        static std::atomic<bool> g_release_notify{false};
        static std::atomic<bool> g_deadlocked{false};
        g_held_cv.store(nullptr);
        g_in_notify.store(false);
        g_release_notify.store(false);
        g_deadlocked.store(false);

        auto cv_hook = [](void* cv) {
            void* expected = nullptr;
            if (g_held_cv.compare_exchange_strong(expected, cv)) {
                g_in_notify.store(true);
                while (!g_release_notify.load()) sleep_ms(1);
            } else if (expected == cv) {
                // Another thread trying to notify the same CV while the first thread holds its internal mutex!
                g_deadlocked.store(true);
                while (!g_release_notify.load()) sleep_ms(1);
            }
        };

        radical::log_open(path.c_str());
        radical::log_set_cv_notify_hook_for_test(cv_hook);
        std::thread paused_notifier([] { RLOG("cv", "triggers notify_all on progress"); });
        while (!g_in_notify.load()) sleep_ms(1);

        std::atomic<bool> emerg_done{false};
        std::thread emerg([&] {
            radical::log_enter_emergency();
            RERROR("gc", "emergency while thread stopped inside cv notify");
            emerg_done.store(true);
        });
        wait_until([&] { return emerg_done.load(); });  // blocked for good if it touches the held CV
        const bool completed_without_block = emerg_done.load() && !g_deadlocked.load();
        g_release_notify.store(true);
        emerg.join();
        paused_notifier.join();
        radical::log_set_cv_notify_hook_for_test(nullptr);
        radical::log_close();
        expect(completed_without_block && contains(lines_of(path), "emergency while thread stopped inside cv notify"),
               "emergency_drain does not call CV notify while another thread is held inside a CV notify");
    }

    // RADICAL_LOG_SYNC=1: logf_nowait() writes its line to the file at once (the emergency route's write, not
    // direct_out), so an out-of-memory backtrace logged with RERROR_NOWAIT isn't lost; nothing is dropped.
    {
#ifdef _WIN32
        _putenv_s("RADICAL_LOG_SYNC", "1");
#else
        setenv("RADICAL_LOG_SYNC", "1", 1);
#endif
        radical::log_open(path.c_str());
        const unsigned long long dropped_before = radical::log_dropped_for_test();
        const bool ok_info = RLOG_NOWAIT("audio", "written in sync mode");
        const bool ok_err = RERROR_NOWAIT("native", "operator new failed in sync mode");
        const bool in_file_at_once = contains(lines_of(path), "E native   operator new failed in sync mode");
        const unsigned long long dropped = radical::log_dropped_for_test() - dropped_before;
        radical::log_close();
        const std::vector<std::string> lines = lines_of(path);
        expect(ok_info && ok_err && dropped == 0 && in_file_at_once && contains(lines, "I audio    written in sync mode"),
               "RADICAL_LOG_SYNC=1: logf_nowait writes its line to the file at once instead of dropping it");
#ifdef _WIN32
        _putenv_s("RADICAL_LOG_SYNC", "");
#else
        unsetenv("RADICAL_LOG_SYNC");
#endif
    }

#ifdef _WIN32
    // Emergency mode on PC with a full 4 KiB stderr pipe and no reader: never blocks on stderr,
    // and every emergency line reaches the log file.
    {
        HANDLE read_end = nullptr, write_end = nullptr;
        CreatePipe(&read_end, &write_end, nullptr, 4096);
        std::fflush(stderr);
        const int saved_fd = _dup(2);
        const HANDLE saved_handle = GetStdHandle(STD_ERROR_HANDLE);
        const int pipe_fd = _open_osfhandle(intptr_t(write_end), _O_BINARY);
        _dup2(pipe_fd, 2);
        SetStdHandle(STD_ERROR_HANDLE, write_end);
        // Pre-fill the 4 KiB pipe so any blocking WriteFile to stderr would immediately hang.
        {
            char fill[4096];
            std::memset(fill, 'X', sizeof fill);
            DWORD w = 0;
            WriteFile(write_end, fill, sizeof fill, &w, nullptr);
        }
        radical::log_open(path.c_str());
        {
            Watchdog dog(10, "emergency mode with a full stderr pipe");
            radical::log_enter_emergency();
            for (int i = 0; i < 64; i++)
                RERROR("emerg", "pipe-full line %02d %s", i, std::string(200, 'e').c_str());
        }
        const std::vector<std::string> lines = lines_of(path);
        expect(contains(lines, "pipe-full line 63"), "emergency mode with full stderr pipe writes all lines without blocking");
        radical::log_close();
        std::fflush(stderr);
        _dup2(saved_fd, 2);
        SetStdHandle(STD_ERROR_HANDLE, saved_handle);
        _close(saved_fd);
        _close(pipe_fd);
        CloseHandle(read_end);
    }
#endif

    // Finding 1: close_locked() must leave s.file open if emergency mode starts during s.thread.join().
    {
        radical::log_set_device_hook_for_test(test_device);
        radical::log_open(path.c_str());
        g_device_delay_ms.store(250);
        RLOG("close", "slow batch while log_close joins");
        while (!g_device_in_delay.load()) sleep_ms(1);
        std::thread closer([] { radical::log_close(); });
        sleep_ms(50);  // closer is now blocked inside s.thread.join()
        {
            Watchdog dog(10, "emergency started during log_close join");
            radical::log_enter_emergency();
            closer.join();
            RERROR("emerg", "emergency line after log_close during emergency");
        }
        const std::vector<std::string> lines = lines_of(path);
        expect(contains(lines, "E emerg    emergency line after log_close during emergency"),
               "close_locked leaves file open when emergency starts during thread.join()");
        radical::log_set_device_hook_for_test(nullptr);
    }

    // Finding 2a: writer_main() must not call notify_cv after s.emergency is set.
    {
        static std::atomic<bool> g_emerg_active{false};
        static std::atomic<int> g_notifies_after_emerg{0};
        g_emerg_active.store(false);
        g_notifies_after_emerg.store(0);
        auto check_cv_hook = [](void*) {
            if (g_emerg_active.load(std::memory_order_acquire)) g_notifies_after_emerg.fetch_add(1);
        };
        radical::log_set_device_hook_for_test(test_device);
        radical::log_open(path.c_str());
        radical::log_set_cv_notify_hook_for_test(check_cv_hook);
        g_device_delay_ms.store(150);
        RLOG("writer", "batch finishing after emergency starts");
        while (!g_device_in_delay.load()) sleep_ms(1);
        g_emerg_active.store(true, std::memory_order_release);
        {
            Watchdog dog(10, "writer exits without notify_cv after emergency");
            radical::log_enter_emergency();
            radical::log_close();
        }
        radical::log_set_cv_notify_hook_for_test(nullptr);
        radical::log_set_device_hook_for_test(nullptr);
        expect(g_notifies_after_emerg.load() == 0,
               "writer_main does not call notify_cv after s.emergency is set (" +
                   std::to_string(g_notifies_after_emerg.load()) + " calls)");
    }

    // Finding 2b: emergency_drain() with inflight == 3 (writer stuck inside write_some) logs a diagnostic note.
    {
        static std::atomic<bool> g_in_write3{false};
        static std::atomic<bool> g_release_write3{false};
        g_in_write3.store(false);
        g_release_write3.store(false);
        auto block_write3 = [](size_t n) -> long {
            if (!g_in_write3.exchange(true)) {
                while (!g_release_write3.load(std::memory_order_acquire)) sleep_ms(1);
                return long(std::min<size_t>(n, 8));
            }
            return long(n);
        };
        radical::log_set_device_hook_for_test(block_write3);
        radical::log_open(path.c_str());
        RLOG("stuck3", "writer stuck inside write_some with inflight == 3");
        while (!g_in_write3.load()) sleep_ms(1);
        {
            Watchdog dog(10, "emergency_drain with inflight == 3");
            radical::log_enter_emergency();
            RERROR("emerg3", "emergency line after inflight == 3");
        }
        g_release_write3.store(true, std::memory_order_release);
        radical::log_close();
        radical::log_set_device_hook_for_test(nullptr);
        const std::vector<std::string> lines = lines_of(path);
        expect(contains(lines, "in-flight bytes may be lost") &&
                   contains(lines, "E emerg3   emergency line after inflight == 3"),
               "emergency_drain with inflight == 3 notes lost in-flight bytes and writes emergency line");
    }

    // Finding 2c: emergency_drain() with inflight == 1 (writer paused between partial writes) writes [batch_done, batch_n).
    {
        static std::atomic<bool> g_paused_inflight1{false};
        static std::atomic<bool> g_release_inflight1{false};
        static std::atomic<bool> g_took_half{false};
        g_paused_inflight1.store(false);
        g_release_inflight1.store(false);
        g_took_half.store(false);
        auto partial_once = [](size_t n) -> long {
            if (!g_took_half.exchange(true)) return long(std::min<size_t>(n, 16));
            return long(n);
        };
        auto pause_inflight1 = []() {
            g_paused_inflight1.store(true, std::memory_order_release);
            while (!g_release_inflight1.load(std::memory_order_acquire)) sleep_ms(1);
        };
        radical::log_set_device_hook_for_test(partial_once);
        radical::log_set_inflight_hook_for_test(pause_inflight1);
        radical::log_open(path.c_str());
        RLOG("part1", "inflight-1-partial-batch-must-finish-cleanly-end");
        while (!g_paused_inflight1.load(std::memory_order_acquire)) sleep_ms(1);
        {
            Watchdog dog(10, "emergency_drain with inflight == 1");
            radical::log_enter_emergency();
            RERROR("emerg1", "emergency line after inflight == 1");
        }
        g_release_inflight1.store(true, std::memory_order_release);
        radical::log_close();
        radical::log_set_inflight_hook_for_test(nullptr);
        radical::log_set_device_hook_for_test(nullptr);
        const std::vector<std::string> lines = lines_of(path);
        expect(contains(lines, "I part1    inflight-1-partial-batch-must-finish-cleanly-end") &&
                   contains(lines, "E emerg1   emergency line after inflight == 1"),
               "emergency_drain with inflight == 1 drains remaining [batch_done, batch_n) bytes cleanly");
    }

    // High-priority producer flooding far more than the ring while the log device is slow:
    // completes within bounded wall time (no deadlock or writer starvation), loses or reorders
    // nothing, and sleeps rather than spin-waiting (producer CPU time stays well below wall time).
    {
        static std::atomic<int> g_slow_write_ms{0};
        g_slow_write_ms.store(15);  // ~15 ms per 64 KiB batch (comparable to Vita memory card writes)
        auto slow_device = [](size_t n) -> long {
            const int delay = g_slow_write_ms.load(std::memory_order_relaxed);
            if (delay > 0) sleep_ms(delay);
            return long(n);
        };
        radical::log_set_device_hook_for_test(slow_device);
        radical::log_open(path.c_str());

        // ~12x kLogQueueBytes (~3 MiB = ~48 batches of 64 KiB -> ~700 ms of device I/O wall time),
        // enough to fill the 256 KiB ring repeatedly and force the producer into QLock::wait.
        const int n = int(radical::kLogQueueBytes / 1000) * 12;
        double wall_s = 0.0;
        double cpu_s = -1.0;
        {
            Watchdog dog(15, "high-priority producer flooding full ring");
            std::thread producer([&] {
#ifdef _WIN32
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
#endif
                const std::string body(980, 'f');
                const auto t0 = std::chrono::steady_clock::now();
                const double c0 = thread_cpu_seconds();
                for (int i = 0; i < n; i++) RLOG("flood", "%06d %s", i, body.c_str());
                const double c1 = thread_cpu_seconds();
                wall_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                if (c0 >= 0.0 && c1 >= 0.0) cpu_s = c1 - c0;
            });
            producer.join();
        }
        g_slow_write_ms.store(0);
        const bool closed = radical::log_close();
        radical::log_set_device_hook_for_test(nullptr);

        const std::vector<std::string> lines = lines_of(path);
        int seen = 0;
        bool ordered = true;
        for (const std::string& l : lines) {
            int i = -1;
            if (std::sscanf(l.c_str(), "I flood    %d", &i) != 1) continue;
            if (i != seen) ordered = false;
            seen++;
        }
        const bool waited = !contains(lines, "callers waited for room 0 times");
        const bool no_spin = cpu_s < 0.0 || wall_s < 0.2 || cpu_s < wall_s * 0.5;
        std::printf("high-prio flood: %d lines in %.3f s wall, %.3f s producer CPU\n", seen, wall_s, cpu_s);
        expect(closed && seen == n && ordered,
               "high-priority ring flood completes without deadlock, loss, or reordering (" +
                   std::to_string(seen) + " of " + std::to_string(n) + ")");
        expect(waited, "high-priority ring flood filled the ring and waited for room");
        expect(no_spin, "high-priority ring flood slept instead of spinning (" + std::to_string(cpu_s) +
                            " s CPU vs " + std::to_string(wall_s) + " s wall)");
    }

    // Write coalescing: Info/Warn lines batch up to the coalescing interval, while log_flush(),
    // RERROR / RESULT, high-watermark (>= kLogBatchBytes), and log_close() flush immediately.
    {
        static std::atomic<int> g_coal_writes{0};
        auto count_writes = [](size_t n) -> long {
            g_coal_writes.fetch_add(1, std::memory_order_relaxed);
            return long(n);
        };
        radical::log_set_device_hook_for_test(count_writes);

        // 1. Coalesced Info/Warn lines stay buffered until the timer elapses, then land in one write.
        g_coal_writes.store(0);
        radical::log_set_write_coalesce_ms(200);
        radical::log_open(path.c_str());
        expect(radical::log_write_coalesce_ms() == 200, "coalesce: active interval reports 200 ms");
        RLOG("coal", "batch-1");
        RWARN("coal", "batch-2");
        RLOG("coal", "batch-3");
        sleep_ms(40);
        expect(g_coal_writes.load() == 0 && !contains(lines_of(path), "batch-1"),
               "coalesce: Info/Warn lines stay buffered before interval elapses");
        const bool landed = wait_until([&] { return g_coal_writes.load() >= 1 && contains(lines_of(path), "batch-3"); }, 5.0);
        expect(landed && g_coal_writes.load() == 1,
               "coalesce: buffered lines flush in a single write after interval (" +
                   std::to_string(g_coal_writes.load()) + " writes)");
        radical::log_close();

        // 2. log_flush() flushes immediately well before a long coalescing interval expires.
        g_coal_writes.store(0);
        radical::log_set_write_coalesce_ms(10000);
        radical::log_open(path.c_str());
        RLOG("coal", "flush-before-timer");
        sleep_ms(30);
        expect(g_coal_writes.load() == 0, "coalesce+flush: stays buffered before log_flush");
        const auto tf0 = std::chrono::steady_clock::now();
        {
            Watchdog dog(5, "log_flush under 10 s coalesce");
            radical::log_flush();
        }
        const double flush_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tf0).count();
        expect(g_coal_writes.load() == 1 && contains(lines_of(path), "flush-before-timer") && flush_ms < 2000.0,
               "coalesce+flush: log_flush writes immediately (" + std::to_string(int(flush_ms)) + " ms)");

        // 3. RERROR flushes immediately (along with prior buffered Info lines) before the timer expires.
        RLOG("coal", "before-error");
        sleep_ms(30);
        expect(g_coal_writes.load() == 1, "coalesce+error: prior Info line still buffered before RERROR");
        const auto te0 = std::chrono::steady_clock::now();
        {
            Watchdog dog(5, "RERROR under 10 s coalesce");
            RERROR("coal", "immediate-error");
        }
        const double err_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - te0).count();
        const std::vector<std::string> err_lines = lines_of(path);
        expect(g_coal_writes.load() == 2 && contains(err_lines, "before-error") &&
                   contains(err_lines, "E coal     immediate-error") && err_ms < 2000.0,
               "coalesce+error: RERROR flushes immediately (" + std::to_string(int(err_ms)) + " ms)");

        // 3b. RESULT lines flush immediately under coalescing, along with prior buffered Info lines.
        RLOG("coal", "before-result");
        sleep_ms(30);
        expect(g_coal_writes.load() == 2, "coalesce+result: prior Info line stays buffered before RESULT");
        const auto tr0 = std::chrono::steady_clock::now();
        {
            Watchdog dog(5, "RESULT under 10 s coalesce");
            RLOG("host", "RESULT exit 0");
        }
        const double res_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tr0).count();
        const std::vector<std::string> res_lines = lines_of(path);
        expect(g_coal_writes.load() == 3 && contains(res_lines, "before-result") &&
                   contains(res_lines, "I host     RESULT exit 0") && res_ms < 2000.0,
               "coalesce+result: RESULT flushes immediately (" + std::to_string(int(res_ms)) + " ms)");

        // 4. High watermark (>= kLogBatchBytes) flushes immediately without waiting for the 10 s timer.
        const int writes_before_hwm = g_coal_writes.load();
        const std::string payload(1000, 'w');
        const int hwm_lines = int(radical::kLogBatchBytes / 1000) + 4;
        for (int i = 0; i < hwm_lines; i++) RLOG("hwm", "%04d %s", i, payload.c_str());
        const bool hwm_flushed = wait_until([&] { return g_coal_writes.load() > writes_before_hwm; }, 2.0);
        expect(hwm_flushed, "coalesce+hwm: buffering >= kLogBatchBytes triggers immediate flush");

        // 5. log_close() flushes remaining buffered lines immediately without waiting for the 10 s timer.
        RLOG("coal", "tail-before-close");
        const auto tc0 = std::chrono::steady_clock::now();
        {
            Watchdog dog(5, "log_close under 10 s coalesce");
            radical::log_close();
        }
        const double close_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tc0).count();
        expect(contains(lines_of(path), "tail-before-close") && close_ms < 2000.0,
               "coalesce+close: log_close flushes immediately (" + std::to_string(int(close_ms)) + " ms)");

        // 5b. Live log_set_write_coalesce_ms(0) wakes a sleeping coalescing writer immediately.
        g_coal_writes.store(0);
        radical::log_set_write_coalesce_ms(10000);
        radical::log_open(path.c_str());
        RLOG("coal", "woken-by-zero");
        sleep_ms(30);
        expect(g_coal_writes.load() == 0, "coalesce+live0: stays buffered before setting coalesce to 0");
        const auto tz0 = std::chrono::steady_clock::now();
        radical::log_set_write_coalesce_ms(0);
        const bool woke_now = wait_until([&] { return g_coal_writes.load() >= 1 && contains(lines_of(path), "woken-by-zero"); }, 2.0);
        const double wake_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tz0).count();
        expect(woke_now && wake_ms < 2000.0,
               "coalesce+live0: live log_set_write_coalesce_ms(0) wakes writer immediately (" +
                   std::to_string(int(wake_ms)) + " ms)");
        radical::log_close();

        // 5c. log_enter_emergency() drains buffered coalesced lines in FIFO order before the emergency line.
        g_coal_writes.store(0);
        radical::log_set_write_coalesce_ms(10000);
        radical::log_open(path.c_str());
        RLOG("coal", "emerg-buffered-1");
        RLOG("coal", "emerg-buffered-2");
        sleep_ms(30);
        expect(g_coal_writes.load() == 0, "coalesce+emerg: buffered before emergency");
        {
            Watchdog dog(5, "emergency drain under 10 s coalesce");
            radical::log_enter_emergency();
            RERROR("coal", "emerg-after-buffered");
        }
        const std::vector<std::string> em_lines = lines_of(path);
        const int e1 = index_of(em_lines, "emerg-buffered-1"), e2 = index_of(em_lines, "emerg-buffered-2"),
                  e3 = index_of(em_lines, "E coal     emerg-after-buffered");
        expect(e1 >= 0 && e2 > e1 && e3 > e2,
               "coalesce+emerg: emergency drain flushes buffered coalesced lines in FIFO order (" +
                   std::to_string(e1) + ", " + std::to_string(e2) + ", " + std::to_string(e3) + ")");
        radical::log_close();

        // 6. RADICAL_LOG_COALESCE_MS env var overrides programmatic default (including =0 to disable).
#ifdef _WIN32
        _putenv_s("RADICAL_LOG_COALESCE_MS", "0");
#else
        setenv("RADICAL_LOG_COALESCE_MS", "0", 1);
#endif
        g_coal_writes.store(0);
        radical::log_open(path.c_str());  // programmatic default is still 10000 ms, env overrides to 0
        expect(radical::log_write_coalesce_ms() == 0, "RADICAL_LOG_COALESCE_MS=0 overrides programmatic default");
        RLOG("coal", "env-override-immediate");
        const bool env_immediate = wait_until([&] { return g_coal_writes.load() >= 1 && contains(lines_of(path), "env-override-immediate"); }, 2.0);
        expect(env_immediate, "RADICAL_LOG_COALESCE_MS=0 writes immediately");
        radical::log_close();
#ifdef _WIN32
        _putenv_s("RADICAL_LOG_COALESCE_MS", "");
#else
        unsetenv("RADICAL_LOG_COALESCE_MS");
#endif
        radical::log_set_write_coalesce_ms(0);
        radical::log_set_device_hook_for_test(nullptr);
    }

    // A host that returns from main with the log open: the writer is stopped at exit, not left waiting.
    radical::log_open(path.c_str());
    RLOG("test", "left open");

    std::printf("log: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
