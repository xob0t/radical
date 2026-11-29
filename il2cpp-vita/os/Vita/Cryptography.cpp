// Radical: os::Cryptography for the PS Vita: random bytes from the kernel's generator (there is no /dev/urandom).
#include "il2cpp-config.h"

#if IL2CPP_TARGET_VITA

#include "os/Cryptography.h"

#include <psp2/kernel/rng.h>

namespace il2cpp
{
namespace os
{
    void* Cryptography::GetCryptographyProvider()
    {
        return (void*)1;
    }

    bool Cryptography::OpenCryptographyProvider()
    {
        return true;
    }

    void Cryptography::ReleaseCryptographyProvider(void*)
    {
    }

    bool Cryptography::FillBufferWithRandomBytes(void*, intptr_t length, unsigned char* data)
    {
        // sceKernelGetRandomNumber takes at most 64 bytes per call.
        while (length > 0)
        {
            int chunk = length > 64 ? 64 : (int)length;
            if (sceKernelGetRandomNumber(data, chunk) < 0)
                return false;
            data += chunk;
            length -= chunk;
        }
        return true;
    }
}
}

#endif
