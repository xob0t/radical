// Host unit tests for the PS Vita Win32 shim (runtime/dn2cpp/dn2cpp_win32_vita_shim.cpp compiled with
// RADICAL_WIN32_SHIM_HOST_TEST) and Windows command-line quoting (format_windows_command_line).
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "dn2cpp/win32_shim_logic.h"

namespace radical_vita_shim_host_test {
int32_t GetLastError();
void SetLastError(int32_t err);
uint32_t GetCurrentProcessId();
uint32_t GetCurrentThreadId();
intptr_t GetCurrentProcess();
intptr_t GetCurrentThread();
int32_t IsDebuggerPresent();
void OutputDebugStringW(void* lpOutputString);
void OutputDebugStringA(void* lpOutputString);
void CoTaskMemFree(intptr_t mem);
uint32_t GetSystemDirectoryW(void* buffer, uint32_t size);
uint32_t GetFullPathNameW(void* file_name, uint32_t buffer_len, void* buffer, intptr_t file_part);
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
void* _aligned_malloc(uintptr_t size, uintptr_t alignment);
void _aligned_free(void* ptr);
int32_t CopyFileExW(void* existing_file, void* new_file, intptr_t progress_routine, intptr_t data, void* cancel,
                    int32_t copy_flags);
int32_t SetFileAttributesW(void* file_name, int32_t file_attributes);
int32_t GetComputerNameW(void* buffer, void* size);
intptr_t LoadLibraryExW(void* file_name, intptr_t file, int32_t flags);
uint8_t GetUserNameExW(int32_t name_format, void* name_buffer, void* size);
uint32_t ConvertInterfaceLuidToIndex(void* interface_luid, void* interface_index);
uint32_t ConvertInterfaceNameToLuidW(void* interface_name, void* interface_luid);
uint32_t BCryptOpenAlgorithmProvider(void* algorithm, void* alg_id, void* impl, int32_t flags);
uint32_t BCryptCloseAlgorithmProvider(intptr_t algorithm, int32_t flags);
uint32_t BCryptGetProperty(intptr_t obj, void* prop, void* output, int32_t output_len, void* result_len,
                           int32_t flags);
uint32_t BCryptCreateHash(intptr_t algorithm, void* hash_handle, intptr_t hash_object, int32_t hash_object_len,
                          void* secret, int32_t secret_len, int32_t flags);
uint32_t BCryptHashData(intptr_t hash_handle, void* input, int32_t input_len, int32_t flags);
uint32_t BCryptFinishHash(intptr_t hash_handle, void* output, int32_t output_len, int32_t flags);
uint32_t BCryptDestroyHash(intptr_t hash_handle);
uint32_t BCryptHash(uintptr_t algorithm, void* secret, int32_t secret_len, void* input, int32_t input_len,
                    void* output, int32_t output_len);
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

void test_system_directory() {
    // Environment.GetFolderPath(System) pulls in both imports, including the
    // UTF-16 marshaller's cleanup for the other special folders.
    shim::CoTaskMemFree(0);
    void* mem = std::malloc(16);
    expect(mem != nullptr, "task memory allocation");
    shim::CoTaskMemFree(reinterpret_cast<intptr_t>(mem));

    constexpr char16_t path[] = u"ux0:data";
    constexpr uint32_t needed = sizeof(path) / sizeof(path[0]);
    expect_eq(shim::GetSystemDirectoryW(nullptr, 0), needed, "system directory size query");
    expect_eq(shim::GetSystemDirectoryW(nullptr, needed), needed, "null buffer cannot receive the path");
    std::vector<uint16_t> buf(32, 0xbeef);
    expect_eq(shim::GetSystemDirectoryW(buf.data(), 0), needed, "zero capacity");
    expect_eq(shim::GetSystemDirectoryW(buf.data(), needed - 1), needed, "no room for terminator");
    expect(buf == std::vector<uint16_t>(32, 0xbeef), "short buffer untouched");
    expect_eq(shim::GetSystemDirectoryW(buf.data(), needed), needed - 1, "exact fit excludes terminator");
    expect(std::memcmp(buf.data(), path, sizeof(path)) == 0, "NUL-terminated UTF-16 system directory");
    expect_eq(buf[needed], 0xbeef, "exact fit guard");

    // CoreLib starts with a 32-character buffer. The device path must also
    // survive the shim's Windows-to-Vita path normalization.
    buf[0] = 0;
    expect_eq(shim::GetSystemDirectoryW(buf.data(), 32), needed - 1, "CoreLib buffer");
    expect_eq(buf[needed], 0xbeef, "oversized buffer guard");
    uint16_t full[32] = {};
    expect_eq(shim::GetFullPathNameW(buf.data(), 32, full, 0), needed - 1, "system directory full path length");
    expect(std::memcmp(full, path, sizeof(path)) == 0, "system directory is absolute");
}

void test_aligned_and_system_shims() {
    constexpr int32_t kErrSuccess = 0;
    constexpr int32_t kErrPathNotFound = 3;
    constexpr int32_t kErrNotSupported = 50;
    constexpr int32_t kErrInvalidParam = 87;
    constexpr int32_t kErrBufferOverflow = 111;
    constexpr int32_t kErrModNotFound = 126;
    constexpr int32_t kErrMoreData = 234;

    // _aligned_malloc / _aligned_free
    expect(shim::_aligned_malloc(64, 0) == nullptr, "_aligned_malloc align 0");
    expect_eq(shim::GetLastError(), kErrInvalidParam, "_aligned_malloc align 0 err");
    expect(shim::_aligned_malloc(64, 24) == nullptr, "_aligned_malloc non-pow2");
    expect_eq(shim::GetLastError(), kErrInvalidParam, "_aligned_malloc non-pow2 err");
    void* p = shim::_aligned_malloc(128, 64);
    expect(p != nullptr, "_aligned_malloc 64-byte aligned");
    expect_eq(reinterpret_cast<uintptr_t>(p) % 64u, 0u, "_aligned_malloc alignment");
    expect_eq(shim::GetLastError(), kErrSuccess, "_aligned_malloc err");
    shim::_aligned_free(p);
    shim::_aligned_free(nullptr);

    // CopyFileExW & SetFileAttributesW path validation on host
    expect_eq(shim::CopyFileExW(nullptr, nullptr, 0, 0, nullptr, 0), 0, "CopyFileExW null");
    expect_eq(shim::GetLastError(), kErrPathNotFound, "CopyFileExW null err");
    expect_eq(shim::SetFileAttributesW(nullptr, 0), 0, "SetFileAttributesW null");
    expect_eq(shim::GetLastError(), kErrInvalidParam, "SetFileAttributesW null err");
    const uint16_t empty_wstr[] = {0};
    expect_eq(shim::SetFileAttributesW(const_cast<uint16_t*>(empty_wstr), 0), 0, "SetFileAttributesW empty");
    expect_eq(shim::GetLastError(), kErrPathNotFound, "SetFileAttributesW empty err");
    const uint16_t sample_path[] = {'u', 'x', '0', ':', 's', 'a', 'v', 'e', '.', 'd', 'a', 't', 0};
    expect_eq(shim::SetFileAttributesW(const_cast<uint16_t*>(sample_path), 0x80), 0, "SetFileAttributesW valid host");
    expect_eq(shim::GetLastError(), kErrNotSupported, "SetFileAttributesW valid host err");

    // GetComputerNameW
    expect_eq(shim::GetComputerNameW(nullptr, nullptr), 0, "GetComputerNameW null size");
    expect_eq(shim::GetLastError(), kErrInvalidParam, "GetComputerNameW null size err");
    uint16_t comp[16]{};
    uint32_t comp_sz = 4;
    expect_eq(shim::GetComputerNameW(comp, &comp_sz), 0, "GetComputerNameW small");
    expect_eq(comp_sz, 7u, "GetComputerNameW needed");
    expect_eq(shim::GetLastError(), kErrBufferOverflow, "GetComputerNameW small err");
    expect_eq(shim::GetComputerNameW(comp, &comp_sz), 1, "GetComputerNameW ok");
    expect_eq(comp_sz, 6u, "GetComputerNameW len");
    expect(comp[0] == 'P' && comp[5] == 'A' && comp[6] == 0, "GetComputerNameW PSVITA");

    // LoadLibraryExW
    expect_eq(shim::LoadLibraryExW(nullptr, 0, 0), 0, "LoadLibraryExW fail");
    expect_eq(shim::GetLastError(), kErrModNotFound, "LoadLibraryExW err");

    // GetUserNameExW
    expect_eq(shim::GetUserNameExW(2, nullptr, nullptr), 0u, "GetUserNameExW null size");
    expect_eq(shim::GetLastError(), kErrInvalidParam, "GetUserNameExW null size err");
    uint16_t user[16]{};
    uint32_t user_sz = 2;
    expect_eq(shim::GetUserNameExW(2, user, &user_sz), 0u, "GetUserNameExW small");
    expect_eq(user_sz, 5u, "GetUserNameExW needed");
    expect_eq(shim::GetLastError(), kErrMoreData, "GetUserNameExW small err");
    expect_eq(shim::GetUserNameExW(2, user, &user_sz), 1u, "GetUserNameExW ok");
    expect_eq(user_sz, 4u, "GetUserNameExW len");
    expect(user[0] == 'v' && user[3] == 'a' && user[4] == 0, "GetUserNameExW vita");

    // IpHlpApi interface helpers
    uint32_t idx = 99;
    expect_eq(shim::ConvertInterfaceLuidToIndex(nullptr, &idx), static_cast<uint32_t>(kErrNotSupported),
              "ConvertInterfaceLuidToIndex");
    expect_eq(idx, 0u, "ConvertInterfaceLuidToIndex zeroed");
    uint64_t luid = 99;
    expect_eq(shim::ConvertInterfaceNameToLuidW(nullptr, &luid), static_cast<uint32_t>(kErrNotSupported),
              "ConvertInterfaceNameToLuidW");
    expect_eq(luid, 0u, "ConvertInterfaceNameToLuidW zeroed");
}

std::string to_hex(const uint8_t* data, size_t n) {
    static const char kHex[] = "0123456789abcdef";
    std::string out(n * 2, '0');
    for (size_t i = 0; i < n; ++i) {
        out[2 * i] = kHex[data[i] >> 4];
        out[2 * i + 1] = kHex[data[i] & 0xF];
    }
    return out;
}

void test_bcrypt_hashing() {
    constexpr uint32_t kStatusSuccess = 0;
    constexpr uint32_t kStatusInvalidHandle = 0xC0000008u;
    constexpr uint32_t kStatusInvalidParam = 0xC000000Du;
    constexpr uint32_t kStatusBufferTooSmall = 0xC0000023u;
    constexpr uint32_t kStatusNotSupported = 0xC00000BBu;
    constexpr int32_t kReusable = 0x20;
    const uint16_t kSha256[] = {'S', 'H', 'A', '2', '5', '6', 0};
    const uint16_t kSha1[] = {'S', 'H', 'A', '1', 0};
    const uint16_t kMd5[] = {'M', 'D', '5', 0};
    const uint16_t kUnknown[] = {'S', 'H', 'A', '9', '9', '9', 0};
    const uint16_t kPropDigestLen[] = {'H', 'a', 's', 'h', 'D', 'i', 'g', 'e', 's', 't', 'L', 'e', 'n', 'g', 't', 'h', 0};

    // Unknown algorithm rejected.
    intptr_t bad_alg = 123;
    expect_eq(shim::BCryptOpenAlgorithmProvider(&bad_alg, const_cast<uint16_t*>(kUnknown), nullptr, 0),
              kStatusNotSupported, "BCrypt unknown alg");
    expect_eq(bad_alg, 0, "BCrypt unknown alg zeroed");

    // SHA-256("abc") via provider + streaming hash + reusable hash.
    intptr_t alg = 0;
    expect_eq(shim::BCryptOpenAlgorithmProvider(&alg, const_cast<uint16_t*>(kSha256), nullptr, kReusable),
              kStatusSuccess, "BCrypt open SHA256");
    uint32_t dlen = 0;
    int32_t res_len = 0;
    expect_eq(shim::BCryptGetProperty(alg, const_cast<uint16_t*>(kPropDigestLen), &dlen, 4, &res_len, 0),
              kStatusSuccess, "BCrypt HashDigestLength");
    expect_eq(dlen, 32u, "SHA256 digest len");
    expect_eq(res_len, 4, "SHA256 prop result len");

    intptr_t h = 0;
    expect_eq(shim::BCryptCreateHash(alg, &h, 0, 0, nullptr, 0, kReusable), kStatusSuccess, "BCrypt create SHA256");
    expect_eq(shim::BCryptHashData(h, const_cast<char*>("ab"), 2, 0), kStatusSuccess, "SHA256 part 1");
    expect_eq(shim::BCryptHashData(h, const_cast<char*>("c"), 1, 0), kStatusSuccess, "SHA256 part 2");
    uint8_t digest[32]{};
    expect_eq(shim::BCryptFinishHash(h, digest, 32, 0), kStatusSuccess, "SHA256 finish");
    expect_str(to_hex(digest, 32), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
               "SHA256('abc')");

    // Reusable hash computes SHA256("") cleanly on second cycle.
    expect_eq(shim::BCryptFinishHash(h, digest, 32, 0), kStatusSuccess, "SHA256 reusable empty");
    expect_str(to_hex(digest, 32), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
               "SHA256('') reusable");
    expect_eq(shim::BCryptDestroyHash(h), kStatusSuccess, "BCryptDestroyHash");
    expect_eq(shim::BCryptCloseAlgorithmProvider(alg, 0), kStatusSuccess, "BCryptCloseAlgorithmProvider");

    // MD5("abc") and SHA1("abc") via pseudo-handles + BCryptHash one-shot.
    uint8_t md5_out[16]{};
    expect_eq(shim::BCryptHash(0x21u, nullptr, 0, const_cast<char*>("abc"), 3, md5_out, 16), kStatusSuccess,
              "BCryptHash MD5");
    expect_str(to_hex(md5_out, 16), "900150983cd24fb0d6963f7d28e17f72", "MD5('abc')");

    uint8_t sha1_out[20]{};
    expect_eq(shim::BCryptHash(0x31u, nullptr, 0, const_cast<char*>("abc"), 3, sha1_out, 20), kStatusSuccess,
              "BCryptHash SHA1");
    expect_str(to_hex(sha1_out, 20), "a9993e364706816aba3e25717850c26c9cd0d89d", "SHA1('abc')");

    // HMAC-SHA256 RFC 4231 Test Case 2: key = "Jefe", data = "what do ya want for nothing?"
    // Windows SDK bcrypt.h pseudo-handles: 0x91 (HMAC-MD5), 0xA1 (HMAC-SHA1), 0xB1 (HMAC-SHA256).
    uint8_t hmac_out[32]{};
    expect_eq(shim::BCryptHash(0x000000B1u, const_cast<char*>("Jefe"), 4,
                               const_cast<char*>("what do ya want for nothing?"), 28, hmac_out, 32),
              kStatusSuccess, "BCryptHash HMAC-SHA256");
    expect_str(to_hex(hmac_out, 32), "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843",
               "HMAC-SHA256 RFC 4231 #2");

    // HMAC-MD5 (0x91) & HMAC-SHA1 (0xA1) RFC 2202 Test Case 2.
    uint8_t hmac_md5[16]{};
    expect_eq(shim::BCryptHash(0x00000091u, const_cast<char*>("Jefe"), 4,
                               const_cast<char*>("what do ya want for nothing?"), 28, hmac_md5, 16),
              kStatusSuccess, "BCryptHash HMAC-MD5");
    expect_str(to_hex(hmac_md5, 16), "750c783e6ab0b503eaa86e310a5db738", "HMAC-MD5 RFC 2202 #2");

    uint8_t hmac_sha1[20]{};
    expect_eq(shim::BCryptHash(0x000000A1u, const_cast<char*>("Jefe"), 4,
                               const_cast<char*>("what do ya want for nothing?"), 28, hmac_sha1, 20),
              kStatusSuccess, "BCryptHash HMAC-SHA1");
    expect_str(to_hex(hmac_sha1, 20), "effcdf6ae5eb2fa2d27416d5f184df9c259a7c79", "HMAC-SHA1 RFC 2202 #2");

    // HMAC-SHA256 with >64-byte key (RFC 4231 Test Case 6: 131 bytes of 0xaa) and empty key.
    {
        std::vector<uint8_t> long_key(131, 0xAA);
        const char* msg = "Test Using Larger Than Block-Size Key - Hash Key First";
        expect_eq(shim::BCryptHash(0x000000B1u, long_key.data(), static_cast<int32_t>(long_key.size()),
                                   const_cast<char*>(msg), static_cast<int32_t>(std::strlen(msg)), hmac_out, 32),
                  kStatusSuccess, "HMAC-SHA256 RFC 4231 #6 (>64B key)");
        expect_str(to_hex(hmac_out, 32), "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54",
                   "HMAC-SHA256 >64B key digest");

        expect_eq(shim::BCryptHash(0x000000B1u, nullptr, 0, const_cast<char*>(""), 0, hmac_out, 32), kStatusSuccess,
                  "HMAC-SHA256 empty key");
        expect_str(to_hex(hmac_out, 32), "b613679a0814d9ec772f95d778c35fc5ff1697c493715653c6c712144292c5ad",
                   "HMAC-SHA256('', '')");
    }

    // Block-boundary inputs (55, 56, 63, 64, 128 bytes of 'a') for SHA-256, SHA-1, and MD5.
    {
        struct BoundaryVec {
            size_t len;
            const char* sha256;
            const char* sha1;
            const char* md5;
        };
        const BoundaryVec vecs[] = {
            {55, "9f4390f8d30c2dd92ec9f095b65e2b9ae9b0a925a5258e241c9f1e910f734318",
             "c1c8bbdc22796e28c0e15163d20899b65621d65a", "ef1772b6dff9a122358552954ad0df65"},
            {56, "b35439a4ac6f0948b6d6f9e3c6af0f5f590ce20f1bde7090ef7970686ec6738a",
             "c2db330f6083854c99d4b5bfb6e8f29f201be699", "3b0c8ac703f828b04c6c197006d17218"},
            {63, "7d3e74a05d7db15bce4ad9ec0658ea98e3f06eeecf16b4c6fff2da457ddc2f34",
             "03f09f5b158a7a8cdad920bddc29b81c18a551f5", "b06521f39153d618550606be297466d5"},
            {64, "ffe054fe7ae0cb6dc65c3af9b61d5209f439851db43d0ba5997337df154668eb",
             "0098ba824b5c16427bd7a1122a5a442a25ec644d", "014842d480b571495a4a0363793f7367"},
            {128, "6836cf13bac400e9105071cd6af47084dfacad4e5e302c94bfed24e013afb73e",
             "ad5b3fdbcb526778c2839d2f151ea753995e26a0", "e510683b3f5ffe4093d021808bc6ff70"},
        };
        for (const auto& v : vecs) {
            std::string msg(v.len, 'a');
            expect_eq(shim::BCryptHash(0x41u, nullptr, 0, msg.data(), static_cast<int32_t>(v.len), digest, 32),
                      kStatusSuccess, "SHA256 boundary " + std::to_string(v.len));
            expect_str(to_hex(digest, 32), v.sha256, "SHA256(" + std::to_string(v.len) + "x'a')");
            expect_eq(shim::BCryptHash(0x31u, nullptr, 0, msg.data(), static_cast<int32_t>(v.len), sha1_out, 20),
                      kStatusSuccess, "SHA1 boundary " + std::to_string(v.len));
            expect_str(to_hex(sha1_out, 20), v.sha1, "SHA1(" + std::to_string(v.len) + "x'a')");
            expect_eq(shim::BCryptHash(0x21u, nullptr, 0, msg.data(), static_cast<int32_t>(v.len), md5_out, 16),
                      kStatusSuccess, "MD5 boundary " + std::to_string(v.len));
            expect_str(to_hex(md5_out, 16), v.md5, "MD5(" + std::to_string(v.len) + "x'a')");
        }
    }

    // Error handling: STATUS_BUFFER_TOO_SMALL, null secret with len>0, non-reusable post-finish rejection,
    // invalid handle & double-close rejection.
    {
        uint8_t tiny[8]{};
        expect_eq(shim::BCryptHash(0x41u, nullptr, 0, const_cast<char*>("abc"), 3, tiny, 8), kStatusBufferTooSmall,
                  "BCryptHash buffer too small");
        expect_eq(shim::BCryptHash(0x000000B1u, nullptr, 4, const_cast<char*>("abc"), 3, digest, 32),
                  kStatusInvalidParam, "BCryptHash null secret with len > 0");
        expect_eq(shim::BCryptCreateHash(0x000000B1u, &h, 0, 0, nullptr, 4, 0), kStatusInvalidParam,
                  "BCryptCreateHash null secret with len > 0");

        intptr_t nr_h = 0;
        expect_eq(shim::BCryptCreateHash(0x41u, &nr_h, 0, 0, nullptr, 0, 0), kStatusSuccess,
                  "BCryptCreateHash non-reusable");
        expect_eq(shim::BCryptFinishHash(nr_h, tiny, 8, 0), kStatusBufferTooSmall,
                  "BCryptFinishHash buffer too small");
        expect_eq(shim::BCryptFinishHash(nr_h, digest, 32, 0), kStatusSuccess, "BCryptFinishHash non-reusable");
        expect_eq(shim::BCryptHashData(nr_h, const_cast<char*>("x"), 1, 0), kStatusInvalidHandle,
                  "BCryptHashData rejected after non-reusable finish");
        expect_eq(shim::BCryptFinishHash(nr_h, digest, 32, 0), kStatusInvalidHandle,
                  "BCryptFinishHash rejected after non-reusable finish");
        expect_eq(shim::BCryptDestroyHash(nr_h), kStatusSuccess, "BCryptDestroyHash valid");
        expect_eq(shim::BCryptDestroyHash(nr_h), kStatusInvalidHandle, "BCryptDestroyHash double-destroy");
        expect_eq(shim::BCryptDestroyHash(0x123456), kStatusInvalidHandle, "BCryptDestroyHash invalid handle");
    }

    // Provider-opened MD5 & SHA1 sanity check + double-close returns STATUS_INVALID_HANDLE.
    expect_eq(shim::BCryptOpenAlgorithmProvider(&alg, const_cast<uint16_t*>(kMd5), nullptr, 0), kStatusSuccess,
              "open MD5");
    expect_eq(shim::BCryptCloseAlgorithmProvider(alg, 0), kStatusSuccess, "close MD5");
    expect_eq(shim::BCryptCloseAlgorithmProvider(alg, 0), kStatusInvalidHandle, "double-close MD5");
    expect_eq(shim::BCryptCloseAlgorithmProvider(0x123456, 0), kStatusInvalidHandle, "close invalid alg");
    expect_eq(shim::BCryptOpenAlgorithmProvider(&alg, const_cast<uint16_t*>(kSha1), nullptr, 0), kStatusSuccess,
              "open SHA1");
    expect_eq(shim::BCryptCloseAlgorithmProvider(alg, 0), kStatusSuccess, "close SHA1");
}

void test_process_and_debug_shims() {
    constexpr int32_t kSentinelErr = 12345;
    shim::SetLastError(kSentinelErr);

    expect_eq(shim::GetCurrentProcessId(), 1u, "GetCurrentProcessId");
    expect_eq(shim::GetLastError(), kSentinelErr, "GetCurrentProcessId preserves GetLastError");
    expect_eq(errno, kSentinelErr, "GetCurrentProcessId preserves errno");

    expect_eq(shim::GetCurrentThreadId(), 1u, "GetCurrentThreadId");
    expect_eq(shim::GetLastError(), kSentinelErr, "GetCurrentThreadId preserves GetLastError");
    expect_eq(errno, kSentinelErr, "GetCurrentThreadId preserves errno");

    expect_eq(shim::GetCurrentProcess(), static_cast<intptr_t>(-1), "GetCurrentProcess pseudo-handle");
    expect_eq(shim::GetLastError(), kSentinelErr, "GetCurrentProcess preserves GetLastError");
    expect_eq(errno, kSentinelErr, "GetCurrentProcess preserves errno");

    expect_eq(shim::GetCurrentThread(), static_cast<intptr_t>(-2), "GetCurrentThread pseudo-handle");
    expect_eq(shim::GetLastError(), kSentinelErr, "GetCurrentThread preserves GetLastError");
    expect_eq(errno, kSentinelErr, "GetCurrentThread preserves errno");

    expect_eq(shim::IsDebuggerPresent(), 0, "IsDebuggerPresent");
    expect_eq(shim::GetLastError(), kSentinelErr, "IsDebuggerPresent preserves GetLastError");
    expect_eq(errno, kSentinelErr, "IsDebuggerPresent preserves errno");

    shim::OutputDebugStringW(nullptr);
    expect_eq(shim::GetLastError(), kSentinelErr, "OutputDebugStringW(nullptr) preserves GetLastError");
    expect_eq(errno, kSentinelErr, "OutputDebugStringW(nullptr) preserves errno");

    const uint16_t utf16_msg[] = {'h', 'e', 'l', 'l', 'o', 0};
    shim::OutputDebugStringW(const_cast<uint16_t*>(utf16_msg));
    expect_eq(shim::GetLastError(), kSentinelErr, "OutputDebugStringW(utf16) preserves GetLastError");
    expect_eq(errno, kSentinelErr, "OutputDebugStringW(utf16) preserves errno");

    shim::OutputDebugStringA(nullptr);
    expect_eq(shim::GetLastError(), kSentinelErr, "OutputDebugStringA(nullptr) preserves GetLastError");
    expect_eq(errno, kSentinelErr, "OutputDebugStringA(nullptr) preserves errno");

    const char ascii_msg[] = "hello";
    shim::OutputDebugStringA(const_cast<char*>(ascii_msg));
    expect_eq(shim::GetLastError(), kSentinelErr, "OutputDebugStringA(ascii) preserves GetLastError");
    expect_eq(errno, kSentinelErr, "OutputDebugStringA(ascii) preserves errno");
}

}  // namespace

int main() {
    test_command_line_quoting();
    test_mutex_handles_and_file_rejection();
    test_expand_environment_strings();
    test_dynamic_time_zone_info();
    test_system_directory();
    test_aligned_and_system_shims();
    test_bcrypt_hashing();
    test_process_and_debug_shims();
    if (failed) {
        std::fprintf(stderr, "%d win32_vita_shim test(s) failed\n", failed);
        return 1;
    }
    return 0;
}
