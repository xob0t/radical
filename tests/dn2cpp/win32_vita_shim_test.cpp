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
uint32_t BCryptSetProperty(intptr_t obj, void* prop, void* input, int32_t input_len, int32_t flags);
uint32_t BCryptGetProperty(intptr_t obj, void* prop, void* output, int32_t output_len, void* result_len,
                           int32_t flags);
uint32_t BCryptImportKey(intptr_t algorithm, intptr_t import_key, void* blob_type, void* key_handle,
                         intptr_t key_object, int32_t key_object_len, void* input, int32_t input_len, int32_t flags);
uint32_t BCryptDestroyKey(intptr_t key);
uint32_t BCryptEncrypt(intptr_t key, void* input, int32_t input_len, intptr_t padding_info, void* iv, int32_t iv_len,
                       void* output, int32_t output_len, void* result_len, int32_t flags);
uint32_t BCryptDecrypt(intptr_t key, void* input, int32_t input_len, intptr_t padding_info, void* iv, int32_t iv_len,
                       void* output, int32_t output_len, void* result_len, int32_t flags);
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

std::vector<uint8_t> from_hex(const char* hex) {
    auto nib = [](char c) -> uint8_t {
        if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
        if (c >= 'a' && c <= 'f') return static_cast<uint8_t>(c - 'a' + 10);
        if (c >= 'A' && c <= 'F') return static_cast<uint8_t>(c - 'A' + 10);
        return 0;
    };
    const size_t n = std::strlen(hex);
    std::vector<uint8_t> out;
    out.reserve(n / 2);
    for (size_t i = 0; i + 1 < n; i += 2) {
        out.push_back(static_cast<uint8_t>((nib(hex[i]) << 4) | nib(hex[i + 1])));
    }
    return out;
}

std::vector<uint16_t> to_utf16(const char* ascii, bool with_nul = true) {
    std::vector<uint16_t> out;
    for (const char* p = ascii; *p; ++p) out.push_back(static_cast<uint8_t>(*p));
    if (with_nul) out.push_back(0);
    return out;
}

std::vector<uint8_t> make_key_data_blob(const std::vector<uint8_t>& key, uint32_t magic = 0x4D42444Bu,
                                        uint32_t version = 1u) {
    std::vector<uint8_t> blob(12 + key.size(), 0);
    const uint32_t cb = static_cast<uint32_t>(key.size());
    std::memcpy(blob.data() + 0, &magic, 4);
    std::memcpy(blob.data() + 4, &version, 4);
    std::memcpy(blob.data() + 8, &cb, 4);
    if (!key.empty()) std::memcpy(blob.data() + 12, key.data(), key.size());
    return blob;
}

void test_bcrypt_aes() {
    constexpr uint32_t kStatusSuccess = 0x00000000u;
    constexpr uint32_t kStatusInvalidHandle = 0xC0000008u;
    constexpr uint32_t kStatusInvalidParam = 0xC000000Du;
    constexpr uint32_t kStatusBufferTooSmall = 0xC0000023u;
    constexpr uint32_t kStatusDataError = 0xC000003Eu;
    constexpr uint32_t kStatusNotSupported = 0xC00000BBu;
    constexpr uint32_t kStatusInvalidBufferSize = 0xC0000206u;
    constexpr int32_t kBlockPadding = 0x00000001;

    auto wAes = to_utf16("AES");
    auto wKeyDataBlob = to_utf16("KeyDataBlob");
    auto wChainingMode = to_utf16("ChainingMode");
    auto wModeEcb = to_utf16("ChainingModeECB");
    auto wModeCbc = to_utf16("ChainingModeCBC");
    auto wModeCfb = to_utf16("ChainingModeCFB");
    auto wModeGcm = to_utf16("ChainingModeGCM");
    auto wBlockLen = to_utf16("BlockLength");
    auto wObjLen = to_utf16("ObjectLength");
    auto wMsgBlockLen = to_utf16("MessageBlockLength");
    auto wKeyLengths = to_utf16("KeyLengths");

    auto import_key = [&](intptr_t alg, const std::vector<uint8_t>& key_bytes) -> intptr_t {
        auto blob = make_key_data_blob(key_bytes);
        intptr_t kh = 0;
        expect_eq(shim::BCryptImportKey(alg, 0, wKeyDataBlob.data(), &kh, 0, 0, blob.data(),
                                        static_cast<int32_t>(blob.size()), 0),
                  kStatusSuccess, "BCryptImportKey");
        expect(kh != 0, "BCryptImportKey handle non-zero");
        return kh;
    };

    // 1. Open AES algorithm provider and verify default properties + size queries + key overrides.
    intptr_t aes_alg = 0;
    expect_eq(shim::BCryptOpenAlgorithmProvider(&aes_alg, wAes.data(), nullptr, 0), kStatusSuccess,
              "BCryptOpenAlgorithmProvider AES");
    expect(aes_alg != 0, "AES alg handle non-zero");

    // Cross-kind rejection: AES algorithm handle must not be accepted by BCryptCreateHash / BCryptHash.
    {
        intptr_t bad_hash = 1;
        expect_eq(shim::BCryptCreateHash(aes_alg, &bad_hash, 0, 0, nullptr, 0, 0), kStatusNotSupported,
                  "BCryptCreateHash rejects AES alg");
        expect_eq(bad_hash, 0, "BCryptCreateHash zeroed handle on AES alg");
        uint8_t out[32]{};
        expect_eq(shim::BCryptHash(static_cast<uintptr_t>(aes_alg), nullptr, 0, const_cast<char*>("a"), 1, out, 32),
                  kStatusNotSupported, "BCryptHash rejects AES alg");
    }

    {
        int32_t res_len = 0;
        uint32_t u32 = 0;
        expect_eq(shim::BCryptGetProperty(aes_alg, wBlockLen.data(), nullptr, 0, &res_len, 0), kStatusSuccess,
                  "BlockLength size query");
        expect_eq(res_len, 4, "BlockLength size");
        expect_eq(shim::BCryptGetProperty(aes_alg, wBlockLen.data(), &u32, 2, &res_len, 0), kStatusBufferTooSmall,
                  "BlockLength buffer too small");
        expect_eq(res_len, 4, "BlockLength too-small needed");
        expect_eq(shim::BCryptGetProperty(aes_alg, wBlockLen.data(), &u32, 4, &res_len, 0), kStatusSuccess,
                  "BlockLength get");
        expect_eq(u32, 16u, "BlockLength == 16");

        expect_eq(shim::BCryptGetProperty(aes_alg, wObjLen.data(), &u32, 4, &res_len, 0), kStatusSuccess,
                  "ObjectLength get");
        expect(u32 >= 240u, "ObjectLength >= 240");

        expect_eq(shim::BCryptGetProperty(aes_alg, wMsgBlockLen.data(), &u32, 4, &res_len, 0), kStatusSuccess,
                  "MessageBlockLength default");
        expect_eq(u32, 1u, "MessageBlockLength default == 1");

        uint32_t kl[3]{};
        expect_eq(shim::BCryptGetProperty(aes_alg, wKeyLengths.data(), nullptr, 0, &res_len, 0), kStatusSuccess,
                  "KeyLengths size query");
        expect_eq(res_len, 12, "KeyLengths size");
        expect_eq(shim::BCryptGetProperty(aes_alg, wKeyLengths.data(), kl, 8, &res_len, 0), kStatusBufferTooSmall,
                  "KeyLengths too small");
        expect_eq(res_len, 12, "KeyLengths too small needed");
        expect_eq(shim::BCryptGetProperty(aes_alg, wKeyLengths.data(), kl, 12, &res_len, 0), kStatusSuccess,
                  "KeyLengths get");
        expect_eq(kl[0], 128u, "KeyLengths min");
        expect_eq(kl[1], 256u, "KeyLengths max");
        expect_eq(kl[2], 64u, "KeyLengths inc");

        // Default chaining mode is CBC.
        expect_eq(shim::BCryptGetProperty(aes_alg, wChainingMode.data(), nullptr, 0, &res_len, 0), kStatusSuccess,
                  "ChainingMode size query");
        expect_eq(res_len, 32, "ChainingMode size == 32 bytes");
        uint16_t mode_buf[16]{};
        expect_eq(shim::BCryptGetProperty(aes_alg, wChainingMode.data(), mode_buf, 16, &res_len, 0),
                  kStatusBufferTooSmall, "ChainingMode too small");
        expect_eq(res_len, 32, "ChainingMode too small needed");
        expect_eq(shim::BCryptGetProperty(aes_alg, wChainingMode.data(), mode_buf, 32, &res_len, 0), kStatusSuccess,
                  "ChainingMode default get");
        expect(std::memcmp(mode_buf, wModeCbc.data(), 32) == 0, "Default ChainingMode is CBC");

        // Setting ChainingMode without NUL terminator works, and per-key override doesn't affect algorithm handle.
        auto wModeEcbNoNul = to_utf16("ChainingModeECB", false);
        expect_eq(shim::BCryptSetProperty(aes_alg, wChainingMode.data(), wModeEcbNoNul.data(),
                                          static_cast<int32_t>(wModeEcbNoNul.size() * 2), 0),
                  kStatusSuccess, "SetProperty ChainingMode ECB (no NUL)");
        expect_eq(shim::BCryptGetProperty(aes_alg, wChainingMode.data(), mode_buf, 32, &res_len, 0), kStatusSuccess,
                  "GetProperty ChainingMode ECB");
        expect(std::memcmp(mode_buf, wModeEcb.data(), 32) == 0, "Alg ChainingMode updated to ECB");

        intptr_t kh = import_key(aes_alg, from_hex("000102030405060708090a0b0c0d0e0f"));
        expect_eq(shim::BCryptGetProperty(kh, wChainingMode.data(), mode_buf, 32, &res_len, 0), kStatusSuccess,
                  "Key inherits alg ChainingMode");
        expect(std::memcmp(mode_buf, wModeEcb.data(), 32) == 0, "Key inherited ECB");
        expect_eq(shim::BCryptSetProperty(kh, wChainingMode.data(), wModeCfb.data(),
                                          static_cast<int32_t>(wModeCfb.size() * 2), 0),
                  kStatusSuccess, "Key override ChainingMode CFB");
        uint32_t mbl16 = 16u;
        expect_eq(shim::BCryptSetProperty(kh, wMsgBlockLen.data(), &mbl16, 4, 0), kStatusSuccess,
                  "Key override MessageBlockLength 16");
        expect_eq(shim::BCryptGetProperty(kh, wChainingMode.data(), mode_buf, 32, &res_len, 0), kStatusSuccess,
                  "Key GetProperty ChainingMode CFB");
        expect(std::memcmp(mode_buf, wModeCfb.data(), 32) == 0, "Key overridden to CFB");
        expect_eq(shim::BCryptGetProperty(kh, wMsgBlockLen.data(), &u32, 4, &res_len, 0), kStatusSuccess,
                  "Key GetProperty MessageBlockLength");
        expect_eq(u32, 16u, "Key MessageBlockLength == 16");

        // Algorithm handle was unaffected by key override.
        expect_eq(shim::BCryptGetProperty(aes_alg, wChainingMode.data(), mode_buf, 32, &res_len, 0), kStatusSuccess,
                  "Alg still ECB after key override");
        expect(std::memcmp(mode_buf, wModeEcb.data(), 32) == 0, "Alg ChainingMode unchanged");
        expect_eq(shim::BCryptGetProperty(aes_alg, wMsgBlockLen.data(), &u32, 4, &res_len, 0), kStatusSuccess,
                  "Alg MessageBlockLength unchanged");
        expect_eq(u32, 1u, "Alg MessageBlockLength still 1");
        expect_eq(shim::BCryptDestroyKey(kh), kStatusSuccess, "DestroyKey after property test");

        // AES pseudo-handles report their fixed chaining modes via BCryptGetProperty.
        expect_eq(shim::BCryptGetProperty(0x000001A1, wChainingMode.data(), mode_buf, 32, &res_len, 0), kStatusSuccess,
                  "Pseudo CBC ChainingMode");
        expect(std::memcmp(mode_buf, wModeCbc.data(), 32) == 0, "Pseudo 0x1A1 is CBC");
        expect_eq(shim::BCryptGetProperty(0x000001B1, wChainingMode.data(), mode_buf, 32, &res_len, 0), kStatusSuccess,
                  "Pseudo ECB ChainingMode");
        expect(std::memcmp(mode_buf, wModeEcb.data(), 32) == 0, "Pseudo 0x1B1 is ECB");
        expect_eq(shim::BCryptGetProperty(0x000001C1, wChainingMode.data(), mode_buf, 32, &res_len, 0), kStatusSuccess,
                  "Pseudo CFB ChainingMode");
        expect(std::memcmp(mode_buf, wModeCfb.data(), 32) == 0, "Pseudo 0x1C1 is CFB");

        // Case-insensitive algorithm & blob names ("aes", "keydatablob").
        auto wLowerAes = to_utf16("aes");
        auto wLowerBlob = to_utf16("keydatablob");
        intptr_t lower_alg = 0;
        expect_eq(shim::BCryptOpenAlgorithmProvider(&lower_alg, wLowerAes.data(), nullptr, 0), kStatusSuccess,
                  "Open lowercase aes");
        auto blob = make_key_data_blob(from_hex("000102030405060708090a0b0c0d0e0f"));
        intptr_t lower_kh = 0;
        expect_eq(shim::BCryptImportKey(lower_alg, 0, wLowerBlob.data(), &lower_kh, 0, 0, blob.data(),
                                        static_cast<int32_t>(blob.size()), 0),
                  kStatusSuccess, "ImportKey lowercase keydatablob");
        expect_eq(shim::BCryptDestroyKey(lower_kh), kStatusSuccess, "Destroy lower_kh");
        expect_eq(shim::BCryptCloseAlgorithmProvider(lower_alg, 0), kStatusSuccess, "Close lower_alg");
    }

    // 2. NIST FIPS-197 Appendix C exact known-answer vectors for AES-128, AES-192, AES-256 (ECB).
    {
        struct Fips197Vec {
            const char* name;
            const char* key_hex;
            const char* pt_hex;
            const char* ct_hex;
        };
        const Fips197Vec vecs[] = {
            {"FIPS-197 C.1 AES-128", "000102030405060708090a0b0c0d0e0f", "00112233445566778899aabbccddeeff",
             "69c4e0d86a7b0430d8cdb78070b4c55a"},
            {"FIPS-197 C.2 AES-192", "000102030405060708090a0b0c0d0e0f1011121314151617",
             "00112233445566778899aabbccddeeff", "dda97ca4864cdfe06eaf70a0ec0d7191"},
            {"FIPS-197 C.3 AES-256", "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f",
             "00112233445566778899aabbccddeeff", "8ea2b7ca516745bfeafc49904b496089"},
        };
        // Use BCRYPT_AES_ECB_ALG_HANDLE pseudo-handle (0x1B1) to test pseudo-handles as well!
        for (const auto& v : vecs) {
            intptr_t kh = import_key(0x000001B1, from_hex(v.key_hex));
            auto pt = from_hex(v.pt_hex);
            uint8_t ct[16]{};
            uint8_t dec[16]{};
            int32_t out_len = 0;
            expect_eq(shim::BCryptEncrypt(kh, pt.data(), 16, 0, nullptr, 0, ct, 16, &out_len, 0), kStatusSuccess,
                      std::string(v.name) + " encrypt");
            expect_eq(out_len, 16, std::string(v.name) + " enc len");
            expect_str(to_hex(ct, 16), v.ct_hex, std::string(v.name) + " ciphertext");

            expect_eq(shim::BCryptDecrypt(kh, ct, 16, 0, nullptr, 0, dec, 16, &out_len, 0), kStatusSuccess,
                      std::string(v.name) + " decrypt");
            expect_eq(out_len, 16, std::string(v.name) + " dec len");
            expect_str(to_hex(dec, 16), v.pt_hex, std::string(v.name) + " plaintext");
            expect_eq(shim::BCryptDestroyKey(kh), kStatusSuccess, std::string(v.name) + " destroy");
        }
    }

    // 3. NIST SP 800-38A multi-block vectors: ECB, CBC, CFB8, CFB128 for AES-128/192/256 + streaming IV chaining.
    {
        const std::string kSpPtHex =
            "6bc1bee22e409f96e93d7e117393172a"
            "ae2d8a571e03ac9c9eb76fac45af8e51"
            "30c81c46a35ce411e5fbc1191a0a52ef"
            "f69f2445df4f9b17ad2b417be66c3710";
        const std::vector<uint8_t> kSpPt = from_hex(kSpPtHex.c_str());
        const std::vector<uint8_t> kSpIv = from_hex("000102030405060708090a0b0c0d0e0f");
        const char* kKey128 = "2b7e151628aed2a6abf7158809cf4f3c";
        const char* kKey192 = "8e73b0f7da0e6452c810f32b809079e562f8ead2522c6b7b";
        const char* kKey256 = "603deb1015ca71be2b73aef0857d77811f352c073b6108d72d9810a30914dff4";

        struct ModeVec {
            const char* name;
            const char* key_hex;
            const char* ct_hex;
        };

        // ECB (SP 800-38A F.1.1 / F.1.3 / F.1.5)
        const ModeVec ecb_vecs[] = {
            {"SP800-38A ECB-128", kKey128,
             "3ad77bb40d7a3660a89ecaf32466ef97f5d3d58503b9699de785895a96fdbaaf"
             "43b1cd7f598ece23881b00e3ed0306887b0c785e27e8ad3f8223207104725dd4"},
            {"SP800-38A ECB-192", kKey192,
             "bd334f1d6e45f25ff712a214571fa5cc974104846d0ad3ad7734ecb3ecee4eef"
             "ef7afd2270e2e60adce0ba2face6444e9a4b41ba738d6c72fb16691603c18e0e"},
            {"SP800-38A ECB-256", kKey256,
             "f3eed1bdb5d2a03c064b5a7e3db181f8591ccb10d410ed26dc5ba74a31362870"
             "b6ed21b99ca6f4f9f153e7b1beafed1d23304b7a39f9f3ff067d8d8f9e24ecc7"},
        };
        for (const auto& v : ecb_vecs) {
            intptr_t kh = import_key(0x000001B1, from_hex(v.key_hex));
            std::vector<uint8_t> ct(64, 0), pt(64, 0);
            int32_t out_len = 0;
            // ECB ignores IV even if a non-null IV is supplied (and must not mutate it).
            std::vector<uint8_t> iv_copy = kSpIv;
            expect_eq(shim::BCryptEncrypt(kh, const_cast<uint8_t*>(kSpPt.data()), 64, 0, iv_copy.data(), 16, ct.data(),
                                          64, &out_len, 0),
                      kStatusSuccess, std::string(v.name) + " enc");
            expect_eq(out_len, 64, std::string(v.name) + " enc len");
            expect_str(to_hex(ct.data(), 64), v.ct_hex, std::string(v.name) + " ct");
            expect(iv_copy == kSpIv, std::string(v.name) + " IV untouched");

            expect_eq(shim::BCryptDecrypt(kh, ct.data(), 64, 0, nullptr, 0, pt.data(), 64, &out_len, 0), kStatusSuccess,
                      std::string(v.name) + " dec");
            expect_str(to_hex(pt.data(), 64), kSpPtHex, std::string(v.name) + " pt");
            expect_eq(shim::BCryptDestroyKey(kh), kStatusSuccess, std::string(v.name) + " destroy");
        }

        // CBC (SP 800-38A F.2.1 / F.2.3 / F.2.5) via one-shot AND streaming block-by-block IV chaining.
        const ModeVec cbc_vecs[] = {
            {"SP800-38A CBC-128", kKey128,
             "7649abac8119b246cee98e9b12e9197d5086cb9b507219ee95db113a917678b2"
             "73bed6b8e3c1743b7116e69e222295163ff1caa1681fac09120eca307586e1a7"},
            {"SP800-38A CBC-192", kKey192,
             "4f021db243bc633d7178183a9fa071e8b4d9ada9ad7dedf4e5e738763f69145a"
             "571b242012fb7ae07fa9baac3df102e008b0e27988598881d920a9e64f5615cd"},
            {"SP800-38A CBC-256", kKey256,
             "f58c4c04d6e5f1ba779eabfb5f7bfbd69cfc4e967edb808d679f777bc6702c7d"
             "39f23369a9d9bacfa530e26304231461b2eb05e2c39be9fcda6c19078c6a9d1b"},
        };
        for (const auto& v : cbc_vecs) {
            intptr_t kh = import_key(0x000001A1, from_hex(v.key_hex));
            std::vector<uint8_t> ct(64, 0), pt(64, 0);
            std::vector<uint8_t> iv = kSpIv;
            int32_t out_len = 0;
            expect_eq(shim::BCryptEncrypt(kh, const_cast<uint8_t*>(kSpPt.data()), 64, 0, iv.data(), 16, ct.data(), 64,
                                          &out_len, 0),
                      kStatusSuccess, std::string(v.name) + " enc");
            expect_eq(out_len, 64, std::string(v.name) + " enc len");
            expect_str(to_hex(ct.data(), 64), v.ct_hex, std::string(v.name) + " ct");
            // IV updated in place to last ciphertext block.
            expect(std::memcmp(iv.data(), ct.data() + 48, 16) == 0, std::string(v.name) + " enc IV updated");

            // Streaming block-by-block encrypt (16 + 32 + 16 bytes) must produce identical ciphertext and final IV.
            std::vector<uint8_t> ct_stream(64, 0);
            std::vector<uint8_t> iv_s = kSpIv;
            const size_t chunks[] = {16, 32, 16};
            size_t off = 0;
            for (size_t sz : chunks) {
                expect_eq(shim::BCryptEncrypt(kh, const_cast<uint8_t*>(kSpPt.data() + off), static_cast<int32_t>(sz), 0,
                                              iv_s.data(), 16, ct_stream.data() + off, static_cast<int32_t>(sz),
                                              &out_len, 0),
                          kStatusSuccess, std::string(v.name) + " stream enc");
                off += sz;
            }
            expect(ct_stream == ct, std::string(v.name) + " stream enc matches one-shot");
            expect(iv_s == iv, std::string(v.name) + " stream enc IV matches");

            // Streaming block-by-block decrypt (32 + 16 + 16 bytes) must recover plaintext and update IV.
            iv_s = kSpIv;
            const size_t dchunks[] = {32, 16, 16};
            off = 0;
            for (size_t sz : dchunks) {
                expect_eq(shim::BCryptDecrypt(kh, ct.data() + off, static_cast<int32_t>(sz), 0, iv_s.data(), 16,
                                              pt.data() + off, static_cast<int32_t>(sz), &out_len, 0),
                          kStatusSuccess, std::string(v.name) + " stream dec");
                off += sz;
            }
            expect_str(to_hex(pt.data(), 64), kSpPtHex, std::string(v.name) + " stream dec pt");
            expect(std::memcmp(iv_s.data(), ct.data() + 48, 16) == 0, std::string(v.name) + " dec IV updated");
            expect_eq(shim::BCryptDestroyKey(kh), kStatusSuccess, std::string(v.name) + " destroy");
        }

        // CFB8 (SP 800-38A F.3.7 / F.3.9 / F.3.11) — MessageBlockLength == 1 (default for BCRYPT_AES_CFB_ALG_HANDLE).
        const ModeVec cfb8_vecs[] = {
            {"SP800-38A CFB8-128", kKey128, "3b79424c9c0dd436bace9e0ed4586a4f32b9"},
            {"SP800-38A CFB8-192", kKey192, "cda2521ef0a905ca44cd057cbf0d47a0678a"},
            {"SP800-38A CFB8-256", kKey256, "dc1f1a8520a64db55fcc8ac554844e889700"},
        };
        for (const auto& v : cfb8_vecs) {
            intptr_t kh = import_key(0x000001C1, from_hex(v.key_hex));
            std::vector<uint8_t> ct(18, 0), pt(18, 0);
            std::vector<uint8_t> iv = kSpIv;
            int32_t out_len = 0;
            // Stream in odd chunk sizes (1, 5, 12 bytes) to verify CFB8 shift register chaining.
            const size_t chunks[] = {1, 5, 12};
            size_t off = 0;
            for (size_t sz : chunks) {
                expect_eq(shim::BCryptEncrypt(kh, const_cast<uint8_t*>(kSpPt.data() + off), static_cast<int32_t>(sz), 0,
                                              iv.data(), 16, ct.data() + off, static_cast<int32_t>(sz), &out_len, 0),
                          kStatusSuccess, std::string(v.name) + " enc");
                expect_eq(out_len, static_cast<int32_t>(sz), std::string(v.name) + " enc len");
                off += sz;
            }
            expect_str(to_hex(ct.data(), 18), v.ct_hex, std::string(v.name) + " ct");
            expect(std::memcmp(iv.data(), ct.data() + 2, 16) == 0, std::string(v.name) + " enc IV shifted");

            // Decrypt in different chunk sizes (7, 11 bytes).
            iv = kSpIv;
            const size_t dchunks[] = {7, 11};
            off = 0;
            for (size_t sz : dchunks) {
                expect_eq(shim::BCryptDecrypt(kh, ct.data() + off, static_cast<int32_t>(sz), 0, iv.data(), 16,
                                              pt.data() + off, static_cast<int32_t>(sz), &out_len, 0),
                          kStatusSuccess, std::string(v.name) + " dec");
                off += sz;
            }
            expect(std::memcmp(pt.data(), kSpPt.data(), 18) == 0, std::string(v.name) + " dec pt");
            expect(std::memcmp(iv.data(), ct.data() + 2, 16) == 0, std::string(v.name) + " dec IV shifted");
            expect_eq(shim::BCryptDestroyKey(kh), kStatusSuccess, std::string(v.name) + " destroy");
        }

        // CFB128 (SP 800-38A F.3.13 / F.3.15 / F.3.17) — MessageBlockLength == 16.
        const ModeVec cfb128_vecs[] = {
            {"SP800-38A CFB128-128", kKey128,
             "3b3fd92eb72dad20333449f8e83cfb4ac8a64537a0b3a93fcde3cdad9f1ce58b"
             "26751f67a3cbb140b1808cf187a4f4dfc04b05357c5d1c0eeac4c66f9ff7f2e6"},
            {"SP800-38A CFB128-192", kKey192,
             "cdc80d6fddf18cab34c25909c99a417467ce7f7f81173621961a2b70171d3d7a"
             "2e1e8a1dd59b88b1c8e60fed1efac4c9c05f9f9ca9834fa042ae8fba584b09ff"},
            {"SP800-38A CFB128-256", kKey256,
             "dc7e84bfda79164b7ecd8486985d386039ffed143b28b1c832113c6331e5407b"
             "df10132415e54b92a13ed0a8267ae2f975a385741ab9cef82031623d55b1e471"},
        };
        for (const auto& v : cfb128_vecs) {
            intptr_t kh = import_key(0x000001C1, from_hex(v.key_hex));
            uint32_t mbl = 16u;
            expect_eq(shim::BCryptSetProperty(kh, wMsgBlockLen.data(), &mbl, 4, 0), kStatusSuccess,
                      std::string(v.name) + " set mbl=16");
            std::vector<uint8_t> ct(64, 0), pt(64, 0);
            std::vector<uint8_t> iv = kSpIv;
            int32_t out_len = 0;
            // Stream 16 + 48 bytes.
            expect_eq(shim::BCryptEncrypt(kh, const_cast<uint8_t*>(kSpPt.data()), 16, 0, iv.data(), 16, ct.data(), 16,
                                          &out_len, 0),
                      kStatusSuccess, std::string(v.name) + " enc part 1");
            expect_eq(shim::BCryptEncrypt(kh, const_cast<uint8_t*>(kSpPt.data() + 16), 48, 0, iv.data(), 16,
                                          ct.data() + 16, 48, &out_len, 0),
                      kStatusSuccess, std::string(v.name) + " enc part 2");
            expect_str(to_hex(ct.data(), 64), v.ct_hex, std::string(v.name) + " ct");
            expect(std::memcmp(iv.data(), ct.data() + 48, 16) == 0, std::string(v.name) + " enc IV updated");

            // Unaligned input rejected for CFB128.
            expect_eq(shim::BCryptEncrypt(kh, const_cast<uint8_t*>(kSpPt.data()), 15, 0, iv.data(), 16, ct.data(), 16,
                                          &out_len, 0),
                      kStatusInvalidBufferSize, std::string(v.name) + " unaligned rejected");

            iv = kSpIv;
            expect_eq(shim::BCryptDecrypt(kh, ct.data(), 64, 0, iv.data(), 16, pt.data(), 64, &out_len, 0),
                      kStatusSuccess, std::string(v.name) + " dec");
            expect_str(to_hex(pt.data(), 64), kSpPtHex, std::string(v.name) + " pt");
            expect(std::memcmp(iv.data(), ct.data() + 48, 16) == 0, std::string(v.name) + " dec IV updated");
            expect_eq(shim::BCryptDestroyKey(kh), kStatusSuccess, std::string(v.name) + " destroy");
        }
    }

    // 4. PKCS#7 padding (BCRYPT_BLOCK_PADDING): 0 -> 16, 7 -> 16, 16 -> 32, 35 -> 48, exact output buffer, bad padding.
    {
        expect_eq(shim::BCryptSetProperty(aes_alg, wChainingMode.data(), wModeCbc.data(),
                                          static_cast<int32_t>(wModeCbc.size() * 2), 0),
                  kStatusSuccess, "Set alg CBC for PKCS#7");
        intptr_t kh = import_key(aes_alg, from_hex("603deb1015ca71be2b73aef0857d77811f352c073b6108d72d9810a30914dff4"));
        const std::vector<uint8_t> kIv = from_hex("000102030405060708090a0b0c0d0e0f");

        const size_t lengths[] = {0, 7, 16, 35};
        const size_t expected_ct_lens[] = {16, 16, 32, 48};
        for (size_t idx = 0; idx < 4; ++idx) {
            const size_t pt_len = lengths[idx];
            const size_t want_ct_len = expected_ct_lens[idx];
            std::vector<uint8_t> pt(pt_len);
            for (size_t i = 0; i < pt_len; ++i) pt[i] = static_cast<uint8_t>(0x30 + (i * 7));

            // Size query (output == nullptr) must NOT mutate IV.
            std::vector<uint8_t> iv = kIv;
            int32_t res_len = 0;
            expect_eq(shim::BCryptEncrypt(kh, pt.empty() ? nullptr : pt.data(), static_cast<int32_t>(pt_len), 0,
                                          iv.data(), 16, nullptr, 0, &res_len, kBlockPadding),
                      kStatusSuccess, "PKCS7 enc size query len=" + std::to_string(pt_len));
            expect_eq(res_len, static_cast<int32_t>(want_ct_len), "PKCS7 enc needed len=" + std::to_string(pt_len));
            expect(iv == kIv, "PKCS7 enc size query preserves IV");

            // Buffer too small must report needed length and NOT mutate IV.
            std::vector<uint8_t> small(want_ct_len - 1, 0xAA);
            expect_eq(shim::BCryptEncrypt(kh, pt.empty() ? nullptr : pt.data(), static_cast<int32_t>(pt_len), 0,
                                          iv.data(), 16, small.data(), static_cast<int32_t>(small.size()), &res_len,
                                          kBlockPadding),
                      kStatusBufferTooSmall, "PKCS7 enc too small len=" + std::to_string(pt_len));
            expect_eq(res_len, static_cast<int32_t>(want_ct_len), "PKCS7 enc too small res_len");
            expect(iv == kIv, "PKCS7 enc too small preserves IV");

            // Actual encrypt.
            std::vector<uint8_t> ct(want_ct_len, 0);
            expect_eq(shim::BCryptEncrypt(kh, pt.empty() ? nullptr : pt.data(), static_cast<int32_t>(pt_len), 0,
                                          iv.data(), 16, ct.data(), static_cast<int32_t>(ct.size()), &res_len,
                                          kBlockPadding),
                      kStatusSuccess, "PKCS7 enc len=" + std::to_string(pt_len));
            expect_eq(res_len, static_cast<int32_t>(want_ct_len), "PKCS7 enc out len");

            // Decrypt size query must NOT mutate IV.
            iv = kIv;
            expect_eq(shim::BCryptDecrypt(kh, ct.data(), static_cast<int32_t>(ct.size()), 0, iv.data(), 16, nullptr, 0,
                                          &res_len, kBlockPadding),
                      kStatusSuccess, "PKCS7 dec size query len=" + std::to_string(pt_len));
            expect_eq(res_len, static_cast<int32_t>(want_ct_len), "PKCS7 dec query upper bound");
            expect(iv == kIv, "PKCS7 dec size query preserves IV");

            // Decrypt with exact unpadded output buffer (smaller than ct.size()!).
            if (pt_len > 0) {
                std::vector<uint8_t> tiny(pt_len - 1, 0xCC);
                expect_eq(shim::BCryptDecrypt(kh, ct.data(), static_cast<int32_t>(ct.size()), 0, iv.data(), 16,
                                              tiny.data(), static_cast<int32_t>(tiny.size()), &res_len, kBlockPadding),
                          kStatusBufferTooSmall, "PKCS7 dec too small len=" + std::to_string(pt_len));
                expect_eq(res_len, static_cast<int32_t>(pt_len), "PKCS7 dec too small reports exact unpadded len");
                expect(iv == kIv, "PKCS7 dec too small preserves IV");
            }
            std::vector<uint8_t> dec(pt_len > 0 ? pt_len : 1, 0xEE);
            expect_eq(shim::BCryptDecrypt(kh, ct.data(), static_cast<int32_t>(ct.size()), 0, iv.data(), 16, dec.data(),
                                          static_cast<int32_t>(pt_len), &res_len, kBlockPadding),
                      kStatusSuccess, "PKCS7 dec exact buffer len=" + std::to_string(pt_len));
            expect_eq(res_len, static_cast<int32_t>(pt_len), "PKCS7 dec out len");
            if (pt_len > 0) expect(std::memcmp(dec.data(), pt.data(), pt_len) == 0, "PKCS7 dec content");
        }

        // Bad PKCS#7 padding rejection: pad=0, pad=17, mismatched padding byte -> STATUS_DATA_ERROR, IV & output untouched.
        auto test_bad_pad = [&](const uint8_t raw_block[16], const char* label) {
            std::vector<uint8_t> iv = kIv;
            uint8_t ct[16]{};
            int32_t out_len = 0;
            expect_eq(shim::BCryptEncrypt(kh, const_cast<uint8_t*>(raw_block), 16, 0, iv.data(), 16, ct, 16, &out_len,
                                          0),
                      kStatusSuccess, std::string(label) + " raw enc");
            iv = kIv;
            std::vector<uint8_t> dec(16, 0x5A);
            out_len = 99;
            expect_eq(shim::BCryptDecrypt(kh, ct, 16, 0, iv.data(), 16, dec.data(), 16, &out_len, kBlockPadding),
                      kStatusDataError, std::string(label) + " rejected STATUS_DATA_ERROR");
            expect_eq(out_len, 0, std::string(label) + " result_len zeroed");
            expect(iv == kIv, std::string(label) + " IV untouched");
            expect(dec == std::vector<uint8_t>(16, 0x5A), std::string(label) + " output untouched");
        };
        const uint8_t bad_zero[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0};
        const uint8_t bad_gt16[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 17};
        const uint8_t bad_mismatch[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 4, 4, 3, 4};
        test_bad_pad(bad_zero, "PKCS7 pad=0");
        test_bad_pad(bad_gt16, "PKCS7 pad=17");
        test_bad_pad(bad_mismatch, "PKCS7 mismatch");

        // In-place (output == input) and forward-overlap (output == input + 4) round-trip with PKCS#7 padding.
        {
            std::vector<uint8_t> orig(35);
            for (size_t i = 0; i < orig.size(); ++i) orig[i] = static_cast<uint8_t>(0xA0 + i);
            std::vector<uint8_t> buf(48, 0);
            std::memcpy(buf.data(), orig.data(), orig.size());
            std::vector<uint8_t> iv = kIv;
            int32_t out_len = 0;
            expect_eq(shim::BCryptEncrypt(kh, buf.data(), 35, 0, iv.data(), 16, buf.data(), 48, &out_len,
                                          kBlockPadding),
                      kStatusSuccess, "in-place PKCS7 enc");
            expect_eq(out_len, 48, "in-place PKCS7 enc len");
            iv = kIv;
            expect_eq(shim::BCryptDecrypt(kh, buf.data(), 48, 0, iv.data(), 16, buf.data(), 48, &out_len,
                                          kBlockPadding),
                      kStatusSuccess, "in-place PKCS7 dec");
            expect_eq(out_len, 35, "in-place PKCS7 dec len");
            expect(std::memcmp(buf.data(), orig.data(), 35) == 0, "in-place PKCS7 round-trip");

            // Forward overlap: output == input + 4.
            std::vector<uint8_t> ov(64, 0);
            std::memcpy(ov.data(), orig.data(), 35);
            iv = kIv;
            expect_eq(shim::BCryptEncrypt(kh, ov.data(), 35, 0, iv.data(), 16, ov.data() + 4, 48, &out_len,
                                          kBlockPadding),
                      kStatusSuccess, "forward-overlap PKCS7 enc");
            expect_eq(out_len, 48, "forward-overlap PKCS7 enc len");
            iv = kIv;
            expect_eq(shim::BCryptDecrypt(kh, ov.data() + 4, 48, 0, iv.data(), 16, ov.data() + 8, 48, &out_len,
                                          kBlockPadding),
                      kStatusSuccess, "forward-overlap PKCS7 dec");
            expect_eq(out_len, 35, "forward-overlap PKCS7 dec len");
            expect(std::memcmp(ov.data() + 8, orig.data(), 35) == 0, "forward-overlap PKCS7 round-trip");
        }

        // Error handling on BCryptEncrypt / BCryptDecrypt.
        {
            uint8_t blk[16]{};
            uint8_t out[32]{};
            std::vector<uint8_t> iv = kIv;
            int32_t res_len = 0;
            expect_eq(shim::BCryptEncrypt(kh, blk, 15, 0, iv.data(), 16, out, 32, &res_len, 0),
                      kStatusInvalidBufferSize, "CBC unaligned enc");
            expect_eq(shim::BCryptDecrypt(kh, blk, 15, 0, iv.data(), 16, out, 32, &res_len, 0),
                      kStatusInvalidBufferSize, "CBC unaligned dec");
            expect_eq(shim::BCryptDecrypt(kh, blk, 0, 0, iv.data(), 16, out, 32, &res_len, kBlockPadding),
                      kStatusInvalidBufferSize, "CBC padded empty dec");
            expect_eq(shim::BCryptDecrypt(kh, blk, 15, 0, iv.data(), 16, out, 32, &res_len, kBlockPadding),
                      kStatusInvalidBufferSize, "CBC padded unaligned dec");
            expect_eq(shim::BCryptEncrypt(kh, blk, 16, 0, nullptr, 0, out, 32, &res_len, 0), kStatusInvalidParam,
                      "CBC missing IV");
            expect_eq(shim::BCryptEncrypt(kh, blk, 16, 0, iv.data(), 8, out, 32, &res_len, 0), kStatusInvalidParam,
                      "CBC short IV");
            expect_eq(shim::BCryptEncrypt(kh, blk, 16, 0, iv.data(), 16, out, 32, &res_len, 0x00000002),
                      kStatusInvalidParam, "unknown encrypt flag");
            expect_eq(shim::BCryptEncrypt(kh, blk, 16, 1, iv.data(), 16, out, 32, &res_len, 0), kStatusInvalidParam,
                      "non-zero padding_info");
            expect_eq(shim::BCryptEncrypt(0x123456, blk, 16, 0, iv.data(), 16, out, 32, &res_len, 0),
                      kStatusInvalidHandle, "encrypt invalid key handle");
            expect_eq(shim::BCryptDecrypt(0x123456, blk, 16, 0, iv.data(), 16, out, 32, &res_len, 0),
                      kStatusInvalidHandle, "decrypt invalid key handle");
        }

        expect_eq(shim::BCryptDestroyKey(kh), kStatusSuccess, "destroy PKCS7 key");
        expect_eq(shim::BCryptDestroyKey(kh), kStatusInvalidHandle, "double-destroy key");
        expect_eq(shim::BCryptDestroyKey(0), kStatusInvalidHandle, "destroy handle 0");

        // PKCS#7 round-trip in ECB, CFB8, and CFB128, plus non-divisor MessageBlockLength padding rejection.
        {
            const uint8_t msg[21] = "Hello CNG AES PKCS7!";
            for (uintptr_t pseudo : {uintptr_t(0x000001B1u), uintptr_t(0x000001C1u)}) {
                intptr_t mkh = import_key(static_cast<intptr_t>(pseudo), from_hex("000102030405060708090a0b0c0d0e0f"));
                for (uint32_t mbl : {1u, 16u}) {
                    if (pseudo == 0x000001B1u && mbl == 16u) break;
                    if (pseudo == 0x000001C1u) {
                        expect_eq(shim::BCryptSetProperty(mkh, wMsgBlockLen.data(), &mbl, 4, 0), kStatusSuccess,
                                  "CFB PKCS7 set mbl");
                    }
                    std::vector<uint8_t> iv = kIv;
                    uint8_t ct[32]{};
                    uint8_t pt[32]{};
                    int32_t out_len = 0;
                    const bool is_ecb = (pseudo == 0x000001B1u);
                    expect_eq(shim::BCryptEncrypt(mkh, const_cast<uint8_t*>(msg), 21, 0, is_ecb ? nullptr : iv.data(),
                                                  is_ecb ? 0 : 16, ct, 32, &out_len, kBlockPadding),
                              kStatusSuccess, "ECB/CFB PKCS7 enc");
                    expect_eq(out_len, 32, "ECB/CFB PKCS7 enc len");
                    iv = kIv;
                    expect_eq(shim::BCryptDecrypt(mkh, ct, 32, 0, is_ecb ? nullptr : iv.data(), is_ecb ? 0 : 16, pt, 32,
                                                  &out_len, kBlockPadding),
                              kStatusSuccess, "ECB/CFB PKCS7 dec");
                    expect_eq(out_len, 21, "ECB/CFB PKCS7 dec len");
                    expect(std::memcmp(pt, msg, 21) == 0, "ECB/CFB PKCS7 content");
                }
                if (pseudo == 0x000001C1u) {
                    uint32_t mbl3 = 3u;
                    expect_eq(shim::BCryptSetProperty(mkh, wMsgBlockLen.data(), &mbl3, 4, 0), kStatusSuccess,
                              "CFB set mbl=3");
                    std::vector<uint8_t> iv = kIv;
                    uint8_t ct[48]{};
                    int32_t out_len = 0;
                    expect_eq(shim::BCryptEncrypt(mkh, ct, 32, 0, iv.data(), 16, ct, 48, &out_len, kBlockPadding),
                              kStatusInvalidParam, "CFB mbl=3 rejects PKCS7 enc");
                    expect_eq(shim::BCryptDecrypt(mkh, ct, 48, 0, iv.data(), 16, ct, 48, &out_len, kBlockPadding),
                              kStatusInvalidParam, "CFB mbl=3 rejects PKCS7 dec");
                }
                expect_eq(shim::BCryptDestroyKey(mkh), kStatusSuccess, "destroy ECB/CFB PKCS7 key");
            }
        }
    }

    // 5. Invalid key import / property error handling.
    {
        intptr_t kh = 123;
        auto good_key = from_hex("000102030405060708090a0b0c0d0e0f");
        auto bad_magic = make_key_data_blob(good_key, 0xDEADBEEFu, 1u);
        expect_eq(shim::BCryptImportKey(aes_alg, 0, wKeyDataBlob.data(), &kh, 0, 0, bad_magic.data(),
                                        static_cast<int32_t>(bad_magic.size()), 0),
                  kStatusInvalidParam, "ImportKey bad magic");
        expect_eq(kh, 0, "ImportKey zeroed handle on fail");

        auto bad_ver = make_key_data_blob(good_key, 0x4D42444Bu, 2u);
        expect_eq(shim::BCryptImportKey(aes_alg, 0, wKeyDataBlob.data(), &kh, 0, 0, bad_ver.data(),
                                        static_cast<int32_t>(bad_ver.size()), 0),
                  kStatusInvalidParam, "ImportKey bad version");

        auto bad_len_key = make_key_data_blob(from_hex("00010203040506070809"));  // 10 bytes
        expect_eq(shim::BCryptImportKey(aes_alg, 0, wKeyDataBlob.data(), &kh, 0, 0, bad_len_key.data(),
                                        static_cast<int32_t>(bad_len_key.size()), 0),
                  kStatusInvalidParam, "ImportKey invalid key size 10");

        auto good_blob = make_key_data_blob(good_key);
        expect_eq(shim::BCryptImportKey(aes_alg, 0, wKeyDataBlob.data(), &kh, 0, 0, good_blob.data(), 20, 0),
                  kStatusInvalidParam, "ImportKey truncated blob");
        expect_eq(shim::BCryptImportKey(aes_alg, 1, wKeyDataBlob.data(), &kh, 0, 0, good_blob.data(),
                                        static_cast<int32_t>(good_blob.size()), 0),
                  kStatusInvalidParam, "ImportKey non-zero import_key");
        auto wBadBlob = to_utf16("OpaqueKeyBlob");
        expect_eq(shim::BCryptImportKey(aes_alg, 0, wBadBlob.data(), &kh, 0, 0, good_blob.data(),
                                        static_cast<int32_t>(good_blob.size()), 0),
                  kStatusNotSupported, "ImportKey unsupported blob type");
        expect_eq(shim::BCryptImportKey(0x00000041, 0, wKeyDataBlob.data(), &kh, 0, 0, good_blob.data(),
                                        static_cast<int32_t>(good_blob.size()), 0),
                  kStatusNotSupported, "ImportKey rejects SHA256 alg");
        expect_eq(shim::BCryptImportKey(0x123456, 0, wKeyDataBlob.data(), &kh, 0, 0, good_blob.data(),
                                        static_cast<int32_t>(good_blob.size()), 0),
                  kStatusInvalidHandle, "ImportKey invalid alg");

        // BCryptSetProperty rejections: unsupported mode, invalid mbl, pseudo-handle, invalid handle.
        expect_eq(shim::BCryptSetProperty(aes_alg, wChainingMode.data(), wModeGcm.data(),
                                          static_cast<int32_t>(wModeGcm.size() * 2), 0),
                  kStatusNotSupported, "SetProperty unsupported GCM");
        uint32_t bad_mbl = 0;
        expect_eq(shim::BCryptSetProperty(aes_alg, wMsgBlockLen.data(), &bad_mbl, 4, 0), kStatusInvalidParam,
                  "SetProperty mbl=0");
        bad_mbl = 17;
        expect_eq(shim::BCryptSetProperty(aes_alg, wMsgBlockLen.data(), &bad_mbl, 4, 0), kStatusInvalidParam,
                  "SetProperty mbl=17");
        expect_eq(shim::BCryptSetProperty(0x000001A1, wChainingMode.data(), wModeEcb.data(),
                                          static_cast<int32_t>(wModeEcb.size() * 2), 0),
                  kStatusInvalidHandle, "SetProperty rejects pseudo-handle");
        expect_eq(shim::BCryptSetProperty(0x123456, wChainingMode.data(), wModeEcb.data(),
                                          static_cast<int32_t>(wModeEcb.size() * 2), 0),
                  kStatusInvalidHandle, "SetProperty rejects invalid handle");
    }

    expect_eq(shim::BCryptCloseAlgorithmProvider(aes_alg, 0), kStatusSuccess, "Close AES alg");
    expect_eq(shim::BCryptCloseAlgorithmProvider(aes_alg, 0), kStatusInvalidHandle, "Double-close AES alg");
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
    test_bcrypt_aes();
    test_process_and_debug_shims();
    if (failed) {
        std::fprintf(stderr, "%d win32_vita_shim test(s) failed\n", failed);
        return 1;
    }
    return 0;
}
