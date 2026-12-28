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
/* Use pthread mutexes for bdwgc's allocation lock instead of USE_SPIN_LOCK: VitaSDK's
 * pthread-embedded implements sched_yield() as sceKernelDelayThread(1000) (a 1 ms sleep per yield),
 * which stalls contended allocations and triggers multi-second delays when the stall watchdog or a
 * background thread contends with main-thread bulk allocations during scene load. USE_PTHREAD_LOCKS
 * wakes waiters immediately via kernel semaphore and matches vita_platform.inc's radical_gc_try_hold(). */
#define USE_PTHREAD_LOCKS 1
#define _setjmp setjmp
#define GC_STATIC_ASSERT_RADICAL_SLOTS_FIT(n) \
    typedef char radical_slots_fit[(n) <= PLATFORM_GC_REG_STORAGE_SIZE ? 1 : -1]

#include "extra/gc.c"

/* Upstream bdwgc 8.2.8 does not carry Unity's GC_on_mark_stack_empty profiler hook;
 * provide a local placeholder so vita_platform.inc compiles unmodified. */
typedef struct GC_ms_entry* (*GC_mark_stack_empty_proc)(struct GC_ms_entry*, struct GC_ms_entry*);
static GC_mark_stack_empty_proc GC_on_mark_stack_empty = 0;

#include "vita_platform.inc"
#include "roots_verify.inc"
