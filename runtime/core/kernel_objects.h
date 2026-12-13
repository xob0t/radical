// The PS Vita kernel objects the process holds (semaphores, mutexes, event flags) and the pthread objects that hold
// them, counted by link-time wraps of their create and delete calls (kernel_objects_vita.cpp; the wraps are on every
// Vita link of radical_runtime). The kernel refuses new objects past a per-process limit, and pthread-embedded doesn't
// check the refusal (core/mutex.h), so a count that only grows across scene loads is a leak that ends in a crash.
//
// RADICAL_VITA_SEMA_LIMIT=<n> (test only) refuses a semaphore past n live ones, as the kernel would at its limit: a run
// shows what fails once semaphores run out, on Vita3K too, which models no limit.
#pragma once

#include <string>

namespace radical::platform {

// One line for the logs: "kernel objects: semaphores 41 live (made 57, failed 0), of them pthread mutexes 12 ...".
// Empty where nothing is counted (PC).
#ifdef __vita__
std::string kernel_object_summary();
// RADICAL_VITA_MUTEX_BENCH=1: logs what a lock and unlock cost, platform::Mutex against vitasdk's std::mutex, alone and
// with two threads taking turns.
void log_mutex_bench();
// Reads RADICAL_VITA_SEMA_LIMIT (above) once, before the host starts its threads.
void configure_kernel_objects();
#else
inline std::string kernel_object_summary() { return {}; }
inline void log_mutex_bench() {}
inline void configure_kernel_objects() {}
#endif

}  // namespace radical::platform
