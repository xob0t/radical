#include "core/log.h"

#include <cstdio>
#include <mutex>

#ifdef __vita__
#include <psp2/kernel/clib.h>
#endif

namespace radical {

namespace {
std::FILE* g_file = nullptr;
std::mutex g_mutex;

#ifdef __vita__
// vitasdk's newlib printf has no C99 length modifiers: "%zu" prints "zu" and shifts the
// arguments after it. size_t and ptrdiff_t are 32-bit here, so 'z' and 't' are dropped, and
// 'j' (64-bit intmax_t) becomes "ll".
const char* portable_format(const char* fmt, char* buf, size_t size) {
    size_t o = 0;
    bool spec = false;
    for (const char* p = fmt; *p && o + 3 < size; p++) {
        char c = *p;
        if (!spec) {
            buf[o++] = c;
            if (c == '%') spec = true;
            continue;
        }
        if (c == 'z' || c == 't') continue;
        if (c == 'j') {
            buf[o++] = 'l';
            buf[o++] = 'l';
            continue;
        }
        buf[o++] = c;
        // A conversion ends at its type letter; "%%" ends at once.
        if ((c >= 'a' && c <= 'z' && c != 'h' && c != 'l' && c != 'q' && c != 'L') || (c >= 'A' && c <= 'Z' && c != 'L') ||
            c == '%')
            spec = false;
    }
    buf[o] = 0;
    return buf;
}
#endif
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
#ifdef __vita__
    char portable[1024];
    fmt = portable_format(fmt, portable, sizeof portable);
#endif
    std::vsnprintf(line, sizeof line, fmt, args);
    va_end(args);

    const char* prefix = level == LogLevel::Error ? "E" : level == LogLevel::Warn ? "W" : "I";
    std::lock_guard<std::mutex> lock(g_mutex);
#ifdef __vita__
    sceClibPrintf("%s %-8s %s\n", prefix, tag, line);  // into the emulator's log, or a console's debug output
#else
    std::fprintf(stderr, "%s %-8s %s\n", prefix, tag, line);
#endif
    if (g_file) {
        std::fprintf(g_file, "%s %-8s %s\n", prefix, tag, line);
        std::fflush(g_file);
    }
}

}  // namespace radical
