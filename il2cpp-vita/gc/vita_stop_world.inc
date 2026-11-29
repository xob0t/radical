/* Radical: Boehm's stop-the-world for the PS Vita, included at the end of vita_gc.c (after all of bdwgc).
 *
 * The Vita has no POSIX signals, so the usual pthread_stop_world.c can't interrupt threads. Its kernel has
 * sceKernelSuspendThreadForVM / sceKernelResumeThreadForVM and _sceKernelGetThreadContextForVM, the calls the
 * console's VM runtimes (PlayStation Mobile's Mono) stop threads with. They act only on threads created with
 * SCE_KERNEL_THREAD_ATTR_VM, so every thread is created with it: the link wraps sceKernelCreateThread
 * (__wrap_sceKernelCreateThread below; pthread-embedded creates its threads through it).
 *
 * The collecting thread holds the allocation lock. It suspends every other registered thread, reads its
 * registers (r0-r12, sp, lr) and keeps them in stop_info, then GC_push_all_stacks scans each thread's stack from
 * the saved sp to its cold end plus the saved registers, and GC_start_world resumes them.
 */
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/clib.h>
#include <malloc.h>

#define RADICAL_THREAD_ATTR_VM 0x04000000U

/* The register block of _sceKernelGetThreadContextForVM: the first word is the block's size. */
typedef struct RadicalVmCpuRegs {
    SceSize size;
    SceUInt32 cpsr;
    SceUInt32 reg[16];   /* r0-r15 */
    SceUInt32 tpidrurw;
    SceUInt32 teehbr;
    SceUInt32 sb;        /* the stack's top and bottom (TLS slots 2 and 3) */
    SceUInt32 st;
} RadicalVmCpuRegs;

int sceKernelSuspendThreadForVM(SceUID thid);
int sceKernelResumeThreadForVM(SceUID thid);
int _sceKernelGetThreadContextForVM(SceUID thid, RadicalVmCpuRegs *cpu, void *vfp);

/* stop_info.registers, read as words: [0..13] r0-r12 and lr (scanned), [16] the SceUID, [17] 1 while suspended. */
#define RADICAL_REG_WORDS(p) ((word *)(p)->stop_info.registers)
#define RADICAL_SCANNED_REGS 14
#define RADICAL_UID_SLOT 16
#define RADICAL_SUSPENDED_SLOT 17

/* Counters the host reports (radical_gc_stop_stats). */
static unsigned long radical_stop_count;
static unsigned long radical_threads_suspended;
static unsigned long long radical_stop_us_total;
static unsigned long long radical_stop_us_max;

SceUID __real_sceKernelCreateThread(const char *name, SceKernelThreadEntry entry, int initPriority, int stackSize,
                                    SceUInt attr, int cpuAffinityMask, const SceKernelThreadOptParam *option);

SceUID __wrap_sceKernelCreateThread(const char *name, SceKernelThreadEntry entry, int initPriority, int stackSize,
                                    SceUInt attr, int cpuAffinityMask, const SceKernelThreadOptParam *option)
{
    return __real_sceKernelCreateThread(name, entry, initPriority, stackSize, attr | RADICAL_THREAD_ATTR_VM,
                                        cpuAffinityMask, option);
}

/* pthread-embedded's pthread_t points at its pte_thread_t, whose first field is the kernel thread's SceUID.
 * GC_stop_init checks this against sceKernelGetThreadId for the calling thread. */
static SceUID radical_thread_uid(pthread_t id)
{
    return *(volatile SceUID *)(uintptr_t)id;
}

GC_INNER void GC_stop_init(void)
{
    SceUID self = sceKernelGetThreadId();
    if (radical_thread_uid(pthread_self()) != self)
        ABORT("vita_stop_world: pthread_t does not lead to the thread's SceUID");
}

GC_INNER void GC_stop_world(void)
{
    int i;
    GC_thread p;
    pthread_t self = pthread_self();
    SceUInt64 t0 = sceKernelGetSystemTimeWide();

    GC_ASSERT(I_HOLD_LOCK());
    for (i = 0; i < THREAD_TABLE_SZ; i++) {
        for (p = GC_threads[i]; p != 0; p = p->next) {
            word *w = RADICAL_REG_WORDS(p);
            RadicalVmCpuRegs regs;
            SceUID uid;
            int r, k;

            w[RADICAL_SUSPENDED_SLOT] = 0;
            if (THREAD_EQUAL(p->id, self) || (p->flags & FINISHED))
                continue;
            uid = radical_thread_uid(p->id);
            w[RADICAL_UID_SLOT] = (word)uid;
            r = sceKernelSuspendThreadForVM(uid);
            if (r < 0) {
                sceClibPrintf("vita_stop_world: suspend of thread 0x%08X failed: 0x%08X\n", uid, r);
                ABORT("vita_stop_world: sceKernelSuspendThreadForVM failed");
            }
            w[RADICAL_SUSPENDED_SLOT] = 1;
            radical_threads_suspended++;
            memset(&regs, 0, sizeof(regs));
            regs.size = sizeof(regs);
            r = _sceKernelGetThreadContextForVM(uid, &regs, NULL);
            if (r < 0) {
                sceClibPrintf("vita_stop_world: context of thread 0x%08X failed: 0x%08X\n", uid, r);
                ABORT("vita_stop_world: _sceKernelGetThreadContextForVM failed");
            }
            for (k = 0; k < 13; k++)
                w[k] = regs.reg[k];
            w[13] = regs.reg[14];
            p->stop_info.stack_ptr = (ptr_t)regs.reg[13];
        }
    }
    {
        SceUInt64 dt = sceKernelGetSystemTimeWide() - t0;
        radical_stop_count++;
        radical_stop_us_total += dt;
        if (dt > radical_stop_us_max)
            radical_stop_us_max = dt;
    }
}

GC_INNER void GC_start_world(void)
{
    int i;
    GC_thread p;

    GC_ASSERT(I_HOLD_LOCK());
    for (i = 0; i < THREAD_TABLE_SZ; i++) {
        for (p = GC_threads[i]; p != 0; p = p->next) {
            word *w = RADICAL_REG_WORDS(p);
            if (w[RADICAL_SUSPENDED_SLOT]) {
                int r = sceKernelResumeThreadForVM((SceUID)w[RADICAL_UID_SLOT]);
                w[RADICAL_SUSPENDED_SLOT] = 0;
                if (r < 0) {
                    sceClibPrintf("vita_stop_world: resume of thread 0x%08X failed: 0x%08X\n", (SceUID)w[RADICAL_UID_SLOT], r);
                    ABORT("vita_stop_world: sceKernelResumeThreadForVM failed");
                }
            }
        }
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
                /* The registers it was stopped with. */
                GC_push_all_stack((ptr_t)RADICAL_REG_WORDS(p),
                                  (ptr_t)(RADICAL_REG_WORDS(p) + RADICAL_SCANNED_REGS));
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

/* Statistics for the host's report. */
void radical_gc_stop_stats(unsigned long *stops, unsigned long *threads, unsigned long long *total_us,
                           unsigned long long *max_us)
{
    *stops = radical_stop_count;
    *threads = radical_threads_suspended;
    *total_us = radical_stop_us_total;
    *max_us = radical_stop_us_max;
}

/* The GC heap: blocks from newlib's heap, aligned to the GC's block size. */
void *platform_get_mem(size_t bytes)
{
    void *p = memalign(HBLKSIZE, bytes);
    if (p)
        memset(p, 0, bytes);
    return p;
}
