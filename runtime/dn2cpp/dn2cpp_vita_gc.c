/* Radical: Upstream MIT Boehm GC (bdwgc 8.2.8) for the PS Vita, paired with
 * il2cpp-vita/gc/vita_platform.inc (SCE_KERNEL_THREAD_ATTR_VM stop-the-world +
 * sceKernelAllocMemBlock heap arena).
 */
#define PLATFORM_STOP_WORLD 1
#define PLATFORM_GETMEM 1
#define HAVE_GET_STACK_BASE 1
#define PLATFORM_HAVE_GC_REG_STORAGE_SIZE 1
#define PLATFORM_GC_REG_STORAGE_SIZE 84
#define _setjmp setjmp
#define GC_STATIC_ASSERT_RADICAL_SLOTS_FIT(n) \
    typedef char radical_slots_fit[(n) <= PLATFORM_GC_REG_STORAGE_SIZE ? 1 : -1]

#include "extra/gc.c"

/* Upstream bdwgc 8.2.8 does not carry Unity's GC_on_mark_stack_empty profiler hook;
 * provide a local placeholder so vita_platform.inc compiles unmodified. */
typedef struct GC_ms_entry* (*GC_mark_stack_empty_proc)(struct GC_ms_entry*, struct GC_ms_entry*);
static GC_mark_stack_empty_proc GC_on_mark_stack_empty = 0;

#include "vita_platform.inc"
