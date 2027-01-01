// Generic lock-free OOM new-handler policy, rate-limiting, and terminate exception classification.
// Pure C++17 with zero heap allocations and zero mutexes so it is safe to run inside std::new_handler
// and std::terminate on constrained targets (PS Vita) and unit-testable directly on PC hosts.
#pragma once

#include <atomic>
#include <cstdint>
#include <limits>
#include <new>
#include <typeinfo>

namespace radical::core {

struct OomLogDecision {
    bool should_log = false;
    uint64_t failure_index = 0;  // 1-based count of OOM failures where eviction freed 0 bytes
    uint64_t suppressed = 0;     // failures suppressed since the previous emitted log
};

// Lock-free, zero-allocation rate limiter for OOM diagnostics:
// logs the first `initial_immediate_logs` failures immediately and thereafter at most once every
// `interval_us` microseconds, tracking how many failures were suppressed in between.
class OomLogLimiter {
public:
    static constexpr uint64_t kDefaultInitialImmediateLogs = 2;
    static constexpr uint64_t kDefaultIntervalUs = 5000000ULL;  // 5 seconds

    constexpr explicit OomLogLimiter(uint64_t initial_immediate_logs = kDefaultInitialImmediateLogs,
                                     uint64_t interval_us = kDefaultIntervalUs) noexcept
        : initial_immediate_logs_(initial_immediate_logs), interval_us_(interval_us) {}

    OomLogLimiter(const OomLogLimiter&) = delete;
    OomLogLimiter& operator=(const OomLogLimiter&) = delete;

    OomLogDecision record_failure(uint64_t now_us) noexcept {
        const uint64_t idx = failure_count_.fetch_add(1, std::memory_order_relaxed) + 1;
        // Store timestamp + 1 so 0 uniquely means "never logged" even if now_us == 0.
        const uint64_t stamp =
            now_us == std::numeric_limits<uint64_t>::max() ? std::numeric_limits<uint64_t>::max() : now_us + 1;

        if (idx <= initial_immediate_logs_) {
            uint64_t prev = last_log_stamp_.load(std::memory_order_relaxed);
            while (prev < stamp &&
                   !last_log_stamp_.compare_exchange_weak(prev, stamp, std::memory_order_acq_rel,
                                                          std::memory_order_relaxed)) {
            }
            return OomLogDecision{true, idx, 0};
        }

        uint64_t prev = last_log_stamp_.load(std::memory_order_acquire);
        for (;;) {
            if (prev != 0) {
                const uint64_t prev_us = prev - 1;
                if (now_us < prev_us || (now_us - prev_us) < interval_us_) {
                    suppressed_.fetch_add(1, std::memory_order_relaxed);
                    return OomLogDecision{false, idx, 0};
                }
            }
            if (last_log_stamp_.compare_exchange_weak(prev, stamp, std::memory_order_acq_rel,
                                                      std::memory_order_acquire)) {
                const uint64_t sup = suppressed_.exchange(0, std::memory_order_acq_rel);
                return OomLogDecision{true, idx, sup};
            }
        }
    }

    uint64_t failure_count() const noexcept { return failure_count_.load(std::memory_order_relaxed); }

    void reset() noexcept {
        failure_count_.store(0, std::memory_order_relaxed);
        suppressed_.store(0, std::memory_order_relaxed);
        last_log_stamp_.store(0, std::memory_order_relaxed);
    }

private:
    uint64_t initial_immediate_logs_;
    uint64_t interval_us_;
    std::atomic<uint64_t> failure_count_{0};
    std::atomic<uint64_t> suppressed_{0};
    std::atomic<uint64_t> last_log_stamp_{0};
};

// Standard C++ [new.handler] recovery flow that NEVER uninstalls the active new_handler:
//   1. Calls `evict()` to drop non-blocking caches. If > 0 bytes were reclaimed, returns normally so
//      `operator new` retries the allocation.
//   2. Otherwise records the OOM failure in `limiter`, invokes `log_oom(decision)` when rate-limiting
//      permits, and throws `std::bad_alloc{}` directly. Leaving the handler installed ensures future
//      allocations still evict refilled caches after any recoverable `catch (const std::bad_alloc&)`.
template <class EvictFn, class NowUsFn, class LogFn>
void handle_new_failure(OomLogLimiter& limiter, EvictFn&& evict, NowUsFn&& now_us, LogFn&& log_oom) {
    if (evict() > 0) return;
    const OomLogDecision decision = limiter.record_failure(now_us());
    if (decision.should_log) log_oom(decision);
    throw std::bad_alloc{};
}

// Zero-allocation check for whether an active uncaught exception type is an allocation failure.
// Used by std::terminate handlers to avoid calling std::current_exception() / rethrowing under OOM
// without relying on a permanent sticky latch that would mislabel later unrelated exceptions.
inline bool is_bad_alloc_exception_type(const std::type_info* t) noexcept {
    if (!t) return false;
    return t == &typeid(std::bad_alloc) || *t == typeid(std::bad_alloc) ||
           t == &typeid(std::bad_array_new_length) || *t == typeid(std::bad_array_new_length);
}

}  // namespace radical::core
