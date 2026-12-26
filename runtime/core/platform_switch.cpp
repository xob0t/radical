#include "core/platform.h"
#include "core/language.h"

#include <switch.h>
#include <sys/stat.h>
#include <cstring>

namespace radical::platform {

double now() {
    static const u64 start = armGetSystemTick();
    return double(armTicksToNs(armGetSystemTick() - start)) * 1e-9;
}

double process_age_ms() { return -1; }

void sleep_until(double deadline) {
    for (;;) {
        const double left = deadline - now();
        if (!(left > 0)) return;
        svcSleepThread(static_cast<s64>(left > 1 ? 1000000000 : left * 1e9));
    }
}

void wait_for_events(int ms) {
    if (ms > 0) svcSleepThread(s64(ms) * 1000000);
}

ProcessMemory process_memory() {
    ProcessMemory mem;
    u64 used;
    if (R_SUCCEEDED(svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0)))
        mem.private_bytes = used;
    return mem;
}
std::string process_memory_error() { return {}; }
int64_t c_heap_free_bytes() { return -1; }

bool make_dir(const std::string& path) {
    if (mkdir(path.c_str(), 0777) == 0) return true;
    struct stat st {};
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

void display_modes(std::vector<DisplayMode>& modes, DisplayMode& current) {
    current = {1280, 720, 60};
    modes = {current};
}
bool window_client_limit(int& width, int& height) {
    width = 1280;
    height = 720;
    return true;
}
bool fixed_display() { return true; }

int32_t system_language() {
    u64 code = 0;
    if (R_SUCCEEDED(setInitialize())) {
        if (R_FAILED(setGetSystemLanguage(&code))) code = 0;
        setExit();
    }
    char locale[9] = {};
    std::memcpy(locale, &code, sizeof code);
    auto lang = language::from_posix_locale(locale);
    return language::resolve_system_language(lang == language::Unknown ? language::English : lang);
}

const char* target() { return "switch"; }

}  // namespace radical::platform
