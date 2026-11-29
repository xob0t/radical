// Radical: Baselib's platform environment for the PS Vita (vitasdk). Baselib's own headers include this by name;
// our Baselib implementation is in il2cpp-vita/baselib/src.
#pragma once

// A Baselib_SystemSemaphore is a SceUID of a kernel semaphore, kept in place.
enum { Baselib_SystemSemaphore_PlatformSize = 8 };

#ifndef EXPORTED_SYMBOL
    #define EXPORTED_SYMBOL __attribute__((visibility("default")))
#endif
#ifndef IMPORTED_SYMBOL
    #define IMPORTED_SYMBOL
#endif

#define BASELIB_DEBUG_TRAP() __builtin_trap()

// The Vita kernel has no futex; locks and events are built on kernel semaphores (Baselib's *_SemaphoreBased).
#define PLATFORM_HAS_NATIVE_FUTEX 0
#define PLATFORM_HAS_NATIVE_LLSC 0
#define PLATFORM_HAS_POSIX_SOCKET_IPV6_SUPPORT 0

// newlib's malloc aligns to 8.
#define PLATFORM_PROPERTY_MEMORY_MALLOC_MIN_ALIGNMENT 8

// Cortex-A9 L1 data cache line.
#define PLATFORM_PROPERTY_CACHE_LINE_SIZE 32
