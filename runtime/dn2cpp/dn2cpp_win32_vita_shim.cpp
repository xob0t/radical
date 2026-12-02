// PS Vita compatibility shim for Windows .NET CoreLib P/Invokes emitted when
// transpiling on a Windows host SDK (CreateFileW, ReadFile, WriteFile,
// QueryPerformanceCounter, etc.), backed directly by vitasdk sceIo and
// sceKernelGetProcessTimeWide(). MIT License.
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#ifdef __vita__
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#endif

namespace {

thread_local uint32_t g_last_error = 0;

constexpr uint32_t kErrSuccess = 0;
constexpr uint32_t kErrFileNotFound = 2;
constexpr uint32_t kErrPathNotFound = 3;
constexpr uint32_t kErrAccessDenied = 5;
constexpr uint32_t kErrInvalidHandle = 6;
constexpr uint32_t kErrNotSupported = 50;
constexpr uint32_t kErrFileExists = 80;
constexpr uint32_t kErrInvalidParam = 87;
constexpr uint32_t kErrAlreadyExists = 183;

void set_win_err(uint32_t err, int posix_err = 0) {
    g_last_error = err;
    errno = posix_err ? posix_err : static_cast<int>(err);
}

#ifdef __vita__
uint32_t sce_err_to_win32(int rc) {
    uint32_t low = static_cast<uint32_t>(rc) & 0xFFFFu;
    if (low == 2) return kErrFileNotFound;
    if (low == 13) return kErrAccessDenied;
    if (low == 17) return kErrAlreadyExists;
    if (low == 22) return kErrInvalidParam;
    return kErrAccessDenied;
}
#endif

// Convert a Windows UTF-16 path (possibly prefixed with "\\?\" or containing backslashes)
// into a PS Vita UTF-8 path (preserving "ux0:", "app0:", etc.).
std::string utf16_path_to_vita_utf8(const void* wpath) {
    if (!wpath) return {};
    const auto* p = static_cast<const uint16_t*>(wpath);
    std::string out;
    // Strip Windows extended-length prefix "\\?\" if present.
    if (p[0] == '\\' && p[1] == '\\' && p[2] == '?' && p[3] == '\\') p += 4;
    for (; *p; ++p) {
        uint32_t cp = *p;
        if (cp == '\\') cp = '/';
        if (cp >= 0xD800 && cp <= 0xDBFF && p[1] >= 0xDC00 && p[1] <= 0xDFFF) {
            cp = 0x10000u + (((cp - 0xD800u) << 10) | (p[1] - 0xDC00u));
            ++p;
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
    (void)file_part;
    if (!file_name) {
        set_win_err(kErrInvalidParam, EINVAL);
        return 0;
    }
    const auto* src = static_cast<const uint16_t*>(file_name);
    uint32_t len = 0;
    while (src[len]) ++len;
    if (buffer && buffer_len > len) {
        auto* dst = static_cast<uint16_t*>(buffer);
        for (uint32_t i = 0; i <= len; ++i) dst[i] = (src[i] == '\\') ? '/' : src[i];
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
    int fd = handle_to_fd(handle);
    if (fd < 0) {
        set_win_err(kErrInvalidHandle, EBADF);
        return 0;
    }
#ifdef __vita__
    sceIoClose(fd);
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
#ifdef __vita__
    if (overlapped) {
        const auto* ov = static_cast<const WinOverlapped*>(overlapped);
        int64_t off = static_cast<int64_t>((static_cast<uint64_t>(ov->offset_high) << 32) | ov->offset);
        sceIoLseek(fd, off, SCE_SEEK_SET);
    }
    int rc = sceIoRead(fd, buffer, static_cast<SceSize>(num_bytes));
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
#ifdef __vita__
    if (overlapped) {
        const auto* ov = static_cast<const WinOverlapped*>(overlapped);
        int64_t off = static_cast<int64_t>((static_cast<uint64_t>(ov->offset_high) << 32) | ov->offset);
        sceIoLseek(fd, off, SCE_SEEK_SET);
    }
    int rc = sceIoWrite(fd, buffer, static_cast<SceSize>(num_bytes));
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
    set_win_err(kErrSuccess, 0);
    return 1;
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
    if (fd < 0 || !info) {
        set_win_err(kErrInvalidHandle, EBADF);
        return 0;
    }
#ifdef __vita__
    if (info_class == 1 /* FileStandardInfo */ && buf_size >= sizeof(WinFileStandardInfo)) {
        int64_t cur = sceIoLseek(fd, 0, SCE_SEEK_CUR);
        int64_t end = sceIoLseek(fd, 0, SCE_SEEK_END);
        if (cur >= 0) sceIoLseek(fd, cur, SCE_SEEK_SET);
        auto* st = static_cast<WinFileStandardInfo*>(info);
        std::memset(st, 0, sizeof(*st));
        st->allocation_size = (end > 0) ? end : 0;
        st->end_of_file = (end > 0) ? end : 0;
        st->number_of_links = 1;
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
    if (fd < 0 || !info) {
        set_win_err(kErrInvalidHandle, EBADF);
        return 0;
    }
    (void)info_class;
    (void)buf_size;
    set_win_err(kErrSuccess, 0);
    return 1;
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

}  // extern "C"
