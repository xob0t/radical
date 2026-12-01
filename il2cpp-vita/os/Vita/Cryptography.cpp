// Radical: os::Cryptography for the PS Vita: random bytes from the kernel's generator (there is no /dev/urandom).
#include "il2cpp-config.h"

#if IL2CPP_TARGET_VITA

#include "os/Cryptography.h"

#include <atomic>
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
            static std::atomic<int> cached{-1};
            int v = cached.load(std::memory_order_relaxed);
            if (v < 0)
            {
                const char* e = std::getenv("RADICAL_FIXED_DT");
                v = (e && *e && std::strcmp(e, "0") != 0) ? 1 : 0;
                cached.store(v, std::memory_order_relaxed);
            }
            return v != 0;
        }

        void fill_deterministic_random(unsigned char* data, size_t length)
        {
            pthread_mutex_lock(&s_random_lock);
            for (size_t i = 0; i < length; i++)
            {
                s_random_state ^= s_random_state << 13;
                s_random_state ^= s_random_state >> 7;
                s_random_state ^= s_random_state << 17;
                data[i] = static_cast<unsigned char>(s_random_state >> 24);
            }
            pthread_mutex_unlock(&s_random_lock);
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
            fill_deterministic_random(data, static_cast<size_t>(length));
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

// System.Random's GenerateGlobalSeed reaches SystemNative_GetNonCryptographicallySecureRandomBytes
// (os/ClassLibraryPAL/pal_random.cpp), which calls arc4random_buf() under IL2CPP_HAVE_ARC4RANDOM_BUF.
// Wrap it (il2cpp.cmake: --wrap=arc4random_buf) so RADICAL_FIXED_DT shares the same deterministic
// stream as os::Cryptography and PC's BCryptGenRandom patch (hosts/pc/main.cpp).
extern "C" void __real_arc4random_buf(void* buf, size_t nbytes);
extern "C" void __wrap_arc4random_buf(void* buf, size_t nbytes)
{
    if (nbytes == 0 || !buf)
        return;
    if (il2cpp::os::deterministic_rng())
    {
        il2cpp::os::fill_deterministic_random(static_cast<unsigned char*>(buf), nbytes);
        return;
    }
    __real_arc4random_buf(buf, nbytes);
}

#endif
