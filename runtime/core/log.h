// Logging. Every line goes to the console (stderr; sceClibPrintf on the Vita) and, once a log file
// is open, to it too.
//
// While a log file is open, lines are written by a writer thread of their own (core/native_thread.h),
// not by the thread that logs them. A line is formatted on the caller's thread and copied into a
// bounded queue (kLogQueueBytes). The writer takes whole lines from it, at most kLogBatchBytes at a
// time, writes them to the file, and then hands them to the console. So the caller never waits for
// the device: on the PS Vita a write to the memory card costs 5-10 ms, and every line used to cost
// the frame that logged it that much.
//
// - Written: handed to the system with one write call (WriteFile, sceIoWrite) that took every byte.
//   A written line can be read from the file by any reader at once. It is not synced to storage: a
//   power cut can still lose it.
// - Order: one sequence for admission and writing. Callers take the queue in turn (first come, first
//   in, even when the queue is full and a short line would fit before a long one), and the file gets
//   the lines in that order, each whole. Lines logged while no writer runs (before log_open, after
//   log_close, under RADICAL_LOG_SYNC=1) are written at once on the caller's thread.
// - A full queue: the caller waits for room. No line is dropped; log_close reports how often a
//   caller waited and for how long. The *_NOWAIT macros never wait: their line is dropped (and
//   counted) instead. The audio thread's device-loss lines use them. With no writer (RADICAL_LOG_SYNC=1)
//   they are written at once, without allocating or taking a lock.
// - The file first, the console after: the console is fed by a thread of its own from a buffer of
//   its own, and a console that doesn't keep up (an unread stderr pipe) loses console lines, never
//   file lines, and holds nothing up.
// - Lines that must reach the file before anything else happens are written through: an Error
//   line, and a line whose message starts with "RESULT" (the hosts' verdicts, which the run tools
//   parse), return once they and every line before them are written. A write the device takes only
//   part of is retried for the rest; a write that keeps failing loses its lines from the file (they
//   still go to the console), and an Error or RESULT line among them is written again directly.
//   logf returns false, and log_close too, when the file didn't get a line.
// - log_flush() waits for everything logged so far. log_close() writes the rest, stops the writer
//   and closes the file. The hosts call it on every exit path, and an atexit callback calls it for
//   a host that returns from main.
// - Crash, abort and stopped-world paths (the hosts' crash handlers, the GC's abort hook) call
//   log_enter_emergency() first. Guarantee: once emergency mode is entered, no path takes any mutex
//   (not even try_lock/unlock) or calls any condition_variable notify (Vita's pthread_cond_broadcast
//   locks an internal mutex that a GC-suspended thread may hold). Emergency mode uses only atomics
//   and direct OS file writes; queued lines are drained if the atomic ring state is free within 50 ms
//   (else a diagnostic line notes they were lost), and the writer/waiters observe the atomic emergency
//   flag on a short poll timeout. On PC, emergency mode never writes to a stderr pipe (which can block).
//   A line logged on the writer thread itself (a handler that runs there) is written straight away too.
// - What isn't covered:
//   - a fault no handler sees (the Vita has no signals: a raw fault, or vitacompanion's `quit`,
//     ends the process at once) loses what is queued and the batch being written: at most
//     kLogQueueBytes + kLogBatchBytes, and normally the last few milliseconds' lines;
//   - lines logged after log_close (static destructors after the atexit callback, a host's last
//     words after it closes the log) go to the console only.
//   RADICAL_LOG_SYNC=1 writes every line on its caller's thread, as before, for chasing a crash
//   with no handler.
#pragma once

#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cstdint>

namespace radical {

enum class LogLevel { Info, Warn, Error };

// The queue's size: some 2,500 lines of a typical length (about 100 bytes), or 60 of the longest.
constexpr size_t kLogQueueBytes = size_t(256) << 10;
// The most the writer takes for one write: whole lines, so a lost write loses at most this much.
constexpr size_t kLogBatchBytes = size_t(64) << 10;

void log_open(const char* path);
// False if the file failed to take a line since log_open (the close's summary line says so too).
bool log_close();
// True if any write to the log file failed since log_open. Call after log_flush() before logging a
// final RESULT line so the log itself reflects earlier write failures.
bool log_had_failure();
// Returns once every line logged before the call is written.
void log_flush();
// Sets the async writer's write-coalescing interval in milliseconds (0 = flush on each wake, the
// default). RADICAL_LOG_COALESCE_MS overrides this at log_open(). When > 0, the writer buffers
// Info/Warn lines up to `ms` milliseconds from the oldest un-flushed line before writing, unless
// buffered bytes reach kLogBatchBytes (or half the queue), a caller waits for room, or an
// immediate flush is needed (Error / RESULT line, log_flush(), log_close(), or emergency).
void log_set_write_coalesce_ms(int ms);
int log_write_coalesce_ms();
// See above: crash, abort and stopped-world paths call it before they log.
void log_enter_emergency();
// Returns false when the line was dropped (a *_NOWAIT line that found no room), or when it is an
// Error or RESULT line the file didn't take. Lines that aren't written through return true.
bool logf(LogLevel level, const char* tag, const char* fmt, ...)
#if defined(__clang__)
    __attribute__((format(printf, 3, 4)))
#elif defined(__GNUC__)
    __attribute__((format(gnu_printf, 3, 4)))
#endif
    ;
// The same, but never waits: not for room in the queue, not for the line to be written, not for a
// lock or stderr. In RADICAL_LOG_SYNC=1, or without an async writer, the line is written at once to
// the file (and the Vita's console) by the emergency route's write: no allocation, no C library lock,
// no stderr pipe on the PC; the device's own write is the one wait.
// In async mode, briefly spins on queue-lock contention before dropping so brief contention does not
// drop lines when room is available.
bool logf_nowait(LogLevel level, const char* tag, const char* fmt, ...)
#if defined(__clang__)
    __attribute__((format(printf, 3, 4)))
#elif defined(__GNUC__)
    __attribute__((format(gnu_printf, 3, 4)))
#endif
    ;

// Per-site cap for log_once_key() / R*_ONCE_KEY so dynamic keys cannot grow memory unboundedly.
constexpr size_t kLogOnceKeyCap = 512;

// Monotonic reset epoch for once-logging sites (starts at 1; incremented by log_reset_once_for_test()).
uint32_t log_once_epoch();
// TEST-ONLY: resets every RLOG_ONCE / RWARN_ONCE / RERROR_ONCE, log_once_key(), and LogOnceLimit site.
void log_reset_once_for_test();

// One boolean once-site. Lock-free on the hot path; thread-safe and resettable via log_reset_once_for_test().
struct LogOnceFlag {
    std::atomic<uint32_t> epoch{0};
};
bool log_once_claim(LogOnceFlag& flag);

// One bounded, keyed once-site (at most kLogOnceKeyCap keys per reset epoch). Thread-safe and resettable.
struct LogOnceKeySite {
    std::atomic<void*> state{nullptr};
};
bool log_once_claim_key(LogOnceKeySite& site, uint64_t key, const char* tag = nullptr, size_t cap = kLogOnceKeyCap);
bool log_once_claim_key(LogOnceKeySite& site, const char* key, const char* tag = nullptr, size_t cap = kLogOnceKeyCap);
bool log_once_claim_key(LogOnceKeySite& site, const char* key, size_t key_len, const char* tag = nullptr,
                        size_t cap = kLogOnceKeyCap);

// Bounded keyed logging: emits the line at most once per distinct key at `site` (capped at kLogOnceKeyCap keys
// per reset epoch). Returns true if this call claimed `key` and logged the line.
bool log_once_key(LogOnceKeySite& site, LogLevel level, const char* tag, uint64_t key, const char* fmt, ...)
#if defined(__clang__)
    __attribute__((format(printf, 5, 6)))
#elif defined(__GNUC__)
    __attribute__((format(gnu_printf, 5, 6)))
#endif
    ;
bool log_once_key(LogOnceKeySite& site, LogLevel level, const char* tag, const char* key, const char* fmt, ...)
#if defined(__clang__)
    __attribute__((format(printf, 5, 6)))
#elif defined(__GNUC__)
    __attribute__((format(gnu_printf, 5, 6)))
#endif
    ;

// One count-limited site (e.g. log the first N occurrences). Lock-free, thread-safe, and resettable.
struct LogOnceLimit {
    std::atomic<uint64_t> packed{0};  // high 32 bits = epoch, low 32 bits = count
};
// Returns the 0-based count before incrementing if below `limit`, or `limit` once the cap is reached.
uint32_t log_once_take(LogOnceLimit& site, uint32_t limit);

// TEST-ONLY (tests/core/log_test.cpp).
// While held, the writer takes nothing, so the queue fills.
void log_hold_writer_for_test(bool hold);
// Takes (true) or gives back (false) the queue's lock on the calling thread, as a thread the GC
// stopped while it held the lock would.
void log_hold_queue_lock_for_test(bool hold);
// Called before each write to the log file with its size; returns how many bytes the "device" takes
// (at most n; 0 or less fails the write). Null: the device takes what it takes.
using LogDeviceHookForTest = long (*)(size_t n);
void log_set_device_hook_for_test(LogDeviceHookForTest hook);
// Waits (at most `seconds`) until the console thread has written everything handed to it.
bool log_console_idle_for_test(double seconds);
// True while the console thread is running.
bool log_console_running_for_test();
// Forces the writer thread start in log_open to fail, to test the synchronous fallback.
void log_fail_writer_start_for_test(bool fail);
// Called right before any condition variable notify on the log's queue CVs (simulates Vita's
// pthread_cond internal mutex being held by a GC-suspended thread during emergency_drain).
using LogCvNotifyHookForTest = void (*)(void* cv);
void log_set_cv_notify_hook_for_test(LogCvNotifyHookForTest hook);
// Returns the current dropped-line counter (for testing NOWAIT drops in sync mode).
unsigned long long log_dropped_for_test();
// Callers that have waited for room in the queue since log_open (the count log_close reports), read under the
// queue's lock: a test knows a thread is waiting in its RLOG rather than sleeping and hoping it got there.
unsigned long long log_room_waits_for_test();
// When non-null, called by the writer thread right after finishing a partial write (while inflight == 1
// and batch_done < batch_n), simulating a thread paused between writes during emergency_drain.
using LogInflightHookForTest = void (*)();
void log_set_inflight_hook_for_test(LogInflightHookForTest hook);

#define RLOG(tag, ...) ::radical::logf(::radical::LogLevel::Info, tag, __VA_ARGS__)
#define RWARN(tag, ...) ::radical::logf(::radical::LogLevel::Warn, tag, __VA_ARGS__)
#define RERROR(tag, ...) ::radical::logf(::radical::LogLevel::Error, tag, __VA_ARGS__)
#define RLOG_NOWAIT(tag, ...) ::radical::logf_nowait(::radical::LogLevel::Info, tag, __VA_ARGS__)
#define RERROR_NOWAIT(tag, ...) ::radical::logf_nowait(::radical::LogLevel::Error, tag, __VA_ARGS__)
#define RLOG_ONCE(tag, ...)                                                               \
    do {                                                                                  \
        static ::radical::LogOnceFlag radical_log_once_flag_;                             \
        if (::radical::log_once_claim(radical_log_once_flag_)) RLOG(tag, __VA_ARGS__);    \
    } while (0)
#define RWARN_ONCE(tag, ...)                                                              \
    do {                                                                                  \
        static ::radical::LogOnceFlag radical_log_once_flag_;                             \
        if (::radical::log_once_claim(radical_log_once_flag_)) RWARN(tag, __VA_ARGS__);   \
    } while (0)
#define RERROR_ONCE(tag, ...)                                                             \
    do {                                                                                  \
        static ::radical::LogOnceFlag radical_log_once_flag_;                             \
        if (::radical::log_once_claim(radical_log_once_flag_)) RERROR(tag, __VA_ARGS__);  \
    } while (0)
#define RLOG_ONCE_KEY(tag, key, ...)                                                                   \
    do {                                                                                               \
        static ::radical::LogOnceKeySite radical_log_once_key_site_;                                   \
        if (::radical::log_once_claim_key(radical_log_once_key_site_, (key), (tag))) RLOG(tag, __VA_ARGS__); \
    } while (0)
#define RWARN_ONCE_KEY(tag, key, ...)                                                                  \
    do {                                                                                               \
        static ::radical::LogOnceKeySite radical_log_once_key_site_;                                   \
        if (::radical::log_once_claim_key(radical_log_once_key_site_, (key), (tag))) RWARN(tag, __VA_ARGS__); \
    } while (0)
#define RERROR_ONCE_KEY(tag, key, ...)                                                                 \
    do {                                                                                               \
        static ::radical::LogOnceKeySite radical_log_once_key_site_;                                   \
        if (::radical::log_once_claim_key(radical_log_once_key_site_, (key), (tag))) RERROR(tag, __VA_ARGS__); \
    } while (0)

}  // namespace radical
