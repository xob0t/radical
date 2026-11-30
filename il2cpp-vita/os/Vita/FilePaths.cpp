// Radical: device paths and safe replacement for the file calls of libil2cpp on the PS Vita.
//
// Both ways the class libraries reach files end in these newlib calls: MonoIO's icalls through os/Posix/File.cpp and
// Directory.cpp (open, stat, lstat, chmod, unlink, rename, utime, access, chdir, mkdir, rmdir, opendir), and the
// System.Native PAL (os/ClassLibraryPAL: stat, lstat, unlink, mkdir, chmod, rename, rmdir, opendir, utimes). They are
// linked with --wrap (il2cpp.cmake), so each path goes through device_path() first (DevicePath.h): the unityaot-linux
// class libraries make "ux0:data/x" relative and join the current directory, app0:, onto it. Both of rename's paths
// are fixed. The engine's own calls of these functions go through the wraps too; a path without a second device is
// passed on unchanged.
//
// rename: vitasdk newlib's _rename_r removes an existing destination and then renames, so a rename that fails after
// the remove loses the destination (a save being replaced). The wrap replaces a file instead in three steps:
//   1. the destination is renamed to <dest>.radical-replace (any stale one first removed: the destination exists);
//   2. the source is renamed to the destination;
//   3. the old copy is removed. If step 2 fails, the old copy is renamed back and rename fails with step 2's error.
// Until step 3 the previous file is on the storage under one of the two names. If the process ends between steps 1
// and 2, the destination is missing and <dest>.radical-replace holds it: open, stat and lstat of a missing path put
// that copy back first. A directory destination is renamed onto directly, without a copy.
#include "il2cpp-config.h"

#if IL2CPP_TARGET_VITA

#include "DevicePath.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <stdarg.h>
#include <string>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include <utime.h>

extern "C" {
int __real_open(const char* path, int flags, ...);
int __real_stat(const char* path, struct stat* st);
int __real_lstat(const char* path, struct stat* st);
int __real_chmod(const char* path, mode_t mode);
int __real_unlink(const char* path);
int __real_utime(const char* path, const struct utimbuf* times);
int __real_utimes(const char* path, const struct timeval times[2]);
int __real_access(const char* path, int mode);
int __real_chdir(const char* path);
int __real_mkdir(const char* path, mode_t mode);
int __real_rmdir(const char* path);
DIR* __real_opendir(const char* path);
}

namespace {

using radical_vita::device_path;

const char kReplaceSuffix[] = ".radical-replace";

// sceIo's errors are SCE_ERROR_ERRNO_* (0x8001xxxx with the errno in the low bits) or others; -1 with errno.
int sce_result(int ret) {
    if (ret >= 0) return 0;
    unsigned u = static_cast<unsigned>(ret);
    errno = (u & 0xFFFF0000u) == 0x80010000u ? int(u & 0xFFFFu) : EIO;
    return -1;
}

bool exists(const char* path, bool* is_dir = nullptr) {
    SceIoStat st;
    if (sceIoGetstat(path, &st) < 0) return false;
    if (is_dir) *is_dir = SCE_S_ISDIR(st.st_mode);
    return true;
}

// A replacement that was cut off between its steps 1 and 2 left the destination missing and its old copy beside it.
void recover_replaced(const char* path) {
    std::string backup = std::string(path) + kReplaceSuffix;
    if (!exists(path) && exists(backup.c_str())) sceIoRename(backup.c_str(), path);
}

}  // namespace

extern "C" {

int __wrap_open(const char* path, int flags, ...) {
    va_list ap;
    va_start(ap, flags);
    int mode = (flags & O_CREAT) ? va_arg(ap, int) : 0;
    va_end(ap);
    path = device_path(path);
    int fd = __real_open(path, flags, mode);
    if (fd < 0 && errno == ENOENT && !(flags & O_CREAT)) {
        recover_replaced(path);
        fd = __real_open(path, flags, mode);
    }
    return fd;
}

int __wrap_stat(const char* path, struct stat* st) {
    path = device_path(path);
    int r = __real_stat(path, st);
    if (r < 0 && errno == ENOENT) {
        recover_replaced(path);
        r = __real_stat(path, st);
    }
    return r;
}

int __wrap_lstat(const char* path, struct stat* st) {
    path = device_path(path);
    int r = __real_lstat(path, st);
    if (r < 0 && errno == ENOENT) {
        recover_replaced(path);
        r = __real_lstat(path, st);
    }
    return r;
}

int __wrap_chmod(const char* path, mode_t mode) { return __real_chmod(device_path(path), mode); }
int __wrap_unlink(const char* path) { return __real_unlink(device_path(path)); }
int __wrap_utime(const char* path, const struct utimbuf* times) { return __real_utime(device_path(path), times); }
int __wrap_utimes(const char* path, const struct timeval times[2]) { return __real_utimes(device_path(path), times); }
int __wrap_access(const char* path, int mode) { return __real_access(device_path(path), mode); }
int __wrap_chdir(const char* path) { return __real_chdir(device_path(path)); }
int __wrap_mkdir(const char* path, mode_t mode) { return __real_mkdir(device_path(path), mode); }
int __wrap_rmdir(const char* path) { return __real_rmdir(device_path(path)); }
DIR* __wrap_opendir(const char* path) { return __real_opendir(device_path(path)); }

// Not newlib's: see the top of this file.
int __wrap_rename(const char* from, const char* to) {
    from = device_path(from);
    to = device_path(to);
    if (!from || !to || !*from || !*to) {
        errno = ENOENT;
        return -1;
    }
    bool to_is_dir = false;
    if (!exists(from)) {
        errno = ENOENT;
        return -1;
    }
    if (!exists(to, &to_is_dir) || to_is_dir) return sce_result(sceIoRename(from, to));
    const std::string backup = std::string(to) + kReplaceSuffix;
    if (exists(backup.c_str())) sceIoRemove(backup.c_str());  // the destination is there, so this copy is stale
    if (sce_result(sceIoRename(to, backup.c_str())) < 0) return -1;
    int ret = sceIoRename(from, to);
    if (ret < 0) {
        sceIoRename(backup.c_str(), to);
        return sce_result(ret);
    }
    sceIoRemove(backup.c_str());
    return 0;
}

}  // extern "C"

#endif
