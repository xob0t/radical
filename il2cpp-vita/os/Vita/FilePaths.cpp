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
#include "FileReplace.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <stdarg.h>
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
int radical_gc_world_stopped(void);
}

namespace {

using radical_vita::device_path;

// sceIo's errors are SCE_ERROR_ERRNO_* (0x8001xxxx with the errno in the low bits) or others; -1 with errno.
int sce_result(int ret) {
    if (ret >= 0) return 0;
    unsigned u = static_cast<unsigned>(ret);
    errno = (u & 0xFFFF0000u) == 0x80010000u ? int(u & 0xFFFFu) : EIO;
    return -1;
}

struct SceFsOps {
    bool exists(const char* path, bool* is_dir) {
        SceIoStat st;
        int r = sceIoGetstat(path, &st);
        if (r < 0) {
            sce_result(r);
            return false;
        }
        if (is_dir) *is_dir = SCE_S_ISDIR(st.st_mode);
        return true;
    }
    int rename_raw(const char* from, const char* to) { return sce_result(sceIoRename(from, to)); }
    int remove_raw(const char* path) { return sce_result(sceIoRemove(path)); }
    int create_exclusive(const char* path) {
        SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_EXCL, 0666);
        if (fd < 0) return sce_result(fd);
        sceIoClose(fd);
        return 0;
    }
};

radical_vita::FileReplaceState& replace_state() {
    static radical_vita::FileReplaceState state;
    return state;
}

bool recover_replaced(const char* path, uint64_t seq_before) {
    SceFsOps ops;
    return radical_vita::recover_replaced(replace_state(), ops, path, seq_before, radical_gc_world_stopped() != 0);
}

}  // namespace

extern "C" {

int __wrap_open(const char* path, int flags, ...) {
    va_list ap;
    va_start(ap, flags);
    int mode = (flags & O_CREAT) ? va_arg(ap, int) : 0;
    va_end(ap);
    path = device_path(path);
    if (flags & O_CREAT) {
        SceFsOps ops;
        return radical_vita::open_create(
            replace_state(), ops, path,
            [flags, mode](const char* p) { return __real_open(p, flags, mode); },
            radical_gc_world_stopped() != 0);
    }
    const uint64_t seq = radical_vita::rename_seq(replace_state());
    int fd = __real_open(path, flags, mode);
    if (fd < 0 && errno == ENOENT && recover_replaced(path, seq)) {
        fd = __real_open(path, flags, mode);
    }
    return fd;
}

int __wrap_stat(const char* path, struct stat* st) {
    path = device_path(path);
    const uint64_t seq = radical_vita::rename_seq(replace_state());
    int r = __real_stat(path, st);
    if (r < 0 && errno == ENOENT && recover_replaced(path, seq)) {
        r = __real_stat(path, st);
    }
    return r;
}

int __wrap_lstat(const char* path, struct stat* st) {
    path = device_path(path);
    const uint64_t seq = radical_vita::rename_seq(replace_state());
    int r = __real_lstat(path, st);
    if (r < 0 && errno == ENOENT && recover_replaced(path, seq)) {
        r = __real_lstat(path, st);
    }
    return r;
}

int __wrap_chmod(const char* path, mode_t mode) { return __real_chmod(device_path(path), mode); }
int __wrap_unlink(const char* path) {
    SceFsOps ops;
    return radical_vita::replace_unlink(
        replace_state(), ops, path, [](const char* p) { return __real_unlink(p); },
        radical_gc_world_stopped() != 0);
}
int __wrap_utime(const char* path, const struct utimbuf* times) { return __real_utime(device_path(path), times); }
int __wrap_utimes(const char* path, const struct timeval times[2]) { return __real_utimes(device_path(path), times); }
int __wrap_access(const char* path, int mode) { return __real_access(device_path(path), mode); }
int __wrap_chdir(const char* path) { return __real_chdir(device_path(path)); }
int __wrap_mkdir(const char* path, mode_t mode) { return __real_mkdir(device_path(path), mode); }
int __wrap_rmdir(const char* path) { return __real_rmdir(device_path(path)); }
DIR* __wrap_opendir(const char* path) { return __real_opendir(device_path(path)); }

// Not newlib's: see the top of this file.
int __wrap_rename(const char* from, const char* to) {
    SceFsOps ops;
    return radical_vita::replace_rename(replace_state(), ops, from, to, radical_gc_world_stopped() != 0);
}

}  // extern "C"

#endif
