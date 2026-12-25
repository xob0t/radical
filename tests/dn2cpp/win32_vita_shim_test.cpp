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
void* _aligned_malloc(uintptr_t size, uintptr_t alignment);
void _aligned_free(void* ptr);
int32_t CopyFileExW(void* existing_file, void* new_file, intptr_t progress_routine, intptr_t data, void* cancel,
                    int32_t copy_flags);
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

    // CopyFileExW path validation on host
    expect_eq(shim::CopyFileExW(nullptr, nullptr, 0, 0, nullptr, 0), 0, "CopyFileExW null");
    expect_eq(shim::GetLastError(), kErrPathNotFound, "CopyFileExW null err");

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
    uint8_t hmac_out[32]{};
    expect_eq(shim::BCryptHash(0x131u, const_cast<char*>("Jefe"), 4,
                               const_cast<char*>("what do ya want for nothing?"), 28, hmac_out, 32),
              kStatusSuccess, "BCryptHash HMAC-SHA256");
    expect_str(to_hex(hmac_out, 32), "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843",
               "HMAC-SHA256 RFC 4231 #2");

    // Provider-opened MD5 & SHA1 sanity check.
    expect_eq(shim::BCryptOpenAlgorithmProvider(&alg, const_cast<uint16_t*>(kMd5), nullptr, 0), kStatusSuccess,
              "open MD5");
    expect_eq(shim::BCryptCloseAlgorithmProvider(alg, 0), kStatusSuccess, "close MD5");
    expect_eq(shim::BCryptOpenAlgorithmProvider(&alg, const_cast<uint16_t*>(kSha1), nullptr, 0), kStatusSuccess,
              "open SHA1");
    expect_eq(shim::BCryptCloseAlgorithmProvider(alg, 0), kStatusSuccess, "close SHA1");
}

}  // namespace

int main() {
    test_command_line_quoting();
    test_mutex_handles_and_file_rejection();
    test_expand_environment_strings();
    test_dynamic_time_zone_info();
    test_aligned_and_system_shims();
    test_bcrypt_hashing();
    if (failed) {
        std::fprintf(stderr, "%d win32_vita_shim test(s) failed\n", failed);
        return 1;
    }
    return 0;
}
