// Radical: Baselib thread-local storage on the PS Vita, over pthread-embedded's keys.
#pragma once

#include <pthread.h>

#ifdef __cplusplus
BASELIB_C_INTERFACE
{
#endif

// Aborts with pthread_setspecific's error (il2cpp-vita/baselib/src/Baselib_Vita.cpp). pthread-embedded allocates a
// list entry the first time a thread sets a key, so the set can fail with ENOMEM.
void radical_baselib_tls_set_failed(int rc);

BASELIB_FORCEINLINE_API void Baselib_TLS_Set(Baselib_TLS_Handle handle, uintptr_t value)
{
    int rc = pthread_setspecific((pthread_key_t)handle, (void*)value);
    if (__builtin_expect(rc != 0, 0))
        radical_baselib_tls_set_failed(rc);
}

BASELIB_FORCEINLINE_API uintptr_t Baselib_TLS_Get(Baselib_TLS_Handle handle)
{
    return (uintptr_t)pthread_getspecific((pthread_key_t)handle);
}

#ifdef __cplusplus
} // BASELIB_C_INTERFACE
#endif
