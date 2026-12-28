#pragma once

#include <cstddef>
#include <cstdint>

namespace radical {

// Shared by non-overlapping frame stages. Only the main thread dispatches, and joins
// the batch before returning. Tasks must not call managed code or dispatch recursively.
struct FrameWorkers {
    static constexpr unsigned max_workers = 2;
    // ID 0 belongs to the caller, IDs 1..count() to persistent native threads.
    using Task = void (*)(void* work, size_t index, uint32_t worker_id);
    static bool available();  // Lazily start the pool.
    static unsigned count();
    static void dispatch(void* work, size_t count, Task execute);
    static void shutdown();
    // Tests: override worker count cap (-1 restores automatic detection; 0 forces serial fallback).
    static void set_max_workers_for_test(int limit);
};

}  // namespace radical
