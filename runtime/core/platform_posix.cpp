// The platform layer on Linux / POSIX; see platform.h.
#include "core/platform.h"

#include "core/language.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <sched.h>
#include <sys/stat.h>
#include <unistd.h>

namespace radical::platform {

namespace {

double monotonic_raw() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return double(ts.tv_sec) + double(ts.tv_nsec) * 1e-9;
}

struct Clock {
    double start = 0.0;
    Clock() : start(monotonic_raw()) {}
};

Clock& clock_state() {
    static Clock c;
    return c;
}

int g_memory_errno = 0;

bool parse_proc_status_kb(const char* line, const char* key, int64_t& out_bytes) {
    const size_t n = std::strlen(key);
    if (std::strncmp(line, key, n) != 0) return false;
    char* end = nullptr;
    const unsigned long long kb = std::strtoull(line + n, &end, 10);
    if (end == line + n) return false;
    out_bytes = int64_t(kb) * 1024;
    return true;
}

}  // namespace

double now() { return monotonic_raw() - clock_state().start; }

double process_age_ms() { return now() * 1000.0; }

void sleep_until(double deadline) {
    for (;;) {
        const double left = deadline - now();
        if (left <= 0.0) return;
        if (left > 0.001) {
            double coarse = left - 0.0005;
            if (coarse > 1.0) coarse = 1.0;
            struct timespec req {};
            req.tv_sec = time_t(coarse);
            req.tv_nsec = long((coarse - double(req.tv_sec)) * 1e9);
            if (req.tv_nsec < 0) req.tv_nsec = 0;
            if (req.tv_nsec >= 1000000000L) req.tv_nsec = 999999999L;
            nanosleep(&req, nullptr);
        } else {
#if defined(__x86_64__) || defined(__i386__)
            __builtin_ia32_pause();
#else
            sched_yield();
#endif
        }
    }
}

void wait_for_events(int ms) {
    if (ms <= 0) return;
    struct timespec req {};
    req.tv_sec = ms / 1000;
    req.tv_nsec = long(ms % 1000) * 1000000L;
    nanosleep(&req, nullptr);
}

ProcessMemory process_memory() {
    ProcessMemory m;
    std::FILE* f = std::fopen("/proc/self/status", "rb");
    if (!f) {
        g_memory_errno = errno;
        return m;
    }
    int64_t vm_rss = -1;
    int64_t rss_anon = -1;
    int64_t vm_data = -1;
    int64_t vm_stk = 0;
    char line[256];
    while (std::fgets(line, sizeof line, f)) {
        if (parse_proc_status_kb(line, "VmRSS:", vm_rss)) continue;
        if (parse_proc_status_kb(line, "RssAnon:", rss_anon)) continue;
        if (parse_proc_status_kb(line, "VmData:", vm_data)) continue;
        if (parse_proc_status_kb(line, "VmStk:", vm_stk)) continue;
    }
    std::fclose(f);
    g_memory_errno = 0;
    m.working_set = vm_rss;
    if (vm_data >= 0) m.private_bytes = vm_data + vm_stk;
    else m.private_bytes = rss_anon;
    return m;
}

std::string process_memory_error() {
    if (!g_memory_errno) return std::string();
    char buf[96];
    std::snprintf(buf, sizeof buf, "/proc/self/status failed (%d: %s)", g_memory_errno, std::strerror(g_memory_errno));
    return buf;
}

int64_t c_heap_free_bytes() { return -1; }

bool make_dir(const std::string& path) {
    if (path.empty()) return false;
    if (::mkdir(path.c_str(), 0755) == 0) return true;
    if (errno == EEXIST) {
        struct stat st {};
        return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
    }
    return false;
}

void display_modes(std::vector<DisplayMode>& modes, DisplayMode& current) {
    current = {1280, 720, 60};
    modes.push_back({1280, 720, 60});
    modes.push_back({1920, 1080, 60});
}

bool window_client_limit(int&, int&) { return false; }

int32_t system_language() {
    const char* loc = std::getenv("LC_ALL");
    if (!loc || !*loc) loc = std::getenv("LC_MESSAGES");
    if (!loc || !*loc) loc = std::getenv("LANG");
    const language::SystemLanguage lang = language::from_posix_locale(loc);
    return int32_t(lang == language::Unknown ? language::English : lang);
}

const char* target() { return "pc"; }

}  // namespace radical::platform
