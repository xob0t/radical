// Console Platform Abstraction Layer for dn2cpp (MIT License).
// Implements all 26 functions declared in dn2cpp/runtime/core/platform/dn2cpp_pal.h
// over vitasdk (sceIo, sceClibPrintf, newlib) for PS Vita ARMv7 builds.
#include "dn2cpp_core.h"
#include "platform/dn2cpp_pal.h"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <malloc.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#ifdef __vita__
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#include "win32_shim_logic.h"

extern "C" int radical_io_open(const char* path, int flags, int mode, int held) __attribute__((weak));
extern "C" int radical_io_close(int fd, int held) __attribute__((weak));
extern "C" int radical_vita_stat_cache_get_kind(const char* path) __attribute__((weak));
extern "C" int64_t radical_vita_stat_cache_get_file_size(const char* path) __attribute__((weak));
extern "C" int radical_vita_stat_cache_probe_parent_dir(const char* path) __attribute__((weak));
extern "C" uint64_t radical_vita_stat_cache_generation() __attribute__((weak));
extern "C" void radical_vita_stat_cache_put_stat(uint64_t expected_gen, const char* path, int kind, int64_t size,
                                                 int64_t ctime_ft, int64_t atime_ft, int64_t mtime_ft)
    __attribute__((weak));
extern "C" uint64_t radical_vita_stat_cache_invalidate(const char* path) __attribute__((weak));
extern "C" void radical_vita_stat_cache_commit_kind(uint64_t expected_gen, const char* path, int kind)
    __attribute__((weak));
extern "C" int radical_profile_is_enabled() __attribute__((weak));
extern "C" void* radical_profile_get_counter(const char* name) __attribute__((weak));
extern "C" void radical_profile_scope_enter(void* counter, void* token, size_t token_size) __attribute__((weak));
extern "C" void radical_profile_scope_leave(void* token) __attribute__((weak));
#endif

namespace {

#ifdef __vita__
struct PalProfileScope {
    alignas(8) unsigned char token_[64];
    bool active_ = false;
    explicit PalProfileScope(void* (*get_counter)()) {
        if (!radical_profile_is_enabled || !radical_profile_is_enabled()) return;
        void* c = get_counter();
        if (!c || !radical_profile_scope_enter) return;
        radical_profile_scope_enter(c, token_, sizeof(token_));
        active_ = true;
    }
    ~PalProfileScope() {
        if (active_ && radical_profile_scope_leave) radical_profile_scope_leave(token_);
    }
    PalProfileScope(const PalProfileScope&) = delete;
    PalProfileScope& operator=(const PalProfileScope&) = delete;
};

#define PAL_PROFILE_SCOPE(var_name, counter_name)                                                  \
    PalProfileScope var_name([]() -> void* {                                                       \
        static void* c = radical_profile_get_counter ? radical_profile_get_counter(counter_name)   \
                                                     : nullptr;                                    \
        return c;                                                                                  \
    })

int sce_rc_to_errno(int rc) {
    switch (static_cast<uint32_t>(rc) & 0xFFFFu) {
        case 2: return ENOENT;
        case 12: return ENOMEM;
        case 13: return EACCES;
        case 17: return EEXIST;
        case 20: return ENOTDIR;
        case 21: return EISDIR;
        case 22: return EINVAL;
        case 24: return EMFILE;
        case 28: return ENOSPC;
        case 30: return EROFS;
        default: return EIO;
    }
}
#else
#define PAL_PROFILE_SCOPE(var_name, counter_name) ((void)0)
#endif

// UTF-8 codec matching dn2cpp's POSIX/WASM ANSI contract (UTF-8 is the narrow encoding).
int32_t utf16_to_utf8_impl(const char16_t* src, int32_t srcLen, char* buf, int32_t bufSize) {
    if (!src || srcLen <= 0) return 0;
    int32_t out = 0;
    for (int32_t i = 0; i < srcLen; ++i) {
        uint32_t cp = static_cast<uint16_t>(src[i]);
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < srcLen) {
            uint32_t lo = static_cast<uint16_t>(src[i + 1]);
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                ++i;
            }
        }
        char tmp[4];
        int32_t n = 0;
        if (cp < 0x80) {
            tmp[0] = static_cast<char>(cp);
            n = 1;
        } else if (cp < 0x800) {
            tmp[0] = static_cast<char>(0xC0 | (cp >> 6));
            tmp[1] = static_cast<char>(0x80 | (cp & 0x3F));
            n = 2;
        } else if (cp < 0x10000) {
            tmp[0] = static_cast<char>(0xE0 | (cp >> 12));
            tmp[1] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            tmp[2] = static_cast<char>(0x80 | (cp & 0x3F));
            n = 3;
        } else {
            tmp[0] = static_cast<char>(0xF0 | (cp >> 18));
            tmp[1] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            tmp[2] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            tmp[3] = static_cast<char>(0x80 | (cp & 0x3F));
            n = 4;
        }
        if (buf && out + n <= bufSize) {
            std::memcpy(buf + out, tmp, static_cast<size_t>(n));
        }
        out += n;
    }
    return out;
}

int32_t utf8_to_utf16_impl(const char* bytes, int32_t byteLen, char16_t* out, int32_t outCap) {
    if (!bytes || byteLen <= 0) return 0;
    const auto* p = reinterpret_cast<const uint8_t*>(bytes);
    int32_t written = 0;
    int32_t i = 0;
    while (i < byteLen) {
        uint32_t cp = 0;
        uint8_t c = p[i];
        if (c < 0x80) {
            cp = c;
            i += 1;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < byteLen) {
            cp = ((c & 0x1Fu) << 6) | (p[i + 1] & 0x3Fu);
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < byteLen) {
            cp = ((c & 0x0Fu) << 12) | ((p[i + 1] & 0x3Fu) << 6) | (p[i + 2] & 0x3Fu);
            i += 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < byteLen) {
            cp = ((c & 0x07u) << 18) | ((p[i + 1] & 0x3Fu) << 12) | ((p[i + 2] & 0x3Fu) << 6) | (p[i + 3] & 0x3Fu);
            i += 4;
        } else {
            cp = 0xFFFD;
            i += 1;
        }
        if (cp <= 0xFFFF) {
            if (out && written < outCap) out[written] = static_cast<char16_t>(cp);
            written += 1;
        } else {
            cp -= 0x10000;
            if (out && written + 1 < outCap) {
                out[written] = static_cast<char16_t>(0xD800 + (cp >> 10));
                out[written + 1] = static_cast<char16_t>(0xDC00 + (cp & 0x3FF));
            }
            written += 2;
        }
    }
    return written;
}

#ifndef __SWITCH__
char g_cwd[512] = "app0:/";
#endif

}  // namespace

char* dn2cpp_pal_getcwd(char* buf, size_t size) {
    if (!buf || size == 0) return nullptr;
#ifdef __SWITCH__
    return ::getcwd(buf, size);
#else
    size_t n = std::strlen(g_cwd);
    if (n + 1 > size) return nullptr;
    std::memcpy(buf, g_cwd, n + 1);
    return buf;
#endif
}

int dn2cpp_pal_unlink(const char* path) {
    PAL_PROFILE_SCOPE(prof_ul, "win32io: pal_unlink");
    if (!path) {
        errno = EINVAL;
        return -1;
    }
#ifdef __vita__
    uint64_t gen = radical_vita_stat_cache_invalidate ? radical_vita_stat_cache_invalidate(path) : 0;
    int rc = sceIoRemove(path);
    if (rc < 0) {
        if (radical_vita_stat_cache_invalidate) radical_vita_stat_cache_invalidate(path);
        errno = sce_rc_to_errno(rc);
        return -1;
    }
    if (radical_vita_stat_cache_commit_kind) {
        radical_vita_stat_cache_commit_kind(gen, path, DN2CPP_PAL_PATH_MISSING);
    }
    return 0;
#else
    return ::unlink(path);
#endif
}

int dn2cpp_pal_chdir(const char* path) {
    if (!path) return -1;
#ifdef __SWITCH__
    return ::chdir(path);
#else
    size_t n = std::strlen(path);
    if (n + 1 > sizeof(g_cwd)) return -1;
    std::memcpy(g_cwd, path, n + 1);
    return 0;
#endif
}

int dn2cpp_pal_path_kind(const char* path) {
    if (!path || !*path) return DN2CPP_PAL_PATH_MISSING;
#ifdef __vita__
    if (radical_vita_stat_cache_get_kind) {
        int cached = radical_vita_stat_cache_get_kind(path);
        if (cached >= 0) return cached;
    }
    PAL_PROFILE_SCOPE(prof_pk, "win32io: pal_path_kind");
    if (radical_vita_stat_cache_probe_parent_dir) {
        int probed = radical_vita_stat_cache_probe_parent_dir(path);
        if (probed >= 0) return probed;
    }
    uint64_t gen = radical_vita_stat_cache_generation ? radical_vita_stat_cache_generation() : 0;
    SceIoStat st{};
    int rc = sceIoGetstat(path, &st);
    if (rc < 0) {
        if (radical_vita_stat_cache_put_stat && sce_rc_to_errno(rc) == ENOENT) {
            radical_vita_stat_cache_put_stat(gen, path, DN2CPP_PAL_PATH_MISSING, 0, 0, 0, 0);
        }
        return DN2CPP_PAL_PATH_MISSING;
    }
    int kind = DN2CPP_PAL_PATH_OTHER;
    if (SCE_S_ISDIR(st.st_mode)) kind = DN2CPP_PAL_PATH_DIR;
    else if (SCE_S_ISREG(st.st_mode)) kind = DN2CPP_PAL_PATH_FILE;
    if (radical_vita_stat_cache_put_stat) {
        int64_t sz = (kind != DN2CPP_PAL_PATH_DIR && st.st_size > 0) ? static_cast<int64_t>(st.st_size) : 0;
        radical_vita_stat_cache_put_stat(gen, path, kind, sz,
                                         radical::win32shim::sce_datetime_to_filetime(st.st_ctime),
                                         radical::win32shim::sce_datetime_to_filetime(st.st_atime),
                                         radical::win32shim::sce_datetime_to_filetime(st.st_mtime));
    }
    return kind;
#else
    struct stat st{};
    if (::stat(path, &st) != 0) return DN2CPP_PAL_PATH_MISSING;
    if (S_ISDIR(st.st_mode)) return DN2CPP_PAL_PATH_DIR;
    if (S_ISREG(st.st_mode)) return DN2CPP_PAL_PATH_FILE;
    return DN2CPP_PAL_PATH_OTHER;
#endif
}

// Direct sceIo whole-file write/read for System.IO.File.{WriteAllText,WriteAllBytes,ReadAllText,ReadAllBytes}
// on PS Vita. Bypasses vitasdk newlib's _open_r (__realpath + __is_dir + sceIoDopen) and 1 KiB BUFSIZ stdio
// chunking so a file is opened once, transferred in a single sceIoWrite/sceIoRead, and closed once without
// per-write sync. Returns 0 on success or a POSIX errno value on failure.
int dn2cpp_pal_write_file(const char* path, const void* data, size_t count) {
    PAL_PROFILE_SCOPE(prof_wf, "win32io: pal_write_file");
    if (!path || !*path) return EINVAL;
#ifdef __vita__
    uint64_t gen = radical_vita_stat_cache_invalidate ? radical_vita_stat_cache_invalidate(path) : 0;
    const int flags = SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC;
    int fd = -1;
    {
        PAL_PROFILE_SCOPE(prof_op, "win32io: pal_write.open");
        fd = radical_io_open ? radical_io_open(path, flags, 0777, 1) : sceIoOpen(path, flags, 0777);
    }
    if (fd < 0) return sce_rc_to_errno(fd);

    int err = 0;
    if (count > 0) {
        PAL_PROFILE_SCOPE(prof_wr, "win32io: pal_write.write");
        const auto* ptr = static_cast<const uint8_t*>(data);
        size_t pos = 0;
        while (pos < count) {
            int rc = sceIoWrite(fd, ptr + pos, static_cast<SceSize>(count - pos));
            if (rc < 0) {
                err = sce_rc_to_errno(rc);
                break;
            }
            if (rc == 0) {
                err = EIO;
                break;
            }
            pos += static_cast<size_t>(rc);
        }
    }

    int close_rc = 0;
    {
        PAL_PROFILE_SCOPE(prof_cl, "win32io: pal_write.close");
        close_rc = radical_io_close ? radical_io_close(fd, 1) : sceIoClose(fd);
    }
    if (close_rc < 0 && err == 0) err = sce_rc_to_errno(close_rc);
    if (err == 0) {
        if (radical_vita_stat_cache_commit_kind) {
            radical_vita_stat_cache_commit_kind(gen, path, DN2CPP_PAL_PATH_FILE);
        }
    } else if (radical_vita_stat_cache_invalidate) {
        radical_vita_stat_cache_invalidate(path);
    }
    return err;
#else
    std::FILE* fp = std::fopen(path, "wb");
    if (!fp) return errno ? errno : EIO;
    int err = 0;
    if (count > 0 && std::fwrite(data, 1, count, fp) != count) err = errno ? errno : EIO;
    if (std::fclose(fp) != 0 && err == 0) err = errno ? errno : EIO;
    return err;
#endif
}

int dn2cpp_pal_read_file(const char* path, std::string& out) {
    PAL_PROFILE_SCOPE(prof_rf, "win32io: pal_read_file");
    out.clear();
    if (!path || !*path) return EINVAL;
#ifdef __vita__
    uint64_t gen = radical_vita_stat_cache_generation ? radical_vita_stat_cache_generation() : 0;
    const int64_t cached_size =
        radical_vita_stat_cache_get_file_size ? radical_vita_stat_cache_get_file_size(path) : -1;
    int fd = radical_io_open ? radical_io_open(path, SCE_O_RDONLY, 0, 1) : sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) return sce_rc_to_errno(fd);

    int err = 0;
    bool sized = false;
    if (cached_size > 0) {
        sized = true;
        const size_t expected = static_cast<size_t>(cached_size);
        out.resize(expected);
        size_t pos = 0;
        while (pos < expected) {
            int rc = sceIoRead(fd, out.data() + pos, static_cast<SceSize>(expected - pos));
            if (rc < 0) {
                err = sce_rc_to_errno(rc);
                break;
            }
            if (rc == 0) break;
            pos += static_cast<size_t>(rc);
        }
        // The cached size is a hint: a file that grew since it was cached (written by something that doesn't go
        // through the cache) is read to its end all the same.
        for (bool more = (err == 0 && pos == expected); more;) {
            if (out.size() - pos < 4096) out.resize(pos + 4096);
            int rc = sceIoRead(fd, out.data() + pos, 4096);
            if (rc < 0) {
                err = sce_rc_to_errno(rc);
                break;
            }
            if (rc == 0) break;
            pos += static_cast<size_t>(rc);
        }
        out.resize(pos);
    } else {
        SceIoStat st{};
        if (sceIoGetstatByFd(fd, &st) >= 0) {
            if (SCE_S_ISDIR(st.st_mode)) {
                if (radical_vita_stat_cache_put_stat) {
                    radical_vita_stat_cache_put_stat(gen, path, DN2CPP_PAL_PATH_DIR, 0,
                                                     radical::win32shim::sce_datetime_to_filetime(st.st_ctime),
                                                     radical::win32shim::sce_datetime_to_filetime(st.st_atime),
                                                     radical::win32shim::sce_datetime_to_filetime(st.st_mtime));
                }
                if (radical_io_close) radical_io_close(fd, 1);
                else sceIoClose(fd);
                return EISDIR;
            }
            if (radical_vita_stat_cache_put_stat && SCE_S_ISREG(st.st_mode)) {
                int64_t sz = st.st_size > 0 ? static_cast<int64_t>(st.st_size) : 0;
                radical_vita_stat_cache_put_stat(gen, path, DN2CPP_PAL_PATH_FILE, sz,
                                                 radical::win32shim::sce_datetime_to_filetime(st.st_ctime),
                                                 radical::win32shim::sce_datetime_to_filetime(st.st_atime),
                                                 radical::win32shim::sce_datetime_to_filetime(st.st_mtime));
            }
            if (st.st_size > 0) {
                sized = true;
                const size_t expected = static_cast<size_t>(st.st_size);
                out.resize(expected);
                size_t pos = 0;
                while (pos < expected) {
                    int rc = sceIoRead(fd, out.data() + pos, static_cast<SceSize>(expected - pos));
                    if (rc < 0) {
                        err = sce_rc_to_errno(rc);
                        break;
                    }
                    if (rc == 0) break;
                    pos += static_cast<size_t>(rc);
                }
                out.resize(pos);
            }
        }
    }
    if (err == 0 && (!sized || !out.empty())) {
        // Probe for trailing bytes (if the file grew or st_size was 0/unavailable) without allocating 64 KiB for empty/exact reads.
        char probe[1024];
        int prc = sceIoRead(fd, probe, sizeof(probe));
        if (prc < 0) {
            err = sce_rc_to_errno(prc);
        } else if (prc > 0) {
            out.append(probe, static_cast<size_t>(prc));
            std::vector<char> chunk(65536);
            while (true) {
                int rc = sceIoRead(fd, chunk.data(), static_cast<SceSize>(chunk.size()));
                if (rc < 0) {
                    err = sce_rc_to_errno(rc);
                    break;
                }
                if (rc == 0) break;
                out.append(chunk.data(), static_cast<size_t>(rc));
            }
        }
    }
    if (radical_io_close) radical_io_close(fd, 1);
    else sceIoClose(fd);
    if (err != 0) out.clear();
    return err;
#else
    std::FILE* fp = std::fopen(path, "rb");
    if (!fp) return errno ? errno : EIO;
    std::vector<char> chunk(65536);
    size_t n = 0;
    while ((n = std::fread(chunk.data(), 1, chunk.size(), fp)) > 0) out.append(chunk.data(), n);
    int err = std::ferror(fp) ? (errno ? errno : EIO) : 0;
    std::fclose(fp);
    if (err != 0) out.clear();
    return err;
#endif
}

const char* dn2cpp_pal_getenv(const char* name) {
    return name ? std::getenv(name) : nullptr;
}

int32_t dn2cpp_pal_ansi_encode(const char16_t* src, int32_t srcLen, char* buf, int32_t bufSize, int32_t bestFit) {
    (void)bestFit;
    return utf16_to_utf8_impl(src, srcLen, buf, bufSize);
}

int32_t dn2cpp_pal_ansi_decode(const char* bytes, int32_t byteLen, char16_t* out, int32_t outCap) {
    return utf8_to_utf16_impl(bytes, byteLen, out, outCap);
}

char16_t dn2cpp_pal_ansi_decode_char(uint8_t b) {
    return b < 0x80 ? static_cast<char16_t>(b) : static_cast<char16_t>(0xFFFD);
}

int32_t dn2cpp_pal_default_locale_name(char* buf, size_t size) {
    (void)buf;
    (void)size;
    return 0;  // invariant culture
}

int32_t dn2cpp_pal_numeric_fallback_locale_name(char* buf, size_t size) {
    (void)buf;
    (void)size;
    return 0;  // root profile
}

bool dn2cpp_pal_locale_name_supported(const char16_t* name, int32_t length) {
    (void)name;
    (void)length;
    return true;
}

bool dn2cpp_pal_locale_number_overrides(const char16_t* name, int32_t length,
                                        Dn2CppPalLocaleNumberOverrides* values) {
    (void)name;
    (void)length;
    (void)values;
    return false;
}

int dn2cpp_pal_executable_path(char* buf, size_t size) {
#ifdef __SWITCH__
    // libnx exposes argv but no authoritative path for the current NRO.
    (void)buf;
    (void)size;
    return -1;
#else
    if (!buf || size < 16) return -1;
    std::snprintf(buf, size, "app0:/eboot.bin");
    return 0;
#endif
}

extern void dn2cpp_throw_platform_not_supported(const char* message);

void dn2cpp_pal_membarrier_processwide(void) {
    // PS Vita SceKernel has no cross-core IPI / membarrier syscall to force other cores to execute a barrier.
    // A local-only fence would silently violate dn2cpp's asymmetric-fence contract on multicore ARMv7.
    dn2cpp_throw_platform_not_supported("Interlocked.MemoryBarrierProcessWide is not supported on this platform");
}

void dn2cpp_pal_localtime(int64_t unixSeconds, std::tm* out) {
    if (!out) return;
    std::time_t t = static_cast<std::time_t>(unixSeconds);
    std::tm* res = std::localtime(&t);
    if (res) *out = *res;
    else std::memset(out, 0, sizeof(*out));
}

int64_t dn2cpp_pal_mktime_local(std::tm* localTm) {
    if (!localTm) return 0;
    return static_cast<int64_t>(std::mktime(localTm));
}

size_t dn2cpp_pal_malloc_usable_size(void* ptr) {
    if (!ptr) return 0;
#if defined(__vita__) || defined(__SWITCH__)
    return malloc_usable_size(ptr);
#else
    return 0;
#endif
}

void dn2cpp_pal_console_write(int stream, const char* bytes, size_t byteCount) {
    if (!bytes || byteCount == 0) return;
#ifdef __vita__
    (void)stream;
    // sceClibPrintf takes a NUL-terminated format string; emit in bounded chunks.
    char chunk[256];
    size_t pos = 0;
    while (pos < byteCount) {
        size_t n = byteCount - pos;
        if (n >= sizeof(chunk)) n = sizeof(chunk) - 1;
        std::memcpy(chunk, bytes + pos, n);
        chunk[n] = '\0';
        sceClibPrintf("%s", chunk);
        pos += n;
    }
#else
    std::fwrite(bytes, 1, byteCount, stream == DN2CPP_PAL_CONSOLE_ERR ? stderr : stdout);
#endif
}

void dn2cpp_pal_console_flush(void) {
#ifndef __vita__
    std::fflush(stdout);
    std::fflush(stderr);
#endif
}

intptr_t dn2cpp_pal_console_stream_open(int32_t stream) { return static_cast<intptr_t>(stream); }
int32_t dn2cpp_pal_console_stream_owned() { return 0; }
void dn2cpp_pal_console_stream_close(intptr_t handle) { (void)handle; }
int32_t dn2cpp_pal_console_stream_read(intptr_t handle, uint8_t* buffer, int32_t length) {
    (void)handle;
    (void)buffer;
    (void)length;
    return 0;
}

void dn2cpp_pal_console_stream_write(intptr_t handle, const uint8_t* buffer, int32_t length) {
    if (!buffer || length <= 0) return;
    int stream = (handle == 2) ? DN2CPP_PAL_CONSOLE_ERR : DN2CPP_PAL_CONSOLE_OUT;
    dn2cpp_pal_console_write(stream, reinterpret_cast<const char*>(buffer), static_cast<size_t>(length));
}

int32_t dn2cpp_pal_backtrace(void** buf, int32_t max) {
    (void)buf;
    (void)max;
    return 0;
}

int32_t dn2cpp_pal_run_process(const char* executable, const char* const* argv, int32_t* exitCode) {
    (void)executable;
    (void)argv;
    (void)exitCode;
    return -1;  // Vita cannot launch child processes
}

// PS Vita has no POSIX mmap; stub MemoryMappedFile platform hooks cleanly.
Dn2CppMappedFile* dn2cpp_mmap_create_from_file(Dn2CppString*, Dn2CppString*, int32_t, int32_t, int64_t) {
    dn2cpp_throw_platform_not_supported("MemoryMappedFile is not supported on this platform.");
}
Dn2CppMappedFile* dn2cpp_mmap_create_from_handle(intptr_t, Dn2CppString*, int32_t, int64_t, int32_t, int64_t, int32_t) {
    dn2cpp_throw_platform_not_supported("MemoryMappedFile is not supported on this platform.");
}
void dn2cpp_mmap_file_dispose(Dn2CppMappedFile*) {}
Dn2CppMappedView dn2cpp_mmap_create_view(Dn2CppMappedFile*, int64_t, int64_t, int32_t) {
    dn2cpp_throw_platform_not_supported("MemoryMappedFile is not supported on this platform.");
}
void dn2cpp_mmap_view_flush(Dn2CppMappedView) {}
void dn2cpp_mmap_view_dispose(Dn2CppMappedView) {}

#ifdef __vita__
// PS Vita has no libdl; dn2cpp_marshal.cpp calls dlopen/dlsym for dynamic NativeLibrary / P/Invoke fallback.
extern "C" void* dlopen(const char* filename, int flags) {
    (void)filename;
    (void)flags;
    return nullptr;
}
extern "C" void* dlsym(void* handle, const char* symbol) {
    (void)handle;
    (void)symbol;
    return nullptr;
}
extern "C" int dlclose(void* handle) {
    (void)handle;
    return 0;
}
extern "C" char* dlerror(void) { return const_cast<char*>("dynamic library loading is not supported on PS Vita"); }
#endif
