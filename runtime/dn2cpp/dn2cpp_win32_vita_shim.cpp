// PS Vita compatibility shim for Windows .NET CoreLib P/Invokes emitted when
// transpiling on a Windows host SDK (CreateFileW, ReadFile, WriteFile,
// QueryPerformanceCounter, etc.), backed directly by vitasdk sceIo and
// sceKernelGetProcessTimeWide(). MIT License.
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef __vita__
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/rng.h>
#endif

namespace {

thread_local uint32_t g_last_error = 0;

constexpr uint32_t kErrSuccess = 0;
constexpr uint32_t kErrFileNotFound = 2;
constexpr uint32_t kErrPathNotFound = 3;
constexpr uint32_t kErrAccessDenied = 5;
constexpr uint32_t kErrInvalidHandle = 6;
constexpr uint32_t kErrNotEnoughMemory = 8;
constexpr uint32_t kErrNoMoreFiles = 18;
constexpr uint32_t kErrWriteProtect = 19;
constexpr uint32_t kErrNotSupported = 50;
constexpr uint32_t kErrFileExists = 80;
constexpr uint32_t kErrInvalidParam = 87;
constexpr uint32_t kErrDiskFull = 112;
constexpr uint32_t kErrNegativeSeek = 131;
constexpr uint32_t kErrDirNotEmpty = 145;
constexpr uint32_t kErrAlreadyExists = 183;

constexpr uint32_t kFileAttrDirectory = 0x10u;
constexpr uint32_t kFileAttrNormal = 0x80u;

constexpr uint32_t kStatusSuccess = 0x00000000u;
constexpr uint32_t kStatusNoMoreFiles = 0x80000006u;
constexpr uint32_t kStatusNotImplemented = 0xC0000002u;
constexpr uint32_t kStatusInvalidHandle = 0xC0000008u;
constexpr uint32_t kStatusInvalidParam = 0xC000000Du;
constexpr uint32_t kStatusObjectNameNotFound = 0xC0000034u;
constexpr uint32_t kStatusNotSupported = 0xC00000BBu;

std::mutex g_fd_table_mu;
std::unordered_map<int, std::shared_ptr<std::mutex>> g_fd_mutexes;

std::shared_ptr<std::mutex> get_fd_mutex(int fd) {
    std::lock_guard<std::mutex> lk(g_fd_table_mu);
    auto& m = g_fd_mutexes[fd];
    if (!m) m = std::make_shared<std::mutex>();
    return m;
}

void erase_fd_mutex(int fd) {
    std::lock_guard<std::mutex> lk(g_fd_table_mu);
    g_fd_mutexes.erase(fd);
}

void set_win_err(uint32_t err, int posix_err = 0) {
    g_last_error = err;
    errno = posix_err ? posix_err : static_cast<int>(err);
}

#ifdef __vita__
uint32_t sce_err_to_win32(int rc) {
    uint32_t low = static_cast<uint32_t>(rc) & 0xFFFFu;
    switch (low) {
        case 2:   return kErrFileNotFound;   // ENOENT
        case 9:   return kErrInvalidHandle;  // EBADF
        case 13:  return kErrAccessDenied;   // EACCES
        case 17:  return kErrAlreadyExists;  // EEXIST
        case 20:  return kErrPathNotFound;   // ENOTDIR
        case 21:  return kErrAccessDenied;   // EISDIR
        case 22:  return kErrInvalidParam;   // EINVAL
        case 28:  return kErrDiskFull;       // ENOSPC
        case 30:  return kErrWriteProtect;   // EROFS
        case 39:
        case 66:  return kErrDirNotEmpty;    // ENOTEMPTY
        case 78:
        case 88:  return kErrNotSupported;   // ENOSYS
        default:  return kErrAccessDenied;
    }
}
#endif

// Convert a Windows UTF-16 path (possibly prefixed with "\\?\" or "\??\" or containing backslashes)
// into a PS Vita UTF-8 path (preserving "ux0:", "app0:", etc.).
std::string utf16_len_path_to_vita_utf8(const uint16_t* p, size_t count) {
    if (!p || count == 0) return {};
    // Strip Windows extended-length "\\?\" or NT "\??\" prefix if present.
    if (count >= 4 && ((p[0] == '\\' && p[1] == '\\' && p[2] == '?' && p[3] == '\\') ||
                       (p[0] == '\\' && p[1] == '?' && p[2] == '?' && p[3] == '\\'))) {
        p += 4;
        count -= 4;
    }
    std::string out;
    out.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        uint32_t cp = p[i];
        if (cp == 0) break;
        if (cp == '\\') cp = '/';
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < count && p[i + 1] >= 0xDC00 && p[i + 1] <= 0xDFFF) {
            cp = 0x10000u + (((cp - 0xD800u) << 10) | (p[i + 1] - 0xDC00u));
            ++i;
        }
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    // Strip any leading slash accidentally placed before a Vita device prefix (e.g. "/ux0:data/...").
    size_t colon = out.find(':');
    if (colon != std::string::npos && colon > 1 && out[0] == '/') {
        bool has_slash_before = false;
        for (size_t i = 1; i < colon; ++i) {
            if (out[i] == '/') {
                has_slash_before = true;
                break;
            }
        }
        if (!has_slash_before) out.erase(0, 1);
    }
    return out;
}

std::string utf16_path_to_vita_utf8(const void* wpath) {
    if (!wpath) return {};
    const auto* p = static_cast<const uint16_t*>(wpath);
    size_t n = 0;
    while (p[n]) ++n;
    return utf16_len_path_to_vita_utf8(p, n);
}

std::u16string utf8_to_utf16_str(const std::string& s) {
    std::u16string out;
    out.reserve(s.size());
    const auto* p = reinterpret_cast<const uint8_t*>(s.data());
    size_t i = 0;
    while (i < s.size()) {
        uint32_t cp = 0;
        uint8_t c = p[i];
        if (c < 0x80) {
            cp = c;
            i += 1;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
            cp = ((c & 0x1Fu) << 6) | (p[i + 1] & 0x3Fu);
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
            cp = ((c & 0x0Fu) << 12) | ((p[i + 1] & 0x3Fu) << 6) | (p[i + 2] & 0x3Fu);
            i += 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < s.size()) {
            cp = ((c & 0x07u) << 18) | ((p[i + 1] & 0x3Fu) << 12) | ((p[i + 2] & 0x3Fu) << 6) | (p[i + 3] & 0x3Fu);
            i += 4;
        } else {
            cp = 0xFFFD;
            i += 1;
        }
        if (cp <= 0xFFFF) {
            out.push_back(static_cast<char16_t>(cp));
        } else {
            cp -= 0x10000;
            out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
        }
    }
    return out;
}

bool wildcard_match_ci(const char* pat, const char* str) {
    const char* star = nullptr;
    const char* ss = str;
    auto lower = [](unsigned char c) -> unsigned char { return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + 32) : c; };
    while (*str) {
        if (*pat == '*') {
            star = pat++;
            ss = str;
        } else if (*pat == '?' || lower(static_cast<unsigned char>(*pat)) == lower(static_cast<unsigned char>(*str))) {
            ++pat;
            ++str;
        } else if (star) {
            pat = star + 1;
            str = ++ss;
        } else {
            return false;
        }
    }
    while (*pat == '*') ++pat;
    return *pat == '\0';
}

struct WinFileTime {
    uint32_t low;
    uint32_t high;
};

struct WinFileAttributeData {
    int32_t file_attributes;
    WinFileTime creation_time;
    WinFileTime last_access_time;
    WinFileTime last_write_time;
    uint32_t file_size_high;
    uint32_t file_size_low;
};
static_assert(sizeof(WinFileAttributeData) == 36, "WinFileAttributeData size mismatch");

struct WinFindData {
    uint32_t file_attributes;
    WinFileTime creation_time;
    WinFileTime last_access_time;
    WinFileTime last_write_time;
    uint32_t file_size_high;
    uint32_t file_size_low;
    uint32_t reserved0;
    uint32_t reserved1;
    uint16_t file_name[260];
    uint16_t alternate_file_name[14];
};
static_assert(sizeof(WinFindData) == 592, "WinFindData size mismatch");

struct WinUnicodeString {
    uint16_t length;
    uint16_t maximum_length;
    intptr_t buffer;
};
static_assert(sizeof(WinUnicodeString) == 2 * sizeof(void*), "WinUnicodeString size mismatch");

struct WinObjectAttributes {
    uint32_t length;
    intptr_t root_directory;
    void* object_name;
    uint32_t attributes;
    void* security_descriptor;
    void* security_quality_of_service;
};
static_assert(sizeof(WinObjectAttributes) == 6 * sizeof(void*), "WinObjectAttributes size mismatch");

struct WinIoStatusBlock {
    uintptr_t status;
    intptr_t information;
};
static_assert(sizeof(WinIoStatusBlock) == 2 * sizeof(void*), "WinIoStatusBlock size mismatch");

struct WinFileFullDirInfo {
    uint32_t next_entry_offset;
    uint32_t file_index;
    int64_t creation_time;
    int64_t last_access_time;
    int64_t last_write_time;
    int64_t change_time;
    int64_t end_of_file;
    int64_t allocation_size;
    int32_t file_attributes;
    uint32_t file_name_length;
    uint32_t ea_size;
    uint16_t file_name[1];
};
static_assert(sizeof(WinFileFullDirInfo) == 72, "WinFileFullDirInfo size mismatch");

struct WinRtlOsVersionInfoEx {
    uint32_t os_version_info_size;
    uint32_t major_version;
    uint32_t minor_version;
    uint32_t build_number;
    uint32_t platform_id;
    uint16_t csd_version[128];
};
static_assert(sizeof(WinRtlOsVersionInfoEx) == 276, "WinRtlOsVersionInfoEx size mismatch");

struct DirEntry {
    std::string name;
    int64_t size = 0;
    bool is_dir = false;
};

struct DirEnumHandle {
    std::string path;
    std::vector<DirEntry> entries;
    size_t cursor = 0;
    bool populated = false;
};

constexpr intptr_t kDirHandleBase = 0x7F000000;
std::mutex g_dir_mu;
std::unordered_map<intptr_t, std::shared_ptr<DirEnumHandle>> g_dir_handles;
intptr_t g_next_dir_handle = 1;

bool is_dir_handle(intptr_t h) {
    std::lock_guard<std::mutex> lk(g_dir_mu);
    return g_dir_handles.find(h) != g_dir_handles.end();
}

intptr_t alloc_dir_handle(std::shared_ptr<DirEnumHandle> d) {
    std::lock_guard<std::mutex> lk(g_dir_mu);
    intptr_t h = kDirHandleBase + (g_next_dir_handle++);
    g_dir_handles[h] = std::move(d);
    return h;
}

std::shared_ptr<DirEnumHandle> find_dir_handle(intptr_t h) {
    std::lock_guard<std::mutex> lk(g_dir_mu);
    auto it = g_dir_handles.find(h);
    return (it != g_dir_handles.end()) ? it->second : nullptr;
}

bool close_dir_handle(intptr_t h) {
    std::lock_guard<std::mutex> lk(g_dir_mu);
    return g_dir_handles.erase(h) > 0;
}

bool populate_dir_entries(const std::string& path, std::vector<DirEntry>& out) {
    out.clear();
#ifdef __vita__
    SceUID dfd = sceIoDopen(path.c_str());
    if (dfd < 0) return false;
    SceIoDirent ent{};
    while (true) {
        std::memset(&ent, 0, sizeof(ent));
        int r = sceIoDread(dfd, &ent);
        if (r <= 0) break;
        DirEntry de;
        de.name = ent.d_name;
        de.size = ent.d_stat.st_size > 0 ? static_cast<int64_t>(ent.d_stat.st_size) : 0;
        de.is_dir = SCE_S_ISDIR(ent.d_stat.st_mode) != 0;
        out.push_back(std::move(de));
    }
    sceIoDclose(dfd);
    return true;
#else
    (void)path;
    return false;
#endif
}

struct FindHandle {
    std::vector<DirEntry> matches;
    size_t cursor = 0;
};

std::mutex g_find_mu;
std::unordered_map<intptr_t, std::shared_ptr<FindHandle>> g_find_handles;
intptr_t g_next_find_handle = 1;

void fill_win_find_data(WinFindData* dst, const DirEntry& de) {
    std::memset(dst, 0, sizeof(*dst));
    dst->file_attributes = de.is_dir ? kFileAttrDirectory : kFileAttrNormal;
    uint64_t sz = de.size > 0 ? static_cast<uint64_t>(de.size) : 0ULL;
    dst->file_size_low = static_cast<uint32_t>(sz & 0xFFFFFFFFu);
    dst->file_size_high = static_cast<uint32_t>(sz >> 32);
    std::u16string u16 = utf8_to_utf16_str(de.name);
    size_t n = u16.size() < 259 ? u16.size() : 259;
    for (size_t i = 0; i < n; ++i) dst->file_name[i] = static_cast<uint16_t>(u16[i]);
    dst->file_name[n] = 0;
}

std::mutex g_rng_mu;
uint64_t g_rng_state = 0x9E3779B97F4A7C15ULL;

void fill_random_bytes(uint8_t* out, size_t len) {
    if (!out || len == 0) return;
#ifdef __vita__
    size_t pos = 0;
    bool hw_ok = true;
    while (pos < len) {
        size_t chunk = (len - pos > 64) ? 64 : (len - pos);
        if (sceKernelGetRandomNumber(out + pos, static_cast<SceSize>(chunk)) < 0) {
            hw_ok = false;
            break;
        }
        pos += chunk;
    }
    if (hw_ok) return;
#endif
    std::lock_guard<std::mutex> lk(g_rng_mu);
#ifdef __vita__
    g_rng_state ^= static_cast<uint64_t>(sceKernelGetProcessTimeWide()) * 0xBF58476D1CE4E5B9ULL;
#endif
    if (g_rng_state == 0) g_rng_state = 0x9E3779B97F4A7C15ULL;
    for (size_t i = 0; i < len; ++i) {
        g_rng_state ^= g_rng_state << 13;
        g_rng_state ^= g_rng_state >> 7;
        g_rng_state ^= g_rng_state << 17;
        out[i] = static_cast<uint8_t>(g_rng_state >> 24);
    }
}

// Win32 OVERLAPPED layout (32-bit pointer width on PS Vita ARMv7).
struct WinOverlapped {
    uintptr_t internal;
    uintptr_t internal_high;
    uint32_t offset;
    uint32_t offset_high;
    intptr_t event;
};

struct WinFileStandardInfo {
    int64_t allocation_size;
    int64_t end_of_file;
    uint32_t number_of_links;
    uint8_t delete_pending;
    uint8_t directory;
    uint8_t pad[2];
};

// Encode SceUID >= 0 as non-zero positive handle (fd + 1) so handle 0 / -1 remain invalid.
inline intptr_t fd_to_handle(int fd) { return (fd < 0) ? static_cast<intptr_t>(-1) : static_cast<intptr_t>(fd + 1); }
inline int handle_to_fd(intptr_t h) { return (h <= 0) ? -1 : static_cast<int>(h - 1); }

}  // namespace

extern "C" {

int32_t GetLastError() { return static_cast<int32_t>(g_last_error); }

void SetLastError(int32_t err) {
    g_last_error = static_cast<uint32_t>(err);
    errno = err;
}

int32_t SetThreadErrorMode(uint32_t new_mode, void* old_mode) {
    (void)new_mode;
    if (old_mode) *static_cast<uint32_t*>(old_mode) = 0;
    return 1;
}

intptr_t LocalAlloc(uint32_t flags, uintptr_t bytes) {
    constexpr uint32_t kLmemZeroInit = 0x0040u;
    size_t sz = bytes ? static_cast<size_t>(bytes) : 1u;
    void* p = (flags & kLmemZeroInit) ? std::calloc(1, sz) : std::malloc(sz);
    if (!p) {
        set_win_err(kErrNotEnoughMemory, ENOMEM);
        return 0;
    }
    set_win_err(kErrSuccess, 0);
    return reinterpret_cast<intptr_t>(p);
}

intptr_t LocalFree(intptr_t mem) {
    std::free(reinterpret_cast<void*>(mem));
    return 0;
}

uint32_t RtlNtStatusToDosError(int32_t status) {
    if (status == 0) return kErrSuccess;
    return kErrAccessDenied;
}

int32_t FormatMessageW(int32_t flags, intptr_t source, uint32_t message_id, int32_t language_id, void* buffer,
                       int32_t size, intptr_t args) {
    (void)flags;
    (void)source;
    (void)language_id;
    (void)args;
    if (!buffer || size <= 0) return 0;
    char tmp[64];
    int n = std::snprintf(tmp, sizeof(tmp), "Vita IO error %u", static_cast<unsigned>(message_id));
    if (n <= 0) return 0;
    auto* dst = static_cast<uint16_t*>(buffer);
    int copy = (n < size - 1) ? n : (size - 1);
    for (int i = 0; i < copy; ++i) dst[i] = static_cast<uint16_t>(static_cast<unsigned char>(tmp[i]));
    dst[copy] = 0;
    return copy;
}

int32_t QueryPerformanceFrequency(void* freq) {
    if (freq) *static_cast<int64_t*>(freq) = 1000000LL;  // microseconds (sceKernelGetProcessTimeWide)
    return 1;
}

int32_t QueryPerformanceCounter(void* count) {
    if (count) {
#ifdef __vita__
        *static_cast<int64_t*>(count) = static_cast<int64_t>(sceKernelGetProcessTimeWide());
#else
        *static_cast<int64_t*>(count) = 0;
#endif
    }
    return 1;
}

int32_t QueryUnbiasedInterruptTime(void* time_100ns) {
    if (time_100ns) {
#ifdef __vita__
        *static_cast<uint64_t*>(time_100ns) = static_cast<uint64_t>(sceKernelGetProcessTimeWide()) * 10ULL;
#else
        *static_cast<uint64_t*>(time_100ns) = 0;
#endif
    }
    return 1;
}

uint32_t GetFullPathNameW(void* file_name, uint32_t buffer_len, void* buffer, intptr_t file_part) {
    if (!file_name) {
        set_win_err(kErrInvalidParam, EINVAL);
        return 0;
    }
    const auto* src = static_cast<const uint16_t*>(file_name);
    if (src[0] == '\\' && src[1] == '\\' && src[2] == '?' && src[3] == '\\') src += 4;
    std::u16string raw;
    for (; *src; ++src) raw.push_back((*src == u'\\') ? u'/' : static_cast<char16_t>(*src));

    // Determine root prefix: Vita device prefix (e.g. "ux0:/", "app0:/"), leading '/', or relative -> "app0:/".
    std::u16string prefix;
    size_t pos = 0;
    size_t colon = raw.find(u':');
    size_t first_slash = raw.find(u'/');
    if (colon != std::u16string::npos && colon > 0 && (first_slash == std::u16string::npos || colon < first_slash)) {
        prefix = raw.substr(0, colon + 1);
        pos = colon + 1;
        if (pos < raw.size() && raw[pos] == u'/') {
            prefix.push_back(u'/');
            ++pos;
        }
    } else if (!raw.empty() && raw[0] == u'/') {
        prefix = u"/";
        pos = 1;
    } else {
        prefix = u"app0:/";
        pos = 0;
    }

    // Resolve '.' and '..' components.
    std::vector<std::u16string> parts;
    const bool trailing_slash = !raw.empty() && raw.back() == u'/';
    while (pos < raw.size()) {
        while (pos < raw.size() && raw[pos] == u'/') ++pos;
        if (pos >= raw.size()) break;
        size_t end = raw.find(u'/', pos);
        if (end == std::u16string::npos) end = raw.size();
        std::u16string seg = raw.substr(pos, end - pos);
        if (seg == u".") {
            // skip
        } else if (seg == u"..") {
            if (!parts.empty()) parts.pop_back();
        } else {
            parts.push_back(std::move(seg));
        }
        pos = end;
    }

    std::u16string norm = prefix;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) norm.push_back(u'/');
        norm += parts[i];
    }
    if (trailing_slash && !parts.empty() && norm.back() != u'/') norm.push_back(u'/');

    const uint32_t len = static_cast<uint32_t>(norm.size());
    if (buffer && buffer_len > len) {
        auto* dst = static_cast<uint16_t*>(buffer);
        for (uint32_t i = 0; i < len; ++i) dst[i] = static_cast<uint16_t>(norm[i]);
        dst[len] = 0;
        if (file_part) {
            auto** out_part = reinterpret_cast<uint16_t**>(file_part);
            if (trailing_slash || parts.empty()) {
                *out_part = nullptr;
            } else {
                size_t last_sep = norm.find_last_of(u"/:");
                *out_part = (last_sep == std::u16string::npos) ? dst : (dst + last_sep + 1);
            }
        }
        set_win_err(kErrSuccess, 0);
        return len;
    }
    return len + 1;
}

uint32_t GetLongPathNameW(void* short_path, void* long_path, uint32_t buffer_len) {
    return GetFullPathNameW(short_path, buffer_len, long_path, 0);
}

intptr_t CreateFileW(void* file_name, int32_t desired_access, int32_t share_mode, void* sec_attrs,
                     int32_t creation_disp, int32_t flags_and_attrs, intptr_t template_file) {
    (void)share_mode;
    (void)sec_attrs;
    (void)flags_and_attrs;
    (void)template_file;
    std::string path = utf16_path_to_vita_utf8(file_name);
    if (path.empty()) {
        set_win_err(kErrPathNotFound, ENOENT);
        return -1;
    }
#ifdef __vita__
    constexpr uint32_t kGenericRead = 0x80000000u;
    constexpr uint32_t kGenericWrite = 0x40000000u;
    constexpr uint32_t kFileReadData = 0x0001u;
    constexpr uint32_t kFileWriteData = 0x0002u;
    constexpr uint32_t kFileAppendData = 0x0004u;
    const uint32_t acc = static_cast<uint32_t>(desired_access);
    const bool want_r = (acc & (kGenericRead | kFileReadData)) != 0;
    const bool want_w = (acc & (kGenericWrite | kFileWriteData | kFileAppendData)) != 0;
    int flags = 0;
    if (want_r && want_w) flags = SCE_O_RDWR;
    else if (want_w) flags = SCE_O_WRONLY;
    else flags = SCE_O_RDONLY;

    switch (creation_disp) {
        case 1: /* CREATE_NEW */
            flags |= SCE_O_CREAT | SCE_O_EXCL;
            break;
        case 2: /* CREATE_ALWAYS */
            flags |= SCE_O_CREAT | SCE_O_TRUNC;
            break;
        case 3: /* OPEN_EXISTING */
            break;
        case 4: /* OPEN_ALWAYS */
            flags |= SCE_O_CREAT;
            break;
        case 5: /* TRUNCATE_EXISTING */
            flags |= SCE_O_TRUNC;
            break;
        default:
            break;
    }
    if (acc & kFileAppendData) flags |= SCE_O_APPEND;

    int fd = sceIoOpen(path.c_str(), flags, 0777);
    if (fd < 0) {
        set_win_err(sce_err_to_win32(fd), ENOENT);
        return -1;
    }
    set_win_err(kErrSuccess, 0);
    return fd_to_handle(fd);
#else
    (void)desired_access;
    (void)creation_disp;
    set_win_err(kErrNotSupported, ENOSYS);
    return -1;
#endif
}

int32_t CloseHandle(intptr_t handle) {
    if (is_dir_handle(handle)) {
        if (!close_dir_handle(handle)) {
            set_win_err(kErrInvalidHandle, EBADF);
            return 0;
        }
        set_win_err(kErrSuccess, 0);
        return 1;
    }
    int fd = handle_to_fd(handle);
    if (fd < 0) {
        set_win_err(kErrInvalidHandle, EBADF);
        return 0;
    }
    auto mu = get_fd_mutex(fd);
    std::lock_guard<std::mutex> lk(*mu);
#ifdef __vita__
    int rc = sceIoClose(fd);
    erase_fd_mutex(fd);
    if (rc < 0) {
        set_win_err(sce_err_to_win32(rc), EIO);
        return 0;
    }
#else
    erase_fd_mutex(fd);
#endif
    set_win_err(kErrSuccess, 0);
    return 1;
}

int32_t ReadFile(intptr_t handle, void* buffer, int32_t num_bytes, void* bytes_read, void* overlapped) {
    int fd = handle_to_fd(handle);
    if (fd < 0) {
        set_win_err(kErrInvalidHandle, EBADF);
        return 0;
    }
    if (num_bytes < 0 || (num_bytes > 0 && !buffer)) {
        set_win_err(kErrInvalidParam, EINVAL);
        return 0;
    }
#ifdef __vita__
    auto mu = get_fd_mutex(fd);
    std::lock_guard<std::mutex> lk(*mu);
    int rc = 0;
    if (overlapped) {
        const auto* ov = static_cast<const WinOverlapped*>(overlapped);
        int64_t off = static_cast<int64_t>((static_cast<uint64_t>(ov->offset_high) << 32) | ov->offset);
        if (off < 0) {
            set_win_err(kErrNegativeSeek, EINVAL);
            return 0;
        }
        rc = sceIoPread(fd, buffer, static_cast<SceSize>(num_bytes), static_cast<SceOff>(off));
    } else {
        rc = sceIoRead(fd, buffer, static_cast<SceSize>(num_bytes));
    }
    if (rc < 0) {
        set_win_err(sce_err_to_win32(rc), EIO);
        return 0;
    }
    if (bytes_read) *static_cast<int32_t*>(bytes_read) = rc;
    set_win_err(kErrSuccess, 0);
    return 1;
#else
    (void)buffer;
    (void)num_bytes;
    (void)bytes_read;
    (void)overlapped;
    return 0;
#endif
}

int32_t WriteFile(intptr_t handle, void* buffer, int32_t num_bytes, void* bytes_written, void* overlapped) {
    int fd = handle_to_fd(handle);
    if (fd < 0) {
        set_win_err(kErrInvalidHandle, EBADF);
        return 0;
    }
    if (num_bytes < 0 || (num_bytes > 0 && !buffer)) {
        set_win_err(kErrInvalidParam, EINVAL);
        return 0;
    }
#ifdef __vita__
    auto mu = get_fd_mutex(fd);
    std::lock_guard<std::mutex> lk(*mu);
    int rc = 0;
    if (overlapped) {
        const auto* ov = static_cast<const WinOverlapped*>(overlapped);
        int64_t off = static_cast<int64_t>((static_cast<uint64_t>(ov->offset_high) << 32) | ov->offset);
        if (off < 0) {
            set_win_err(kErrNegativeSeek, EINVAL);
            return 0;
        }
        rc = sceIoPwrite(fd, buffer, static_cast<SceSize>(num_bytes), static_cast<SceOff>(off));
    } else {
        rc = sceIoWrite(fd, buffer, static_cast<SceSize>(num_bytes));
    }
    if (rc < 0) {
        set_win_err(sce_err_to_win32(rc), EIO);
        return 0;
    }
    if (bytes_written) *static_cast<int32_t*>(bytes_written) = rc;
    set_win_err(kErrSuccess, 0);
    return 1;
#else
    (void)buffer;
    (void)num_bytes;
    (void)bytes_written;
    (void)overlapped;
    return 0;
#endif
}

int32_t FlushFileBuffers(intptr_t handle) {
    int fd = handle_to_fd(handle);
    if (fd < 0) {
        set_win_err(kErrInvalidHandle, EBADF);
        return 0;
    }
#ifdef __vita__
    auto mu = get_fd_mutex(fd);
    std::lock_guard<std::mutex> lk(*mu);
    int rc = sceIoSyncByFd(fd, 0);
    if (rc < 0) {
        set_win_err(sce_err_to_win32(rc), EIO);
        return 0;
    }
    set_win_err(kErrSuccess, 0);
    return 1;
#else
    set_win_err(kErrNotSupported, ENOSYS);
    return 0;
#endif
}

int32_t DeleteFileW(void* file_name) {
    std::string path = utf16_path_to_vita_utf8(file_name);
#ifdef __vita__
    int rc = sceIoRemove(path.c_str());
    if (rc < 0) {
        set_win_err(sce_err_to_win32(rc), ENOENT);
        return 0;
    }
    set_win_err(kErrSuccess, 0);
    return 1;
#else
    (void)path;
    return 0;
#endif
}

int32_t GetFileType(intptr_t handle) {
    if (handle_to_fd(handle) < 0) {
        set_win_err(kErrInvalidHandle, EBADF);
        return 0;
    }
    set_win_err(kErrSuccess, 0);
    return 1;  // FILE_TYPE_DISK
}

int32_t GetFileInformationByHandleEx(intptr_t handle, int32_t info_class, void* info, uint32_t buf_size) {
    int fd = handle_to_fd(handle);
    if (fd < 0) {
        set_win_err(kErrInvalidHandle, EBADF);
        return 0;
    }
    if (!info) {
        set_win_err(kErrInvalidParam, EINVAL);
        return 0;
    }
#ifdef __vita__
    if (info_class == 1 /* FileStandardInfo */) {
        if (buf_size < sizeof(WinFileStandardInfo)) {
            set_win_err(kErrInvalidParam, EINVAL);
            return 0;
        }
        auto mu = get_fd_mutex(fd);
        std::lock_guard<std::mutex> lk(*mu);
        SceIoStat io_st{};
        int rc = sceIoGetstatByFd(fd, &io_st);
        if (rc < 0) {
            set_win_err(sce_err_to_win32(rc), EIO);
            return 0;
        }
        auto* st = static_cast<WinFileStandardInfo*>(info);
        std::memset(st, 0, sizeof(*st));
        st->allocation_size = (io_st.st_size > 0) ? io_st.st_size : 0;
        st->end_of_file = (io_st.st_size > 0) ? io_st.st_size : 0;
        st->number_of_links = 1;
        st->directory = SCE_S_ISDIR(io_st.st_mode) ? 1 : 0;
        set_win_err(kErrSuccess, 0);
        return 1;
    }
#endif
    (void)info_class;
    (void)buf_size;
    set_win_err(kErrNotSupported, ENOSYS);
    return 0;
}

int32_t SetFileInformationByHandle(intptr_t handle, int32_t info_class, void* info, uint32_t buf_size) {
    int fd = handle_to_fd(handle);
    if (fd < 0) {
        set_win_err(kErrInvalidHandle, EBADF);
        return 0;
    }
    if (!info) {
        set_win_err(kErrInvalidParam, EINVAL);
        return 0;
    }
#ifdef __vita__
    if (info_class == 6 /* FileEndOfFileInfo */) {
        if (buf_size < sizeof(int64_t)) {
            set_win_err(kErrInvalidParam, EINVAL);
            return 0;
        }
        int64_t new_len = *static_cast<const int64_t*>(info);
        if (new_len < 0) {
            set_win_err(kErrInvalidParam, EINVAL);
            return 0;
        }
        auto mu = get_fd_mutex(fd);
        std::lock_guard<std::mutex> lk(*mu);
        SceIoStat io_st{};
        io_st.st_size = static_cast<SceOff>(new_len);
        int rc = sceIoChstatByFd(fd, &io_st, SCE_CST_SIZE);
        if (rc < 0) {
            set_win_err(sce_err_to_win32(rc), EIO);
            return 0;
        }
        set_win_err(kErrSuccess, 0);
        return 1;
    }
#endif
    (void)info_class;
    (void)buf_size;
    set_win_err(kErrNotSupported, ENOSYS);
    return 0;
}

int32_t NtQueryInformationFile(intptr_t handle, void* io_status, void* file_info, uint32_t length,
                               uint32_t info_class) {
    if (handle_to_fd(handle) < 0) return static_cast<int32_t>(0xC0000008);  // STATUS_INVALID_HANDLE
    if (io_status) std::memset(io_status, 0, 2 * sizeof(uintptr_t));
    if (info_class == 16 /* FileModeInformation */ && file_info && length >= 4) {
        *static_cast<uint32_t*>(file_info) = 0x20u;  // FILE_SYNCHRONOUS_IO_NONALERT
        return 0;
    }
    return static_cast<int32_t>(0xC0000002);  // STATUS_NOT_IMPLEMENTED
}

int32_t DeviceIoControl(intptr_t handle, uint32_t code, void* in_buf, uint32_t in_size, void* out_buf,
                        uint32_t out_size, void* bytes_returned, intptr_t overlapped) {
    (void)handle;
    (void)code;
    (void)in_buf;
    (void)in_size;
    (void)out_buf;
    (void)out_size;
    (void)bytes_returned;
    (void)overlapped;
    set_win_err(kErrNotSupported, ENOSYS);
    return 0;
}

int32_t CreateDirectoryW(void* path_name, void* sec_attrs) {
    (void)sec_attrs;
    std::string path = utf16_path_to_vita_utf8(path_name);
    if (path.empty()) {
        set_win_err(kErrPathNotFound, ENOENT);
        return 0;
    }
#ifdef __vita__
    int rc = sceIoMkdir(path.c_str(), 0777);
    if (rc < 0) {
        set_win_err(sce_err_to_win32(rc), EIO);
        return 0;
    }
    set_win_err(kErrSuccess, 0);
    return 1;
#else
    set_win_err(kErrNotSupported, ENOSYS);
    return 0;
#endif
}

int32_t RemoveDirectoryW(void* path_name) {
    std::string path = utf16_path_to_vita_utf8(path_name);
    if (path.empty()) {
        set_win_err(kErrPathNotFound, ENOENT);
        return 0;
    }
#ifdef __vita__
    int rc = sceIoRmdir(path.c_str());
    if (rc < 0) {
        set_win_err(sce_err_to_win32(rc), EIO);
        return 0;
    }
    set_win_err(kErrSuccess, 0);
    return 1;
#else
    set_win_err(kErrNotSupported, ENOSYS);
    return 0;
#endif
}

int32_t DeleteVolumeMountPointW(void* mount_point) {
    (void)mount_point;
    set_win_err(kErrNotSupported, ENOSYS);
    return 0;
}

int32_t GetFileAttributesExW(void* file_name, uint32_t info_level, void* file_info) {
    (void)info_level;
    if (!file_name || !file_info) {
        set_win_err(kErrInvalidParam, EINVAL);
        return 0;
    }
    std::string path = utf16_path_to_vita_utf8(file_name);
    if (path.empty()) {
        set_win_err(kErrPathNotFound, ENOENT);
        return 0;
    }
#ifdef __vita__
    SceIoStat st{};
    int rc = sceIoGetstat(path.c_str(), &st);
    if (rc < 0) {
        set_win_err(sce_err_to_win32(rc), ENOENT);
        return 0;
    }
    auto* dst = static_cast<WinFileAttributeData*>(file_info);
    std::memset(dst, 0, sizeof(*dst));
    dst->file_attributes = SCE_S_ISDIR(st.st_mode) ? static_cast<int32_t>(kFileAttrDirectory)
                                                   : static_cast<int32_t>(kFileAttrNormal);
    uint64_t sz = st.st_size > 0 ? static_cast<uint64_t>(st.st_size) : 0ULL;
    dst->file_size_low = static_cast<uint32_t>(sz & 0xFFFFFFFFu);
    dst->file_size_high = static_cast<uint32_t>(sz >> 32);
    set_win_err(kErrSuccess, 0);
    return 1;
#else
    set_win_err(kErrNotSupported, ENOSYS);
    return 0;
#endif
}

int32_t MoveFileExW(void* existing_name, void* new_name, uint32_t flags) {
    constexpr uint32_t kMoveFileReplaceExisting = 0x1u;
    std::string src = utf16_path_to_vita_utf8(existing_name);
    std::string dst = utf16_path_to_vita_utf8(new_name);
    if (src.empty() || dst.empty()) {
        set_win_err(kErrInvalidParam, EINVAL);
        return 0;
    }
#ifdef __vita__
    if (flags & kMoveFileReplaceExisting) {
        SceIoStat st{};
        if (sceIoGetstat(dst.c_str(), &st) >= 0 && !SCE_S_ISDIR(st.st_mode)) {
            sceIoRemove(dst.c_str());
        }
    }
    int rc = sceIoRename(src.c_str(), dst.c_str());
    if (rc < 0) {
        set_win_err(sce_err_to_win32(rc), EIO);
        return 0;
    }
    set_win_err(kErrSuccess, 0);
    return 1;
#else
    (void)flags;
    set_win_err(kErrNotSupported, ENOSYS);
    return 0;
#endif
}

int32_t ReplaceFileW(void* replaced_name, void* replacement_name, void* backup_name, int32_t flags, intptr_t exclude,
                     intptr_t reserved) {
    (void)flags;
    (void)exclude;
    (void)reserved;
    std::string target = utf16_path_to_vita_utf8(replaced_name);
    std::string repl = utf16_path_to_vita_utf8(replacement_name);
    std::string backup = utf16_path_to_vita_utf8(backup_name);
    if (target.empty() || repl.empty()) {
        set_win_err(kErrInvalidParam, EINVAL);
        return 0;
    }
#ifdef __vita__
    if (!backup.empty()) {
        sceIoRemove(backup.c_str());
        sceIoRename(target.c_str(), backup.c_str());
    } else {
        sceIoRemove(target.c_str());
    }
    int rc = sceIoRename(repl.c_str(), target.c_str());
    if (rc < 0) {
        set_win_err(sce_err_to_win32(rc), EIO);
        return 0;
    }
    set_win_err(kErrSuccess, 0);
    return 1;
#else
    set_win_err(kErrNotSupported, ENOSYS);
    return 0;
#endif
}

intptr_t FindFirstFileExW(void* file_name, uint32_t info_level, void* find_data, uint32_t search_op,
                          intptr_t search_filter, int32_t additional_flags) {
    (void)info_level;
    (void)search_op;
    (void)search_filter;
    (void)additional_flags;
    if (!file_name || !find_data) {
        set_win_err(kErrInvalidParam, EINVAL);
        return -1;
    }
    std::string full = utf16_path_to_vita_utf8(file_name);
    if (full.empty()) {
        set_win_err(kErrFileNotFound, ENOENT);
        return -1;
    }
    size_t slash = full.find_last_of('/');
    std::string dir;
    std::string pat;
    if (slash == std::string::npos) {
        size_t colon = full.find(':');
        if (colon != std::string::npos) {
            dir = full.substr(0, colon + 1);
            pat = full.substr(colon + 1);
        } else {
            dir = "app0:/";
            pat = full;
        }
    } else {
        dir = full.substr(0, slash);
        pat = full.substr(slash + 1);
    }
    if (pat.empty()) pat = "*";
    std::vector<DirEntry> all;
    if (!populate_dir_entries(dir, all)) {
        set_win_err(kErrPathNotFound, ENOENT);
        return -1;
    }
    auto fh = std::make_shared<FindHandle>();
    for (auto& de : all) {
        if (wildcard_match_ci(pat.c_str(), de.name.c_str())) {
            fh->matches.push_back(std::move(de));
        }
    }
    if (fh->matches.empty()) {
        set_win_err(kErrFileNotFound, ENOENT);
        return -1;
    }
    fill_win_find_data(static_cast<WinFindData*>(find_data), fh->matches[0]);
    fh->cursor = 1;
    std::lock_guard<std::mutex> lk(g_find_mu);
    intptr_t handle = g_next_find_handle++;
    g_find_handles[handle] = std::move(fh);
    set_win_err(kErrSuccess, 0);
    return handle;
}

int32_t FindNextFileW(intptr_t find_handle, void* find_data) {
    if (!find_data) {
        set_win_err(kErrInvalidParam, EINVAL);
        return 0;
    }
    std::shared_ptr<FindHandle> fh;
    {
        std::lock_guard<std::mutex> lk(g_find_mu);
        auto it = g_find_handles.find(find_handle);
        if (it != g_find_handles.end()) fh = it->second;
    }
    if (!fh) {
        set_win_err(kErrInvalidHandle, EBADF);
        return 0;
    }
    if (fh->cursor >= fh->matches.size()) {
        set_win_err(kErrNoMoreFiles, ENOENT);
        return 0;
    }
    fill_win_find_data(static_cast<WinFindData*>(find_data), fh->matches[fh->cursor++]);
    set_win_err(kErrSuccess, 0);
    return 1;
}

int32_t FindClose(intptr_t find_handle) {
    std::lock_guard<std::mutex> lk(g_find_mu);
    if (g_find_handles.erase(find_handle) == 0) {
        set_win_err(kErrInvalidHandle, EBADF);
        return 0;
    }
    set_win_err(kErrSuccess, 0);
    return 1;
}

uint32_t NtCreateFile(void* file_handle, uint32_t desired_access, void* object_attributes, void* io_status_block,
                      void* allocation_size, int32_t file_attributes, int32_t share_access, uint32_t create_disposition,
                      uint32_t create_options, void* ea_buffer, uint32_t ea_length) {
    (void)desired_access;
    (void)allocation_size;
    (void)file_attributes;
    (void)share_access;
    (void)create_disposition;
    (void)ea_buffer;
    (void)ea_length;
    if (!file_handle || !object_attributes) return kStatusInvalidParam;
    const auto* oa = static_cast<const WinObjectAttributes*>(object_attributes);
    std::string path;
    if (oa->object_name) {
        const auto* us = static_cast<const WinUnicodeString*>(oa->object_name);
        if (us->buffer && us->length > 0) {
            path = utf16_len_path_to_vita_utf8(reinterpret_cast<const uint16_t*>(us->buffer), us->length / 2);
        }
    }
    if (oa->root_directory && is_dir_handle(oa->root_directory)) {
        auto base = find_dir_handle(oa->root_directory);
        if (base && !base->path.empty()) {
            if (path.empty()) {
                path = base->path;
            } else {
                std::string prefix = base->path;
                if (!prefix.empty() && prefix.back() != '/' && prefix.back() != ':') prefix.push_back('/');
                path = prefix + path;
            }
        }
    }
    if (path.empty()) return kStatusObjectNameNotFound;
#ifdef __vita__
    constexpr uint32_t kFileDirectoryFile = 0x00000001u;
    SceIoStat st{};
    int stat_rc = sceIoGetstat(path.c_str(), &st);
    if ((create_options & kFileDirectoryFile) || (stat_rc >= 0 && SCE_S_ISDIR(st.st_mode))) {
        if (stat_rc < 0 || !SCE_S_ISDIR(st.st_mode)) return kStatusObjectNameNotFound;
        auto dh = std::make_shared<DirEnumHandle>();
        dh->path = std::move(path);
        intptr_t h = alloc_dir_handle(std::move(dh));
        *static_cast<intptr_t*>(file_handle) = h;
        if (io_status_block) {
            auto* iosb = static_cast<WinIoStatusBlock*>(io_status_block);
            iosb->status = kStatusSuccess;
            iosb->information = 1;  // FILE_OPENED
        }
        return kStatusSuccess;
    }
#else
    (void)create_options;
#endif
    (void)io_status_block;
    return kStatusNotSupported;
}

int32_t NtQueryDirectoryFile(intptr_t file_handle, intptr_t event, intptr_t apc_routine, intptr_t apc_context,
                             void* io_status_block, intptr_t file_info_buf, uint32_t length, uint32_t info_class,
                             uint8_t return_single_entry, void* file_name, uint8_t restart_scan) {
    (void)event;
    (void)apc_routine;
    (void)apc_context;
    (void)info_class;
    (void)file_name;
    auto dh = find_dir_handle(file_handle);
    if (!dh) return static_cast<int32_t>(kStatusInvalidHandle);
    if (!file_info_buf || length < sizeof(WinFileFullDirInfo)) return static_cast<int32_t>(kStatusInvalidParam);
    if (restart_scan || !dh->populated) {
        dh->populated = true;
        dh->cursor = 0;
        if (!populate_dir_entries(dh->path, dh->entries)) {
            return static_cast<int32_t>(kStatusNoMoreFiles);
        }
    }
    if (dh->cursor >= dh->entries.size()) {
        if (io_status_block) {
            auto* iosb = static_cast<WinIoStatusBlock*>(io_status_block);
            iosb->status = kStatusNoMoreFiles;
            iosb->information = 0;
        }
        return static_cast<int32_t>(kStatusNoMoreFiles);
    }
    auto* base = reinterpret_cast<uint8_t*>(file_info_buf);
    uint32_t offset = 0;
    WinFileFullDirInfo* prev = nullptr;
    while (dh->cursor < dh->entries.size()) {
        const DirEntry& de = dh->entries[dh->cursor];
        std::u16string u16 = utf8_to_utf16_str(de.name);
        uint32_t name_bytes = static_cast<uint32_t>(u16.size() * 2);
        uint32_t entry_size = static_cast<uint32_t>(offsetof(WinFileFullDirInfo, file_name)) + name_bytes;
        uint32_t aligned_size = (entry_size + 7u) & ~7u;
        if (offset + entry_size > length) {
            if (prev == nullptr) return static_cast<int32_t>(kStatusInvalidParam);
            break;
        }
        auto* info = reinterpret_cast<WinFileFullDirInfo*>(base + offset);
        std::memset(info, 0, entry_size);
        info->file_index = static_cast<uint32_t>(dh->cursor);
        info->end_of_file = de.size;
        info->allocation_size = de.size;
        info->file_attributes = de.is_dir ? static_cast<int32_t>(kFileAttrDirectory)
                                          : static_cast<int32_t>(kFileAttrNormal);
        info->file_name_length = name_bytes;
        if (name_bytes > 0) std::memcpy(info->file_name, u16.data(), name_bytes);
        if (prev) prev->next_entry_offset = offset - static_cast<uint32_t>(reinterpret_cast<uint8_t*>(prev) - base);
        prev = info;
        ++dh->cursor;
        offset += aligned_size;
        if (return_single_entry) break;
    }
    if (io_status_block) {
        auto* iosb = static_cast<WinIoStatusBlock*>(io_status_block);
        iosb->status = kStatusSuccess;
        iosb->information = static_cast<intptr_t>(offset);
    }
    return static_cast<int32_t>(kStatusSuccess);
}

int32_t RtlGetVersion(void* os_ver_info) {
    if (!os_ver_info) return static_cast<int32_t>(kStatusInvalidParam);
    auto* v = static_cast<WinRtlOsVersionInfoEx*>(os_ver_info);
    v->major_version = 10;
    v->minor_version = 0;
    v->build_number = 19041;
    v->platform_id = 2;  // VER_PLATFORM_WIN32_NT
    v->csd_version[0] = 0;
    return static_cast<int32_t>(kStatusSuccess);
}

uint32_t BCryptGenRandom(intptr_t algorithm, void* buffer, int32_t count, int32_t flags) {
    (void)algorithm;
    (void)flags;
    if (count < 0 || (count > 0 && !buffer)) return kStatusInvalidParam;
    fill_random_bytes(static_cast<uint8_t*>(buffer), static_cast<size_t>(count));
    return kStatusSuccess;
}

int32_t CoCreateGuid(void* guid) {
    if (!guid) return static_cast<int32_t>(0x80070057u);  // E_INVALIDARG
    auto* b = static_cast<uint8_t*>(guid);
    fill_random_bytes(b, 16);
    b[7] = static_cast<uint8_t>((b[7] & 0x0Fu) | 0x40u);  // version 4 (little-endian Data3 high nibble)
    b[8] = static_cast<uint8_t>((b[8] & 0x3Fu) | 0x80u);  // RFC 4122 variant
    return 0;  // S_OK
}

uint32_t BCryptOpenAlgorithmProvider(void* algorithm, void* alg_id, void* impl, int32_t flags) {
    (void)alg_id;
    (void)impl;
    (void)flags;
    if (algorithm) *static_cast<intptr_t*>(algorithm) = 0;
    return kStatusNotSupported;
}

uint32_t BCryptCloseAlgorithmProvider(intptr_t algorithm, int32_t flags) {
    (void)algorithm;
    (void)flags;
    return kStatusSuccess;
}

uint32_t BCryptSetProperty(intptr_t obj, void* prop, void* input, int32_t input_len, int32_t flags) {
    (void)obj;
    (void)prop;
    (void)input;
    (void)input_len;
    (void)flags;
    return kStatusNotSupported;
}

uint32_t BCryptImportKey(intptr_t algorithm, intptr_t import_key, void* blob_type, void* key_handle,
                         intptr_t key_object, int32_t key_object_len, void* input, int32_t input_len, int32_t flags) {
    (void)algorithm;
    (void)import_key;
    (void)blob_type;
    (void)key_object;
    (void)key_object_len;
    (void)input;
    (void)input_len;
    (void)flags;
    if (key_handle) *static_cast<intptr_t*>(key_handle) = 0;
    return kStatusNotSupported;
}

uint32_t BCryptDestroyKey(intptr_t key) {
    (void)key;
    return kStatusSuccess;
}

uint32_t BCryptEncrypt(intptr_t key, void* input, int32_t input_len, intptr_t padding_info, void* iv, int32_t iv_len,
                       void* output, int32_t output_len, void* result_len, int32_t flags) {
    (void)key;
    (void)input;
    (void)input_len;
    (void)padding_info;
    (void)iv;
    (void)iv_len;
    (void)output;
    (void)output_len;
    (void)result_len;
    (void)flags;
    return kStatusNotSupported;
}

uint32_t BCryptDecrypt(intptr_t key, void* input, int32_t input_len, intptr_t padding_info, void* iv, int32_t iv_len,
                       void* output, int32_t output_len, void* result_len, int32_t flags) {
    (void)key;
    (void)input;
    (void)input_len;
    (void)padding_info;
    (void)iv;
    (void)iv_len;
    (void)output;
    (void)output_len;
    (void)result_len;
    (void)flags;
    return kStatusNotSupported;
}

}  // extern "C"
