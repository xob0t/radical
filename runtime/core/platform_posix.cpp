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

bool read_initial_process_age_ms(double& out_ms) {
#ifdef CLOCK_BOOTTIME
    const long ticks_per_sec = ::sysconf(_SC_CLK_TCK);
    if (ticks_per_sec <= 0) return false;
    std::FILE* f = std::fopen("/proc/self/stat", "rb");
    if (!f) return false;
    char buf[1024];
    const size_t n = std::fread(buf, 1, sizeof buf - 1, f);
    std::fclose(f);
    buf[n] = '\0';
    // Field 2 is "(comm)" and may contain spaces or ')'; locate the last ')'.
    const char* p = std::strrchr(buf, ')');
    if (!p) return false;
    p++;
    // Skip fields 3..21 to reach field 22 (starttime in clock ticks since boot).
    int field = 3;
    while (*p && field < 22) {
        while (*p == ' ') p++;
        while (*p && *p != ' ') p++;
        field++;
    }
    while (*p == ' ') p++;
    if (field != 22 || *p < '0' || *p > '9') return false;
    char* end = nullptr;
    const unsigned long long start_ticks = std::strtoull(p, &end, 10);
    if (end == p) return false;
    struct timespec boot {};
    if (clock_gettime(CLOCK_BOOTTIME, &boot) != 0) return false;
    const double boot_sec = double(boot.tv_sec) + double(boot.tv_nsec) * 1e-9;
    const double start_sec = double(start_ticks) / double(ticks_per_sec);
    out_ms = boot_sec >= start_sec ? (boot_sec - start_sec) * 1000.0 : 0.0;
    return true;
#else
    (void)out_ms;
    return false;
#endif
}

struct Clock {
    double start = 0.0;
    double initial_age_ms = 0.0;
    bool has_age = false;
    Clock() : start(monotonic_raw()) { has_age = read_initial_process_age_ms(initial_age_ms); }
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

double process_age_ms() {
    const Clock& c = clock_state();
    if (!c.has_age) return -1.0;
    return c.initial_age_ms + now() * 1000.0;
}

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
    current = {1920, 1080, 60};
    modes.push_back({1280, 720, 60});
    modes.push_back({1920, 1080, 60});
}

bool window_client_limit(int&, int&) { return false; }
bool fixed_display() { return false; }

int32_t system_language() {
    const char* loc = std::getenv("LC_ALL");
    if (!loc || !*loc) loc = std::getenv("LC_MESSAGES");
    if (!loc || !*loc) loc = std::getenv("LANG");
    const language::SystemLanguage lang = language::from_posix_locale(loc);
    return int32_t(lang == language::Unknown ? language::English : lang);
}

const char* target() { return "pc"; }

}  // namespace radical::platform
