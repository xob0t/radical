// File operations for Windows CoreLib P/Invokes on statically linked consoles.
// Both backends return a negative code with POSIX errno in the low word,
// as expected by win32_shim_logic.h.
#pragma once

#ifdef __SWITCH__
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
extern "C" {
#include <switch/arm/counter.h>
#include <switch/kernel/random.h>
}
#endif

namespace radical::win32shim::io {

#ifdef __vita__
using Stat = SceIoStat;
constexpr int ReadOnly = SCE_O_RDONLY, WriteOnly = SCE_O_WRONLY, ReadWrite = SCE_O_RDWR;
constexpr int Create = SCE_O_CREAT, Exclusive = SCE_O_EXCL, Truncate = SCE_O_TRUNC, Append = SCE_O_APPEND;
inline bool is_dir(int mode) { return SCE_S_ISDIR(mode); }
inline bool is_file(int mode) { return SCE_S_ISREG(mode); }
inline int open(const char* path, int flags, int mode) {
    return radical_io_open ? radical_io_open(path, flags, mode, 1) : sceIoOpen(path, flags, mode);
}
inline int close(int fd) { return radical_io_close ? radical_io_close(fd, 1) : sceIoClose(fd); }
constexpr auto read = sceIoRead;
constexpr auto write = sceIoWrite;
constexpr auto pread = sceIoPread;
constexpr auto pwrite = sceIoPwrite;
constexpr auto stat = sceIoGetstat;
constexpr auto fstat = sceIoGetstatByFd;
constexpr auto remove = sceIoRemove;
constexpr auto rename = sceIoRename;
constexpr auto mkdir = sceIoMkdir;
constexpr auto rmdir = sceIoRmdir;
inline int sync(int fd) { return sceIoSyncByFd(fd, 0); }
inline int truncate(int fd, int64_t size) {
    SceIoStat st{};
    st.st_size = static_cast<SceOff>(size);
    return sceIoChstatByFd(fd, &st, SCE_CST_SIZE);
}
inline int64_t filetime(const SceDateTime& time) { return sce_datetime_to_filetime(time); }
#elif defined(__SWITCH__)
using Stat = struct ::stat;
constexpr int ReadOnly = O_RDONLY, WriteOnly = O_WRONLY, ReadWrite = O_RDWR;
constexpr int Create = O_CREAT, Exclusive = O_EXCL, Truncate = O_TRUNC, Append = O_APPEND;
inline bool is_dir(mode_t mode) { return S_ISDIR(mode); }
inline bool is_file(mode_t mode) { return S_ISREG(mode); }
inline int result(int rc) { return rc < 0 ? static_cast<int>(0x80010000u | (errno & 0xffff)) : rc; }
inline int open(const char* path, int flags, int mode) { return result(::open(path, flags, mode)); }
inline int close(int fd) { return result(::close(fd)); }
inline int read(int fd, void* buf, size_t n) { return result(::read(fd, buf, n)); }
inline int write(int fd, const void* buf, size_t n) { return result(::write(fd, buf, n)); }
inline int stat(const char* path, Stat* st) { return result(::stat(path, st)); }
inline int fstat(int fd, Stat* st) { return result(::fstat(fd, st)); }
inline int remove(const char* path) { return result(::unlink(path)); }
inline int rename(const char* from, const char* to) { return result(::rename(from, to)); }
inline int mkdir(const char* path, int mode) { return result(::mkdir(path, mode)); }
inline int rmdir(const char* path) {
    // Some emulator filesystems recursively delete a nonempty directory
    // or terminate the process instead of returning ENOTEMPTY.
    DIR* dir = ::opendir(path);
    if (!dir) return result(-1);
    int rc;
    for (;;) {
        errno = 0;
        dirent* entry = ::readdir(dir);
        if (!entry) {
            rc = errno ? result(-1) : 0;
            break;
        }
        if (std::strcmp(entry->d_name, ".") && std::strcmp(entry->d_name, "..")) {
            errno = ENOTEMPTY;
            rc = result(-1);
            break;
        }
    }
    if (::closedir(dir) < 0 && !rc) return result(-1);
    return rc ? rc : result(::rmdir(path));
}
inline int sync(int fd) { return result(::fsync(fd)); }
inline int truncate(int fd, int64_t size) { return result(::ftruncate(fd, size)); }
inline int64_t filetime(time_t time) { return (int64_t(time) + 11644473600LL) * 10000000LL; }

// devkitA64 newlib lacks pread/pwrite. The shim already holds the fd's lock
// across each transfer, including the seek and restoration of the cursor.
template <class Transfer>
inline int positioned(int fd, int64_t offset, Transfer transfer) {
    off_t old = ::lseek(fd, 0, SEEK_CUR);
    if (old == -1 || ::lseek(fd, offset, SEEK_SET) == -1) return result(-1);
    int rc = transfer();
    return ::lseek(fd, old, SEEK_SET) == -1 ? result(-1) : rc;
}
inline int pread(int fd, void* buf, size_t n, int64_t offset) {
    return positioned(fd, offset, [&] { return io::read(fd, buf, n); });
}
inline int pwrite(int fd, const void* buf, size_t n, int64_t offset) {
    return positioned(fd, offset, [&] { return io::write(fd, buf, n); });
}
#endif

}  // namespace radical::win32shim::io
