// Radical: libil2cpp's platform config for the PS Vita built with vitasdk (GCC, newlib, pthread-embedded).
//
// libil2cpp includes this first from os/c-api/il2cpp-config-platforms.h when IL2CPP_USE_PLATFORM_CONFIG is 1, and
// takes its "defined handled externally" branch, since vitasdk defines neither __linux__ nor __ANDROID__. We present
// the Vita as a POSIX target (newlib and pthread-embedded give most of POSIX) and replace the pieces that aren't
// there through libil2cpp's own IL2CPP_USE_PLATFORM_SPECIFIC_* switches, with our files under il2cpp-vita/os.
#pragma once

#if !defined(__vita__)
#error "il2cpp-vita's platform config is for vitasdk's arm-vita-eabi toolchain"
#endif

#include <limits.h>
#include <sys/syslimits.h>  // PATH_MAX, which os/Posix uses (newlib limits.h leaves it out here)

#define IL2CPP_TARGET_VITA 1
#define IL2CPP_TARGET_POSIX 1

// Code placement: one .text, as on most ELF targets without the managed-code section.
#define IL2CPP_PLATFORM_SUPPORTS_CUSTOM_SECTIONS 0
#define IL2CPP_LARGE_EXECUTABLE_ARM_WORKAROUND 0

// No execinfo backtrace(); our os/Vita/StackTrace.cpp walks the stack with libgcc's ARM EHABI unwinder.
#define IL2CPP_PLATFORM_SUPPORTS_BACKTRACE_CALL 0
#define IL2CPP_ENABLE_NATIVE_STACKTRACES 1
#define IL2CPP_USE_PLATFORM_SPECIFIC_STACKTRACE 1

// No mmap: the metadata file is read into memory (os/Generic/MemoryMappedFile.cpp).
#define IL2CPP_USE_GENERIC_MEMORY_MAPPED_FILE 1

// No signals, so the POSIX crash helpers (sigaction) don't apply.
#define IL2CPP_USE_GENERIC_CRASH_HELPERS 1

// P/Invoke into "libc" by name isn't meaningful here; __Internal calls link directly.
#define IL2CPP_PLATFORM_DISABLE_LIBC_PINVOKE 1

#define IL2CPP_PLATFORM_SUPPORTS_CPU_INFO 0
#define IL2CPP_PLATFORM_SUPPORTS_TIMEZONEINFO 0
#define IL2CPP_PLATFORM_SUPPORTS_SYSTEM_CERTIFICATES 0
#define IL2CPP_SUPPORT_IPV6 0
#define IL2CPP_HAS_CLOSE_EXEC 0
#define IL2CPP_HAS_DUP 0

// Thread stacks: libil2cpp passes its stack size (1 MB, .NET's default) to pthread only with this set (only iOS
// sets it). Linux gets away without it through glibc's 8 MB default; pthread-embedded's default is 4 KB, which
// IL2CPP threads overflow into the next memory block (a thread's kernel TLS, here).
#define IL2CPP_ENABLE_PLATFORM_THREAD_STACKSIZE 1

// Sockets: off for the first gate. The Vita has BSD sockets through SceNet, which a later step can wire up.
#define IL2CPP_SUPPORT_SOCKETS 0

// newlib has no strtod_l; numbers are parsed with libil2cpp's own culture-aware code, as on Android.
#define IL2CPP_SUPPORT_LOCALE_INDEPENDENT_PARSING 0

// Replaced by il2cpp-vita/os/Vita: no gettimeofday declaration (Time), no termios (Console), no /proc/self/exe and
// device-prefixed absolute paths (Path), no /dev/urandom (Cryptography: the kernel's generator).
#define IL2CPP_USE_PLATFORM_SPECIFIC_TIME 1
#define IL2CPP_USE_PLATFORM_SPECIFIC_CONSOLE 1
#define IL2CPP_USE_PLATFORM_SPECIFIC_PATH 1
#define IL2CPP_USE_PLATFORM_SPECIFIC_CRYPTO 1

// The class libraries' System.Native layer (os/ClassLibraryPAL): its POSIX implementation over newlib. Its platform
// switch (pal_platform.h) has no entry for us, but this header comes first, so the switches are set here.
#define IL2CPP_USES_POSIX_CLASS_LIBRARY_PAL 1
#define IL2CPP_HAVE_FIXED_SIZE_DIRENT 1
#define IL2CPP_HAVE_ARC4RANDOM_BUF 1  // newlib's, over getentropy (the kernel's generator)
#include <dirent.h>  // pal_io.cpp expects the platform header to bring it in
