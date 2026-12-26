/* libnx + upstream bdwgc, built as one translation unit to supply its
 * PLATFORM_STOP_WORLD hooks. libnx uses pthreads, not the vendor SDK ABI
 * selected by NN_BUILD_TARGET_PLATFORM_NX. Use bdwgc's AArch64 NOSYS path
 * and bind its stack/data boundaries to libnx's actual memory layout. */
#include <malloc.h>
#include <switch/arm/counter.h>
#include <switch/kernel/svc.h>
#include <switch/kernel/thread.h>
#include <switch/result.h>
#include "gc/vita_mem_arena.h"

#define PLATFORM_STOP_WORLD 1
#define PLATFORM_GETMEM 1
#define HAVE_GET_STACK_BASE 1
#define PLATFORM_HAVE_GC_REG_STORAGE_SIZE 1
#define PLATFORM_GC_REG_STORAGE_SIZE ((sizeof(ThreadContext) + sizeof(void*) - 1) / sizeof(void*) + 1)
#define NO_HANDLE_FORK 1
#define GC_NO_PTHREAD_SIGMASK 1
#define _setjmp setjmp

/* Pull in the single-TU declarations first so the overrides below apply
 * before any collector code uses the newlib crt0 defaults (end, __stack_base__). */
#define GC_INNER STATIC
#define GC_EXTERN GC_INNER
#include "private/gc_priv.h"

/* The NOSYS fallback uses clock(), which is unsuitable for elapsed-time
 * budgets in newlib. Convert the hardware tick delta, not system uptime. */
#undef CLOCK_TYPE
#undef GET_TIME
#undef MS_TIME_DIFF
#undef NS_FRAC_TIME_DIFF
#define CLOCK_TYPE u64
#define GET_TIME(x) (void)((x) = armGetSystemTick())
#define MS_TIME_DIFF(a, b) ((unsigned long)(armTicksToNs((a) - (b)) / 1000000UL))
#define NS_FRAC_TIME_DIFF(a, b) ((unsigned long)(armTicksToNs((a) - (b)) % 1000000UL))

extern char __bss_end__[];
#undef DATAEND
#define DATAEND ((ptr_t)__bss_end__)
#undef STACKBOTTOM
#define STACKBOTTOM switch_stack_end(threadGetSelf())

static ptr_t switch_stack_end(Thread *t)
{
    return (ptr_t)t->stack_mirror + t->stack_sz;
}

#include "extra/gc.c"

static RadicalMemArena arena;
static int stopping;
static void *mark_reserve;
static size_t mark_reserve_bytes;

/* alloc_mark_stack doubles its size under the allocation lock, possibly
 * with the world stopped. Keep one growth available independently of the
 * current arena tail. The reserve is untouched by ordinary heap growth. */
static void reserve_mark_stack(void)
{
    if (GC_mark_stack_size > SIZE_MAX / (2 * sizeof(struct GC_ms_entry)))
        return;
    size_t bytes = radical_arena_round_pages(2 * GC_mark_stack_size * sizeof(struct GC_ms_entry));
    if (bytes <= mark_reserve_bytes)
        return;
    void *next = memalign(RADICAL_ARENA_PAGE_SIZE, bytes);
    if (next) {
        free(mark_reserve);
        mark_reserve = next;
        mark_reserve_bytes = bytes;
    }
}

static void *allocate_block(size_t bytes, void *unused)
{
    (void)unused;
    /* A paused mutator might own the newlib allocator lock. The collector
     * can still draw from the current block, or retry after the stop. */
    return stopping ? NULL : memalign(RADICAL_ARENA_PAGE_SIZE, bytes);
}

void *platform_get_mem(size_t bytes)
{
    void *p = radical_arena_alloc(&arena, bytes, allocate_block, NULL, NULL);
    if (!p && stopping && bytes && bytes <= mark_reserve_bytes) {
        p = mark_reserve;
        mark_reserve = NULL;
        mark_reserve_bytes = 0;
    }
    return p;
}

/* libnx's __syscall_thread_self returns the Thread pointer as pthread_t.
 * Verify this on the primordial thread and on every worker registration. */
static Thread *current_thread(void)
{
    Thread *t = threadGetSelf();
    if (!t || (void *)pthread_self() != (void *)t || !t->stack_mirror || !t->stack_sz)
        ABORT("libnx thread or stack layout mismatch");
    return t;
}

GC_INNER void GC_stop_init(void)
{
    (void)current_thread();
}

GC_API int GC_CALL GC_get_stack_base(struct GC_stack_base *sb)
{
    sb->mem_base = switch_stack_end(current_thread());
    return GC_SUCCESS;
}

/* The final word is reserved for our pause flag. Copy the full snapshot
 * (including all NEON lanes) because a managed pointer can live only in
 * registers. ThreadContext needs stronger alignment than bdwgc's word[]. */
_Static_assert(sizeof(((GC_thread)0)->stop_info.registers) >= sizeof(ThreadContext) + sizeof(word),
               "ThreadContext overlaps the libnx pause flag");
#define PAUSED(p) ((p)->stop_info.registers[PLATFORM_GC_REG_STORAGE_SIZE - 1])

static int resume_threads(void)
{
    int ok = 1;
    for (int i = 0; i < THREAD_TABLE_SZ; ++i) {
        for (GC_thread p = GC_threads[i]; p; p = p->next) {
            if (PAUSED(p)) {
                if (R_FAILED(threadResume((Thread *)p->id)))
                    ok = 0;
                PAUSED(p) = 0;
            }
        }
    }
    return ok;
}

static int pause_threads(void)
{
    pthread_t self = pthread_self();
    for (int i = 0; i < THREAD_TABLE_SZ; ++i) {
        for (GC_thread p = GC_threads[i]; p; p = p->next) {
            if ((p->flags & FINISHED) || THREAD_EQUAL(p->id, self))
                continue;
            Thread *t = (Thread *)p->id;
            ThreadContext ctx = {0};
            if (R_FAILED(threadPause(t)))
                return 0;
            PAUSED(p) = 1;
            if (R_FAILED(threadDumpContext(&ctx, t)))
                return 0;
            if (ctx.sp < (uintptr_t)t->stack_mirror || ctx.sp > (uintptr_t)switch_stack_end(t))
                return 0;
            p->stop_info.stack_ptr = (ptr_t)ctx.sp;
            memcpy(p->stop_info.registers, &ctx, sizeof(ctx));
        }
    }
    return 1;
}

GC_INNER void GC_stop_world(void)
{
    GC_ASSERT(I_HOLD_LOCK());
    reserve_mark_stack();
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (attempt)
            svcSleepThread(1000000);
        stopping = 1;
        GC_acquire_dirty_lock();
        int ok = pause_threads();
        GC_release_dirty_lock();
        if (ok) {
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            return;
        }
        /* Never mark from a partial snapshot or pause a thread twice. */
        if (!resume_threads())
            ABORT("libnx could not release a partially paused world");
        stopping = 0;
    }
    ABORT("libnx could not capture all managed threads");
}

GC_INNER void GC_start_world(void)
{
    GC_ASSERT(I_HOLD_LOCK());
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (!resume_threads())
        ABORT("libnx could not resume a managed thread");
    stopping = 0;
}

GC_INNER void GC_push_all_stacks(void)
{
    pthread_t self = pthread_self();
    int found_self = 0;
    word total = 0;
    if (!GC_thr_initialized)
        GC_thr_init();
    for (int i = 0; i < THREAD_TABLE_SZ; ++i) {
        for (GC_thread p = GC_threads[i]; p; p = p->next) {
            if (p->flags & FINISHED)
                continue;
            struct GC_traced_stack_sect_s *section = p->traced_stack_sect;
            ptr_t lo, hi = (p->flags & MAIN_THREAD) ? GC_stackbottom : p->stack_end;
            if (THREAD_EQUAL(p->id, self)) {
                found_self = 1;
                lo = GC_approx_sp();
            } else {
                lo = p->stop_info.stack_ptr;
                if (section && section->saved_stack_ptr == lo)
                    section = section->prev;
                ptr_t regs = (ptr_t)p->stop_info.registers;
                GC_push_all_stack(regs, regs + sizeof(ThreadContext));
            }
            if (!lo || lo > hi)
                ABORT("Invalid libnx stack bounds");
            GC_push_all_stack_sections(lo, hi, section);
            total += hi - lo;
        }
    }
    if (!found_self && !GC_in_thread_creation)
        ABORT("Collecting from unregistered libnx thread");
    GC_total_stacksize = total;
}
