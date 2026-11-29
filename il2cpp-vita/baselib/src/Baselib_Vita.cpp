// Radical: our Baselib implementation for the PS Vita (vitasdk).
//
// Unity ships Baselib as headers plus per-platform prebuilt libraries, and there is none for the Vita, so these are
// the functions libil2cpp links against, written on the Vita kernel (sceKernel*), newlib and pthread-embedded. The
// declarations come from Unity's Baselib headers (external/baselib/Include) with our platform headers
// (il2cpp-vita/baselib/Include). Locks, events and condition variables are Baselib's own semaphore-based inline
// code (PLATFORM_HAS_NATIVE_FUTEX 0) over Baselib_SystemSemaphore below.
#include "Baselib.h"
#include "C/Baselib_Debug.h"
#include "C/Baselib_DynamicLibrary.h"
#include "C/Baselib_ErrorState.h"
#include "C/Baselib_FileIO.h"
#include "C/Baselib_Memory.h"
#include "C/Baselib_Process.h"
#include "C/Baselib_SystemFutex.h"
#include "C/Baselib_SystemSemaphore.h"
#include "C/Baselib_Thread.h"
#include "C/Baselib_ThreadLocalStorage.h"
#include "C/Baselib_Timer.h"

#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <psp2/kernel/clib.h>
#include <psp2/kernel/error.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#define RAISE(errorState, code) \
    Baselib_ErrorState_RaiseError(errorState, code, Baselib_ErrorState_NativeErrorCodeType_None, 0, \
        Baselib_ErrorState_ExtraInformationType_None, 0, BASELIB_SOURCELOCATION)
#define RAISE_ERRNO(errorState, code) \
    Baselib_ErrorState_RaiseError(errorState, code, Baselib_ErrorState_NativeErrorCodeType_errno, (uint64_t)errno, \
        Baselib_ErrorState_ExtraInformationType_None, 0, BASELIB_SOURCELOCATION)

// ---- Timer: the process clock, in microseconds ----

BASELIB_C_INTERFACE
{
const double Baselib_Timer_TickToNanosecondsConversionFactor = 1000.0;

Baselib_Timer_TickToNanosecondConversionRatio Baselib_Timer_GetTicksToNanosecondsConversionRatio(void)
{
    Baselib_Timer_TickToNanosecondConversionRatio ratio = { 1000, 1 };
    return ratio;
}

Baselib_Timer_Ticks Baselib_Timer_GetHighPrecisionTimerTicks(void)
{
    return (Baselib_Timer_Ticks)sceKernelGetProcessTimeWide();
}

void Baselib_Timer_WaitForAtLeast(uint32_t timeInMilliseconds)
{
    sceKernelDelayThread(timeInMilliseconds * 1000u);
}

double Baselib_Timer_GetTimeSinceStartupInSeconds(void)
{
    return sceKernelGetProcessTimeWide() / 1e6;
}

// ---- System semaphore: a kernel semaphore; the handle is its SceUID ----

static Baselib_SystemSemaphore_Handle MakeSemaphore()
{
    SceUID uid = sceKernelCreateSema("baselib", 0, 0, 0x7fffffff, NULL);
    if (uid < 0)
    {
        sceClibPrintf("Baselib: sceKernelCreateSema failed 0x%08X\n", uid);
        Baselib_Process_Abort(Baselib_ErrorCode_OutOfSystemResources);
    }
    Baselib_SystemSemaphore_Handle h = { (void*)(intptr_t)uid };
    return h;
}

static inline SceUID Uid(Baselib_SystemSemaphore_Handle h) { return (SceUID)(intptr_t)h.handle; }

Baselib_SystemSemaphore_Handle Baselib_SystemSemaphore_Create(void) { return MakeSemaphore(); }

Baselib_SystemSemaphore_Handle Baselib_SystemSemaphore_CreateInplace(void* semaphoreData)
{
    Baselib_SystemSemaphore_Handle h = MakeSemaphore();
    memcpy(semaphoreData, &h.handle, sizeof(h.handle));
    return h;
}

void Baselib_SystemSemaphore_Acquire(Baselib_SystemSemaphore_Handle semaphore)
{
    sceKernelWaitSema(Uid(semaphore), 1, NULL);
}

bool Baselib_SystemSemaphore_TryAcquire(Baselib_SystemSemaphore_Handle semaphore)
{
    return sceKernelPollSema(Uid(semaphore), 1) == 0;
}

bool Baselib_SystemSemaphore_TryTimedAcquire(Baselib_SystemSemaphore_Handle semaphore, uint32_t timeoutInMilliseconds)
{
    SceUInt timeout = timeoutInMilliseconds * 1000u;
    return sceKernelWaitSema(Uid(semaphore), 1, &timeout) == 0;
}

void Baselib_SystemSemaphore_Release(Baselib_SystemSemaphore_Handle semaphore, uint32_t count)
{
    if (count)
        sceKernelSignalSema(Uid(semaphore), (int)count);
}

void Baselib_SystemSemaphore_Free(Baselib_SystemSemaphore_Handle semaphore)
{
    sceKernelDeleteSema(Uid(semaphore));
}

void Baselib_SystemSemaphore_FreeInplace(Baselib_SystemSemaphore_Handle semaphore)
{
    sceKernelDeleteSema(Uid(semaphore));
}

// ---- Futex: the Vita has none (PLATFORM_HAS_NATIVE_FUTEX 0), so nothing should call these ----

void Baselib_SystemFutex_Wait(int32_t*, int32_t, uint32_t)
{
    Baselib_Process_Abort(Baselib_ErrorCode_NotSupported);
}

void Baselib_SystemFutex_Notify(int32_t*, uint32_t, Baselib_WakeupFallbackStrategy)
{
    Baselib_Process_Abort(Baselib_ErrorCode_NotSupported);
}

// ---- Threads: pthreads, so pthread-embedded and Boehm see them ----

struct Baselib_Thread
{
    pthread_t thread;
    Baselib_Thread_EntryPointFunction entry;
    void* arg;
};

static void* ThreadMain(void* p)
{
    Baselib_Thread* t = (Baselib_Thread*)p;
    t->entry(t->arg);
    return NULL;
}

void Baselib_Thread_YieldExecution(void)
{
    sceKernelDelayThread(0);
}

Baselib_Thread_Id Baselib_Thread_GetCurrentThreadId(void)
{
    return (Baselib_Thread_Id)sceKernelGetThreadId();
}

Baselib_Thread* Baselib_Thread_Create(Baselib_Thread_Config config, Baselib_ErrorState* errorState)
{
    Baselib_Thread* t = (Baselib_Thread*)calloc(1, sizeof(Baselib_Thread));
    if (!t)
    {
        RAISE(errorState, Baselib_ErrorCode_OutOfMemory);
        return NULL;
    }
    t->entry = config.entryPoint;
    t->arg = config.entryPointArgument;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    // pthread-embedded's default stack is 4 KB; use .NET's 1 MB unless the caller asks.
    pthread_attr_setstacksize(&attr, config.stackSize ? (size_t)config.stackSize : 1024 * 1024);
    int rc = pthread_create(&t->thread, &attr, ThreadMain, t);
    pthread_attr_destroy(&attr);
    if (rc != 0)
    {
        free(t);
        RAISE(errorState, Baselib_ErrorCode_OutOfSystemResources);
        return NULL;
    }
    return t;
}

void Baselib_Thread_Join(Baselib_Thread* thread, uint32_t, Baselib_ErrorState* errorState)
{
    if (!thread)
    {
        RAISE(errorState, Baselib_ErrorCode_InvalidArgument);
        return;
    }
    pthread_join(thread->thread, NULL);
    free(thread);
}

Baselib_Thread_Id Baselib_Thread_GetId(Baselib_Thread* thread)
{
    return thread ? (Baselib_Thread_Id)*(volatile SceUID*)(uintptr_t)thread->thread : Baselib_Thread_InvalidId;
}

bool Baselib_Thread_SupportsThreads(void) { return true; }

// ---- TLS ----

Baselib_TLS_Handle Baselib_TLS_Alloc(void)
{
    pthread_key_t key;
    if (pthread_key_create(&key, NULL) != 0)
        Baselib_Process_Abort(Baselib_ErrorCode_OutOfSystemResources);
    return (Baselib_TLS_Handle)key;
}

void Baselib_TLS_Free(Baselib_TLS_Handle handle)
{
    pthread_key_delete((pthread_key_t)handle);
}

// ---- Memory: newlib's heap. No virtual memory: "pages" are aligned heap blocks. ----

enum { kPageSize = 4096 };

void Baselib_Memory_GetPageSizeInfo(Baselib_Memory_PageSizeInfo* out)
{
    memset(out, 0, sizeof(*out));
    out->defaultPageSize = kPageSize;
    out->pageSizes[0] = kPageSize;
    out->pageSizesLen = 1;
}

void* Baselib_Memory_Allocate(size_t size) { return malloc(size ? size : 1); }
void* Baselib_Memory_Reallocate(void* ptr, size_t newSize) { return realloc(ptr, newSize ? newSize : 1); }
void Baselib_Memory_Free(void* ptr) { free(ptr); }

void* Baselib_Memory_AlignedAllocate(size_t size, size_t alignment)
{
    return memalign(alignment < 8 ? 8 : alignment, size ? size : 1);
}

void* Baselib_Memory_AlignedReallocate(void* ptr, size_t newSize, size_t alignment)
{
    if (!ptr)
        return Baselib_Memory_AlignedAllocate(newSize, alignment);
    size_t oldSize = malloc_usable_size(ptr);
    void* p = realloc(ptr, newSize ? newSize : 1);
    if (!p || ((uintptr_t)p & (alignment - 1)) == 0)
        return p;
    void* q = Baselib_Memory_AlignedAllocate(newSize, alignment);
    if (q)
        memcpy(q, p, oldSize < newSize ? oldSize : newSize);
    free(p);
    return q;
}

void Baselib_Memory_AlignedFree(void* ptr) { free(ptr); }

Baselib_Memory_PageAllocation Baselib_Memory_AllocatePagesEx(uint64_t pageSize, uint64_t pageCount,
    uint64_t alignmentInMultipleOfPageSize, Baselib_Memory_PageState, uint32_t, Baselib_ErrorState* errorState)
{
    uint64_t bytes = pageSize * pageCount;
    uint64_t align = pageSize * (alignmentInMultipleOfPageSize ? alignmentInMultipleOfPageSize : 1);
    void* p = (bytes && bytes < 0x80000000ull) ? memalign((size_t)align, (size_t)bytes) : NULL;
    if (!p)
    {
        RAISE(errorState, Baselib_ErrorCode_OutOfMemory);
        return Baselib_Memory_PageAllocation_Invalid;
    }
    memset(p, 0, (size_t)bytes);
    Baselib_Memory_PageAllocation a = { p, pageSize, pageCount };
    return a;
}

Baselib_Memory_PageAllocation Baselib_Memory_AllocatePages(uint64_t pageSize, uint64_t pageCount,
    uint64_t alignmentInMultipleOfPageSize, Baselib_Memory_PageState pageState, Baselib_ErrorState* errorState)
{
    return Baselib_Memory_AllocatePagesEx(pageSize, pageCount, alignmentInMultipleOfPageSize, pageState, 0, errorState);
}

void Baselib_Memory_ReleasePages(Baselib_Memory_PageAllocation pageAllocation, Baselib_ErrorState*)
{
    free(pageAllocation.ptr);
}

void Baselib_Memory_SetPageStateEx(void*, uint64_t, uint64_t, Baselib_Memory_PageState, uint32_t, Baselib_ErrorState*)
{
    // No page protection for user code; the pages stay read-write.
}

void Baselib_Memory_SetPageState(void* p, uint64_t pageSize, uint64_t pageCount, Baselib_Memory_PageState state,
    Baselib_ErrorState* errorState)
{
    Baselib_Memory_SetPageStateEx(p, pageSize, pageCount, state, 0, errorState);
}

// ---- Process, debug, errors ----

void Baselib_Process_Abort(Baselib_ErrorCode error)
{
    sceClibPrintf("Baselib_Process_Abort(%d)\n", (int)error);
    abort();
}

bool Baselib_Debug_IsDebuggerAttached(void) { return false; }

uint32_t Baselib_ErrorState_Explain(const Baselib_ErrorState* errorState, char buffer[], uint32_t bufferLen,
    Baselib_ErrorState_ExplainVerbosity verbosity)
{
    if (!errorState)
        return 0;
    int n;
    if (verbosity == Baselib_ErrorState_ExplainVerbosity_ErrorType)
        n = snprintf(buffer, bufferLen, "Baselib error %d", (int)errorState->code);
    else
        n = snprintf(buffer, bufferLen, "Baselib error %d (native %llu) at %s:%d %s", (int)errorState->code,
            (unsigned long long)errorState->nativeErrorCode,
            errorState->sourceLocation.file ? errorState->sourceLocation.file : "?",
            (int)errorState->sourceLocation.lineNumber,
            errorState->sourceLocation.function ? errorState->sourceLocation.function : "");
    return n < 0 ? 0 : (uint32_t)n + 1;
}

// ---- Dynamic libraries: none on the Vita. P/Invoke uses "__Internal" (linked directly). ----

Baselib_DynamicLibrary_Handle Baselib_DynamicLibrary_OpenUtf8(const char*, Baselib_ErrorState* errorState)
{
    RAISE(errorState, Baselib_ErrorCode_FailedToOpenDynamicLibrary);
    return Baselib_DynamicLibrary_Handle_Invalid;
}

Baselib_DynamicLibrary_Handle Baselib_DynamicLibrary_OpenUtf16(const baselib_char16_t*, Baselib_ErrorState* errorState)
{
    RAISE(errorState, Baselib_ErrorCode_FailedToOpenDynamicLibrary);
    return Baselib_DynamicLibrary_Handle_Invalid;
}

Baselib_DynamicLibrary_Handle Baselib_DynamicLibrary_OpenProgramHandle(Baselib_ErrorState* errorState)
{
    RAISE(errorState, Baselib_ErrorCode_FailedToOpenDynamicLibrary);
    return Baselib_DynamicLibrary_Handle_Invalid;
}

Baselib_DynamicLibrary_Handle Baselib_DynamicLibrary_FromNativeHandle(uint64_t, uint32_t, Baselib_ErrorState* errorState)
{
    RAISE(errorState, Baselib_ErrorCode_InvalidArgument);
    return Baselib_DynamicLibrary_Handle_Invalid;
}

void* Baselib_DynamicLibrary_GetFunction(Baselib_DynamicLibrary_Handle, const char*, Baselib_ErrorState* errorState)
{
    RAISE(errorState, Baselib_ErrorCode_FunctionNotFound);
    return NULL;
}

void Baselib_DynamicLibrary_Close(Baselib_DynamicLibrary_Handle) {}
} // BASELIB_C_INTERFACE
