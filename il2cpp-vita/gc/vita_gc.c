/* Radical: Boehm GC (Unity's bdwgc 7.7.0 fork, read from the Unity extraction) for the PS Vita.
 *
 * This is one translation unit: Unity's extra/gc.c (all of bdwgc), then our platform pieces, which bdwgc leaves to
 * the platform through its PLATFORM_* hooks:
 *   PLATFORM_STOP_WORLD  extra/gc.c leaves out pthread_stop_world.c (signals); vita_stop_world.inc stops threads
 *                        with sceKernelSuspendThreadForVM and reads their registers with the ForVM context call.
 *   PLATFORM_GETMEM      the heap comes from platform_get_mem (newlib's heap; the Vita has no mmap).
 *   HAVE_GET_STACK_BASE  os_dep.c's fallback GC_get_stack_base (GC_UNIMPLEMENTED with threads) is left out;
 *                        ours reads the calling thread's stack from sceKernelGetThreadInfo.
 * GC_INNER functions are static in a C build of gc.c, so the stop-world code has to be in this same file.
 *
 * bdwgc's configuration on vitasdk: ARM32 with no known OS gives NOSYS; GC_THREADS gives GC_PTHREADS over
 * pthread-embedded.
 */
#define PLATFORM_STOP_WORLD 1
#define PLATFORM_GETMEM 1
#define HAVE_GET_STACK_BASE 1
/* r0-r12, sp, lr, pc of a stopped thread as 64-bit slots (thread_stop_info.registers), plus its SceUID. */
#define PLATFORM_GC_REG_STORAGE_SIZE 9

#include "extra/gc.c"

#include "vita_stop_world.inc"
