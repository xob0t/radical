// The platform layer on Windows; see platform.h.
#include "core/platform.h"

#include "core/language.h"

#include <windows.h>
#include <psapi.h>

#include <cstdio>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace radical::platform {

namespace {

struct Clock {
    LARGE_INTEGER freq, start;
    HANDLE timer = nullptr;
    Clock() {
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&start);
        timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!timer) {
            timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
            timeBeginPeriod(1);
        }
    }
};

Clock& clock() {
    static Clock c;
    return c;
}

DWORD g_memory_error = 0;

}  // namespace

double now() {
    Clock& c = clock();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart - c.start.QuadPart) / double(c.freq.QuadPart);
}

double process_age_ms() {
    FILETIME created, exited, kernel, user, now;
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return -1;
    GetSystemTimePreciseAsFileTime(&now);
    auto ticks = [](const FILETIME& f) { return (uint64_t(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
    return double(ticks(now) - ticks(created)) / 1e4;
}

void sleep_until(double deadline) {
    Clock& c = clock();
    for (;;) {
        double left = deadline - now();
        if (left <= 0) return;
        if (left > 0.0015) {
            // Waitable timer to ~0.5 ms before, then spin: Sleep alone overshoots by a tick.
            double coarse = left - 0.001;
            if (c.timer) {
                LARGE_INTEGER due;
                due.QuadPart = -LONGLONG(coarse * 1e7);  // relative, 100 ns units
                if (SetWaitableTimer(c.timer, &due, 0, nullptr, nullptr, FALSE)) {
                    WaitForSingleObject(c.timer, INFINITE);
                    continue;
                }
            }
            Sleep(DWORD(coarse * 1000));
        } else {
            YieldProcessor();
        }
    }
}

int32_t system_language() { return int32_t(language::from_windows_langid(GetUserDefaultUILanguage())); }

void wait_for_events(int ms) { MsgWaitForMultipleObjects(0, nullptr, FALSE, DWORD(ms), QS_ALLINPUT); }

ProcessMemory process_memory() {
    ProcessMemory m;
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof pmc;
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof pmc)) {
        m.private_bytes = int64_t(pmc.PrivateUsage);
        m.working_set = int64_t(pmc.WorkingSetSize);
        g_memory_error = 0;
    } else {
        g_memory_error = GetLastError();
    }
    return m;
}

std::string process_memory_error() {
    if (!g_memory_error) return std::string();
    char buf[64];
    std::snprintf(buf, sizeof buf, "GetProcessMemoryInfo failed (%lu)", g_memory_error);
    return buf;
}

bool make_dir(const std::string& path) {
    if (CreateDirectoryA(path.c_str(), nullptr)) return true;
    DWORD a = GetFileAttributesA(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

void display_modes(std::vector<DisplayMode>& modes, DisplayMode& current) {
    DEVMODEW dm = {};
    dm.dmSize = sizeof dm;
    for (DWORD i = 0; EnumDisplaySettingsW(nullptr, i, &dm); i++) {
        if (dm.dmBitsPerPel != 32 && dm.dmBitsPerPel != 0) continue;
        modes.push_back({int(dm.dmPelsWidth), int(dm.dmPelsHeight), uint32_t(dm.dmDisplayFrequency)});
    }
    if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm))
        current = {int(dm.dmPelsWidth), int(dm.dmPelsHeight), uint32_t(dm.dmDisplayFrequency)};
}

bool window_client_limit(int& max_w, int& max_h) {
    RECT work;
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) return false;
    RECT frame = {0, 0, 0, 0};
    AdjustWindowRect(&frame, WS_OVERLAPPEDWINDOW, FALSE);
    max_w = (work.right - work.left) - (frame.right - frame.left);
    max_h = (work.bottom - work.top) - (frame.bottom - frame.top);
    return true;
}

const char* target() { return "pc"; }

}  // namespace radical::platform
