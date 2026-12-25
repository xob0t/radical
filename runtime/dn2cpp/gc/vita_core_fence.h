/* Radical: a release on every user core, then an acquire on the calling one (docs/vita-gc.md, "Memory ordering
 * across cores").
 *
 * The collector reads a stopped thread's stack and the heap from its own core. A store the thread made just before
 * it was suspended may still be on its way out of the other core's store buffer: ARMv7 orders it for another core
 * only after a barrier on the core that made it. Whether sceKernelSuspendThreadForVM's path (an inter-processor
 * interrupt to the thread's core, then the scheduler there) executes one before the suspend returns is the kernel's
 * business, and its code isn't ours to read. So the collector makes its own release: one helper thread pinned to
 * each user core, at the highest user priority, waits on a semaphore. radical_fence_cores() wakes all three; each
 * runs `dmb ish` on its core and then bumps its counter; the caller waits for the three counters to move and runs
 * its own `dmb ish`. A store any thread made on core c before it was stopped is before the helper's barrier in
 * core c's program order, the barrier orders it before the helper's counter store, and the caller's barrier after
 * reading that counter orders it before every read of the scan (message passing with a barrier on each side, which
 * ARMv7 guarantees; the DMB is cumulative, so a store core c only observed from a thread that ran there earlier is
 * covered too). A thread that ran on the caller's own core is covered by the caller's barrier.
 *
 * Header-only, so the probe that measured it (vmprobe, docs/vita-gc.md) ran the same code as the collector. The
 * includer may define RADICAL_FENCE_CREATE_THREAD (the GC: its unwrapped sceKernelCreateThread; the helpers need no
 * VM attribute, they are never suspended).
 */
#ifndef RADICAL_VITA_CORE_FENCE_H
#define RADICAL_VITA_CORE_FENCE_H

#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#ifndef RADICAL_FENCE_CREATE_THREAD
#define RADICAL_FENCE_CREATE_THREAD sceKernelCreateThread
#endif

#define RADICAL_FENCE_CORES 3        /* the user cores: SCE_KERNEL_CPU_MASK_USER_0..2 */
#define RADICAL_FENCE_PRIORITY 64    /* the highest user priority */

typedef struct RadicalFenceCore {
    volatile unsigned seen;          /* written only by the core's helper, after its barrier */
    unsigned asked;                  /* written only by the caller */
    SceUID go;
    SceUID thread;
    volatile int cpu;                /* sceKernelGetCpuId() of the helper, once it ran */
    char pad[12];                    /* one 32-byte cache line each */
} RadicalFenceCore;

static RadicalFenceCore radical_fence[RADICAL_FENCE_CORES] __attribute__((aligned(32)));
static SceUID radical_fence_done = -1;
static int radical_fence_ready = 0;

int sceKernelGetCpuId(void);

static int radical_fence_helper(SceSize args, void *argp)
{
    RadicalFenceCore *f = &radical_fence[*(const int *)argp];
    (void)args;
    f->cpu = sceKernelGetCpuId();
    for (;;) {
        if (sceKernelWaitSema(f->go, 1, NULL) < 0)
            return 0;
        __asm__ volatile("dmb ish" ::: "memory");
        f->seen = f->seen + 1;
        sceKernelSignalSema(radical_fence_done, 1);
    }
}

/* Creates the helpers. 0, or the kernel's error code. On partial failure, cleans up every object
 * created so a later retry starts cleanly instead of falsely reporting success. */
static int radical_fence_init(void)
{
    int c, j, r;
    if (radical_fence_ready)
        return 0;
    for (c = 0; c < RADICAL_FENCE_CORES; c++) {
        radical_fence[c].seen = 0;
        radical_fence[c].asked = 0;
        radical_fence[c].go = -1;
        radical_fence[c].thread = -1;
        radical_fence[c].cpu = -1;
    }
    r = sceKernelCreateSema("radical_fence_done", 0, 0, RADICAL_FENCE_CORES, NULL);
    if (r < 0)
        return r;
    radical_fence_done = r;
    for (c = 0; c < RADICAL_FENCE_CORES; c++) {
        RadicalFenceCore *f = &radical_fence[c];
        r = sceKernelCreateSema("radical_fence_go", 0, 0, 1, NULL);
        if (r < 0)
            goto fail;
        f->go = r;
        r = RADICAL_FENCE_CREATE_THREAD("radical_fence", radical_fence_helper, RADICAL_FENCE_PRIORITY, 0x4000, 0,
                                        SCE_KERNEL_CPU_MASK_USER_0 << c, NULL);
        if (r < 0)
            goto fail;
        f->thread = r;
        r = sceKernelStartThread(f->thread, sizeof(c), &c);
        if (r < 0)
            goto fail;
    }
    radical_fence_ready = 1;
    return 0;

fail:
    if (radical_fence[c].thread >= 0) {
        sceKernelDeleteThread(radical_fence[c].thread);
        radical_fence[c].thread = -1;
    }
    if (radical_fence[c].go >= 0) {
        sceKernelDeleteSema(radical_fence[c].go);
        radical_fence[c].go = -1;
    }
    for (j = 0; j < c; j++) {
        /* Deleting `go` wakes the helper with an error so it returns cleanly; clear the field only
         * after the helper exits so it never races on reading `f->go`. */
        if (radical_fence[j].go >= 0)
            sceKernelDeleteSema(radical_fence[j].go);
        if (radical_fence[j].thread >= 0) {
            sceKernelWaitThreadEnd(radical_fence[j].thread, NULL, NULL);
            sceKernelDeleteThread(radical_fence[j].thread);
            radical_fence[j].thread = -1;
        }
        radical_fence[j].go = -1;
        radical_fence[j].cpu = -1;
    }
    if (radical_fence_done >= 0) {
        sceKernelDeleteSema(radical_fence_done);
        radical_fence_done = -1;
    }
    return r;
}

/* The release on every user core and the acquire here. 0, or the kernel's error code (a negative value) if a
 * helper didn't answer within timeout_us, in which case nothing is ordered. */
static int radical_fence_cores(SceUInt timeout_us)
{
    int c, r;
    int skip = -1;
    int need = RADICAL_FENCE_CORES;
    SceUInt timeout = timeout_us;
    if (!radical_fence_ready)
        return (int)0x80028001;  /* SCE_KERNEL_ERROR_INVALID_ARGUMENT */
    /* Fence the collector's own core inline before waiting so we don't force a same-core
     * high-priority helper preemption + double context switch. Only skip `self_cpu` when
     * it stays stable across the local `dmb ish` and matches that helper's recorded core id
     * (so out-of-range ids, migration mid-barrier, or an unstarted helper safely fall back
     * to fencing all three cores). */
    {
        int self_cpu = sceKernelGetCpuId();
        __asm__ volatile("dmb ish" ::: "memory");
        if (self_cpu >= 0 && self_cpu < RADICAL_FENCE_CORES
            && sceKernelGetCpuId() == self_cpu
            && radical_fence[self_cpu].cpu == self_cpu) {
            skip = self_cpu;
            need = RADICAL_FENCE_CORES - 1;
        }
    }
    for (c = 0; c < RADICAL_FENCE_CORES; c++) {
        if (c == skip)
            continue;
        radical_fence[c].asked++;
        r = sceKernelSignalSema(radical_fence[c].go, 1);
        if (r < 0)
            return r;
    }
    r = sceKernelWaitSema(radical_fence_done, need, &timeout);
    if (r < 0)
        return r;
    /* Each helper bumped its counter before it signalled; the semaphore isn't what orders it, so wait for the store
     * itself to be seen (no time in practice — avoid calling sceKernelGetProcessTimeWide when already visible). */
    for (c = 0; c < RADICAL_FENCE_CORES; c++) {
        if (c == skip)
            continue;
        if (radical_fence[c].seen != radical_fence[c].asked) {
            SceUInt64 t0 = sceKernelGetProcessTimeWide();
            while (radical_fence[c].seen != radical_fence[c].asked)
                if (sceKernelGetProcessTimeWide() - t0 > timeout_us)
                    return (int)0x80028005;  /* SCE_KERNEL_ERROR_WAIT_TIMEOUT */
        }
    }
    __asm__ volatile("dmb ish" ::: "memory");
    return 0;
}

#endif
