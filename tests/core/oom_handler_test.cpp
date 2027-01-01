// Host unit tests for core/oom_handler.h:
//   - Lock-free OomLogLimiter (first 2 immediate, then 5 s rate limit + suppressed counter)
//   - Zero-allocation is_bad_alloc_exception_type classification for std::terminate
//   - Permanent std::new_handler contract: after a caught std::bad_alloc, the handler stays
//     installed and evicts newly-refilled caches on subsequent allocation failures.
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <new>
#include <stdexcept>
#include <typeinfo>

#include "core/oom_handler.h"
#include "test_runner.h"

namespace {

using namespace radical::core;

int g_passed = 0, g_failed = 0;

void expect(bool ok, const char* what) {
    if (ok) {
        g_passed++;
    } else {
        g_failed++;
        std::printf("FAILED: %s\n", what);
    }
}

void test_rate_limiter() {
    OomLogLimiter lim;  // default: 2 immediate, 5,000,000 us interval

    // Failure #1 at t = 0 (verify t = 0 does not collide with unset sentinel).
    {
        const OomLogDecision d = lim.record_failure(0);
        expect(d.should_log && d.failure_index == 1 && d.suppressed == 0,
               "rate limiter: failure #1 at t=0 logs immediately");
    }
    // Failure #2 at t = 1000 us logs immediately.
    {
        const OomLogDecision d = lim.record_failure(1000);
        expect(d.should_log && d.failure_index == 2 && d.suppressed == 0,
               "rate limiter: failure #2 logs immediately");
    }
    // Failures #3..#5 within < 5 s are suppressed.
    {
        const OomLogDecision d3 = lim.record_failure(2000);
        const OomLogDecision d4 = lim.record_failure(2500000);
        const OomLogDecision d5 = lim.record_failure(5000999);
        expect(!d3.should_log && d3.failure_index == 3 && d3.suppressed == 0,
               "rate limiter: failure #3 within interval suppressed");
        expect(!d4.should_log && d4.failure_index == 4 && d4.suppressed == 0,
               "rate limiter: failure #4 within interval suppressed");
        expect(!d5.should_log && d5.failure_index == 5 && d5.suppressed == 0,
               "rate limiter: failure #5 just before 5 s boundary suppressed");
    }
    // Failure #6 at exact t = 1000 + 5,000,000 = 5,001,000 us emits with suppressed == 3.
    {
        const OomLogDecision d6 = lim.record_failure(5001000);
        expect(d6.should_log && d6.failure_index == 6 && d6.suppressed == 3,
               "rate limiter: failure #6 at exact 5 s boundary logs with suppressed=3");
    }
    // Backwards clock stays suppressed cleanly.
    {
        const OomLogDecision d7 = lim.record_failure(4000000);
        expect(!d7.should_log && d7.failure_index == 7,
               "rate limiter: backwards clock suppressed safely");
    }
    // Another failure within new 5 s window suppressed, then at 10,001,000 us emits with suppressed=2.
    {
        const OomLogDecision d8 = lim.record_failure(10000999);
        const OomLogDecision d9 = lim.record_failure(10001000);
        expect(!d8.should_log && d8.failure_index == 8, "rate limiter: failure #8 suppressed");
        expect(d9.should_log && d9.failure_index == 9 && d9.suppressed == 2,
               "rate limiter: failure #9 after next 5 s logs with suppressed=2");
        expect(lim.failure_count() == 9, "rate limiter: failure_count matches total failures");
    }

    // Custom configuration: 0 immediate logs, 100 us interval.
    {
        OomLogLimiter custom(0, 100);
        const OomLogDecision a = custom.record_failure(0);
        const OomLogDecision b = custom.record_failure(50);
        const OomLogDecision c = custom.record_failure(100);
        expect(a.should_log && a.failure_index == 1 && a.suppressed == 0,
               "custom limiter(0, 100): first failure at t=0 logs");
        expect(!b.should_log && b.failure_index == 2,
               "custom limiter(0, 100): second failure at t=50 suppressed");
        expect(c.should_log && c.failure_index == 3 && c.suppressed == 1,
               "custom limiter(0, 100): third failure at t=100 logs with suppressed=1");
    }
}

void test_bad_alloc_classification() {
    expect(!is_bad_alloc_exception_type(nullptr), "classify: nullptr is not bad_alloc");
    expect(is_bad_alloc_exception_type(&typeid(std::bad_alloc)), "classify: std::bad_alloc detected");
    expect(is_bad_alloc_exception_type(&typeid(std::bad_array_new_length)),
           "classify: std::bad_array_new_length detected");
    expect(!is_bad_alloc_exception_type(&typeid(std::runtime_error)),
           "classify: std::runtime_error is NOT mislabeled as bad_alloc");
    expect(!is_bad_alloc_exception_type(&typeid(std::exception)),
           "classify: std::exception is NOT mislabeled as bad_alloc");
    expect(!is_bad_alloc_exception_type(&typeid(int)), "classify: non-std type is NOT mislabeled as bad_alloc");
}

struct NewHandlerHarness {
    OomLogLimiter limiter;
    size_t cache_bytes = 0;
    uint64_t now_us = 100000;
    int evict_calls = 0;
    int evict_freed_calls = 0;
    size_t total_evicted_bytes = 0;
    int log_calls = 0;
    OomLogDecision last_decision{};
};

NewHandlerHarness* g_harness = nullptr;

void test_new_handler_fn() {
    auto* h = g_harness;
    handle_new_failure(
        h->limiter,
        [h]() -> size_t {
            h->evict_calls++;
            const size_t freed = h->cache_bytes;
            if (freed > 0) {
                h->cache_bytes = 0;
                h->evict_freed_calls++;
                h->total_evicted_bytes += freed;
            }
            return freed;
        },
        [h]() -> uint64_t { return h->now_us; },
        [h](const OomLogDecision& d) {
            h->log_calls++;
            h->last_decision = d;
        });
}

struct ScopedNewHandler {
    std::new_handler prev;
    explicit ScopedNewHandler(std::new_handler next) : prev(std::set_new_handler(next)) {}
    ~ScopedNewHandler() { std::set_new_handler(prev); }
};

void test_permanent_new_handler_across_caught_bad_alloc() {
    NewHandlerHarness h;
    g_harness = &h;
    ScopedNewHandler guard(&test_new_handler_fn);

    // Impossible allocation size guaranteed to fail malloc and invoke std::get_new_handler().
    constexpr size_t kImpossible = std::numeric_limits<size_t>::max() / 2;

    // 1. First OOM: cache starts with 266 KiB -> handler evicts it, operator new retries, retry still
    //    fails (cache now 0) -> logs failure #1 and throws std::bad_alloc. Caller catches it (like
    //    texture_subst recovering via CDRAM scratch).
    h.cache_bytes = 266 * 1024;
    bool caught1 = false;
    try {
        void* p = ::operator new(kImpossible);
        ::operator delete(p);
    } catch (const std::bad_alloc&) {
        caught1 = true;
    }
    expect(caught1, "permanent handler: first OOM throws catchable std::bad_alloc");
    expect(std::get_new_handler() == &test_new_handler_fn,
           "permanent handler: remains installed after caught std::bad_alloc");
    expect(h.cache_bytes == 0 && h.evict_freed_calls == 1 && h.evict_calls == 2 && h.log_calls == 1 &&
               h.last_decision.failure_index == 1 && h.limiter.failure_count() == 1,
           "permanent handler: evicted cache, retried, then logged failure #1");

    // 2. Later in the run, caches refill. Another failing operator new MUST still invoke the handler
    //    and evict the refilled cache instead of going straight to uncaught bad_alloc / terminate!
    h.now_us += 100000;
    h.cache_bytes = 512 * 1024;
    bool caught2 = false;
    try {
        void* p = ::operator new(kImpossible);
        ::operator delete(p);
    } catch (const std::bad_alloc&) {
        caught2 = true;
    }
    expect(caught2, "permanent handler: second OOM throws catchable std::bad_alloc");
    expect(std::get_new_handler() == &test_new_handler_fn,
           "permanent handler: still installed after second caught std::bad_alloc");
    expect(h.cache_bytes == 0 && h.evict_freed_calls == 2 && h.total_evicted_bytes == (266 + 512) * 1024 &&
               h.log_calls == 2 && h.last_decision.failure_index == 2,
           "permanent handler: evicted newly-refilled cache on second OOM and logged failure #2");

    // 3. Simulated recoverable allocation after caught bad_allocs: refilled cache eviction makes retry
    //    succeed on the very first attempt, with zero std::bad_alloc thrown and zero new OOM logs.
    h.cache_bytes = 1024 * 1024;
    size_t free_ram = 0;
    auto try_alloc_with_handler = [&](size_t need) -> bool {
        for (;;) {
            if (free_ram >= need) {
                free_ram -= need;
                return true;
            }
            std::new_handler nh = std::get_new_handler();
            if (!nh) throw std::bad_alloc{};
            const size_t before_evicted = h.total_evicted_bytes;
            nh();
            free_ram += (h.total_evicted_bytes - before_evicted);
        }
    };
    bool recovered = false;
    try {
        recovered = try_alloc_with_handler(512 * 1024);
    } catch (const std::bad_alloc&) {
        recovered = false;
    }
    expect(recovered && free_ram == 512 * 1024 && h.cache_bytes == 0 && h.log_calls == 2 &&
               h.limiter.failure_count() == 2,
           "permanent handler: recoverable allocation succeeds via cache eviction after earlier bad_alloc");

    // 4. Burst of 4 unrecoverable OOMs within 1 s: suppressed by rate limiter; 5 s later logs again.
    h.now_us += 500000;
    for (int i = 0; i < 4; ++i) {
        bool caught = false;
        try {
            void* p = ::operator new(kImpossible);
            ::operator delete(p);
        } catch (const std::bad_alloc&) {
            caught = true;
        }
        expect(caught, "permanent handler: burst OOM throws catchable std::bad_alloc");
        h.now_us += 100000;
    }
    expect(h.log_calls == 2 && h.limiter.failure_count() == 6 &&
               std::get_new_handler() == &test_new_handler_fn,
           "permanent handler: rate-limits burst OOM diagnostics while staying installed");

    h.now_us += OomLogLimiter::kDefaultIntervalUs;
    bool caught_after_interval = false;
    try {
        void* p = ::operator new(kImpossible);
        ::operator delete(p);
    } catch (const std::bad_alloc&) {
        caught_after_interval = true;
    }
    expect(caught_after_interval && h.log_calls == 3 && h.last_decision.failure_index == 7 &&
               h.last_decision.suppressed == 4,
           "permanent handler: emits periodic diagnostic after 5 s with accurate suppressed count");

    // 5. std::nothrow operator new still returns nullptr cleanly when handler throws std::bad_alloc.
    void* nt = ::operator new(kImpossible, std::nothrow);
    expect(nt == nullptr && std::get_new_handler() == &test_new_handler_fn,
           "permanent handler: nothrow operator new catches bad_alloc and returns nullptr");

    g_harness = nullptr;
}

}  // namespace

RADICAL_TEST_MAIN() {
    test_rate_limiter();
    test_bad_alloc_classification();
    test_permanent_new_handler_across_caught_bad_alloc();
    std::printf("oom_handler: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
