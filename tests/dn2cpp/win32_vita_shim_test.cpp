// Host unit tests for the PS Vita Win32 shim (runtime/dn2cpp/dn2cpp_win32_vita_shim.cpp compiled with
// RADICAL_WIN32_SHIM_HOST_TEST) and Windows command-line quoting (format_windows_command_line).
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "dn2cpp/win32_shim_logic.h"

namespace radical_vita_shim_host_test {
int32_t GetLastError();
void SetLastError(int32_t err);
int32_t CloseHandle(intptr_t handle);
int32_t ReadFile(intptr_t handle, void* buffer, int32_t num_bytes, void* bytes_read, void* overlapped);
int32_t WriteFile(intptr_t handle, void* buffer, int32_t num_bytes, void* bytes_written, void* overlapped);
int32_t FlushFileBuffers(intptr_t handle);
int32_t GetFileType(intptr_t handle);
int32_t GetFileInformationByHandleEx(intptr_t handle, int32_t info_class, void* info, uint32_t buf_size);
int32_t NtQueryInformationFile(intptr_t handle, void* io_status, void* file_info, uint32_t length, uint32_t info_class);
intptr_t CreateMutexExW(intptr_t mutex_attrs, void* name, uint32_t flags, uint32_t desired_access);
int32_t ReleaseMutex(intptr_t handle);
uint32_t ExpandEnvironmentStringsW(void* src, void* dst, uint32_t dst_size);
uint32_t GetDynamicTimeZoneInformation(void* tz_info);
}  // namespace radical_vita_shim_host_test

namespace shim = radical_vita_shim_host_test;
namespace ws = radical::win32shim;

namespace {

int failed = 0;

void expect(bool cond, const std::string& msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg.c_str());
        ++failed;
    }
}

template <class A, class B>
void expect_eq(const A& got, const B& want, const std::string& msg) {
    if (!(got == want)) {
        std::fprintf(stderr, "FAIL: %s: got %lld, want %lld\n", msg.c_str(), static_cast<long long>(got),
                     static_cast<long long>(want));
        ++failed;
    }
}

void expect_str(const std::string& got, const std::string& want, const std::string& msg) {
    if (got != want) {
        std::fprintf(stderr, "FAIL: %s: got [%s], want [%s]\n", msg.c_str(), got.c_str(), want.c_str());
        ++failed;
    }
}

// Reference Windows CommandLineToArgvW parser (post-argv[0] rules, matching CoreLib's SegmentCommandLine)
// to verify round-trip fidelity of format_windows_command_line().
std::vector<std::string> parse_win_cmdline(const std::string& cmd) {
    std::vector<std::string> out;
    size_t i = 0;
    const size_t n = cmd.size();
    while (i < n) {
        while (i < n && (cmd[i] == ' ' || cmd[i] == '\t')) ++i;
        if (i >= n) break;
        std::string arg;
        bool in_quotes = false;
        while (i < n) {
            if (!in_quotes && (cmd[i] == ' ' || cmd[i] == '\t')) break;
            if (cmd[i] == '\\') {
                size_t bs = 0;
                while (i < n && cmd[i] == '\\') {
                    ++bs;
                    ++i;
                }
                if (i < n && cmd[i] == '"') {
                    arg.append(bs / 2, '\\');
                    if (bs % 2 == 1) {
                        arg.push_back('"');
                    } else {
                        in_quotes = !in_quotes;
                    }
                    ++i;
                } else {
                    arg.append(bs, '\\');
                }
            } else if (cmd[i] == '"') {
                in_quotes = !in_quotes;
                ++i;
            } else {
                arg.push_back(cmd[i]);
                ++i;
            }
        }
        out.push_back(std::move(arg));
    }
    return out;
}

void test_command_line_quoting() {
    expect_str(ws::format_windows_command_line(0, nullptr), "", "argc 0");

    {
        const char* argv[] = {"radical", "-mrb-diag", "-mrb-route", "Menu@600;Level 1-1@650"};
        const std::string cmd = ws::format_windows_command_line(4, argv);
        expect_str(cmd, "radical -mrb-diag -mrb-route \"Menu@600;Level 1-1@650\"", "basic spaces");
        auto parsed = parse_win_cmdline(cmd);
        expect_eq(parsed.size(), 4u, "basic round-trip count");
        for (size_t i = 0; i < 4 && i < parsed.size(); ++i) expect_str(parsed[i], argv[i], "basic round-trip");
    }

    {
        // Empty args, embedded quotes, backslashes before quotes, trailing backslashes, tabs.
        const char* argv[] = {
            "app",
            "",
            "has space",
            "tab\there",
            "a\"b",
            "a\\\"b",
            "a\\\\\"b",
            "C:\\plain\\trail\\",
            "C:\\dir with space\\",
            "C:\\dir with space\\\\",
            "  leading and trailing  ",
            nullptr,
        };
        const int argc = static_cast<int>(sizeof(argv) / sizeof(argv[0]));
        const std::string cmd = ws::format_windows_command_line(argc, argv);
        auto parsed = parse_win_cmdline(cmd);
        expect_eq(parsed.size(), static_cast<size_t>(argc), "complex round-trip count");
        for (int i = 0; i < argc && static_cast<size_t>(i) < parsed.size(); ++i) {
            const std::string want = argv[i] ? argv[i] : "";
            expect_str(parsed[static_cast<size_t>(i)], want, "complex round-trip[" + std::to_string(i) + "]");
        }
    }
}

void test_mutex_handles_and_file_rejection() {
    constexpr int32_t kErrSuccess = 0;
    constexpr int32_t kErrInvalidHandle = 6;
    constexpr int32_t kStatusInvalidHandle = static_cast<int32_t>(0xC0000008u);
    constexpr intptr_t kMutexBase = 0x7E000000;
    constexpr intptr_t kDirBase = 0x7F000000;

    intptr_t h1 = shim::CreateMutexExW(0, nullptr, 0, 0);
    expect_eq(shim::GetLastError(), kErrSuccess, "CreateMutexExW err");
    expect(h1 >= kMutexBase && h1 < kDirBase, "h1 in mutex range");

    intptr_t h2 = shim::CreateMutexExW(0, nullptr, 0, 0);
    expect(h2 >= kMutexBase && h2 < kDirBase && h2 != h1, "h2 distinct in mutex range");

    // ReleaseMutex succeeds on live mutex, fails on invalid handles.
    expect_eq(shim::ReleaseMutex(h1), 1, "ReleaseMutex live h1");
    expect_eq(shim::GetLastError(), kErrSuccess, "ReleaseMutex live err");
    expect_eq(shim::ReleaseMutex(0), 0, "ReleaseMutex 0");
    expect_eq(shim::GetLastError(), kErrInvalidHandle, "ReleaseMutex 0 err");
    expect_eq(shim::ReleaseMutex(-1), 0, "ReleaseMutex -1");
    expect_eq(shim::GetLastError(), kErrInvalidHandle, "ReleaseMutex -1 err");

    // File helpers must reject live mutex handles cleanly with ERROR_INVALID_HANDLE / STATUS_INVALID_HANDLE.
    uint8_t buf[16]{};
    int32_t io_bytes = 0;
    uint8_t file_info[64]{};
    uint8_t iosb[32]{};
    expect_eq(shim::ReadFile(h1, buf, sizeof(buf), &io_bytes, nullptr), 0, "ReadFile live mutex");
    expect_eq(shim::GetLastError(), kErrInvalidHandle, "ReadFile live mutex err");
    expect_eq(shim::WriteFile(h1, buf, sizeof(buf), &io_bytes, nullptr), 0, "WriteFile live mutex");
    expect_eq(shim::GetLastError(), kErrInvalidHandle, "WriteFile live mutex err");
    expect_eq(shim::FlushFileBuffers(h1), 0, "FlushFileBuffers live mutex");
    expect_eq(shim::GetLastError(), kErrInvalidHandle, "FlushFileBuffers live mutex err");
    expect_eq(shim::GetFileType(h1), 0, "GetFileType live mutex");
    expect_eq(shim::GetLastError(), kErrInvalidHandle, "GetFileType live mutex err");
    expect_eq(shim::GetFileInformationByHandleEx(h1, 1, file_info, sizeof(file_info)), 0, "GetFileInfo(1) live mutex");
    expect_eq(shim::GetLastError(), kErrInvalidHandle, "GetFileInfo(1) live mutex err");
    expect_eq(shim::GetFileInformationByHandleEx(h1, 99, file_info, sizeof(file_info)), 0,
              "GetFileInfo(99) live mutex");
    expect_eq(shim::GetLastError(), kErrInvalidHandle, "GetFileInfo(99) live mutex err");
    expect_eq(shim::NtQueryInformationFile(h1, iosb, file_info, sizeof(file_info), 16), kStatusInvalidHandle,
              "NtQueryInformationFile live mutex");

    // First CloseHandle succeeds; double-close must fail with ERROR_INVALID_HANDLE (and never touch fd table).
    expect_eq(shim::CloseHandle(h1), 1, "CloseHandle h1 first");
    expect_eq(shim::GetLastError(), kErrSuccess, "CloseHandle h1 first err");
    expect_eq(shim::CloseHandle(h1), 0, "CloseHandle h1 double-close");
    expect_eq(shim::GetLastError(), kErrInvalidHandle, "CloseHandle h1 double-close err");
    expect_eq(shim::ReleaseMutex(h1), 0, "ReleaseMutex closed h1");
    expect_eq(shim::GetLastError(), kErrInvalidHandle, "ReleaseMutex closed h1 err");

    // File helpers must also reject already-closed and unallocated handles in the mutex range.
    expect_eq(shim::ReadFile(h1, buf, sizeof(buf), &io_bytes, nullptr), 0, "ReadFile closed mutex");
    expect_eq(shim::GetLastError(), kErrInvalidHandle, "ReadFile closed mutex err");
    expect_eq(shim::GetFileType(h1), 0, "GetFileType closed mutex");
    expect_eq(shim::GetLastError(), kErrInvalidHandle, "GetFileType closed mutex err");
    expect_eq(shim::GetFileInformationByHandleEx(h1, 1, file_info, sizeof(file_info)), 0,
              "GetFileInfo(1) closed mutex");
    expect_eq(shim::GetLastError(), kErrInvalidHandle, "GetFileInfo(1) closed mutex err");
    expect_eq(shim::NtQueryInformationFile(h1, iosb, file_info, sizeof(file_info), 16), kStatusInvalidHandle,
              "NtQueryInformationFile closed mutex");

    const intptr_t unalloc_mutex = kMutexBase + 0x12345;
    expect_eq(shim::CloseHandle(unalloc_mutex), 0, "CloseHandle unallocated mutex-range");
    expect_eq(shim::GetLastError(), kErrInvalidHandle, "CloseHandle unallocated mutex-range err");

    // Clean up h2.
    expect_eq(shim::CloseHandle(h2), 1, "CloseHandle h2");
    expect_eq(shim::GetLastError(), kErrSuccess, "CloseHandle h2 err");
}

void test_expand_environment_strings() {
    constexpr int32_t kErrSuccess = 0;
    constexpr int32_t kErrInvalidParam = 87;

    expect_eq(shim::ExpandEnvironmentStringsW(nullptr, nullptr, 0), 0u, "ExpandEnv null src");
    expect_eq(shim::GetLastError(), kErrInvalidParam, "ExpandEnv null src err");

    const uint16_t src[] = {'%', 'T', 'E', 'M', 'P', '%', '/', 'a', 0};
    constexpr uint32_t kNeeded = 9;

    // Query required length.
    expect_eq(shim::ExpandEnvironmentStringsW(const_cast<uint16_t*>(src), nullptr, 0), kNeeded, "ExpandEnv query");
    expect_eq(shim::GetLastError(), kErrSuccess, "ExpandEnv query err");

    // Undersized buffer writes NUL and reports needed count.
    uint16_t small[4] = {'X', 'Y', 'Z', 'W'};
    expect_eq(shim::ExpandEnvironmentStringsW(const_cast<uint16_t*>(src), small, 4), kNeeded, "ExpandEnv small");
    expect_eq(small[0], 0u, "ExpandEnv small NUL");

    // Exact buffer copies whole string.
    uint16_t exact[kNeeded]{};
    expect_eq(shim::ExpandEnvironmentStringsW(const_cast<uint16_t*>(src), exact, kNeeded), kNeeded, "ExpandEnv exact");
    expect(std::memcmp(exact, src, sizeof(src)) == 0, "ExpandEnv exact content");

    // Overlapping dst == src + 1 exercises std::memmove safety.
    uint16_t overlap[12] = {'A', 'B', 'C', 'D', 'E', 0, 'x', 'x', 'x', 'x', 'x', 'x'};
    expect_eq(shim::ExpandEnvironmentStringsW(overlap, overlap + 1, 11), 6u, "ExpandEnv overlap shift");
    const uint16_t want_overlap[] = {'A', 'B', 'C', 'D', 'E', 0};
    expect(std::memcmp(overlap + 1, want_overlap, sizeof(want_overlap)) == 0, "ExpandEnv overlap content");
}

void test_dynamic_time_zone_info() {
    constexpr int32_t kErrSuccess = 0;
    constexpr int32_t kErrInvalidParam = 87;

    expect_eq(shim::GetDynamicTimeZoneInformation(nullptr), 0xFFFFFFFFu, "GetDynTZ null");
    expect_eq(shim::GetLastError(), kErrInvalidParam, "GetDynTZ null err");

    struct DynTz {
        int32_t bias;
        uint16_t standard_name[32];
        uint16_t standard_date[8];
        int32_t standard_bias;
        uint16_t daylight_name[32];
        uint16_t daylight_date[8];
        int32_t daylight_bias;
        uint16_t time_zone_key_name[128];
        uint8_t dynamic_daylight_time_disabled;
        uint8_t pad[3];
    };
    static_assert(sizeof(DynTz) == 432, "DynTz layout size");

    DynTz tz;
    std::memset(&tz, 0xCC, sizeof(tz));
    expect_eq(shim::GetDynamicTimeZoneInformation(&tz), 0u, "GetDynTZ return TIME_ZONE_ID_UNKNOWN");
    expect_eq(shim::GetLastError(), kErrSuccess, "GetDynTZ err");
    expect_eq(tz.bias, 0, "GetDynTZ bias");
    expect_eq(tz.standard_bias, 0, "GetDynTZ standard_bias");
    expect_eq(tz.daylight_bias, 0, "GetDynTZ daylight_bias");
    expect_eq(tz.dynamic_daylight_time_disabled, 1u, "GetDynTZ DST disabled");
    expect(tz.standard_name[0] == 'U' && tz.standard_name[1] == 'T' && tz.standard_name[2] == 'C' &&
               tz.standard_name[3] == 0,
           "GetDynTZ standard_name UTC");
    expect(tz.time_zone_key_name[0] == 'U' && tz.time_zone_key_name[1] == 'T' && tz.time_zone_key_name[2] == 'C' &&
               tz.time_zone_key_name[3] == 0,
           "GetDynTZ key_name UTC");
}

}  // namespace

int main() {
    test_command_line_quoting();
    test_mutex_handles_and_file_rejection();
    test_expand_environment_strings();
    test_dynamic_time_zone_info();
    if (failed) {
        std::fprintf(stderr, "%d win32_vita_shim test(s) failed\n", failed);
        return 1;
    }
    return 0;
}
