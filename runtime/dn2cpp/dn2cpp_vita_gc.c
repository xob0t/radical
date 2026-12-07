/* Radical: Upstream MIT Boehm GC (bdwgc 8.2.8) for the PS Vita, paired with
 * gc/vita_platform.inc (SCE_KERNEL_THREAD_ATTR_VM stop-the-world +
 * sceKernelAllocMemBlock heap arena).
 *
 * This is one translation unit: bdwgc's extra/gc.c, then the platform layer, which bdwgc leaves to
 * the platform through its PLATFORM_* hooks:
 *   PLATFORM_STOP_WORLD  extra/gc.c leaves out pthread_stop_world.c (signals); vita_platform.inc stops threads
 *                        with sceKernelSuspendThreadForVM and reads their registers with the ForVM context call.
 *   PLATFORM_GETMEM      the heap comes from platform_get_mem (kernel memory blocks via
 *                        sceKernelAllocMemBlock, carved from 4 MiB chunks; the Vita has no mmap, and
 *                        the collector must not take newlib's malloc lock while the world is stopped).
 *   HAVE_GET_STACK_BASE  os_dep.c's fallback GC_get_stack_base (GC_UNIMPLEMENTED with threads) is left out;
 *                        ours reads the calling thread's stack from sceKernelGetThreadInfo.
 * GC_INNER functions are static in a C build of gc.c, so the stop-world code has to be in this same file.
 */
#define PLATFORM_STOP_WORLD 1
#define PLATFORM_GETMEM 1
#define HAVE_GET_STACK_BASE 1
#define PLATFORM_HAVE_GC_REG_STORAGE_SIZE 1
#define PLATFORM_GC_REG_STORAGE_SIZE 84
/* Parallel GC marking (bdwgc PARALLEL_MARK): helper threads are created with raw pthread_create
 * (unregistered from GC_threads[]), so radical_stop_all() leaves them awake to assist marking.
 * Vita has no POSIX signals (NO_MARKER_SPECIAL_SIGMASK), and pthread-embedded's default stack is
 * small relative to GC_help_marker's local_mark_stack (DEFAULT_STACK_MAYBE_SMALL -> 128 KiB min). */
#ifndef PARALLEL_MARK
#define PARALLEL_MARK 1
#endif
#define NO_MARKER_SPECIAL_SIGMASK 1
#define DEFAULT_STACK_MAYBE_SMALL 1
#define _setjmp setjmp
#define GC_STATIC_ASSERT_RADICAL_SLOTS_FIT(n) \
    typedef char radical_slots_fit[(n) <= PLATFORM_GC_REG_STORAGE_SIZE ? 1 : -1]

/* Replace pthread-embedded's pthread_cond_wait / pthread_cond_broadcast for bdwgc's two
 * parallel-mark condition variables (mark_cv, builder_cv) with raw Vita kernel semaphores.
 * pthread-embedded polls its semaphore every 1 ms inside pthread_cond_wait (burning ~3.8% of
 * an ARM core while mark helpers sleep) and lazily calloc()s static PTHREAD_COND_INITIALIZERs.
 * A direct SceUID semaphore sleeps at 0.0% idle CPU and never touches newlib's malloc lock. */
#include <pthread.h>
#include <psp2/kernel/threadmgr.h>

typedef struct RadicalVitaCond {
    const void *key;
    SceUID sema;
    int waiters;
} RadicalVitaCond;

static RadicalVitaCond radical_vita_conds[4];
static volatile int radical_vita_cond_lock;

static RadicalVitaCond *radical_vita_cond_slot(const void *key)
{
    int i;
    for (i = 0; i < 4; i++) {
        if (__atomic_load_n(&radical_vita_conds[i].key, __ATOMIC_ACQUIRE) == key)
            return &radical_vita_conds[i];
    }
    while (__atomic_test_and_set(&radical_vita_cond_lock, __ATOMIC_ACQUIRE)) {}
    for (i = 0; i < 4; i++) {
        if (radical_vita_conds[i].key == key) {
            __atomic_clear(&radical_vita_cond_lock, __ATOMIC_RELEASE);
            return &radical_vita_conds[i];
        }
        if (radical_vita_conds[i].key == NULL) {
            SceUID s = sceKernelCreateSema("radical_gc_cv", 0, 0, 256, NULL);
            radical_vita_conds[i].sema = s;
            radical_vita_conds[i].waiters = 0;
            __atomic_store_n(&radical_vita_conds[i].key, key, __ATOMIC_RELEASE);
            __atomic_clear(&radical_vita_cond_lock, __ATOMIC_RELEASE);
            return &radical_vita_conds[i];
        }
    }
    __atomic_clear(&radical_vita_cond_lock, __ATOMIC_RELEASE);
    return NULL;
}

static int radical_vita_cond_wait(pthread_cond_t *cv, pthread_mutex_t *mu)
{
    RadicalVitaCond *slot = radical_vita_cond_slot(cv);
    if (!slot || slot->sema < 0)
        return -1;
    __atomic_fetch_add(&slot->waiters, 1, __ATOMIC_ACQ_REL);
    if (pthread_mutex_unlock(mu) != 0)
        return -1;
    sceKernelWaitSema(slot->sema, 1, NULL);
    if (pthread_mutex_lock(mu) != 0)
        return -1;
    return 0;
}

static int radical_vita_cond_broadcast(pthread_cond_t *cv)
{
    RadicalVitaCond *slot = radical_vita_cond_slot(cv);
    int w;
    if (!slot || slot->sema < 0)
        return -1;
    w = __atomic_exchange_n(&slot->waiters, 0, __ATOMIC_ACQ_REL);
    if (w > 0)
        sceKernelSignalSema(slot->sema, w);
    return 0;
}

#define pthread_cond_wait radical_vita_cond_wait
#define pthread_cond_broadcast radical_vita_cond_broadcast

#include "extra/gc.c"

#undef pthread_cond_wait
#undef pthread_cond_broadcast

/* Upstream bdwgc 8.2.8 does not carry Unity's GC_on_mark_stack_empty profiler hook;
 * provide a local placeholder so vita_platform.inc compiles unmodified. */
typedef struct GC_ms_entry* (*GC_mark_stack_empty_proc)(struct GC_ms_entry*, struct GC_ms_entry*);
static GC_mark_stack_empty_proc GC_on_mark_stack_empty = 0;

#include "vita_platform.inc"
#include "roots_verify.inc"

/* Ensure pthread-embedded's static PTHREAD_COND_INITIALIZER (mark_cv) has initialized its
 * internal control block before any mutator can be suspended holding newlib's malloc lock. */
void radical_gc_warm_mark_cv(void)
{
#ifdef PARALLEL_MARK
    if (GC_parallel) {
        GC_acquire_mark_lock();
        GC_notify_all_marker();
        GC_release_mark_lock();
    }
#endif
}
