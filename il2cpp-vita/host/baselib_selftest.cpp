// Radical Vita gate 1: checks of our Baselib (il2cpp-vita/baselib/src/Baselib_Vita.cpp) against the contracts in
// Baselib's headers, called from the managed test (rt_baselib_selftest), and the fault scenarios that must abort.
#include "Baselib.h"
#include "C/Baselib_Memory.h"
#include "C/Baselib_SystemSemaphore.h"
#include "C/Baselib_Thread.h"
#include "C/Baselib_Timer.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

extern "C" void rt_log(const char* line);

namespace
{
    int g_failures;

    void Check(const char* name, bool ok, const char* detail = "")
    {
        char line[256];
        snprintf(line, sizeof(line), "%s baselib-%s %s", ok ? "PASS" : "FAIL", name, detail);
        rt_log(line);
        if (!ok)
            g_failures++;
    }

    uint64_t NowUs() { return sceKernelGetProcessTimeWide(); }

    Baselib_SystemSemaphore_Handle g_sema;

    void ReleaseLater(void*)
    {
        Baselib_Timer_WaitForAtLeast(30);
        Baselib_SystemSemaphore_Release(g_sema, 1);
    }

    void SleepFor200(void*)
    {
        Baselib_Timer_WaitForAtLeast(200);
    }

    void Semaphores()
    {
        Baselib_SystemSemaphore_Handle s = Baselib_SystemSemaphore_Create();
        Check("sema-try-empty", !Baselib_SystemSemaphore_TryAcquire(s));
        Baselib_SystemSemaphore_Release(s, 2);
        Check("sema-release-acquire", Baselib_SystemSemaphore_TryAcquire(s) && Baselib_SystemSemaphore_TryAcquire(s) &&
                                          !Baselib_SystemSemaphore_TryAcquire(s));

        // Saturation: releases past MaxCount are discarded, not an error.
        Baselib_SystemSemaphore_Release(s, Baselib_SystemSemaphore_MaxCount);
        Baselib_SystemSemaphore_Release(s, Baselib_SystemSemaphore_MaxCount);
        Baselib_SystemSemaphore_Release(s, 5);
        Check("sema-release-saturates", Baselib_SystemSemaphore_TryAcquire(s));
        Baselib_SystemSemaphore_Free(s);

        // Timed waits: 0 polls, a short one times out after roughly its time, a long one (whose microseconds don't
        // fit 32 bits) is woken by a release.
        s = Baselib_SystemSemaphore_Create();
        uint64_t t0 = NowUs();
        bool got = Baselib_SystemSemaphore_TryTimedAcquire(s, 0);
        Check("sema-timed-zero", !got && NowUs() - t0 < 20000);
        t0 = NowUs();
        got = Baselib_SystemSemaphore_TryTimedAcquire(s, 40);
        uint64_t waited = NowUs() - t0;
        char detail[64];
        snprintf(detail, sizeof(detail), "(waited %llu us)", (unsigned long long)waited);
        Check("sema-timed-timeout", !got && waited >= 35000 && waited < 1000000, detail);
        g_sema = s;
        Baselib_ErrorState es = Baselib_ErrorState_Create();
        Baselib_Thread_Config config = {};
        config.name = "release-later";
        config.entryPoint = ReleaseLater;
        Baselib_Thread* t = Baselib_Thread_Create(config, &es);
        t0 = NowUs();
        got = Baselib_SystemSemaphore_TryTimedAcquire(s, 5000000u);  // 5000 s: 5e9 us overflows 32 bits
        waited = NowUs() - t0;
        snprintf(detail, sizeof(detail), "(woken after %llu us)", (unsigned long long)waited);
        Check("sema-timed-long-woken", got && waited < 2000000, detail);
        Baselib_Thread_Join(t, 2000, &es);
        Check("thread-join", !Baselib_ErrorState_ErrorRaised(&es));
        Baselib_SystemSemaphore_Free(s);
    }

    void Threads()
    {
        Baselib_ErrorState es = Baselib_ErrorState_Create();
        Baselib_Thread_Config config = {};
        config.entryPoint = SleepFor200;
        Baselib_Thread* t = Baselib_Thread_Create(config, &es);
        Check("thread-create", t != NULL && !Baselib_ErrorState_ErrorRaised(&es));
        uint64_t t0 = NowUs();
        Baselib_Thread_Join(t, 20, &es);
        uint64_t waited = NowUs() - t0;
        Check("thread-join-timeout", es.code == Baselib_ErrorCode_Timeout && waited < 150000);
        Baselib_ErrorState_Reset(&es);
        Baselib_Thread_Join(t, 2000, &es);  // the wrapper is still valid after the timeout
        Check("thread-join-after-timeout", !Baselib_ErrorState_ErrorRaised(&es));
        Baselib_Thread_Config bad = {};
        Baselib_ErrorState_Reset(&es);
        Check("thread-create-null-entry", Baselib_Thread_Create(bad, &es) == NULL && es.code == Baselib_ErrorCode_InvalidArgument);
        Baselib_ErrorState_Reset(&es);
        Baselib_Thread_Join(NULL, 0, &es);
        Check("thread-join-null", es.code == Baselib_ErrorCode_InvalidArgument);
    }

    void Pages()
    {
        Baselib_ErrorState es = Baselib_ErrorState_Create();
        Baselib_Memory_PageAllocation a = Baselib_Memory_AllocatePages(4096, 4, 4, Baselib_Memory_PageState_ReadWrite, &es);
        bool aligned = ((uintptr_t)a.ptr & (4 * 4096 - 1)) == 0;
        Check("pages-readwrite", a.ptr && aligned && !Baselib_ErrorState_ErrorRaised(&es));
        if (a.ptr)
            memset(a.ptr, 0x5A, 4 * 4096);
        Baselib_Memory_SetPageState((char*)a.ptr + 4096, 4096, 2, Baselib_Memory_PageState_ReadWrite, &es);
        Check("pages-set-readwrite", !Baselib_ErrorState_ErrorRaised(&es));
        Baselib_Memory_SetPageState((char*)a.ptr + 4096, 4096, 1, Baselib_Memory_PageState_NoAccess, &es);
        Check("pages-set-noaccess-unsupported", es.code == Baselib_ErrorCode_UnsupportedPageState);
        Baselib_ErrorState_Reset(&es);
        Baselib_Memory_SetPageState((char*)a.ptr + 3 * 4096, 4096, 2, Baselib_Memory_PageState_ReadWrite, &es);
        Check("pages-set-past-end", es.code == Baselib_ErrorCode_InvalidAddressRange);
        Baselib_ErrorState_Reset(&es);
        Baselib_Memory_ReleasePages(a, &es);
        Check("pages-release", !Baselib_ErrorState_ErrorRaised(&es));
        Baselib_Memory_ReleasePages(a, &es);
        Check("pages-release-twice", es.code == Baselib_ErrorCode_InvalidAddressRange);

        struct Case { const char* name; uint64_t size, count, align; Baselib_Memory_PageState state; Baselib_ErrorCode want; };
        const Case cases[] = {
            { "pages-reserved-unsupported", 4096, 1, 1, Baselib_Memory_PageState_Reserved, Baselib_ErrorCode_UnsupportedPageState },
            { "pages-readonly-unsupported", 4096, 1, 1, Baselib_Memory_PageState_ReadOnly, Baselib_ErrorCode_UnsupportedPageState },
            { "pages-exec-unsupported", 4096, 1, 1, Baselib_Memory_PageState_ReadWrite_Executable, Baselib_ErrorCode_UnsupportedPageState },
            { "pages-bad-size", 8192, 1, 1, Baselib_Memory_PageState_ReadWrite, Baselib_ErrorCode_InvalidPageSize },
            { "pages-zero-count", 4096, 0, 1, Baselib_Memory_PageState_ReadWrite, Baselib_ErrorCode_InvalidPageCount },
            { "pages-bad-alignment", 4096, 1, 3, Baselib_Memory_PageState_ReadWrite, Baselib_ErrorCode_UnsupportedAlignment },
            { "pages-overflow", 4096, 0x0010000000000001ull, 1, Baselib_Memory_PageState_ReadWrite, Baselib_ErrorCode_OutOfMemory },
            { "pages-too-big", 4096, 0x100000, 1, Baselib_Memory_PageState_ReadWrite, Baselib_ErrorCode_OutOfMemory },
        };
        for (const Case& c : cases)
        {
            Baselib_ErrorState e = Baselib_ErrorState_Create();
            Baselib_Memory_PageAllocation r = Baselib_Memory_AllocatePages(c.size, c.count, c.align, c.state, &e);
            Check(c.name, r.ptr == NULL && e.code == c.want);
        }
    }

    void Heap()
    {
        char* p = (char*)Baselib_Memory_AlignedAllocate(100, 256);
        for (int i = 0; i < 100; i++)
            p[i] = (char)i;
        char* q = (char*)Baselib_Memory_AlignedReallocate(p, 5000, 512);
        bool ok = ((uintptr_t)q & 511) == 0;
        for (int i = 0; i < 100; i++)
            ok &= q[i] == (char)i;
        Check("aligned-realloc-keeps-data", ok);
        Baselib_Memory_AlignedFree(q);
        void* r = Baselib_Memory_Reallocate(NULL, 64);
        Check("realloc-null", r != NULL);
        Baselib_Memory_Free(r);
    }
}

extern "C" int rt_baselib_selftest(void)
{
    g_failures = 0;
    Semaphores();
    Threads();
    Pages();
    Heap();
    return g_failures;
}

// Fault scenario: a semaphore handle that names no semaphore. Baselib must abort with the kernel's code.
extern "C" void rt_baselib_invalid_semaphore(void)
{
    Baselib_SystemSemaphore_Handle bogus = { (void*)(intptr_t)0x7FFF1234 };
    rt_log("SCENARIO sema-invalid: acquiring a semaphore with an invalid uid; expecting an abort");
    Baselib_SystemSemaphore_Acquire(bogus);
    rt_log("SCENARIO sema-invalid: FAIL, Acquire returned");
}
