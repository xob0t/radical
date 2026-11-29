// Logging. Every line goes to stderr and, once a log file is open, to it too.
#pragma once

#include <cstdarg>

namespace radical {

enum class LogLevel { Info, Warn, Error };

void log_open(const char* path);
void log_close();
void logf(LogLevel level, const char* tag, const char* fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(gnu_printf, 3, 4)))
#endif
    ;

#define RLOG(tag, ...) ::radical::logf(::radical::LogLevel::Info, tag, __VA_ARGS__)
#define RWARN(tag, ...) ::radical::logf(::radical::LogLevel::Warn, tag, __VA_ARGS__)
#define RERROR(tag, ...) ::radical::logf(::radical::LogLevel::Error, tag, __VA_ARGS__)

}  // namespace radical
