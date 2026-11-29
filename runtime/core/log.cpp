#include "core/log.h"

#include <cstdio>
#include <mutex>

namespace radical {

namespace {
std::FILE* g_file = nullptr;
std::mutex g_mutex;
}  // namespace

void log_open(const char* path) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_file) std::fclose(g_file);
    g_file = std::fopen(path, "w");
}

void log_close() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_file) std::fclose(g_file);
    g_file = nullptr;
}

void logf(LogLevel level, const char* tag, const char* fmt, ...) {
    char line[4096];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(line, sizeof line, fmt, args);
    va_end(args);

    const char* prefix = level == LogLevel::Error ? "E" : level == LogLevel::Warn ? "W" : "I";
    std::lock_guard<std::mutex> lock(g_mutex);
    std::fprintf(stderr, "%s %-8s %s\n", prefix, tag, line);
    if (g_file) {
        std::fprintf(g_file, "%s %-8s %s\n", prefix, tag, line);
        std::fflush(g_file);
    }
}

}  // namespace radical
