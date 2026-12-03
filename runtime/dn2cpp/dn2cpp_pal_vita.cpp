// PS Vita Platform Abstraction Layer for dn2cpp (MIT License).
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
#include <sys/stat.h>
#include <unistd.h>

#ifdef __vita__
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#endif

namespace {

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

char g_cwd[512] = "app0:/";

}  // namespace

char* dn2cpp_pal_getcwd(char* buf, size_t size) {
    if (!buf || size == 0) return nullptr;
    size_t n = std::strlen(g_cwd);
    if (n + 1 > size) return nullptr;
    std::memcpy(buf, g_cwd, n + 1);
    return buf;
}

int dn2cpp_pal_unlink(const char* path) {
    if (!path) {
        errno = EINVAL;
        return -1;
    }
#ifdef __vita__
    int rc = sceIoRemove(path);
    if (rc < 0) {
        errno = (rc == static_cast<int>(0x80010002)) ? ENOENT : EIO;
        return -1;
    }
    return 0;
#else
    return ::unlink(path);
#endif
}

int dn2cpp_pal_chdir(const char* path) {
    if (!path) return -1;
    size_t n = std::strlen(path);
    if (n + 1 > sizeof(g_cwd)) return -1;
    std::memcpy(g_cwd, path, n + 1);
    return 0;
}

int dn2cpp_pal_path_kind(const char* path) {
    if (!path || !*path) return DN2CPP_PAL_PATH_MISSING;
#ifdef __vita__
    SceIoStat st{};
    if (sceIoGetstat(path, &st) < 0) return DN2CPP_PAL_PATH_MISSING;
    if (SCE_S_ISDIR(st.st_mode)) return DN2CPP_PAL_PATH_DIR;
    if (SCE_S_ISREG(st.st_mode)) return DN2CPP_PAL_PATH_FILE;
    return DN2CPP_PAL_PATH_OTHER;
#else
    struct stat st{};
    if (::stat(path, &st) != 0) return DN2CPP_PAL_PATH_MISSING;
    if (S_ISDIR(st.st_mode)) return DN2CPP_PAL_PATH_DIR;
    if (S_ISREG(st.st_mode)) return DN2CPP_PAL_PATH_FILE;
    return DN2CPP_PAL_PATH_OTHER;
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
    if (!buf || size < 16) return -1;
    std::snprintf(buf, size, "app0:/eboot.bin");
    return 0;
}

extern void dn2cpp_throw_platform_not_supported(const char* message);

void dn2cpp_pal_membarrier_processwide(void) {
    // PS Vita SceKernel has no cross-core IPI / membarrier syscall to force other cores to execute a barrier.
    // A local-only fence would silently violate dn2cpp's asymmetric-fence contract on multicore ARMv7.
    dn2cpp_throw_platform_not_supported("Interlocked.MemoryBarrierProcessWide is not supported on PS Vita");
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
#ifdef __vita__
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
Dn2CppMappedFile* dn2cpp_mmap_create_from_file(Dn2CppString*, Dn2CppString*, int32_t, int64_t, int32_t) {
    dn2cpp_throw_platform_not_supported("MemoryMappedFile is not supported on PS Vita.");
}
Dn2CppMappedFile* dn2cpp_mmap_create_from_handle(intptr_t, Dn2CppString*, int32_t, int64_t, int32_t, int32_t, int32_t,
                                                 Dn2CppObject*, int32_t) {
    dn2cpp_throw_platform_not_supported("MemoryMappedFile is not supported on PS Vita.");
}
void dn2cpp_mmap_file_dispose(Dn2CppMappedFile*) {}
Dn2CppMappedView dn2cpp_mmap_create_view(Dn2CppMappedFile*, int64_t, int64_t, int32_t) {
    dn2cpp_throw_platform_not_supported("MemoryMappedFile is not supported on PS Vita.");
}
void dn2cpp_mmap_view_flush(Dn2CppMappedView) {}
void dn2cpp_mmap_view_dispose(Dn2CppMappedView) {}
int32_t dn2cpp_mmap_read_into(Dn2CppMappedView, int64_t, void*, int32_t, int32_t) { return 0; }
void dn2cpp_mmap_write_from(Dn2CppMappedView, int64_t, const void*, int32_t, int32_t) {}
