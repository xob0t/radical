// Radical: Baselib thread-local storage on the PS Vita, over pthread-embedded's keys.
#pragma once

#include <pthread.h>

#ifdef __cplusplus
BASELIB_C_INTERFACE
{
#endif

BASELIB_FORCEINLINE_API void Baselib_TLS_Set(Baselib_TLS_Handle handle, uintptr_t value)
{
    pthread_setspecific((pthread_key_t)handle, (void*)value);
}

BASELIB_FORCEINLINE_API uintptr_t Baselib_TLS_Get(Baselib_TLS_Handle handle)
{
    return (uintptr_t)pthread_getspecific((pthread_key_t)handle);
}

#ifdef __cplusplus
} // BASELIB_C_INTERFACE
#endif
