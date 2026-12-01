// Radical: os::Cryptography for the PS Vita: random bytes from the kernel's generator (there is no /dev/urandom).
#include "il2cpp-config.h"

#if IL2CPP_TARGET_VITA

#include "os/Cryptography.h"

#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <pthread.h>
#include <psp2/kernel/rng.h>

namespace il2cpp
{
namespace os
{
    namespace
    {
        // Match hosts/pc/main.cpp under RADICAL_FIXED_DT: a fixed xorshift64 stream so
        // System.Random's GenerateSeed replays deterministically.
        uint64_t s_random_state = 0x9E3779B97F4A7C15ull;
        pthread_mutex_t s_random_lock = PTHREAD_MUTEX_INITIALIZER;

        bool deterministic_rng()
        {
            const char* e = std::getenv("RADICAL_FIXED_DT");
            return e && *e && std::strcmp(e, "0") != 0;
        }
    }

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
        if (length <= 0)
            return true;
        if (!data)
            return false;
        if (deterministic_rng())
        {
            pthread_mutex_lock(&s_random_lock);
            for (intptr_t i = 0; i < length; i++)
            {
                s_random_state ^= s_random_state << 13;
                s_random_state ^= s_random_state >> 7;
                s_random_state ^= s_random_state << 17;
                data[i] = static_cast<unsigned char>(s_random_state >> 24);
            }
            pthread_mutex_unlock(&s_random_lock);
            return true;
        }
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
