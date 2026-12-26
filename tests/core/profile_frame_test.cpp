// Unit tests of core/profile.h (init-order independence, thread filtering, and per-frame boundaries)
// and platform_win32_dir.h (UTF-8 directory creation via CreateDirectoryW / GetFileAttributesW).
// The clock is this file's: platform::now is defined here and moved by hand.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include "core/profile.h"
#ifdef _WIN32
#include "core/platform_win32_dir.h"
#undef near
#undef far
#endif

namespace radical::platform {
namespace {
double g_now = 100.0;
}
double now() { return g_now; }
double process_age_ms() { return g_now * 1000.0; }
}  // namespace radical::platform

namespace {

int g_failed = 0, g_passed = 0;

void expect(bool ok, const std::string& what) {
    if (ok) {
        g_passed++;
    } else {
        g_failed++;
        std::printf("FAILED: %s\n", what.c_str());
    }
}

void set_env(const char* k, const char* v) {
#ifdef _WIN32
    _putenv_s(k, v ? v : "");
#else
    if (v && *v) setenv(k, v, 1);
    else unsetenv(k);
#endif
}

void advance_ms(double ms) { radical::platform::g_now += ms / 1000.0; }

bool near(double a, double b) { return std::fabs(a - b) < 1e-6; }

#ifdef _WIN32
void test_utf8_make_dir() {
    wchar_t temp_dir[MAX_PATH] = {};
    const DWORD n = GetTempPathW(MAX_PATH, temp_dir);
    expect(n > 0 && n < MAX_PATH, "GetTempPathW succeeded");
    if (n == 0 || n >= MAX_PATH) return;

    // Multi-byte UTF-8 directory name: "radical_utf8_café_テスト_<pid>"
    const DWORD pid = GetCurrentProcessId();
    const std::wstring wide_sub = std::wstring(temp_dir) + L"radical_utf8_caf\u00E9_\u30C6\u30B9\u30C8_" +
                                  std::to_wstring(pid);
    const int u8_len = WideCharToMultiByte(CP_UTF8, 0, wide_sub.c_str(), -1, nullptr, 0, nullptr, nullptr);
    expect(u8_len > 0, "WideCharToMultiByte length");
    std::string utf8_sub(static_cast<size_t>(u8_len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide_sub.c_str(), -1, utf8_sub.data(), u8_len, nullptr, nullptr);

    RemoveDirectoryW(wide_sub.c_str());  // clean any leftover from a prior interrupted run
    expect(!radical::platform::detail::make_dir_utf8(""), "make_dir_utf8(\"\") returns false");
    expect(radical::platform::detail::make_dir_utf8(utf8_sub), "make_dir_utf8 creates UTF-8 directory");

    const DWORD attrs = GetFileAttributesW(wide_sub.c_str());
    expect(attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0,
           "UTF-8 directory exists on disk with exact UTF-16 name");
    expect(radical::platform::detail::make_dir_utf8(utf8_sub),
           "make_dir_utf8 returns true when UTF-8 directory already exists");

    // A regular file at the path is not a directory -> must return false.
    const std::wstring wide_file = wide_sub + L"\\f\u00E9.txt";
    HANDLE h = CreateFileW(wide_file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    expect(h != INVALID_HANDLE_VALUE, "created test file inside UTF-8 directory");
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    const std::string utf8_file = utf8_sub + "\\f\xC3\xA9.txt";
    expect(!radical::platform::detail::make_dir_utf8(utf8_file), "make_dir_utf8 returns false for an existing file");

    DeleteFileW(wide_file.c_str());
    expect(RemoveDirectoryW(wide_sub.c_str()) != 0, "cleaned up UTF-8 directory");
}
#endif

}  // namespace

int main() {
    namespace profile = radical::profile;

    // 1. Calling enabled() before set_main_thread() must not permanently cache false across a later setenv().
    set_env("RADICAL_PROFILE", "");
    expect(!profile::enabled(), "enabled() is false when RADICAL_PROFILE is unset");
    set_env("RADICAL_PROFILE", "1");
    expect(profile::enabled(), "enabled() sees RADICAL_PROFILE=1 set after an earlier call");

    // 2. set_main_thread() with profiling OFF still records the main thread so excluding() filters by thread.
    set_env("RADICAL_PROFILE", "0");
    profile::set_main_thread();
    expect(!profile::enabled(), "enabled() is false after set_main_thread() with RADICAL_PROFILE=0");
    profile::frame_begin();
    {
        profile::Excluded main_excl;
        expect(profile::excluding(), "excluding() is true on main thread even with profiling off");
        bool worker_saw_excluding = true;
        std::thread worker([&] { worker_saw_excluding = profile::excluding(); });
        worker.join();
        expect(!worker_saw_excluding, "excluding() is false on a worker thread while main thread is excluded");
        advance_ms(5);
    }
    expect(!profile::excluding(), "excluding() returns false after Excluded closes");
    expect(near(profile::frame_excluded_seconds() * 1000.0, 5.0),
           "Excluded on main thread records time with profiling off");
    {
        // An Excluded scope on a worker thread must not affect main-thread excluding() or frame_excluded_seconds().
        bool worker_saw_excluding = true;
        std::thread worker([&] {
            profile::Excluded w_excl;
            worker_saw_excluding = profile::excluding();
        });
        worker.join();
        expect(!worker_saw_excluding, "Excluded on a worker thread does not set excluding()");
        expect(near(profile::frame_excluded_seconds() * 1000.0, 5.0),
               "Excluded on a worker thread does not add to frame_excluded_seconds()");
    }

    // 3. Re-enable profiling via set_main_thread() and verify frame boundaries and worker-thread scope filtering.
    radical::platform::g_now = 200.0;
    set_env("RADICAL_PROFILE", "1");
    profile::set_main_thread();
    expect(profile::enabled(), "enabled() is true after set_main_thread() with RADICAL_PROFILE=1");
    profile::Counter* render = profile::counter("render");
    profile::Counter* draw = profile::counter("draw");
    profile::Counter* readback = profile::counter("readback");
    profile::Counter* between = profile::counter("between frames");
    profile::Counter* worker_c = profile::counter("worker");

    // A scope on a worker thread counts nothing.
    {
        std::thread worker([&] {
            profile::Scope s(worker_c);
        });
        worker.join();
        expect(worker_c->calls.load() == 0, "Scope on a worker thread is not timed");
    }

    // A scope between frames counts in neither.
    {
        profile::Scope timed(between);
        advance_ms(7);
    }

    // A frame of 50 ms: 10 of the game's in scopes, 40 of screenshots (30 untimed, 10 in a scope of their own).
    profile::frame_begin();
    const double start = radical::platform::now();
    {
        profile::Scope r(render);
        advance_ms(5);
        {
            profile::Scope d(draw);
            advance_ms(2);
        }
        {
            profile::Excluded shots;
            expect(profile::excluding(), "an Excluded scope is open");
            advance_ms(30);
            profile::Scope rb(readback);
            advance_ms(10);
        }
        expect(!profile::excluding(), "the Excluded scope is closed");
        advance_ms(3);
    }
    const double work_ms = ((radical::platform::now() - start) - profile::frame_excluded_seconds()) * 1000.0;
    expect(near(profile::frame_excluded_seconds() * 1000.0, 40.0),
           "the frame's excluded time is the screenshots' (" + std::to_string(profile::frame_excluded_seconds() * 1000.0) +
               " ms)");
    expect(near(work_ms, 10.0), "the frame's work leaves the screenshots out (" + std::to_string(work_ms) + " ms)");
    const double covered = profile::frame_end(1, work_ms);
    expect(near(covered, 10.0), "its timed scopes leave them out too (" + std::to_string(covered) + " ms)");
    expect(work_ms - covered > -1e-6, "time outside the timed scopes isn't negative");
    expect(near(double(render->frame_total_ns) * 1e-6, 10.0) && near(double(render->frame_self_ns) * 1e-6, 8.0),
           "a scope around the screenshots: total and self less them (" + std::to_string(render->frame_total_ns) + ", " +
               std::to_string(render->frame_self_ns) + " ns)");
    expect(near(double(render->total_ns.load()) * 1e-6, 10.0) && near(double(render->self_ns.load()) * 1e-6, 8.0),
           "cumulative total_ns/self_ns also exclude Excluded tooling time (" + std::to_string(render->total_ns.load()) +
               ", " + std::to_string(render->self_ns.load()) + " ns)");
    expect(near(double(draw->frame_self_ns) * 1e-6, 2.0), "a scope beside them keeps its time");
    expect(readback->frame_total_ns == 0 && readback->total_ns.load() == 0,
           "a scope inside them counts nothing in frame or cumulative totals");
    expect(between->frame_total_ns == 0 || between->frame_serial != render->frame_serial,
           "a scope between frames isn't in the frame");

    // The next frame starts clean.
    profile::frame_begin();
    expect(profile::frame_excluded_seconds() == 0, "frame_begin starts the excluded time again");
    advance_ms(1);
    expect(near(profile::frame_end(2, 1.0), 0.0), "a frame with no scopes covers nothing");

#ifdef _WIN32
    test_utf8_make_dir();
#endif

    std::printf("profile_frame: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
