// Radical: small pieces libil2cpp expects from the platform that the Vita build leaves out.
#include "il2cpp-config.h"

#if IL2CPP_TARGET_VITA

#include "os/Socket.h"

#include <errno.h>
#include <malloc.h>
#include <sys/types.h>
#include <unistd.h>

namespace il2cpp
{
namespace os
{
    // Sockets are off (IL2CPP_SUPPORT_SOCKETS 0), but Runtime::Init and Shutdown still call these.
    void Socket::Startup() {}
    void Socket::Cleanup() {}
}
}

// newlib on the Vita has memalign but not posix_memalign, which os/Posix/Memory.cpp uses.
extern "C" int posix_memalign(void** out, size_t alignment, size_t size)
{
    void* p = memalign(alignment < sizeof(void*) ? sizeof(void*) : alignment, size ? size : 1);
    if (!p)
        return ENOMEM;
    *out = p;
    return 0;
}

// newlib's sysconf doesn't know the processor count and fails, and os/Posix/Environment.cpp's GetProcessorCount
// then returns its result (-1) instead of falling back to 1. Environment.ProcessorCount <= 0 breaks the class
// libraries: ConcurrentDictionary's default concurrency level is the processor count, so FormatterServices' static
// constructor throws. An application has three of the Vita's four cores. Linked with --wrap=sysconf (il2cpp.cmake).
extern "C" long __real_sysconf(int name);
extern "C" long __wrap_sysconf(int name)
{
#if defined(_SC_NPROCESSORS_ONLN)
    if (name == _SC_NPROCESSORS_ONLN)
        return 3;
#endif
#if defined(_SC_NPROCESSORS_CONF)
    if (name == _SC_NPROCESSORS_CONF)
        return 3;
#endif
    return __real_sysconf(name);
}

// The Vita's file systems have no symbolic links; System.Native's ReadLink asks anyway.
extern "C" ssize_t readlink(const char*, char*, size_t)
{
    errno = EINVAL;
    return -1;
}

// Nor can they make one. System.Native's Symlink is linked in once code that can call it is (File.Replace and
// Directory.Delete's code paths in the class libraries); newlib has no symlink.
extern "C" int symlink(const char*, const char*)
{
    errno = ENOSYS;
    return -1;
}

#endif
