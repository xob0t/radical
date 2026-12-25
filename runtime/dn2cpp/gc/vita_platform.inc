/* Radical: Boehm's PS Vita platform layer, included at the end of vita_gc.c (after all of bdwgc).
 *
 * Stop-the-world. The Vita has no POSIX signals, so pthread_stop_world.c can't interrupt threads. Its kernel has
 * sceKernelSuspendThreadForVM / sceKernelResumeThreadForVM and libkernel's sceKernelGetThreadContextForVM, the
 * calls the console's VM runtimes (PlayStation Mobile's Mono) stop threads with. They act only on threads created
 * with SCE_KERNEL_THREAD_ATTR_VM (a thread without it gets 0x80020008), so every thread is created with it: the link
 * wraps sceKernelCreateThread (__wrap_sceKernelCreateThread below; pthread-embedded creates its threads through
 * it). On a console the kernel refuses that attribute (0x8002000E) to an eboot made UNSAFE, so every VPK that links
 * this layer is a safe one (docs/vita-gc.md, "On a console"). The collecting thread holds the allocation lock. It suspends every other registered thread and takes a
 * complete snapshot of each: core and VFP registers in one context read, with sp checked against the stack bounds
 * recorded when the thread registered. Then a release on every user core and an acquire on the collector's
 * (vita_core_fence.h), so the stores the threads made before they stopped are visible here whatever the kernel's
 * suspend path orders. GC_push_all_stacks scans each stack from the saved sp to its cold end plus the saved
 * registers, and GC_start_world resumes them. The saved registers are all of r0-r12, lr and d0-d31: a preempted
 * thread's are exact on a console, and a thread blocked in a kernel call gets filler (0x7ff8dead...) in the
 * caller-saved ones, which are dead across the call by the AAPCS, so scanning them is harmless (docs/vita-gc.md,
 * "Every register the GC scans"). A collection never marks from a partial root set: if any
 * thread can't be suspended or read, every thread stopped so far is resumed and the stop is retried; if it keeps
 * failing, the collector aborts with the thread and the kernel's code.
 *
 * Heap. GET_MEM takes kernel memory blocks, not newlib's heap: a mutator may be suspended while it holds newlib's
 * malloc lock, and the collector must never wait for it while the world is stopped. GET_MEM is always called with
 * the allocation lock held, so the arena needs no lock of its own.
 */
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <string.h>

#define RADICAL_THREAD_ATTR_VM 0x04000000U

/* The register blocks of sceKernelGetThreadContextForVM: each starts with its own size. */
typedef struct RadicalVmCpuRegs {
    SceSize size;
    SceUInt32 cpsr;
    SceUInt32 reg[16];   /* r0-r15 */
    SceUInt32 tpidrurw;
    SceUInt32 teehbr;
    SceUInt32 sb;        /* the stack's top and bottom (TLS slots 2 and 3) */
    SceUInt32 st;
} RadicalVmCpuRegs;

typedef struct RadicalVmVfpRegs {
    SceSize size;
    SceUInt32 fpscr;
    SceUInt32 reg[64];   /* d0-d31 as words */
} RadicalVmVfpRegs;

int sceKernelSuspendThreadForVM(SceUID thid);
int sceKernelResumeThreadForVM(SceUID thid);
/* libkernel's (SceLibKernel, NID 0x22C9595E). The syscall it wraps, _sceKernelGetThreadContextForVM (SceThreadmgr), fails
 * on a console with SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS (0x80022005) for blocks on the caller's stack; Vita3K
 * accepts both. */
int sceKernelGetThreadContextForVM(SceUID thid, RadicalVmCpuRegs *cpu, RadicalVmVfpRegs *vfp);

/* Per thread, in its own GC_Thread_Rep (stop_info.registers is ours with PLATFORM_GC_REG_STORAGE_SIZE, see
 * vita_gc.c), so any number of threads can be stopped: the snapshot of r0-r12, lr and d0-d31 (scanned as roots),
 * the SceUID, whether we suspended it, and the stack bounds recorded at registration. */
#define RADICAL_REG_WORDS(p) ((word *)(p)->stop_info.registers)
#define RADICAL_CORE_WORDS 14               /* r0-r12, lr */
#define RADICAL_VFP_WORDS 64                /* d0-d31 */
#define RADICAL_SCANNED_WORDS (RADICAL_CORE_WORDS + RADICAL_VFP_WORDS)
#define RADICAL_UID_SLOT 78
#define RADICAL_SUSPENDED_SLOT 79
#define RADICAL_STACK_LO_SLOT 80
#define RADICAL_STACK_HI_SLOT 81
#define RADICAL_STACK_UID_SLOT 82
#define RADICAL_SLOTS 83
GC_STATIC_ASSERT_RADICAL_SLOTS_FIT(RADICAL_SLOTS);

/* Stopping is retried this many times (resuming everything in between) before the collector aborts. */
#define RADICAL_STOP_ATTEMPTS 4
static unsigned long radical_stop_retries;
/* The time from each stop's start to its last attempt: the failed attempts (every thread resumed after each) and the
 * waits between them, while the world runs. The world-stopped time (radical_world_us, and the host's stop timing)
 * leaves it out. */
static unsigned long long radical_stop_retry_us;

/* Test switch (rt_gc_inject_context_faults): the next n context reads report a failure. */
static volatile int radical_fault_context_reads;

void radical_gc_inject_context_faults(int n)
{
    radical_fault_context_reads = n;
}

/* For the host's stall watchdog (hosts/vita/game_main.cpp): the allocation lock, only if it is free. GC_stop_world runs
 * under it, so while it is held here no collection is stopping the world, or can start to: a thread the watchdog
 * suspends and resumes is never one the collector stopped. Never waits. 1 if taken; radical_gc_unhold gives it back.
 * Any thread, registered with the GC or not. */
int radical_gc_try_hold(void)
{
#if defined(USE_SPIN_LOCK)
    return AO_test_and_set_acquire(&GC_allocate_lock) == AO_TS_CLEAR;
#elif defined(USE_PTHREAD_LOCKS)
    return pthread_mutex_trylock(&GC_allocate_ml) == 0;
#else
#   error "vita_platform: the stall watchdog needs bdwgc's spin or pthread allocation lock"
#endif
}

void radical_gc_unhold(void)
{
#if defined(USE_SPIN_LOCK)
    AO_CLEAR(&GC_allocate_lock);
#else
    pthread_mutex_unlock(&GC_allocate_ml);
#endif
}

unsigned long radical_gc_stop_retries(void)
{
    return radical_stop_retries;
}

/* The retries so far and their time (radical_stop_retry_us). Read under the allocation lock, or by the host's
 * collection-event callback, which runs under it. */
void radical_gc_retry_stats(unsigned long *retries, unsigned long long *us_total)
{
    *retries = radical_stop_retries;
    *us_total = radical_stop_retry_us;
}

/* Diagnostic (docs/vita-gc.md, "Thread stacks"): kernel TLS word 5 makes sceKernelLockLwMutex
 * fail with CAN_NOT_WAIT, and newlib's heap lock then fails. Nothing of ours writes it, so every collection checks it
 * on each stopped thread and logs the first nonzero value with its neighbours. */
static int radical_tls_reported;

static void radical_check_tls(SceUID uid)
{
    volatile int *w = (volatile int *)sceKernelGetThreadTLSAddr(uid, 5);
    if (!w || *w == 0 || radical_tls_reported >= 4)
        return;
    radical_tls_reported++;
    sceClibPrintf("vita_platform: TLS word 5 of thread 0x%08X is 0x%08X (words 0-9: %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X)\n",
                  uid, w[0], w[-5], w[-4], w[-3], w[-2], w[-1], w[0], w[1], w[2], w[3], w[4]);
}

/* Counters the host reports (radical_gc_stats). */
static unsigned long radical_stop_count;
static unsigned long radical_threads_suspended;
static unsigned long long radical_stop_us_total, radical_stop_us_max;
static unsigned long long radical_world_us_total, radical_world_us_max;
static SceUInt64 radical_world_t0;
/* Tracks the collecting thread's SceUID while mutators are suspended (vita_world_stop.h).
 * Set after radical_stop_all() succeeds and cleared BEFORE radical_resume_all(), so only
 * the collecting thread itself (e.g. a GC profiler callback) takes a try_lock fallback in
 * the platform's file layer; native threads and resumed mutators wait on its lock normally. */
#include "vita_world_stop.h"
static RadicalWorldStop radical_world_stop = RADICAL_WORLD_STOP_INIT;

static int radical_get_tid(void)
{
    return (int)sceKernelGetThreadId();
}

int radical_gc_world_stopped(void)
{
    return radical_world_stop_is_stopper(&radical_world_stop, radical_get_tid);
}

SceUID __real_sceKernelCreateThread(const char *name, SceKernelThreadEntry entry, int initPriority, int stackSize,
                                    SceUInt attr, int cpuAffinityMask, const SceKernelThreadOptParam *option);

/* The cross-core release and acquire after every stop (docs/vita-gc.md, "Memory ordering across cores"). */
#define RADICAL_FENCE_CREATE_THREAD __real_sceKernelCreateThread
#include "vita_core_fence.h"
#define RADICAL_FENCE_TIMEOUT_US 2000000
static unsigned long radical_fence_count;
static unsigned long long radical_fence_us_total, radical_fence_us_max;

/* Every thread also gets at least 64 KB of stack: GC_clear_stack alone scrubs 8 KB below sp in any thread that
 * allocates, and pthread-embedded's default is 4 KB, which overflows into the next memory block. A program can ask
 * for more (dn2cpp_vita.cmake's RADICAL_MIN_THREAD_STACK_KB; Radical's engine threads need 256 KB). This is the program's
 * only wrap of sceKernelCreateThread. */
#ifndef RADICAL_MIN_THREAD_STACK
#define RADICAL_MIN_THREAD_STACK (64 * 1024)
#endif
#if RADICAL_MIN_THREAD_STACK < 64 * 1024
#error "RADICAL_MIN_THREAD_STACK must be at least 64 KB"
#endif

/* core/native_thread.cpp: the threads a slow frame's report looks at (weak: a link without it notes nothing). */
void radical_note_thread(int uid) __attribute__((weak));

SceUID __wrap_sceKernelCreateThread(const char *name, SceKernelThreadEntry entry, int initPriority, int stackSize,
                                    SceUInt attr, int cpuAffinityMask, const SceKernelThreadOptParam *option)
{
    SceUID uid;
    if (stackSize < RADICAL_MIN_THREAD_STACK)
        stackSize = RADICAL_MIN_THREAD_STACK;
    uid = __real_sceKernelCreateThread(name, entry, initPriority, stackSize, attr | RADICAL_THREAD_ATTR_VM,
                                       cpuAffinityMask, option);
    if (uid == (SceUID)0x8002000E && !(attr & RADICAL_THREAD_ATTR_VM))
        sceClibPrintf("vita_platform: the kernel refuses SCE_KERNEL_THREAD_ATTR_VM (0x8002000E) for thread '%s'. An "
                      "eboot made UNSAFE can't have VM threads; build it safe (vita_create_self without UNSAFE).\n",
                      name ? name : "");
    if (uid >= 0 && radical_note_thread)
        radical_note_thread(uid);
    return uid;
}

/* pthread-embedded's pthread_t points at its pte_thread_t, whose first field is the kernel thread's SceUID.
 * GC_stop_init checks this against sceKernelGetThreadId for the calling thread. */
static SceUID radical_thread_uid(pthread_t id)
{
    return *(volatile SceUID *)(uintptr_t)id;
}

/* The thread's stack block, from the kernel's thread info. Returns 0 or the kernel's error code. */
static int radical_thread_stack(SceUID uid, word *lo, word *hi)
{
    SceKernelThreadInfo info;
    int r;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    r = sceKernelGetThreadInfo(uid, &info);
    if (r < 0)
        return r;
    *lo = (word)info.stack;
    *hi = (word)info.stack + info.stackSize;
    return 0;
}

/* Records the calling thread's stack bounds in its GC_Thread_Rep. Called with the allocation lock held. */
static void radical_record_stack(GC_thread t)
{
    word *w = RADICAL_REG_WORDS(t);
    SceUID self = sceKernelGetThreadId();
    if (radical_thread_stack(self, &w[RADICAL_STACK_LO_SLOT], &w[RADICAL_STACK_HI_SLOT]) < 0)
        ABORT("vita_platform: sceKernelGetThreadInfo failed for a registering thread");
    w[RADICAL_STACK_UID_SLOT] = (word)self;
}

GC_INNER void GC_stop_init(void)
{
    GC_thread me;
    SceUID self = sceKernelGetThreadId();
    if (radical_thread_uid(pthread_self()) != self)
        ABORT("vita_platform: pthread_t does not lead to the thread's SceUID");
    /* GC_thr_init has just entered the initial thread, under the allocation lock. */
    me = GC_lookup_thread(pthread_self());
    if (!me)
        ABORT("vita_platform: the initial thread is not registered");
    radical_record_stack(me);
    {
        int r = radical_fence_init();
        if (r < 0) {
            sceClibPrintf("vita_platform: the core fence's helper threads: 0x%08X\n", r);
            ABORT("vita_platform: could not create the core fence's helper threads");
        }
    }
}

/* The runtime registers every other thread through GC_register_my_thread (linked with --wrap): record its bounds. */
int __real_GC_register_my_thread(const struct GC_stack_base *sb);

int __wrap_GC_register_my_thread(const struct GC_stack_base *sb)
{
    int r = __real_GC_register_my_thread(sb);
    if (r == GC_SUCCESS || r == GC_DUPLICATE) {
        GC_thread me;
        DCL_LOCK_STATE;
        LOCK();
        me = GC_lookup_thread(pthread_self());
        if (me)
            radical_record_stack(me);
        UNLOCK();
    }
    return r;
}

/* Resumes every thread this stop has suspended so far. */
static void radical_resume_all(void)
{
    int i;
    GC_thread p;
    for (i = 0; i < THREAD_TABLE_SZ; i++) {
        for (p = GC_threads[i]; p != 0; p = p->next) {
            word *w = RADICAL_REG_WORDS(p);
            if (w[RADICAL_SUSPENDED_SLOT]) {
                int r = sceKernelResumeThreadForVM((SceUID)w[RADICAL_UID_SLOT]);
                w[RADICAL_SUSPENDED_SLOT] = 0;
                if (r < 0) {
                    sceClibPrintf("vita_platform: resume of thread 0x%08X failed: 0x%08X\n", (SceUID)w[RADICAL_UID_SLOT], r);
                    ABORT("vita_platform: sceKernelResumeThreadForVM failed");
                }
            }
        }
    }
}

/* Why the last stop attempt failed, for the abort message. */
static const char *radical_fail_what;
static SceUID radical_fail_uid;
static int radical_fail_code;
static word radical_fail_sp, radical_fail_lo, radical_fail_hi;

/* Suspends every other registered thread and takes its complete snapshot. Returns FALSE, with the threads it
 * suspended still suspended, if any thread can't be suspended, read or validated. *suspended counts the threads it
 * suspended. */
static GC_bool radical_stop_all(int *suspended)
{
    int i;
    GC_thread p;
    pthread_t self = pthread_self();

    for (i = 0; i < THREAD_TABLE_SZ; i++) {
        for (p = GC_threads[i]; p != 0; p = p->next) {
            word *w = RADICAL_REG_WORDS(p);
            RadicalVmCpuRegs regs;
            RadicalVmVfpRegs vfp;
            SceUID uid;
            int r, k;
            word sp;

            w[RADICAL_SUSPENDED_SLOT] = 0;
            if (THREAD_EQUAL(p->id, self) || (p->flags & FINISHED))
                continue;
            uid = radical_thread_uid(p->id);
            w[RADICAL_UID_SLOT] = (word)uid;
            r = sceKernelSuspendThreadForVM(uid);
            if (r < 0) {
                radical_fail_what = "sceKernelSuspendThreadForVM (is the thread missing SCE_KERNEL_THREAD_ATTR_VM?)";
                radical_fail_uid = uid;
                radical_fail_code = r;
                return FALSE;
            }
            w[RADICAL_SUSPENDED_SLOT] = 1;
            radical_threads_suspended++;
            (*suspended)++;
            memset(&regs, 0, sizeof(regs));
            regs.size = sizeof(regs);
            memset(&vfp, 0, sizeof(vfp));
            vfp.size = sizeof(vfp);
            if (radical_fault_context_reads > 0) {
                radical_fault_context_reads--;
                r = (int)0x80020001;  /* injected (tests) */
            } else {
                r = sceKernelGetThreadContextForVM(uid, &regs, &vfp);
            }
            if (r < 0) {
                radical_fail_what = "sceKernelGetThreadContextForVM (core and VFP registers)";
                radical_fail_uid = uid;
                radical_fail_code = r;
                return FALSE;
            }
            sp = regs.reg[13];
            /* Refresh the cached stack bounds when they haven't been recorded yet (the thread is between
             * __real_GC_register_my_thread and our wrap, which can't acquire the allocation lock while we hold it),
             * when a FINISHED GC_Thread_Rep was reused in place (pthread_support.c:GC_register_my_thread does not
             * zero stop_info.registers), or when sp falls outside the cached bounds. */
            if (w[RADICAL_STACK_HI_SLOT] == 0 || w[RADICAL_STACK_UID_SLOT] != (word)uid ||
                sp < w[RADICAL_STACK_LO_SLOT] || sp > w[RADICAL_STACK_HI_SLOT]) {
                word lo = 0, hi = 0;
                int sr = radical_thread_stack(uid, &lo, &hi);
                if (sr < 0) {
                    radical_fail_what = "sceKernelGetThreadInfo (thread stack bounds)";
                    radical_fail_uid = uid;
                    radical_fail_code = sr;
                    return FALSE;
                }
                w[RADICAL_STACK_LO_SLOT] = lo;
                w[RADICAL_STACK_HI_SLOT] = hi;
                w[RADICAL_STACK_UID_SLOT] = (word)uid;
            }
            if (w[RADICAL_STACK_HI_SLOT] == 0 || sp < w[RADICAL_STACK_LO_SLOT] || sp > w[RADICAL_STACK_HI_SLOT]) {
                radical_fail_what = "the thread's sp is outside the stack it registered with";
                radical_fail_uid = uid;
                radical_fail_code = 0;
                radical_fail_sp = sp;
                radical_fail_lo = w[RADICAL_STACK_LO_SLOT];
                radical_fail_hi = w[RADICAL_STACK_HI_SLOT];
                return FALSE;
            }
            for (k = 0; k < 13; k++)
                w[k] = regs.reg[k];
            w[13] = regs.reg[14];
            memcpy(&w[RADICAL_CORE_WORDS], vfp.reg, sizeof(vfp.reg));
            p->stop_info.stack_ptr = (ptr_t)sp;
            radical_check_tls(uid);
        }
    }
    return TRUE;
}

/* ---- The stop profile (vita_gc_profile.h), opt-in ----
 * GC_stopped_mark's phases have no hooks of their own, so the edges are where this layer is called anyway: our
 * GC_stop_world and GC_start_world; GC_push_other_roots (wrapped here), which GC_push_roots calls after the dirty
 * pages and the static roots and which pushes the runtime's registered roots; our GC_push_all_stacks, which that ends
 * with; and the runtime's mark-stack-empty proc (wrapped). Only a stop's edges are recorded: GC_push_roots also runs in
 * the steps between stops, with the world going, and those are left alone. */
#include "vita_gc_profile.h"
static int radical_prof_mode;
static int radical_prof_open;                  /* a stop is being recorded */
static SceUInt64 radical_prof_t;               /* the last edge */
static unsigned radical_prof_n;                /* stops kept, at most RADICAL_GC_PROFILE_KEPT */
static RadicalGcStopProfile radical_prof[RADICAL_GC_PROFILE_KEPT];
static RadicalGcStopProfile radical_prof_spare; /* the stop being recorded once the list is full */
static RadicalGcStopProfile *radical_prof_rec; /* the stop being recorded */
static RadicalGcProfileSummary radical_prof_sum;
static size_t radical_prof_stack_at_start;     /* GC_mark_stack_size at the stop's start */
static GC_bool radical_prof_small_at_start;    /* GC_mark_stack_too_small at the stop's start */
static GC_push_other_roots_proc radical_prof_prev_push_other_roots;
static GC_mark_stack_empty_proc radical_prof_prev_mark_stack_empty;

void radical_gc_profile_set(int mode)
{
    radical_prof_mode = mode;
}

unsigned radical_gc_profile_count(void)
{
    return radical_prof_n;
}

int radical_gc_profile_get(unsigned i, RadicalGcStopProfile *out)
{
    if (i >= radical_prof_n)
        return 0;
    *out = radical_prof[i];
    return 1;
}

void radical_gc_profile_summary(RadicalGcProfileSummary *out)
{
    *out = radical_prof_sum;
}

static unsigned radical_prof_total_us(const RadicalGcStopProfile *r)
{
    return r->suspend_us + r->fence_us + r->dirty_us + r->roots_us + r->stacks_us + r->rest_us + r->resume_us;
}

static RadicalGcStopProfile *radical_prof_cur(void)
{
    return radical_prof_open ? radical_prof_rec : NULL;
}

/* Adds the time since the last edge to *field, and makes now the last edge. */
static void radical_prof_lap(unsigned *field)
{
    SceUInt64 now = sceKernelGetProcessTimeWide();
    *field += (unsigned)(now - radical_prof_t);
    radical_prof_t = now;
}

/* Mode 2: marks from everything pushed so far, so the phase that pushed it is charged with its marking.
 * Stops on mark stack overflow (MS_INVALID) so GC_mark_some_inner grows the mark stack and recovers cleanly. */
static void radical_prof_drain(void)
{
    if (radical_prof_mode < 2)
        return;
    while ((word)GC_mark_stack_top >= (word)GC_mark_stack && GC_mark_state != MS_INVALID) {
        MARK_FROM_MARK_STACK();
    }
}

static void radical_prof_push_other_roots(void)
{
    RadicalGcStopProfile *r = radical_prof_cur();
    if (r) {
        radical_prof_drain();
        radical_prof_lap(&r->dirty_us);
        r->flags |= RADICAL_GC_PROFILE_ROOTS;
    }
    if (radical_prof_prev_push_other_roots)
        radical_prof_prev_push_other_roots();
}

static struct GC_ms_entry *radical_prof_mark_stack_empty(struct GC_ms_entry *top, struct GC_ms_entry *limit)
{
    RadicalGcStopProfile *r = radical_prof_cur();
    SceUInt64 t0 = r ? sceKernelGetProcessTimeWide() : 0;
    if (radical_prof_prev_mark_stack_empty)
        top = radical_prof_prev_mark_stack_empty(top, limit);
    if (r)
        r->ephemeron_us += (unsigned)(sceKernelGetProcessTimeWide() - t0);
    return top;
}

/* At a stop's start: a new record, and the hooks put in place over the runtime's (which it sets before GC_init). */
static void radical_prof_begin(SceUInt64 t0)
{
    RadicalGcStopProfile *r;
    if (!radical_prof_mode)
        return;
    if (GC_push_other_roots != radical_prof_push_other_roots) {
        radical_prof_prev_push_other_roots = GC_push_other_roots;
        GC_push_other_roots = radical_prof_push_other_roots;
    }
    if (GC_on_mark_stack_empty != radical_prof_mark_stack_empty) {
        radical_prof_prev_mark_stack_empty = GC_on_mark_stack_empty;
        GC_on_mark_stack_empty = radical_prof_mark_stack_empty;
    }
    r = radical_prof_n < RADICAL_GC_PROFILE_KEPT ? &radical_prof[radical_prof_n++] : &radical_prof_spare;
    memset(r, 0, sizeof(*r));
    r->at_us = t0;
    radical_prof_rec = r;
    radical_prof_stack_at_start = GC_mark_stack_size;
    radical_prof_small_at_start = GC_mark_stack_too_small;
    radical_prof_open = 1;
}

/* At a stop's end: its record added to the run's summary. */
static void radical_prof_close(void)
{
    const RadicalGcStopProfile *r = radical_prof_rec;
    RadicalGcProfileSummary *s = &radical_prof_sum;
    const unsigned total = radical_prof_total_us(r);
    s->stops++;
    if (r != &radical_prof_spare)
        s->kept++;
    s->suspend_us += r->suspend_us;
    s->fence_us += r->fence_us;
    s->dirty_us += r->dirty_us;
    s->roots_us += r->roots_us;
    s->stacks_us += r->stacks_us;
    s->rest_us += r->rest_us;
    s->ephemeron_us += r->ephemeron_us;
    s->resume_us += r->resume_us;
    if (r->flags & RADICAL_GC_PROFILE_FINISHED)
        s->finished++;
    if (r->flags & RADICAL_GC_PROFILE_STACK_GREW)
        s->stack_grew++;
    if (total >= radical_prof_total_us(&s->worst)) {
        s->worst = *r;
        s->worst_index = s->stops - 1;
    }
    radical_prof_open = 0;
}

/* At GC_start_world's start: the rest of the mark, and what the stop did. */
static void radical_prof_end_mark(void)
{
    RadicalGcStopProfile *r = radical_prof_cur();
    int i;
    if (!r)
        return;
    radical_prof_lap(&r->rest_us);
    if (GC_mark_state == MS_NONE)
        r->flags |= RADICAL_GC_PROFILE_FINISHED;
    if (GC_is_full_gc)
        r->flags |= RADICAL_GC_PROFILE_FULL;
    /* Not an overflow count. Boehm sets GC_mark_stack_too_small on an overflow, but also when the dirty pages' rescan
     * nears the stack's end without overflowing, and clears it when it grows the stack, which it may do within the
     * same stop. What is recorded is what can be read for sure: the stack grew during the stop, or the stop left it
     * asking to grow. */
    if (GC_mark_stack_size != radical_prof_stack_at_start || (GC_mark_stack_too_small && !radical_prof_small_at_start))
        r->flags |= RADICAL_GC_PROFILE_STACK_GREW;
#   if !defined(GC_DISABLE_INCREMENTAL)
    r->dirty_pages = (unsigned)GC_n_rescuing_pages;
#   endif
    for (i = 0; i < n_root_sets; i++)
        r->static_root_bytes += (unsigned)(GC_static_roots[i].r_end - GC_static_roots[i].r_start);
    r->stack_bytes = (unsigned)GC_total_stacksize;
    r->mark_stack_entries = (unsigned)GC_mark_stack_size;
}

GC_INNER void GC_stop_world(void)
{
    int attempt;
    SceUInt64 t0 = sceKernelGetProcessTimeWide();
    radical_prof_begin(t0);

    GC_ASSERT(I_HOLD_LOCK());
    for (attempt = 1;; attempt++) {
        GC_bool ok;
        int suspended = 0;
        /* The world is stopped from the start of the attempt that succeeds; earlier ones count as retries. */
        SceUInt64 attempt_t0 = attempt == 1 ? t0 : sceKernelGetProcessTimeWide();
        radical_world_t0 = attempt_t0;
        /* As pthread_stop_world.c: no thread may be stopped in the middle of setting a dirty bit (incremental
         * mode's write barrier). A no-op where the bits are set atomically. */
        GC_acquire_dirty_lock();
        ok = radical_stop_all(&suspended);
        GC_release_dirty_lock();
        if (ok) {
            radical_world_stop_enter(&radical_world_stop, (int)sceKernelGetThreadId());
            if (radical_prof_open) {
                radical_prof_t = attempt_t0;
                radical_prof_lap(&radical_prof_rec->suspend_us);
            }
            if (suspended > 0) {
                SceUInt64 f0 = sceKernelGetProcessTimeWide(), fdt;
                int r = radical_fence_cores(RADICAL_FENCE_TIMEOUT_US);
                if (r < 0) {
                    sceClibPrintf("vita_platform: the core fence failed: 0x%08X (helpers on cores %d %d %d)\n", r,
                                  radical_fence[0].cpu, radical_fence[1].cpu, radical_fence[2].cpu);
                    ABORT("vita_platform: no release from every core; not scanning stacks that may be stale");
                }
                fdt = sceKernelGetProcessTimeWide() - f0;
                if (radical_prof_open)
                    radical_prof_lap(&radical_prof_rec->fence_us);
                radical_fence_count++;
                radical_fence_us_total += fdt;
                if (fdt > radical_fence_us_max)
                    radical_fence_us_max = fdt;
            }
            radical_stop_retry_us += attempt_t0 - t0;
            break;
        }
        radical_resume_all();
        sceClibPrintf("vita_platform: stop attempt %d of %d failed: %s, thread 0x%08X, code 0x%08X, sp 0x%08X "
                      "(stack 0x%08X..0x%08X); every stopped thread was resumed\n", attempt, RADICAL_STOP_ATTEMPTS,
                      radical_fail_what, radical_fail_uid, (unsigned)radical_fail_code, (unsigned)radical_fail_sp,
                      (unsigned)radical_fail_lo, (unsigned)radical_fail_hi);
        if (attempt >= RADICAL_STOP_ATTEMPTS)
            ABORT("vita_platform: could not stop the world with a complete root set; not collecting from a partial one");
        radical_stop_retries++;
        sceKernelDelayThread(1000);
    }
    radical_check_tls(sceKernelGetThreadId());
    {
        SceUInt64 dt = sceKernelGetProcessTimeWide() - t0;
        radical_stop_count++;
        radical_stop_us_total += dt;
        if (dt > radical_stop_us_max)
            radical_stop_us_max = dt;
    }
}

GC_INNER void GC_start_world(void)
{
    GC_ASSERT(I_HOLD_LOCK());
    radical_prof_end_mark();
    radical_world_stop_leave(&radical_world_stop);
    radical_resume_all();
    if (radical_prof_open) {
        radical_prof_lap(&radical_prof_rec->resume_us);
        radical_prof_close();
    }
    {
        SceUInt64 dt = sceKernelGetProcessTimeWide() - radical_world_t0;
        radical_world_us_total += dt;
        if (dt > radical_world_us_max)
            radical_world_us_max = dt;
    }
}

GC_INNER void GC_push_all_stacks(void)
{
    GC_bool found_me = FALSE;
    int i;
    GC_thread p;
    ptr_t lo, hi;
    struct GC_traced_stack_sect_s *traced_stack_sect;
    pthread_t self = pthread_self();
    word total_size = 0;

    if (!EXPECT(GC_thr_initialized, TRUE))
        GC_thr_init();
    if (radical_prof_open) {
        radical_prof_drain();
        radical_prof_lap(&radical_prof_rec->roots_us);
    }
    for (i = 0; i < THREAD_TABLE_SZ; i++) {
        for (p = GC_threads[i]; p != 0; p = p->next) {
            if (p->flags & FINISHED)
                continue;
            traced_stack_sect = p->traced_stack_sect;
            if (THREAD_EQUAL(p->id, self)) {
                lo = GC_approx_sp();
                found_me = TRUE;
            } else {
                lo = p->stop_info.stack_ptr;
                if (traced_stack_sect != NULL && traced_stack_sect->saved_stack_ptr == lo)
                    traced_stack_sect = traced_stack_sect->prev;
                /* The core and VFP registers it was stopped with. */
                GC_push_all_stack((ptr_t)RADICAL_REG_WORDS(p),
                                  (ptr_t)(RADICAL_REG_WORDS(p) + RADICAL_SCANNED_WORDS));
            }
            hi = (p->flags & MAIN_THREAD) ? GC_stackbottom : p->stack_end;
            if (0 == lo)
                ABORT("GC_push_all_stacks: sp not set!");
            GC_push_all_stack_sections(lo, hi, traced_stack_sect);
            total_size += hi - lo;
        }
    }
    if (!found_me && !GC_in_thread_creation)
        ABORT("Collecting from unknown thread");
    GC_total_stacksize = total_size;
    if (radical_prof_open) {
        radical_prof_drain();
        radical_prof_lap(&radical_prof_rec->stacks_us);
    }
}

/* The cold end of the calling thread's stack, from the kernel's thread info. */
static ptr_t radical_current_stack_end(void)
{
    SceKernelThreadInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    if (sceKernelGetThreadInfo(sceKernelGetThreadId(), &info) < 0)
        return 0;
    return (ptr_t)info.stack + info.stackSize;
}

/* The calling thread's stack, for GC_register_my_thread: its cold end is the top of the kernel's stack block. */
GC_API int GC_CALL GC_get_stack_base(struct GC_stack_base *sb)
{
    ptr_t end = radical_current_stack_end();
    if (!end)
        return GC_UNIMPLEMENTED;
    sb->mem_base = end;
    return GC_SUCCESS;
}

/* Test hooks (VitaTest.cs): exercise a reused FINISHED GC_Thread_Rep with stale non-zero stack bounds
 * (uid_only == 0) or a UID-only mismatch whose cached bounds still cover sp (uid_only != 0) during
 * the gap between __real_GC_register_my_thread and radical_record_stack. GC_dont_gc is raised across
 * the brief FINISHED transition so a concurrent collection cannot skip this thread's stack roots
 * before __real_GC_register_my_thread clears FINISHED. */
int radical_gc_enter_reused_rep_gap(int uid_only)
{
    struct GC_stack_base sb;
    GC_thread me;
    word *w;
    unsigned char old_flags;
    word poison_lo = (word)0x1000u;
    word poison_hi = (word)0x2000u;
    word poison_uid = (word)0x7FFFFFFFu;
    int r;
    DCL_LOCK_STATE;

    if (GC_get_stack_base(&sb) != GC_SUCCESS)
        return 0;
    if (uid_only) {
        SceUID self = sceKernelGetThreadId();
        word real_lo = 0, real_hi = 0;
        if (radical_thread_stack(self, &real_lo, &real_hi) < 0)
            return 0;
        /* Keep sp inside [poison_lo, poison_hi] so only RADICAL_STACK_UID_SLOT != uid triggers refresh. */
        poison_lo = ((word)&sb > real_lo + 16) ? (real_lo + 16) : real_lo;
        poison_hi = real_hi;
        poison_uid = (word)self ^ (word)0x12345u;
        if (poison_uid == (word)self)
            poison_uid ^= 1u;
    }
    LOCK();
    me = GC_lookup_thread(pthread_self());
    if (!me) {
        UNLOCK();
        return 0;
    }
    old_flags = me->flags;
    w = RADICAL_REG_WORDS(me);
    w[RADICAL_STACK_LO_SLOT] = poison_lo;
    w[RADICAL_STACK_HI_SLOT] = poison_hi;
    w[RADICAL_STACK_UID_SLOT] = poison_uid;
    me->flags = (unsigned char)((me->flags & ~DETACHED) | FINISHED);
    GC_dont_gc++;
    UNLOCK();

    r = __real_GC_register_my_thread(&sb);

    LOCK();
    GC_dont_gc--;
    me = GC_lookup_thread(pthread_self());
    if (r != GC_SUCCESS || !me) {
        if (me) {
            me->flags = old_flags;
            radical_record_stack(me);
        }
        UNLOCK();
        return 0;
    }
    w = RADICAL_REG_WORDS(me);
    {
        int stale = (me->flags & FINISHED) == 0 &&
                    w[RADICAL_STACK_LO_SLOT] == poison_lo &&
                    w[RADICAL_STACK_HI_SLOT] == poison_hi &&
                    w[RADICAL_STACK_UID_SLOT] == poison_uid;
        if (!stale) {
            me->flags |= DETACHED;
            radical_record_stack(me);
        }
        UNLOCK();
        return stale;
    }
}

int radical_gc_finish_reused_rep_gap(void)
{
    GC_thread me;
    word *w;
    word lo = 0, hi = 0;
    SceUID self = sceKernelGetThreadId();
    int ok = 0;
    DCL_LOCK_STATE;

    if (radical_thread_stack(self, &lo, &hi) < 0)
        return 0;
    LOCK();
    me = GC_lookup_thread(pthread_self());
    if (me) {
        w = RADICAL_REG_WORDS(me);
        ok = (w[RADICAL_STACK_LO_SLOT] == lo &&
              w[RADICAL_STACK_HI_SLOT] == hi &&
              w[RADICAL_STACK_UID_SLOT] == (word)self);
        me->flags |= DETACHED;
        if (!ok)
            radical_record_stack(me);
    }
    UNLOCK();
    return ok;
}

/* ---- The GC heap: kernel memory blocks (Boehm never gives GET_MEM memory back in this configuration) ----
 * Small requests (the GC's own tables, heap growth below a chunk) are carved from 4 MB blocks; a request of a chunk
 * or more gets a block of its own, so the current chunk's tail stays in use. */

#include "vita_mem_arena.h"
static RadicalMemArena radical_arena;
static unsigned long radical_arena_blocks;
static unsigned long long radical_arena_bytes;
static int radical_phycont_inited;

static void *radical_alloc_memblock(const char *name, SceKernelMemBlockType type, size_t size, int log_fail)
{
    void *base = NULL;
    int r;
    SceUID uid;
    SceKernelFreeMemorySizeInfo fm;
    uid = sceKernelAllocMemBlock(name, type, size, NULL);
    if (uid < 0) {
        if (log_fail)
            sceClibPrintf("vita_platform: GC heap block of %u bytes failed: 0x%08X\n", (unsigned)size, uid);
        return NULL;
    }
    r = sceKernelGetMemBlockBase(uid, &base);
    if (r < 0) {
        sceClibPrintf("vita_platform: sceKernelGetMemBlockBase for %u bytes failed: 0x%08X\n", (unsigned)size, r);
        sceKernelFreeMemBlock(uid);
        return NULL;
    }
    radical_arena_blocks++;
    radical_arena_bytes += size;
    memset(&fm, 0, sizeof(fm));
    fm.size = sizeof(fm);
    if (sceKernelGetFreeMemorySize(&fm) == 0) {
        const uint32_t free_user = (int32_t)fm.size_user > 0 ? (uint32_t)fm.size_user : 0u;
        const uint32_t free_phycont = (int32_t)fm.size_phycont > 0 ? (uint32_t)fm.size_phycont : 0u;
        sceClibPrintf("vita_platform: GC heap +%u KiB (%s, total %llu KiB); kernel free: user %u KiB, phycont %u KiB\n",
                      (unsigned)(size >> 10),
                      type == SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_RW ? "phycont" : "user",
                      radical_arena_bytes >> 10,
                      (unsigned)(free_user >> 10),
                      (unsigned)(free_phycont >> 10));
    }
    return base;
}

/* Cached physically contiguous main RAM (separate from USER_RW). Only called for 1 MiB multiples
 * within the startup budget that leaves RADICAL_PHYCONT_RESERVE_BYTES (6 MiB) free. */
static void *radical_alloc_phycont(size_t size, void *ctx)
{
    (void)ctx;
    return radical_alloc_memblock("radical_gc_phy", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_RW, size, 0);
}

static void *radical_alloc_user(size_t size, void *ctx)
{
    (void)ctx;
    return radical_alloc_memblock("radical_gc", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, size, 1);
}

static RadicalBlockPool radical_block_pool = {
    radical_alloc_phycont,
    radical_alloc_user,
    NULL,
    0,
    0,
    0,
    0
};

static void radical_init_phycont_budget(void)
{
    SceKernelFreeMemorySizeInfo fm;
    if (radical_phycont_inited)
        return;
    radical_phycont_inited = 1;
    memset(&fm, 0, sizeof(fm));
    fm.size = sizeof(fm);
    if (sceKernelGetFreeMemorySize(&fm) == 0 && fm.size_phycont > 0) {
        radical_block_pool.phycont_budget_bytes = radical_phycont_gc_budget((size_t)fm.size_phycont);
        sceClibPrintf("vita_platform: startup kernel free: phycont %u KiB -> GC phycont budget %u KiB (reserve %u KiB)\n",
                      (unsigned)(fm.size_phycont >> 10),
                      (unsigned)(radical_block_pool.phycont_budget_bytes >> 10),
                      (unsigned)(RADICAL_PHYCONT_RESERVE_BYTES >> 10));
    }
}

void *platform_get_mem(size_t bytes)
{
    /* radical_arena is a pure bump allocator carving only from freshly allocated
     * sceKernelAllocMemBlock mappings (never recycled or unmapped), and SceSysmem
     * guarantees newly allocated user memblocks are zero-filled; skip a redundant memset. */
    radical_init_phycont_budget();
    return radical_arena_alloc(&radical_arena, bytes, radical_block_pool_alloc, &radical_block_pool, NULL);
}

/* Statistics for the host's report. */
void radical_gc_stats(unsigned long *stops, unsigned long *threads, unsigned long long *suspend_us_total,
                      unsigned long long *suspend_us_max, unsigned long long *world_us_total,
                      unsigned long long *world_us_max, unsigned long *arena_blocks,
                      unsigned long long *arena_bytes)
{
    *stops = radical_stop_count;
    *threads = radical_threads_suspended;
    *suspend_us_total = radical_stop_us_total;
    *suspend_us_max = radical_stop_us_max;
    *world_us_total = radical_world_us_total;
    *world_us_max = radical_world_us_max;
    *arena_blocks = radical_arena_blocks;
    *arena_bytes = radical_arena_bytes;
}

/* The core fences so far (vita_core_fence.h): how many, and their time in all and at most. */
void radical_gc_fence_stats(unsigned long *count, unsigned long long *us_total, unsigned long long *us_max)
{
    *count = radical_fence_count;
    *us_total = radical_fence_us_total;
    *us_max = radical_fence_us_max;
}

/* Resets the maxima, so a test section can measure its own worst pause. */
void radical_gc_reset_max(void)
{
    radical_stop_us_max = 0;
    radical_world_us_max = 0;
    radical_fence_us_max = 0;
}
