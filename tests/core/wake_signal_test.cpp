// Unit tests of platform::WakeSignal (core/native_thread.h): the wake-up the audio workers sleep on between passes.
// A notify made before the wait is kept, several count as one, a timed wait sleeps (it doesn't return early), and a
// notify from another thread ends a long wait at once.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

#include "core/native_thread.h"
#include "test_runner.h"

namespace {

int g_failed = 0, g_passed = 0;

void expect(bool ok, const std::string& what) {
    if (ok) {
        g_passed++;
        std::printf("  ok   %s\n", what.c_str());
    } else {
        g_failed++;
        std::printf("  FAIL %s\n", what.c_str());
    }
}

double seconds_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

}  // namespace

RADICAL_TEST_MAIN() {
    using radical::platform::WakeSignal;
    {
        WakeSignal w;
        const auto t0 = std::chrono::steady_clock::now();
        const bool woke = w.wait_for(0.02);
        const double took = seconds_since(t0);
        expect(!woke && took >= 0.015, "a wait with nothing notified times out after its time (took " +
                                           std::to_string(took * 1000) + " ms)");
    }
    {
        WakeSignal w;
        w.notify();
        const auto t0 = std::chrono::steady_clock::now();
        const bool woke = w.wait_for(1.0);
        expect(woke && seconds_since(t0) < 0.5, "a notify made before the wait is kept: the wait returns at once");
        expect(!w.wait_for(0), "and taken by that wait: none is left");
    }
    {
        WakeSignal w;
        w.notify();
        w.notify();
        w.notify();
        expect(w.wait_for(0), "several notifies before a wait");
        expect(!w.wait_for(0.005), "count as one");
    }
    {
        WakeSignal w;
        w.notify();
        expect(w.wait(), "wait() takes a pending notify");
    }
    {
        WakeSignal w;
        std::atomic<bool> started{false};
        double took = -1;
        bool woke = false;
        std::thread waiter([&] {
            started.store(true);
            const auto t0 = std::chrono::steady_clock::now();
            woke = w.wait_for(10.0);
            took = seconds_since(t0);
        });
        while (!started.load()) std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        w.notify();
        waiter.join();
        expect(woke && took < 5.0, "a notify from another thread ends a long wait (after " + std::to_string(took * 1000) +
                                       " ms)");
    }
    {
        // The workers' idle loop: wait_for(4 ms) over and over with nothing to do sleeps, so 50 of them take 50 waits'
        // time, not a moment.
        WakeSignal w;
        const auto t0 = std::chrono::steady_clock::now();
        int woken = 0;
        for (int i = 0; i < 50; i++) woken += w.wait_for(0.004);
        const double took = seconds_since(t0);
        expect(woken == 0 && took >= 0.15, "50 idle 4 ms waits sleep (" + std::to_string(took * 1000) + " ms)");
    }
    std::printf("%d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
