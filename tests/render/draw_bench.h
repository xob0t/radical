#pragma once

#include <chrono>
#include <cstdio>
#include <cstdlib>

#ifdef _WIN32
extern "C" __declspec(dllimport) int __stdcall QueryThreadCycleTime(void*, unsigned long long*);
extern "C" __declspec(dllimport) void* __stdcall GetCurrentThread();
#endif

namespace radical::test {

// Opt in to timing on an idle host. Keep correctness tests independent of timing.
template <typename Fn>
void draw_bench(const char* name, int iterations, Fn run) {
    if (!std::getenv("RADICAL_DRAW_BENCH")) return;
    unsigned sum = 0;
#ifdef _WIN32
    unsigned long long first = 0, last = 0;
    QueryThreadCycleTime(GetCurrentThread(), &first);
#endif
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < iterations; ++i) sum += run(i);
    const auto elapsed = std::chrono::steady_clock::now() - start;
#ifdef _WIN32
    if (first && QueryThreadCycleTime(GetCurrentThread(), &last))
        std::printf("cycles %s %.1f cycles/op\n", name, double(last - first) / iterations);
#endif
    std::printf("bench %s %.1f ns/op (%u)\n", name, std::chrono::duration<double, std::nano>(elapsed).count() / iterations,
                sum);
}

}  // namespace radical::test
