// Unit tests for the PC stub of radical::trophy (runtime/core/trophy_win32.cpp).
#include "core/trophy.h"

#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>
#include "test_runner.h"

#ifdef _WIN32
#define SETENV(k, v) _putenv_s(k, v)
#else
#define SETENV(k, v) setenv(k, v, 1)
#endif

static int g_fails = 0;

static void check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        g_fails++;
    }
}

RADICAL_TEST_MAIN() {
    SETENV("RADICAL_TROPHIES_TEST", "");
    radical::trophy::init(nullptr);
    radical::trophy::init("DEMO00001_00");
    check(!radical::trophy::available(), "available() must be false on PC without RADICAL_TROPHIES_TEST=1");
    check(!radical::trophy::is_setup_running(), "is_setup_running() must be false on PC");
    check(!radical::trophy::unlock(-1), "unlock(-1) must return false");
    check(!radical::trophy::unlock(128), "unlock(128) must return false");
    check(!radical::trophy::unlock(0), "unlock(0) returns false when RADICAL_TROPHIES_TEST != 1");

    SETENV("RADICAL_TROPHIES_TEST", "1");
    radical::trophy::init("DEMO00001_00");
    check(radical::trophy::available(), "available() must be true when RADICAL_TROPHIES_TEST=1");
    check(!radical::trophy::unlock(-1), "unlock(-1) still false when enabled");
    check(!radical::trophy::unlock(128), "unlock(128) still false when enabled");
    check(radical::trophy::unlock(0), "unlock(0) accepted");
    check(radical::trophy::unlock(0), "unlock(0) deduped repeat still returns true");
    check(radical::trophy::unlock(127), "unlock(127) accepted");

    // Concurrent unlock calls across threads.
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; t++) {
        threads.emplace_back([] {
            for (int id = 0; id < 128; id++) {
                check(radical::trophy::unlock(id), "concurrent unlock must succeed");
            }
        });
    }
    for (auto& th : threads) th.join();

    radical::trophy::poll_setup();
    radical::trophy::set_suspended(true);
    radical::trophy::set_suspended(false);
    radical::trophy::shutdown();
    SETENV("RADICAL_TROPHIES_TEST", "");
    check(!radical::trophy::available(), "available() false again after clearing env");

    if (g_fails == 0) std::printf("trophy_test: PASS\n");
    return g_fails ? 1 : 0;
}
