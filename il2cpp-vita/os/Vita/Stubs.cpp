// Radical: small pieces libil2cpp expects from the platform that the Vita build leaves out.
#include "il2cpp-config.h"

#if IL2CPP_TARGET_VITA

#include "os/Socket.h"

#include <errno.h>
#include <malloc.h>
#include <sys/types.h>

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

// The Vita's file systems have no symbolic links; System.Native's ReadLink asks anyway.
extern "C" ssize_t readlink(const char*, char*, size_t)
{
    errno = EINVAL;
    return -1;
}

#endif
