// Radical: our Baselib implementation for the PS Vita (vitasdk).
//
// Unity ships Baselib as headers plus per-platform prebuilt libraries, and there is none for the Vita, so these are
// the functions libil2cpp links against, written on the Vita kernel (sceKernel*), newlib and pthread-embedded. The
// declarations come from Unity's Baselib headers (external/baselib/Include) with our platform headers
// (il2cpp-vita/baselib/Include). Locks, events and condition variables are Baselib's own semaphore-based inline
// code (PLATFORM_HAS_NATIVE_FUTEX 0) over Baselib_SystemSemaphore below.
//
// Error policy, following the contracts in Baselib's headers: every kernel result is classified explicitly. A
// result an API documents as an outcome (a timeout, an empty semaphore, an out-of-range request) is reported as that
// outcome or through Baselib_ErrorState; anything else is a broken invariant and aborts with the kernel's code.
// Nothing reports success for work it didn't do.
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
#define RAISE_SCE(errorState, code, sce) \
    Baselib_ErrorState_RaiseError(errorState, code, (Baselib_ErrorState_NativeErrorCodeType)Baselib_ErrorState_NativeErrorCodeType_SceError, \
        (uint64_t)(uint32_t)(sce), Baselib_ErrorState_ExtraInformationType_None, 0, BASELIB_SOURCELOCATION)

// A kernel call failed in a way its caller can't handle: say which, with the kernel's code, and abort.
static void __attribute__((noreturn)) Fatal(const char* what, int sce, Baselib_ErrorCode code)
{
    sceClibPrintf("Baselib: %s failed with 0x%08X; aborting\n", what, (unsigned)sce);
    Baselib_Process_Abort(code);
}

BASELIB_C_INTERFACE
{
// ---- Timer: the process clock, in microseconds (monotonic, 64-bit) ----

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
    // In bounded chunks against a deadline: ms * 1000 doesn't fit a SceUInt past 71 minutes.
    const uint64_t deadline = sceKernelGetProcessTimeWide() + (uint64_t)timeInMilliseconds * 1000u;
    for (;;)
    {
        uint64_t now = sceKernelGetProcessTimeWide();
        if (now >= deadline)
            return;
        uint64_t left = deadline - now;
        sceKernelDelayThread((SceUInt)(left > 1000000u ? 1000000u : left));
    }
}

double Baselib_Timer_GetTimeSinceStartupInSeconds(void)
{
    return sceKernelGetProcessTimeWide() / 1e6;
}

// ---- System semaphore: a kernel semaphore; the handle is its SceUID ----

static Baselib_SystemSemaphore_Handle MakeSemaphore()
{
    SceUID uid = sceKernelCreateSema("baselib", 0, 0, Baselib_SystemSemaphore_MaxCount, NULL);
    if (uid < 0)
        Fatal("sceKernelCreateSema", uid, Baselib_ErrorCode_OutOfSystemResources);  // the header's contract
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

// sceKernelWaitSema with no timeout returns 0 when it took a token. WAIT_TIMEOUT can't happen without a timeout, and
// WAIT_DELETE / WAIT_CANCEL mean someone deleted or cancelled a semaphore that is still in use: no result but 0 is
// a token, and none is retryable.
void Baselib_SystemSemaphore_Acquire(Baselib_SystemSemaphore_Handle semaphore)
{
    int r = sceKernelWaitSema(Uid(semaphore), 1, NULL);
    if (r != 0)
        Fatal("sceKernelWaitSema", r, Baselib_ErrorCode_UnexpectedError);
}

// sceKernelPollSema: 0 took a token, SEMA_ZERO means none was available; anything else is an error.
bool Baselib_SystemSemaphore_TryAcquire(Baselib_SystemSemaphore_Handle semaphore)
{
    int r = sceKernelPollSema(Uid(semaphore), 1);
    if (r == 0)
        return true;
    if (r == (int)SCE_KERNEL_ERROR_SEMA_ZERO)
        return false;
    Fatal("sceKernelPollSema", r, Baselib_ErrorCode_UnexpectedError);
}

// Waits against a monotonic deadline in chunks of at most a second, so a long timeout neither overflows the
// kernel's 32-bit microsecond timeout nor depends on one long kernel wait. WAIT_TIMEOUT on a chunk is retried until
// the deadline; any other error aborts.
bool Baselib_SystemSemaphore_TryTimedAcquire(Baselib_SystemSemaphore_Handle semaphore, uint32_t timeoutInMilliseconds)
{
    if (timeoutInMilliseconds == 0)
        return Baselib_SystemSemaphore_TryAcquire(semaphore);
    const uint64_t deadline = sceKernelGetProcessTimeWide() + (uint64_t)timeoutInMilliseconds * 1000u;
    for (;;)
    {
        uint64_t now = sceKernelGetProcessTimeWide();
        if (now >= deadline)
            return Baselib_SystemSemaphore_TryAcquire(semaphore);
        uint64_t left = deadline - now;
        SceUInt chunk = (SceUInt)(left > 1000000u ? 1000000u : left);
        int r = sceKernelWaitSema(Uid(semaphore), 1, &chunk);
        if (r == 0)
            return true;
        if (r != (int)SCE_KERNEL_ERROR_WAIT_TIMEOUT)
            Fatal("sceKernelWaitSema (timed)", r, Baselib_ErrorCode_UnexpectedError);
    }
}

// The header's contract: tokens past Baselib_SystemSemaphore_MaxCount are silently discarded. The kernel refuses a
// signal that would pass the semaphore's maximum (SEMA_OVF) and adds nothing, so on SEMA_OVF the count that still
// fits is signalled instead, rechecked in case other threads released or acquired meanwhile.
void Baselib_SystemSemaphore_Release(Baselib_SystemSemaphore_Handle semaphore, uint32_t count)
{
    if (count == 0)
        return;
    if (count > (uint32_t)Baselib_SystemSemaphore_MaxCount)
        count = Baselib_SystemSemaphore_MaxCount;
    for (int attempt = 0; attempt < 64; ++attempt)
    {
        int r = sceKernelSignalSema(Uid(semaphore), (int)count);
        if (r == 0)
            return;
        if (r != (int)SCE_KERNEL_ERROR_SEMA_OVF)
            Fatal("sceKernelSignalSema", r, Baselib_ErrorCode_UnexpectedError);
        SceKernelSemaInfo info;
        memset(&info, 0, sizeof(info));
        info.size = sizeof(info);
        int q = sceKernelGetSemaInfo(Uid(semaphore), &info);
        if (q < 0)
            Fatal("sceKernelGetSemaInfo", q, Baselib_ErrorCode_UnexpectedError);
        int room = info.maxCount - info.currentCount;
        if (room <= 0)
            return;  // full: the rest is discarded, as documented
        if ((uint32_t)room < count)
            count = (uint32_t)room;
    }
    // Other threads kept refilling it between the check and the signal; it is at or near its maximum.
}

void Baselib_SystemSemaphore_Free(Baselib_SystemSemaphore_Handle semaphore)
{
    int r = sceKernelDeleteSema(Uid(semaphore));
    if (r < 0)
        Fatal("sceKernelDeleteSema", r, Baselib_ErrorCode_UnexpectedError);
}

void Baselib_SystemSemaphore_FreeInplace(Baselib_SystemSemaphore_Handle semaphore)
{
    Baselib_SystemSemaphore_Free(semaphore);
}

// ---- Futex: the Vita has none (PLATFORM_HAS_NATIVE_FUTEX 0), so nothing may call these ----

void Baselib_SystemFutex_Wait(int32_t*, int32_t, uint32_t)
{
    sceClibPrintf("Baselib: Baselib_SystemFutex_Wait called, but this platform has no futex; aborting\n");
    Baselib_Process_Abort(Baselib_ErrorCode_NotSupported);
}

void Baselib_SystemFutex_Notify(int32_t*, uint32_t, Baselib_WakeupFallbackStrategy)
{
    sceClibPrintf("Baselib: Baselib_SystemFutex_Notify called, but this platform has no futex; aborting\n");
    Baselib_Process_Abort(Baselib_ErrorCode_NotSupported);
}

// ---- Threads: pthreads, so pthread-embedded and Boehm see them ----
// pthread-embedded has no timed join, so a thread signals a kernel semaphore when its entry point returns; Join waits
// for that against the deadline, and only then joins and frees the wrapper.

struct Baselib_Thread
{
    pthread_t thread;
    SceUID done;     // signalled once when the entry point has returned
    SceUID uid;      // the kernel thread, for Baselib_Thread_GetId and the self-join check
    volatile bool finished;  // the done token has been taken by a Join that timed in
    Baselib_Thread_EntryPointFunction entry;
    void* arg;
};

static void* ThreadMain(void* p)
{
    Baselib_Thread* t = (Baselib_Thread*)p;
    t->entry(t->arg);
    int r = sceKernelSignalSema(t->done, 1);
    if (r < 0)
        Fatal("sceKernelSignalSema (thread done)", r, Baselib_ErrorCode_UnexpectedError);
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
    if (!config.entryPoint)
    {
        RAISE(errorState, Baselib_ErrorCode_InvalidArgument);
        return NULL;
    }
    Baselib_Thread* t = (Baselib_Thread*)calloc(1, sizeof(Baselib_Thread));
    if (!t)
    {
        RAISE(errorState, Baselib_ErrorCode_OutOfSystemResources);
        return NULL;
    }
    t->entry = config.entryPoint;
    t->arg = config.entryPointArgument;
    t->done = sceKernelCreateSema("baselib_thread", 0, 0, 1, NULL);
    if (t->done < 0)
    {
        RAISE_SCE(errorState, Baselib_ErrorCode_OutOfSystemResources, t->done);
        free(t);
        return NULL;
    }
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    // pthread-embedded's default stack is 4 KB; use .NET's 1 MB unless the caller asks.
    pthread_attr_setstacksize(&attr, config.stackSize ? (size_t)config.stackSize : 1024 * 1024);
    int rc = pthread_create(&t->thread, &attr, ThreadMain, t);
    pthread_attr_destroy(&attr);
    if (rc != 0)
    {
        sceKernelDeleteSema(t->done);
        free(t);
        RAISE(errorState, Baselib_ErrorCode_OutOfSystemResources);
        return NULL;
    }
    t->uid = *(volatile SceUID*)(uintptr_t)t->thread;  // pthread-embedded: pthread_t -> pte_thread_t, SceUID first
    return t;
}

void Baselib_Thread_Join(Baselib_Thread* thread, uint32_t timeoutInMilliseconds, Baselib_ErrorState* errorState)
{
    if (!thread)
    {
        RAISE(errorState, Baselib_ErrorCode_InvalidArgument);
        return;
    }
    if (thread->uid == sceKernelGetThreadId())
    {
        RAISE(errorState, Baselib_ErrorCode_ThreadCannotJoinSelf);
        return;
    }
    if (!thread->finished)
    {
        Baselib_SystemSemaphore_Handle done = { (void*)(intptr_t)thread->done };
        if (!Baselib_SystemSemaphore_TryTimedAcquire(done, timeoutInMilliseconds))
        {
            RAISE(errorState, Baselib_ErrorCode_Timeout);
            return;  // the thread and its wrapper stay valid for another Join
        }
        thread->finished = true;
    }
    // The entry point has returned; pthread_join only waits for the last few instructions of ThreadMain.
    int rc = pthread_join(thread->thread, NULL);
    if (rc != 0)
    {
        RAISE(errorState, Baselib_ErrorCode_UnexpectedError);
        return;  // not freed: the thread wasn't reaped
    }
    sceKernelDeleteSema(thread->done);
    free(thread);
}

Baselib_Thread_Id Baselib_Thread_GetId(Baselib_Thread* thread)
{
    return thread ? (Baselib_Thread_Id)thread->uid : Baselib_Thread_InvalidId;
}

bool Baselib_Thread_SupportsThreads(void) { return true; }

// ---- TLS ----

Baselib_TLS_Handle Baselib_TLS_Alloc(void)
{
    pthread_key_t key;
    int rc = pthread_key_create(&key, NULL);
    if (rc != 0)
        Fatal("pthread_key_create", rc, Baselib_ErrorCode_OutOfSystemResources);
    return (Baselib_TLS_Handle)key;
}

void Baselib_TLS_Free(Baselib_TLS_Handle handle)
{
    int rc = pthread_key_delete((pthread_key_t)handle);
    if (rc != 0)
        Fatal("pthread_key_delete", rc, Baselib_ErrorCode_InvalidArgument);
}

void radical_baselib_tls_set_failed(int rc)
{
    Fatal("pthread_setspecific", rc, Baselib_ErrorCode_OutOfMemory);
}

// ---- Heap: newlib. Failures and invalid alignments abort, as the header specifies. ----

static void CheckAlignment(size_t alignment)
{
    if (alignment == 0 || (alignment & (alignment - 1)) != 0 || (alignment % sizeof(void*)) != 0 ||
        alignment > Baselib_Memory_MaxAlignment)
    {
        sceClibPrintf("Baselib: invalid alignment %u; aborting\n", (unsigned)alignment);
        Baselib_Process_Abort(Baselib_ErrorCode_UnsupportedAlignment);
    }
}

static void* OrAbort(void* p, size_t size)
{
    if (!p)
    {
        sceClibPrintf("Baselib: allocation of %u bytes failed; aborting\n", (unsigned)size);
        Baselib_Process_Abort(Baselib_ErrorCode_OutOfMemory);
    }
    return p;
}

void* Baselib_Memory_Allocate(size_t size) { return OrAbort(malloc(size ? size : 1), size); }

void* Baselib_Memory_Reallocate(void* ptr, size_t newSize) { return OrAbort(realloc(ptr, newSize ? newSize : 1), newSize); }

void Baselib_Memory_Free(void* ptr) { free(ptr); }

void* Baselib_Memory_AlignedAllocate(size_t size, size_t alignment)
{
    CheckAlignment(alignment);
    if (alignment < Baselib_Memory_MinGuaranteedAlignment)
        alignment = Baselib_Memory_MinGuaranteedAlignment;
    return OrAbort(memalign(alignment, size ? size : 1), size);
}

// The old block stays allocated until the new one exists and has the data, so a failure loses nothing (and
// aborts, per the contract).
void* Baselib_Memory_AlignedReallocate(void* ptr, size_t newSize, size_t alignment)
{
    CheckAlignment(alignment);
    if (!ptr)
        return Baselib_Memory_AlignedAllocate(newSize, alignment);
    void* q = Baselib_Memory_AlignedAllocate(newSize, alignment);
    size_t oldSize = malloc_usable_size(ptr);
    memcpy(q, ptr, oldSize < newSize ? oldSize : newSize);
    free(ptr);
    return q;
}

void Baselib_Memory_AlignedFree(void* ptr) { free(ptr); }

// ---- Pages: no virtual memory for user code here. ----
// Only ReadWrite can be honoured: memory from the kernel is committed and can't be protected. Reserved, NoAccess,
// ReadOnly and the executable states raise UnsupportedPageState, as the header allows, rather than pretending.
// Allocations are recorded so SetPageState and ReleasePages can check the address range.

enum { kPageSize = 4096 };

struct PageAllocationRecord
{
    PageAllocationRecord* next;
    char* ptr;
    uint64_t pageSize, pageCount;
};
static PageAllocationRecord* s_PageAllocations;
static pthread_mutex_t s_PageLock = PTHREAD_MUTEX_INITIALIZER;

void Baselib_Memory_GetPageSizeInfo(Baselib_Memory_PageSizeInfo* out)
{
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    out->defaultPageSize = kPageSize;
    out->pageSizes[0] = kPageSize;
    out->pageSizesLen = 1;
}

static bool PageStateSupported(Baselib_Memory_PageState state)
{
    return state == Baselib_Memory_PageState_ReadWrite;
}

Baselib_Memory_PageAllocation Baselib_Memory_AllocatePagesEx(uint64_t pageSize, uint64_t pageCount,
    uint64_t alignmentInMultipleOfPageSize, Baselib_Memory_PageState pageState, uint32_t extPageState,
    Baselib_ErrorState* errorState)
{
    if (pageSize != kPageSize)
    {
        RAISE(errorState, Baselib_ErrorCode_InvalidPageSize);
        return Baselib_Memory_PageAllocation_Invalid;
    }
    if (pageCount == 0)
    {
        RAISE(errorState, Baselib_ErrorCode_InvalidPageCount);
        return Baselib_Memory_PageAllocation_Invalid;
    }
    if (alignmentInMultipleOfPageSize == 0 || (alignmentInMultipleOfPageSize & (alignmentInMultipleOfPageSize - 1)) != 0)
    {
        RAISE(errorState, Baselib_ErrorCode_UnsupportedAlignment);
        return Baselib_Memory_PageAllocation_Invalid;
    }
    if (!PageStateSupported(pageState) || extPageState != 0)
    {
        RAISE(errorState, Baselib_ErrorCode_UnsupportedPageState);
        return Baselib_Memory_PageAllocation_Invalid;
    }
    uint64_t bytes, align;
    if (__builtin_mul_overflow(pageSize, pageCount, &bytes) ||
        __builtin_mul_overflow(pageSize, alignmentInMultipleOfPageSize, &align) ||
        bytes > 0x7FFFFFFFu || align > 0x7FFFFFFFu)
    {
        RAISE(errorState, Baselib_ErrorCode_OutOfMemory);  // more than the 32-bit address space can hold
        return Baselib_Memory_PageAllocation_Invalid;
    }
    PageAllocationRecord* rec = (PageAllocationRecord*)malloc(sizeof(PageAllocationRecord));
    void* p = rec ? memalign((size_t)align, (size_t)bytes) : NULL;
    if (!p)
    {
        free(rec);
        RAISE(errorState, Baselib_ErrorCode_OutOfMemory);
        return Baselib_Memory_PageAllocation_Invalid;
    }
    memset(p, 0, (size_t)bytes);
    rec->ptr = (char*)p;
    rec->pageSize = pageSize;
    rec->pageCount = pageCount;
    pthread_mutex_lock(&s_PageLock);
    rec->next = s_PageAllocations;
    s_PageAllocations = rec;
    pthread_mutex_unlock(&s_PageLock);
    Baselib_Memory_PageAllocation a = { p, pageSize, pageCount };
    return a;
}

Baselib_Memory_PageAllocation Baselib_Memory_AllocatePages(uint64_t pageSize, uint64_t pageCount,
    uint64_t alignmentInMultipleOfPageSize, Baselib_Memory_PageState pageState, Baselib_ErrorState* errorState)
{
    return Baselib_Memory_AllocatePagesEx(pageSize, pageCount, alignmentInMultipleOfPageSize, pageState, 0, errorState);
}

void Baselib_Memory_ReleasePages(Baselib_Memory_PageAllocation pageAllocation, Baselib_ErrorState* errorState)
{
    if (!pageAllocation.ptr || pageAllocation.pageCount == 0)
        return;
    pthread_mutex_lock(&s_PageLock);
    PageAllocationRecord** link = &s_PageAllocations;
    while (*link && (*link)->ptr != pageAllocation.ptr)
        link = &(*link)->next;
    PageAllocationRecord* rec = *link;
    if (rec && rec->pageSize == pageAllocation.pageSize && rec->pageCount == pageAllocation.pageCount)
        *link = rec->next;
    pthread_mutex_unlock(&s_PageLock);
    if (!rec || rec->pageCount != pageAllocation.pageCount)
    {
        RAISE(errorState, Baselib_ErrorCode_InvalidAddressRange);
        return;
    }
    if (rec->pageSize != pageAllocation.pageSize)
    {
        RAISE(errorState, Baselib_ErrorCode_InvalidPageSize);
        return;
    }
    free(rec->ptr);
    free(rec);
}

void Baselib_Memory_SetPageStateEx(void* addressOfFirstPage, uint64_t pageSize, uint64_t pageCount,
    Baselib_Memory_PageState pageState, uint32_t extPageState, Baselib_ErrorState* errorState)
{
    if (!addressOfFirstPage || pageCount == 0)
        return;
    const uintptr_t first = reinterpret_cast<uintptr_t>(addressOfFirstPage);
    uint64_t bytes;
    bool covered = false, sizeMatches = false;
    if (!__builtin_mul_overflow(pageSize, pageCount, &bytes))
    {
        pthread_mutex_lock(&s_PageLock);
        for (PageAllocationRecord* r = s_PageAllocations; r; r = r->next)
        {
            const uintptr_t base = reinterpret_cast<uintptr_t>(r->ptr);
            const uint64_t size = r->pageSize * r->pageCount;
            if (first >= base)
            {
                const uint64_t offset = static_cast<uint64_t>(first - base);
                if (offset <= size && bytes <= size - offset)
                {
                    covered = true;
                    sizeMatches = r->pageSize == pageSize && (offset % pageSize) == 0;
                    break;
                }
            }
        }
        pthread_mutex_unlock(&s_PageLock);
    }
    if (!covered)
    {
        RAISE(errorState, Baselib_ErrorCode_InvalidAddressRange);
        return;
    }
    if (!sizeMatches)
    {
        RAISE(errorState, Baselib_ErrorCode_InvalidPageSize);
        return;
    }
    if (!PageStateSupported(pageState) || extPageState != 0)
    {
        RAISE(errorState, Baselib_ErrorCode_UnsupportedPageState);
        return;
    }
    // ReadWrite on pages that are already read-write (the only state we allocate): nothing to change.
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
        n = snprintf(buffer, bufferLen, "Baselib error %d (native 0x%llx) at %s:%d %s", (int)errorState->code,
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
