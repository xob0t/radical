// Unit tests of the log (core/log.h): with a file open, lines go through the writer thread and still
// arrive whole, each thread's in its order; a full queue makes the caller wait, and no line is lost;
// Error and RESULT lines and log_flush return only once the file holds them; log_close writes what is
// queued; RADICAL_LOG_SYNC=1 writes each line before the call returns. Writes under the build folder
// (ctest's working directory). The lines also go to stderr, which ctest keeps.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "core/log.h"

namespace {

int g_failed = 0, g_passed = 0;

void expect(bool ok, const std::string& what) {
    if (ok) {
        g_passed++;
    } else {
        g_failed++;
        std::printf("FAILED: %s\n", what.c_str());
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

}  // namespace

int main() {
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
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        const int while_held = logged.load();
        expect(while_held > 0 && while_held <= int(radical::kLogQueueBytes / 1000) + 1,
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

    // A host that returns from main with the log open: the writer is stopped at exit, not left waiting.
    radical::log_open(path.c_str());
    RLOG("test", "left open");

    std::printf("log: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
