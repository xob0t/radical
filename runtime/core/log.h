// Logging. Every line goes to the console (stderr; sceClibPrintf on the Vita) and, once a log file
// is open, to it too.
//
// While a log file is open, lines are written by a writer thread of their own (core/native_thread.h),
// not by the thread that logs them. A line is formatted on the caller's thread and copied into a
// bounded queue (kQueueBytes) in the order the calls took the queue's lock; the writer takes all
// that is queued, writes it to the console and the file in one write, and flushes the file. So the
// caller never waits for the device: on the PS Vita a flushed write to the memory card costs 5-10 ms,
// and every line used to cost the frame that logged it that much.
//
// - Order: lines reach the console and the file in the order they were queued, one whole line at a
//   time. A line logged while no file is open (before log_open, after log_close) is written at once
//   on the caller's thread, as every line was before.
// - A full queue: the caller waits for room. No line is dropped and none is reordered; log_close
//   reports how often a caller waited and for how long.
// - Lines that must reach the file before anything else happens are written through: an Error
//   line, and a line whose message starts with "RESULT" (the hosts' verdicts, which the run tools
//   parse), return only once they and every line before them are written and flushed.
// - log_flush() waits for everything logged so far. log_close() writes the rest, stops the writer
//   and closes the file; the hosts call it on every exit path and in their crash handlers (abort,
//   std::terminate, an unhandled exception). A crash handler that runs on the writer thread itself
//   writes the queue directly.
// - What a hard crash with no handler loses (the Vita has no signals): the lines queued but not yet
//   written, at most the last few milliseconds' worth. RADICAL_LOG_SYNC=1 writes every line on its
//   caller's thread, flushed, as before, for chasing such a crash.
#pragma once

#include <cstdarg>
#include <cstddef>

namespace radical {

enum class LogLevel { Info, Warn, Error };

// The queue's size: some 2,500 lines of a typical length (about 100 bytes), or 60 of the longest.
constexpr size_t kLogQueueBytes = size_t(256) << 10;

void log_open(const char* path);
void log_close();
// Returns once every line logged before the call is written and the file flushed.
void log_flush();
// TEST-ONLY (tests/core/log_test.cpp): while held, the writer takes nothing, so the queue fills.
void log_hold_writer_for_test(bool hold);
void logf(LogLevel level, const char* tag, const char* fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(gnu_printf, 3, 4)))
#endif
    ;

#define RLOG(tag, ...) ::radical::logf(::radical::LogLevel::Info, tag, __VA_ARGS__)
#define RWARN(tag, ...) ::radical::logf(::radical::LogLevel::Warn, tag, __VA_ARGS__)
#define RERROR(tag, ...) ::radical::logf(::radical::LogLevel::Error, tag, __VA_ARGS__)

}  // namespace radical
