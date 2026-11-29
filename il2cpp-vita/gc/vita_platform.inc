/* Radical: Boehm's PS Vita platform layer, included at the end of vita_gc.c (after all of bdwgc).
 *
 * Stop-the-world. The Vita has no POSIX signals, so pthread_stop_world.c can't interrupt threads. Its kernel has
 * sceKernelSuspendThreadForVM / sceKernelResumeThreadForVM and _sceKernelGetThreadContextForVM, the calls the
 * console's VM runtimes (PlayStation Mobile's Mono) stop threads with. They act only on threads created with
 * SCE_KERNEL_THREAD_ATTR_VM (a thread without it gets 0x80020008), so every thread is created with it: the link
 * wraps sceKernelCreateThread (__wrap_sceKernelCreateThread below; pthread-embedded creates its threads through
 * it). The collecting thread holds the allocation lock. It suspends every other registered thread, reads its core
 * and VFP registers into stop_info, then GC_push_all_stacks scans each stack from the saved sp to its cold end
 * plus the saved registers, and GC_start_world resumes them.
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

/* The register blocks of _sceKernelGetThreadContextForVM: each starts with its own size. */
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
int _sceKernelGetThreadContextForVM(SceUID thid, RadicalVmCpuRegs *cpu, RadicalVmVfpRegs *vfp);

/* Per thread, kept in its GC_Thread_Rep (stop_info.registers is ours with PLATFORM_GC_REG_STORAGE_SIZE): the
 * core registers r0-r12 and lr, the SceUID and whether we suspended it. A pointer held only in a VFP register is
 * rare (GCC can spill there), so those are kept too, in a side table indexed like GC_threads. */
#define RADICAL_REG_WORDS(p) ((word *)(p)->stop_info.registers)
#define RADICAL_SCANNED_REGS 14
#define RADICAL_UID_SLOT 16
#define RADICAL_SUSPENDED_SLOT 17

/* VFP registers of the stopped threads, in stop order. */
#define RADICAL_MAX_STOPPED 64
static SceUInt32 radical_vfp_words[RADICAL_MAX_STOPPED][64];
static int radical_vfp_count;
static GC_bool radical_vfp_unsupported;

/* Diagnostic (docs/vita-il2cpp.md, "An intermittent Vita3K crash"): kernel TLS word 5 makes sceKernelLockLwMutex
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

SceUID __real_sceKernelCreateThread(const char *name, SceKernelThreadEntry entry, int initPriority, int stackSize,
                                    SceUInt attr, int cpuAffinityMask, const SceKernelThreadOptParam *option);

/* Every thread also gets at least 64 KB of stack: GC_clear_stack alone scrubs 8 KB below sp in any thread that
 * allocates, and pthread-embedded's default is 4 KB, which overflows into the next memory block. */
#define RADICAL_MIN_THREAD_STACK (64 * 1024)

SceUID __wrap_sceKernelCreateThread(const char *name, SceKernelThreadEntry entry, int initPriority, int stackSize,
                                    SceUInt attr, int cpuAffinityMask, const SceKernelThreadOptParam *option)
{
    if (stackSize < RADICAL_MIN_THREAD_STACK)
        stackSize = RADICAL_MIN_THREAD_STACK;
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
        ABORT("vita_platform: pthread_t does not lead to the thread's SceUID");
}

GC_INNER void GC_stop_world(void)
{
    int i;
    GC_thread p;
    pthread_t self = pthread_self();
    SceUInt64 t0 = sceKernelGetProcessTimeWide();

    GC_ASSERT(I_HOLD_LOCK());
    radical_world_t0 = t0;
    radical_vfp_count = 0;
    /* As pthread_stop_world.c: no thread may be stopped in the middle of setting a dirty bit (incremental mode's
     * write barrier). A no-op where the bits are set atomically. */
    GC_acquire_dirty_lock();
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
                sceClibPrintf("vita_platform: suspend of thread 0x%08X failed: 0x%08X\n", uid, r);
                ABORT("vita_platform: sceKernelSuspendThreadForVM failed (a thread without SCE_KERNEL_THREAD_ATTR_VM?)");
            }
            w[RADICAL_SUSPENDED_SLOT] = 1;
            radical_threads_suspended++;
            memset(&regs, 0, sizeof(regs));
            regs.size = sizeof(regs);
            r = _sceKernelGetThreadContextForVM(uid, &regs, NULL);
            if (r < 0) {
                sceClibPrintf("vita_platform: context of thread 0x%08X failed: 0x%08X\n", uid, r);
                ABORT("vita_platform: _sceKernelGetThreadContextForVM failed");
            }
            for (k = 0; k < 13; k++)
                w[k] = regs.reg[k];
            w[13] = regs.reg[14];
            p->stop_info.stack_ptr = (ptr_t)regs.reg[13];
            radical_check_tls(uid);
            if (!radical_vfp_unsupported && radical_vfp_count < RADICAL_MAX_STOPPED) {
                RadicalVmVfpRegs vfp;
                memset(&vfp, 0, sizeof(vfp));
                vfp.size = sizeof(vfp);
                r = _sceKernelGetThreadContextForVM(uid, NULL, &vfp);
                if (r < 0) {
                    sceClibPrintf("vita_platform: VFP context not available (0x%08X); VFP registers are not scanned\n", r);
                    radical_vfp_unsupported = TRUE;
                } else {
                    memcpy(radical_vfp_words[radical_vfp_count++], vfp.reg, sizeof(vfp.reg));
                }
            } else if (!radical_vfp_unsupported) {
                ABORT("vita_platform: more than RADICAL_MAX_STOPPED threads to stop");
            }
        }
    }
    GC_release_dirty_lock();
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
                    sceClibPrintf("vita_platform: resume of thread 0x%08X failed: 0x%08X\n", (SceUID)w[RADICAL_UID_SLOT], r);
                    ABORT("vita_platform: sceKernelResumeThreadForVM failed");
                }
            }
        }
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
                /* The core registers it was stopped with. */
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
    /* The VFP registers of the stopped threads. */
    if (radical_vfp_count > 0)
        GC_push_all_stack((ptr_t)radical_vfp_words, (ptr_t)radical_vfp_words[radical_vfp_count]);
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

/* ---- The GC heap: kernel memory blocks (Boehm never gives GET_MEM memory back in this configuration) ----
 * Small requests (the GC's own tables, heap growth below a chunk) are carved from 4 MB blocks; a request of a chunk
 * or more gets a block of its own, so the current chunk's tail stays in use. */

#define RADICAL_ARENA_CHUNK (4u << 20)
static char *radical_arena_next, *radical_arena_end;
static unsigned long radical_arena_blocks;
static unsigned long long radical_arena_bytes;

static void *radical_alloc_block(size_t size)
{
    void *base = NULL;
    SceUID uid = sceKernelAllocMemBlock("radical_gc", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, size, NULL);
    if (uid < 0 || sceKernelGetMemBlockBase(uid, &base) < 0) {
        sceClibPrintf("vita_platform: GC heap block of %u bytes failed: 0x%08X\n", (unsigned)size, uid);
        return NULL;
    }
    radical_arena_blocks++;
    radical_arena_bytes += size;
    return base;
}

void *platform_get_mem(size_t bytes)
{
    char *p;
    bytes = (bytes + 4095u) & ~(size_t)4095u;
    if (bytes >= RADICAL_ARENA_CHUNK) {
        p = (char *)radical_alloc_block(bytes);
    } else {
        if ((size_t)(radical_arena_end - radical_arena_next) < bytes) {
            char *base = (char *)radical_alloc_block(RADICAL_ARENA_CHUNK);
            if (!base)
                return NULL;
            radical_arena_next = base;
            radical_arena_end = base + RADICAL_ARENA_CHUNK;
        }
        p = radical_arena_next;
        radical_arena_next += bytes;
    }
    if (p)
        memset(p, 0, bytes);
    return p;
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

/* Resets the maxima, so a test section can measure its own worst pause. */
void radical_gc_reset_max(void)
{
    radical_stop_us_max = 0;
    radical_world_us_max = 0;
}
