/* Which processes the console lets create SCE_KERNEL_THREAD_ATTR_VM threads, and what the GC's thread stop gets
 * from them there (docs/vita-il2cpp.md, "On a console"). Logs to ux0:data/radical-vmprobe/<VARIANT>.txt.
 *
 * Every test logs "RESULT <test>: PASS", "FAIL" (a check failed) or "INCOMPLETE" (it ran fewer samples than it
 * should have, or couldn't start), with the samples it completed and the cores it ran on. The log ends with a
 * SUMMARY line and DONE.
 *
 * - wait: a VM thread blocked in sceKernelWaitSema with known values in r3-r12 and d0-d31, read from another core.
 * - regs: a VM thread interrupted asynchronously in a loop that writes no register (regs.S, probe_allregs_spin), with
 *   known values in r0-r12 and d0-d31, read from another core; with and without a thread on the same core that
 *   scribbles d0-d31, so the kernel switches VFP contexts under it.
 * - order: a VM thread stores a sequence number to its stack and the heap, then to a register, with no barrier
 *   (regs.S, probe_order_loop); another core suspends it, reads memory at once, then the context, and checks that
 *   memory holds what the registers and pc say it must. Every pair of user cores. "fenced" runs the GC's core fence
 *   (il2cpp-vita/gc/vita_core_fence.h) between the suspend and the reads, and measures it.
 */
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>

#include "vita_core_fence.h"

#ifndef VARIANT
#define VARIANT "unknown"
#endif

#define ATTR_VM 0x04000000U
#define ORDER_RAW_ROUNDS 100000     /* per ordered pair of cores: 600,000 in all */
#define ORDER_FENCED_ROUNDS 10000
#define REGS_ROUNDS 5000            /* per case: 3 cores x (quiet, noise) */
#define WAIT_REPEATS 10             /* per core */

typedef struct CpuRegs {
    SceSize size;
    SceUInt32 cpsr;
    SceUInt32 reg[16];
    SceUInt32 tpidrurw, teehbr, sb, st;
} CpuRegs;

typedef struct VfpRegs {
    SceSize size;
    SceUInt32 fpscr;
    SceUInt32 reg[64];
} VfpRegs;

int sceKernelSuspendThreadForVM(SceUID thid);
int sceKernelResumeThreadForVM(SceUID thid);
int _sceKernelGetThreadContextForVM(SceUID thid, CpuRegs *cpu, VfpRegs *vfp);
int sceKernelGetThreadContextForVM(SceUID thid, CpuRegs *cpu, VfpRegs *vfp);

/* regs.S */
int probe_allregs_spin(void);
void probe_allregs_loop(void);
void probe_allregs_exit(void);
int probe_wait_allregs(SceUID sema);
void probe_vfp_scribble(void);
int probe_order_loop(volatile SceUInt32 *heap, SceUInt32 *filler);
extern const char probe_order_at_stack[], probe_order_at_heap[], probe_order_at_reg[], probe_order_at_branch[],
    probe_order_end[];
volatile SceUInt32 probe_allregs_slot, probe_order_slot;
volatile int probe_order_ready, probe_order_stop;

static const char log_path[] = "ux0:data/radical-vmprobe/" VARIANT ".txt";
static SceUID log_fd = -1;
static int n_pass, n_fail, n_incomplete;

static void plog(const char *fmt, ...)
{
    char buf[768];
    va_list ap;
    va_start(ap, fmt);
    int n = sceClibVsnprintf(buf, sizeof(buf) - 2, fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    if (n > (int)sizeof(buf) - 2)
        n = sizeof(buf) - 2;
    buf[n++] = '\n';
    buf[n] = 0;
    sceClibPrintf("%s", buf);
    /* Open, append, close per line, so a hang or a kill loses nothing written so far. */
    SceUID fd = sceIoOpen(log_path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
    if (fd >= 0) {
        sceIoWrite(fd, buf, n);
        sceIoClose(fd);
    }
}

/* Set by pin_self when the collector's affinity call succeeded but sceKernelGetCpuId shows another core (Vita3K
 * reports core 0 for every thread). Each test clears it before it pins. */
static int pin_unconfirmed;

/* PASS only if every planned sample completed, nothing failed and the collector ran on the core it was pinned to. */
static void result(const char *test, int completed, int planned, int failures, const char *detail)
{
    int incomplete = !failures && (completed < planned || pin_unconfirmed);
    const char *verdict = failures ? "FAIL" : incomplete ? "INCOMPLETE" : "PASS";
    n_fail += failures != 0;
    n_incomplete += incomplete;
    n_pass += !failures && !incomplete;
    plog("RESULT %s: %s, %d of %d samples, %d failed checks%s; %s", test, verdict, completed, planned, failures,
         pin_unconfirmed ? ", the collector's core not confirmed" : "", detail);
}

static unsigned rng = 0x2545F491;

static unsigned rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

static void spin(unsigned n)
{
    for (volatile unsigned k = 0; k < n; k++) {
    }
}

static SceUInt32 reg_value(int k)
{
    return 0xC0000000u | (SceUInt32)k << 8 | (SceUInt32)k;
}

static SceUInt32 vfp_lo(int n)
{
    return 0xD1000000u | (SceUInt32)n << 8 | (SceUInt32)n;
}

static SceUInt32 vfp_hi(int n)
{
    return 0xD2000000u | (SceUInt32)n << 8 | (SceUInt32)n;
}

static SceUInt32 code_addr(const void *f)
{
    return (SceUInt32)(uintptr_t)f & ~1u;
}

static int read_context(SceUID t, CpuRegs *cpu, VfpRegs *vfp)
{
    memset(cpu, 0, sizeof(*cpu));
    memset(vfp, 0, sizeof(*vfp));
    cpu->size = sizeof(*cpu);
    vfp->size = sizeof(*vfp);
    return sceKernelGetThreadContextForVM(t, cpu, vfp);
}

static int stack_of(SceUID t, SceUInt32 *lo, SceUInt32 *hi)
{
    SceKernelThreadInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    int r = sceKernelGetThreadInfo(t, &info);
    *lo = (SceUInt32)info.stack;
    *hi = (SceUInt32)info.stack + info.stackSize;
    return r;
}

static int last_cpu_of(SceUID t)
{
    SceKernelThreadInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    if (sceKernelGetThreadInfo(t, &info) < 0)
        return -1;
    return info.lastExecutedCpuId;
}

/* Cores seen, as a bit mask, printed as a list. */
static const char *cores_str(unsigned mask, char *buf)
{
    int n = 0;
    buf[0] = 0;
    for (int c = 0; c < 4; c++)
        if (mask & (1u << c))
            n += sceClibSnprintf(buf + n, 16 - n, n ? ",%d" : "%d", c);
    if (mask & 0x80000000u)
        n += sceClibSnprintf(buf + n, 16 - n, n ? ",?" : "?");
    if (!n)
        sceClibSnprintf(buf, 16, "none");
    return buf;
}

static unsigned core_bit(int c)
{
    return c >= 0 && c < 4 ? 1u << c : 0x80000000u;
}

/* Pins the calling thread to one user core and checks that it runs there. Negative if the affinity call failed;
 * sets pin_unconfirmed if it succeeded but the thread reads another core. */
static int pin_self(int core)
{
    int r = sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), SCE_KERNEL_CPU_MASK_USER_0 << core);
    sceKernelDelayThread(1000);
    int now = sceKernelGetCpuId();
    if (r < 0 || now != core) {
        plog("pin: affinity to core %d -> 0x%08x, now on core %d", core, r, now);
        if (r >= 0)
            pin_unconfirmed = 1;
    }
    return r < 0 ? r : 0;
}

static int empty_entry(SceSize a, void *p)
{
    (void)a;
    (void)p;
    return 0;
}

/* Creation matrix: which attribute, affinity and priority combinations the kernel accepts. */
static void creation_matrix(void)
{
    const SceUInt attrs[] = {0, ATTR_VM, ATTR_VM | 0x00080000};
    const int masks[] = {0, SCE_KERNEL_CPU_MASK_USER_0, SCE_KERNEL_CPU_MASK_USER_1, SCE_KERNEL_CPU_MASK_USER_ALL};
    const int prios[] = {0x10000100, 0x70, 0xA0};
    for (unsigned a = 0; a < sizeof(attrs) / sizeof(attrs[0]); a++)
        for (unsigned m = 0; m < sizeof(masks) / sizeof(masks[0]); m++)
            for (unsigned p = 0; p < sizeof(prios) / sizeof(prios[0]); p++) {
                SceUID t = sceKernelCreateThread("vmprobe", empty_entry, prios[p], 0x10000, attrs[a], masks[m], NULL);
                plog("create attr 0x%08x mask 0x%05x prio 0x%08x -> 0x%08x", attrs[a], masks[m], prios[p], t);
                if (t >= 0)
                    sceKernelDeleteThread(t);
            }
}

/* Where each thread entry ran, from sceKernelGetCpuId at its start and end. */
static volatile int entry_cpu_start, entry_cpu_end;

/* ---- wait ---- */

static SceUID wait_sema;

static int wait_entry(SceSize a, void *p)
{
    (void)a;
    (void)p;
    entry_cpu_start = sceKernelGetCpuId();
    probe_wait_allregs(wait_sema);
    entry_cpu_end = sceKernelGetCpuId();
    return 0;
}

/* Callee-saved registers (AAPCS): r4-r11 and d8-d15 must hold the thread's values in a call. The others are dead at
 * a call by the ABI; they are reported, not required. */
static int callee_saved_core(int k)
{
    return k >= 4 && k <= 11;
}

static int callee_saved_vfp(int n)
{
    return n >= 8 && n <= 15;
}

static void wait_test(void)
{
    int completed = 0, failures = 0, planned = 3 * WAIT_REPEATS;
    unsigned cores = 0;
    int other_core_wrong[13] = {0}, other_vfp_wrong[32] = {0};
    int logged_other = 0;
    char detail[512], cb[16];
    pin_unconfirmed = 0;
    for (int core = 0; core < 3; core++) {
        int col = core == 1 ? 2 : 1;
        if (pin_self(col) < 0)
            break;
        for (int rep = 0; rep < WAIT_REPEATS; rep++) {
            wait_sema = sceKernelCreateSema("vmsema", 0, 0, 1, NULL);
            entry_cpu_start = entry_cpu_end = -1;
            SceUID t = sceKernelCreateThread("vmwait", wait_entry, 0xA0, 0x10000, ATTR_VM,
                                             SCE_KERNEL_CPU_MASK_USER_0 << core, NULL);
            if (t < 0) {
                plog("wait: create 0x%08x", t);
                sceKernelDeleteSema(wait_sema);
                goto done;
            }
            sceKernelStartThread(t, 0, NULL);
            sceKernelDelayThread(20000);
            SceUInt32 lo, hi;
            stack_of(t, &lo, &hi);
            int s = sceKernelSuspendThreadForVM(t);
            if (core == 0 && rep == 0) {
                CpuRegs c2;
                VfpRegs v2;
                memset(&c2, 0, sizeof(c2));
                memset(&v2, 0, sizeof(v2));
                c2.size = sizeof(c2);
                v2.size = sizeof(v2);
                plog("wait: _sceKernelGetThreadContextForVM (syscall) -> 0x%08x",
                     _sceKernelGetThreadContextForVM(t, &c2, &v2));
            }
            CpuRegs cpu;
            VfpRegs vfp;
            int c = s >= 0 ? read_context(t, &cpu, &vfp) : -1;
            if (s < 0 || c < 0) {
                plog("wait: core %d: suspend 0x%08x read 0x%08x", core, s, c);
                failures++;
            } else {
                int bad_callee = 0;
                for (int k = 0; k < 13; k++) {
                    SceUInt32 want = k == 0 ? (SceUInt32)wait_sema : k == 1 ? 1u : k == 2 ? 0u : reg_value(k);
                    if (cpu.reg[k] == want)
                        continue;
                    if (callee_saved_core(k)) {
                        bad_callee++;
                        plog("wait: core %d: r%d = 0x%08x, not 0x%08x (callee-saved)", core, k, cpu.reg[k], want);
                    } else {
                        other_core_wrong[k]++;
                        if (logged_other++ < 12)
                            plog("wait: core %d: r%d = 0x%08x, not 0x%08x (caller-saved)", core, k, cpu.reg[k], want);
                    }
                }
                for (int n = 0; n < 32; n++) {
                    if (vfp.reg[2 * n] == vfp_lo(n) && vfp.reg[2 * n + 1] == vfp_hi(n))
                        continue;
                    if (callee_saved_vfp(n)) {
                        bad_callee++;
                        plog("wait: core %d: d%d = 0x%08x%08x (callee-saved)", core, n, vfp.reg[2 * n + 1],
                             vfp.reg[2 * n]);
                    } else {
                        other_vfp_wrong[n]++;
                        if (logged_other++ < 12)
                            plog("wait: core %d: d%d = 0x%08x%08x, not 0x%08x%08x (caller-saved)", core, n,
                                 vfp.reg[2 * n + 1], vfp.reg[2 * n], vfp_hi(n), vfp_lo(n));
                    }
                }
                SceUInt32 sp = cpu.reg[13];
                if (sp < lo || sp > hi) {
                    bad_callee++;
                    plog("wait: core %d: sp 0x%08x off its stack 0x%08x..0x%08x", core, sp, lo, hi);
                }
                if (rep == 0)
                    plog("wait: core %d: pc 0x%08x lr 0x%08x sp 0x%08x (stack 0x%08x..0x%08x) cpsr 0x%08x fpscr 0x%08x",
                         core, cpu.reg[15], cpu.reg[14], sp, lo, hi, cpu.cpsr, vfp.fpscr);
                cores |= core_bit(last_cpu_of(t));
                failures += bad_callee != 0;
                completed++;
            }
            int r = s >= 0 ? sceKernelResumeThreadForVM(t) : 0;
            sceKernelSignalSema(wait_sema, 1);
            SceUInt timeout = 1000000;
            int e = sceKernelWaitThreadEnd(t, NULL, &timeout);
            if (r < 0 || e < 0) {
                plog("wait: core %d: resume 0x%08x, thread end 0x%08x", core, r, e);
                failures++;
            }
            cores |= core_bit(entry_cpu_start) | core_bit(entry_cpu_end);
            sceKernelDeleteThread(t);
            sceKernelDeleteSema(wait_sema);
        }
    }
done:;
    int n = 0;
    n += sceClibSnprintf(detail + n, sizeof(detail) - n, "mutator ran on cores %s; caller-saved registers that differed:",
                         cores_str(cores, cb));
    int any = 0;
    for (int k = 0; k < 13; k++)
        if (other_core_wrong[k]) {
            n += sceClibSnprintf(detail + n, sizeof(detail) - n, " r%d x%d", k, other_core_wrong[k]);
            any = 1;
        }
    for (int d = 0; d < 32; d++)
        if (other_vfp_wrong[d]) {
            n += sceClibSnprintf(detail + n, sizeof(detail) - n, " d%d x%d", d, other_vfp_wrong[d]);
            any = 1;
        }
    if (!any)
        sceClibSnprintf(detail + n, sizeof(detail) - n, " none");
    result("wait (r4-r11, d8-d15 and sp in sceKernelWaitSema)", completed, planned, failures, detail);
}

/* ---- regs ---- */

static volatile int noise_stop, noise_rounds, noise_cpu;

static int regs_entry(SceSize a, void *p)
{
    (void)a;
    (void)p;
    entry_cpu_start = sceKernelGetCpuId();
    probe_allregs_spin();
    entry_cpu_end = sceKernelGetCpuId();
    return 0;
}

static int noise_entry(SceSize a, void *p)
{
    (void)a;
    (void)p;
    noise_cpu = sceKernelGetCpuId();
    while (!noise_stop) {
        probe_vfp_scribble();
        noise_rounds++;
        sceKernelDelayThread(50);
    }
    return 0;
}

static void regs_case(int core, int col, int noise)
{
    char name[96], detail[512], cb[16];
    int completed = 0, failures = 0, not_in_loop = 0, bad_call = 0, logged = 0;
    int core_wrong[13] = {0}, vfp_wrong[32] = {0}, sp_wrong = 0;
    unsigned cores = 0;
    SceUInt64 s_max = 0, c_max = 0, r_max = 0;
    sceClibSnprintf(name, sizeof(name), "regs (r0-r12, d0-d31, mutator core %d, collector core %d, %s)", core, col,
                    noise ? "VFP noise on the mutator's core" : "quiet");
    pin_unconfirmed = 0;
    if (pin_self(col) < 0) {
        result(name, 0, REGS_ROUNDS, 0, "could not pin the collector");
        return;
    }
    probe_allregs_slot = 0;
    entry_cpu_start = entry_cpu_end = -1;
    SceUID t = sceKernelCreateThread("vmregs", regs_entry, 0xA0, 0x10000, ATTR_VM, SCE_KERNEL_CPU_MASK_USER_0 << core,
                                     NULL);
    if (t < 0) {
        sceClibSnprintf(detail, sizeof(detail), "create 0x%08x", t);
        result(name, 0, REGS_ROUNDS, 0, detail);
        return;
    }
    sceKernelStartThread(t, 0, NULL);
    for (int w = 0; !probe_allregs_slot && w < 2000; w++)
        sceKernelDelayThread(1000);
    if (!probe_allregs_slot) {
        result(name, 0, REGS_ROUNDS, 0, "the thread never reached its loop");
        return;  /* leaves the thread: nothing can stop it */
    }
    SceUInt32 slot = probe_allregs_slot;
    SceUID nt = -1;
    noise_stop = 0;
    noise_rounds = 0;
    noise_cpu = -1;
    if (noise) {
        nt = sceKernelCreateThread("vmnoise", noise_entry, 0x60, 0x10000, 0, SCE_KERNEL_CPU_MASK_USER_0 << core, NULL);
        if (nt >= 0)
            sceKernelStartThread(nt, 0, NULL);
        else
            plog("regs: noise thread create 0x%08x", nt);
    }
    sceKernelDelayThread(2000);
    for (int i = 0; i < REGS_ROUNDS; i++) {
        spin(rnd() % 20000);
        SceUInt64 t0 = sceKernelGetProcessTimeWide();
        int s = sceKernelSuspendThreadForVM(t);
        SceUInt64 t1 = sceKernelGetProcessTimeWide();
        if (s < 0) {
            if (bad_call++ < 4)
                plog("regs: suspend 0x%08x", s);
            continue;
        }
        CpuRegs cpu;
        VfpRegs vfp;
        int c = read_context(t, &cpu, &vfp);
        SceUInt64 t2 = sceKernelGetProcessTimeWide();
        if ((i & 255) == 0)
            cores |= core_bit(last_cpu_of(t));
        int r = sceKernelResumeThreadForVM(t);
        SceUInt64 t3 = sceKernelGetProcessTimeWide();
        if (c < 0 || r < 0) {
            if (bad_call++ < 4)
                plog("regs: read 0x%08x resume 0x%08x", c, r);
            continue;
        }
        if (t1 - t0 > s_max)
            s_max = t1 - t0;
        if (t2 - t1 > c_max)
            c_max = t2 - t1;
        if (t3 - t2 > r_max)
            r_max = t3 - t2;
        if (cpu.reg[15] != code_addr(probe_allregs_loop)) {
            if (not_in_loop++ < 4)
                plog("regs: round %d: pc 0x%08x, not the loop at 0x%08x", i, cpu.reg[15],
                     code_addr(probe_allregs_loop));
            continue;
        }
        int bad = 0;
        for (int k = 0; k < 13; k++)
            if (cpu.reg[k] != reg_value(k)) {
                core_wrong[k]++;
                bad = 1;
                if (logged++ < 16)
                    plog("regs: round %d: r%d = 0x%08x, not 0x%08x", i, k, cpu.reg[k], reg_value(k));
            }
        for (int n = 0; n < 32; n++)
            if (vfp.reg[2 * n] != vfp_lo(n) || vfp.reg[2 * n + 1] != vfp_hi(n)) {
                vfp_wrong[n]++;
                bad = 1;
                if (logged++ < 16)
                    plog("regs: round %d: d%d = 0x%08x%08x, not 0x%08x%08x", i, n, vfp.reg[2 * n + 1], vfp.reg[2 * n],
                         vfp_hi(n), vfp_lo(n));
            }
        if (cpu.reg[13] != slot) {
            sp_wrong++;
            bad = 1;
        }
        failures += bad;
        completed++;
    }
    *(volatile SceUInt32 *)slot = (SceUInt32)(uintptr_t)probe_allregs_exit;
    SceUInt timeout = 1000000;
    int e = sceKernelWaitThreadEnd(t, NULL, &timeout);
    noise_stop = 1;
    if (nt >= 0) {
        SceUInt nto = 1000000;
        sceKernelWaitThreadEnd(nt, NULL, &nto);
        sceKernelDeleteThread(nt);
    }
    if (e < 0)
        plog("regs: thread end 0x%08x", e);
    else
        sceKernelDeleteThread(t);
    cores |= core_bit(entry_cpu_start) | core_bit(entry_cpu_end);
    int n = sceClibSnprintf(detail, sizeof(detail),
                            "mutator ran on cores %s, collector on %d; pc not yet in the loop %d; failed calls %d; "
                            "sp wrong %d; registers wrong:",
                            cores_str(cores, cb), sceKernelGetCpuId(), not_in_loop, bad_call, sp_wrong);
    int any = 0;
    for (int k = 0; k < 13; k++)
        if (core_wrong[k]) {
            n += sceClibSnprintf(detail + n, sizeof(detail) - n, " r%d x%d", k, core_wrong[k]);
            any = 1;
        }
    for (int d = 0; d < 32; d++)
        if (vfp_wrong[d]) {
            n += sceClibSnprintf(detail + n, sizeof(detail) - n, " d%d x%d", d, vfp_wrong[d]);
            any = 1;
        }
    n += sceClibSnprintf(detail + n, sizeof(detail) - n, "%s", any ? "" : " none");
    if (noise)
        n += sceClibSnprintf(detail + n, sizeof(detail) - n, "; noise thread on core %d ran %d times", noise_cpu,
                             noise_rounds);
    sceClibSnprintf(detail + n, sizeof(detail) - n, "; max us: suspend %llu, read %llu, resume %llu", s_max, c_max,
                    r_max);
    /* A round that found the thread outside its loop, or a call that failed, is no sample. */
    result(name, completed, REGS_ROUNDS, failures, detail);
}

/* ---- order ---- */

static volatile SceUInt32 *order_heap;
static SceUInt32 *order_filler;

static int order_entry(SceSize a, void *p)
{
    (void)a;
    (void)p;
    entry_cpu_start = sceKernelGetCpuId();
    probe_order_loop(order_heap, order_filler);
    entry_cpu_end = sceKernelGetCpuId();
    return 0;
}

static int order_alloc(void)
{
    void *base = NULL;
    SceUID b = sceKernelAllocMemBlock("vmprobe_heap", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, 0x1000, NULL);
    if (b < 0 || sceKernelGetMemBlockBase(b, &base) < 0)
        return b < 0 ? b : -1;
    order_heap = (volatile SceUInt32 *)base;
    order_filler = (SceUInt32 *)base + 64;  /* 256 bytes on: other cache lines */
    return 0;
}

/* A thread's scheduling state, for a stall's log line. */
static void log_thread(const char *what, SceUID t)
{
    SceKernelThreadInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    int r = sceKernelGetThreadInfo(t, &info);
    plog("  %s 0x%08x: info 0x%08x status 0x%x cpu %d last cpu %d prio 0x%x wait type 0x%x id 0x%08x run %llu us, "
         "preempted %u released %u",
         what, t, r, info.status, info.currentCpuId, info.lastExecutedCpuId, info.currentPriority, info.waitType,
         info.waitId, (unsigned long long)info.runClocks, info.threadPreemptCount, info.threadReleaseCount);
}

/* How long the mutator took to store again after it was resumed (or, fence only, after the fence). */
typedef struct Progress {
    SceUInt64 max;
    int over_1ms, over_10ms, over_100ms, stalls;
} Progress;

/* Waits for *order_heap to move from last. Logs the threads once it has waited 200 ms, and gives up after 3 s.
 * Returns 0, or -1 if it never moved. */
static int wait_progress(SceUInt32 last, Progress *pr, SceUID t, int core, int round)
{
    SceUInt64 w0 = sceKernelGetProcessTimeWide(), dt = 0;
    int logged = 0;
    while (*order_heap == last) {
        dt = sceKernelGetProcessTimeWide() - w0;
        if (dt >= 200000 && !logged) {
            logged = 1;
            pr->stalls++;
            plog("order: round %d: no store in 200 ms; the threads on core %d:", round, core);
            log_thread("mutator", t);
            if (radical_fence_done >= 0)
                log_thread("fence helper", radical_fence[core].thread);
        }
        if (dt >= 3000000) {
            plog("order: round %d: no store in 3 s", round);
            log_thread("mutator", t);
            return -1;
        }
    }
    dt = sceKernelGetProcessTimeWide() - w0;
    if (logged)
        plog("order: round %d: the mutator stored again after %llu us", round, dt);
    if (dt > pr->max)
        pr->max = dt;
    pr->over_1ms += dt > 1000;
    pr->over_10ms += dt > 10000;
    pr->over_100ms += dt > 100000;
    return 0;
}

typedef struct OrderTotals {
    unsigned long long rounds, s_total, c_total, r_total, f_total;
    SceUInt64 s_max, c_max, r_max, f_max;
} OrderTotals;

static void order_pair(int core, int col, int rounds, int fenced, OrderTotals *tot)
{
    char name[96], detail[800], cb[16];
    int completed = 0, failures = 0;
    int stale_stack = 0, stale_heap = 0, ahead_stack = 0, ahead_heap = 0, changed = 0, pc_outside = 0, sp_wrong = 0;
    int bad_suspend = 0, bad_read = 0, bad_resume = 0, bad_fence = 0, no_progress = 0, logged = 0;
    Progress pr;
    memset(&pr, 0, sizeof(pr));
    int at_heap = 0, at_reg = 0, at_branch = 0, at_other = 0;
    unsigned cores = 0;
    static const char *const modes[] = {"raw", "fenced", "fence only (no suspend)"};
    sceClibSnprintf(name, sizeof(name), "order %s (mutator core %d, collector core %d)", modes[fenced], core, col);
    pin_unconfirmed = 0;
    if (pin_self(col) < 0) {
        result(name, 0, rounds, 0, "could not pin the collector");
        return;
    }
    const SceUInt32 L_heap = code_addr(probe_order_at_heap), L_reg = code_addr(probe_order_at_reg),
                    L_branch = code_addr(probe_order_at_branch), L_lo = code_addr(probe_order_loop),
                    L_hi = code_addr(probe_order_end);
    probe_order_ready = probe_order_stop = 0;
    probe_order_slot = 0;
    entry_cpu_start = entry_cpu_end = -1;
    SceUID t = sceKernelCreateThread("vmorder", order_entry, 0xA0, 0x10000, ATTR_VM, SCE_KERNEL_CPU_MASK_USER_0 << core,
                                     NULL);
    if (t < 0) {
        sceClibSnprintf(detail, sizeof(detail), "create 0x%08x", t);
        result(name, 0, rounds, 0, detail);
        return;
    }
    sceKernelStartThread(t, 0, NULL);
    for (int w = 0; !probe_order_ready && w < 2000; w++)
        sceKernelDelayThread(1000);
    if (!probe_order_ready) {
        probe_order_stop = 1;
        result(name, 0, rounds, 0, "the thread never reached its loop");
        return;
    }
    volatile SceUInt32 *slot = (volatile SceUInt32 *)probe_order_slot;
    SceUInt32 last = *order_heap;
    for (int i = 0; i < rounds; i++) {
        if (wait_progress(last, &pr, t, core, i) < 0) {
            no_progress++;
            break;
        }
        spin(rnd() % 2000);
        if (fenced == 2) {
            /* The fence alone, with the mutator running: does it hold the mutator up? */
            last = *order_heap;
            SceUInt64 f0 = sceKernelGetProcessTimeWide();
            int f = radical_fence_cores(1000000);
            SceUInt64 f1 = sceKernelGetProcessTimeWide();
            if (f < 0) {
                plog("order: core fence 0x%08x", f);
                bad_fence++;
                break;
            }
            completed++;
            tot->rounds++;
            tot->f_total += f1 - f0;
            if (f1 - f0 > tot->f_max)
                tot->f_max = f1 - f0;
            continue;
        }
        SceUInt64 t0 = sceKernelGetProcessTimeWide();
        int s = sceKernelSuspendThreadForVM(t);
        SceUInt64 t1 = sceKernelGetProcessTimeWide(), tf = t1;
        if (s < 0) {
            if (bad_suspend++ < 4)
                plog("order: suspend 0x%08x", s);
            continue;
        }
        if (fenced) {
            int f = radical_fence_cores(1000000);
            tf = sceKernelGetProcessTimeWide();
            if (f < 0) {
                plog("order: core fence 0x%08x", f);
                bad_fence++;
                sceKernelResumeThreadForVM(t);
                break;  /* the helpers' counts are off now */
            }
        }
        /* Memory first, at once; the registers can't change while the thread is suspended. */
        SceUInt32 ms1 = *slot, mh1 = *order_heap;
        CpuRegs cpu;
        VfpRegs vfp;
        int c = read_context(t, &cpu, &vfp);
        SceUInt64 t2 = sceKernelGetProcessTimeWide();
        SceUInt32 ms2 = *slot, mh2 = *order_heap;
        if ((i & 1023) == 0)
            cores |= core_bit(last_cpu_of(t));
        int r = sceKernelResumeThreadForVM(t);
        SceUInt64 t3 = sceKernelGetProcessTimeWide();
        last = mh2;
        if (c < 0) {
            if (bad_read++ < 4)
                plog("order: read 0x%08x", c);
            continue;
        }
        if (r < 0 && bad_resume++ < 4)
            plog("order: resume 0x%08x", r);
        SceUInt32 pc = cpu.reg[15], r4 = cpu.reg[4], r7 = cpu.reg[7];
        int bad = 0;
        if (pc < L_lo || pc >= L_hi) {
            if (pc_outside++ < 4)
                plog("order: round %d: pc 0x%08x outside the loop 0x%08x..0x%08x", i, pc, L_lo, L_hi);
            bad = 1;
        } else {
            /* What each location must hold given where the thread stopped (regs.S, probe_order_loop). */
            SceUInt32 want_stack = (pc == L_heap || pc == L_reg) ? r7 : r4;
            SceUInt32 want_heap = pc == L_reg ? r7 : r4;
            at_heap += pc == L_heap;
            at_reg += pc == L_reg;
            at_branch += pc == L_branch;
            at_other += pc != L_heap && pc != L_reg && pc != L_branch;
            if (ms1 != want_stack) {
                if ((int)(ms1 - want_stack) < 0)
                    stale_stack++;
                else
                    ahead_stack++;
                bad = 1;
            }
            if (mh1 != want_heap) {
                if ((int)(mh1 - want_heap) < 0)
                    stale_heap++;
                else
                    ahead_heap++;
                bad = 1;
            }
            if (bad && logged++ < 8)
                plog("order: round %d: pc 0x%08x r4 %u r7 %u; read at once stack %u heap %u (want %u, %u); after the "
                     "context read stack %u heap %u",
                     i, pc, r4, r7, ms1, mh1, want_stack, want_heap, ms2, mh2);
        }
        if (ms2 != ms1 || mh2 != mh1) {
            changed++;
            bad = 1;
        }
        if (cpu.reg[13] != (SceUInt32)(uintptr_t)slot) {
            sp_wrong++;
            bad = 1;
        }
        failures += bad;
        completed++;
        tot->rounds++;
        tot->s_total += t1 - t0;
        tot->c_total += t2 - tf;
        tot->r_total += t3 - t2;
        tot->f_total += tf - t1;
        if (t1 - t0 > tot->s_max)
            tot->s_max = t1 - t0;
        if (t2 - tf > tot->c_max)
            tot->c_max = t2 - tf;
        if (t3 - t2 > tot->r_max)
            tot->r_max = t3 - t2;
        if (tf - t1 > tot->f_max)
            tot->f_max = tf - t1;
    }
    probe_order_stop = 1;
    SceUInt timeout = 1000000;
    int e = sceKernelWaitThreadEnd(t, NULL, &timeout);
    if (e < 0)
        plog("order: thread end 0x%08x", e);
    else
        sceKernelDeleteThread(t);
    cores |= core_bit(entry_cpu_start) | core_bit(entry_cpu_end);
    failures += bad_suspend + bad_read + bad_resume + bad_fence + no_progress;
    sceClibSnprintf(detail, sizeof(detail),
                    "mutator ran on cores %s, collector on %d; stale (memory older than the registers) stack %d heap "
                    "%d; ahead stack %d heap %d; memory changed while suspended %d; pc outside the loop %d; sp wrong "
                    "%d; stopped with the stack store done but not the heap's %d, both but not the register %d, all "
                    "three %d, elsewhere %d; failed suspends %d reads %d resumes %d fences %d; the next store took "
                    "at most %llu us, over 1 ms %d times, over 10 ms %d, over 100 ms %d, over 200 ms (stalls) %d",
                    cores_str(cores, cb), sceKernelGetCpuId(), stale_stack, stale_heap, ahead_stack, ahead_heap,
                    changed, pc_outside, sp_wrong, at_heap, at_reg, at_branch, at_other, bad_suspend, bad_read,
                    bad_resume, bad_fence, pr.max, pr.over_1ms, pr.over_10ms, pr.over_100ms, pr.stalls);
    failures += pr.stalls;
    result(name, completed, rounds, failures, detail);
}

static void order_test(int fenced, int rounds)
{
    OrderTotals tot;
    memset(&tot, 0, sizeof(tot));
    for (int core = 0; core < 3; core++)
        for (int col = 0; col < 3; col++)
            if (col != core)
                order_pair(core, col, rounds, fenced, &tot);
    if (tot.rounds)
        plog("order %s: %llu samples; avg/max us: suspend %llu/%llu, core fence %llu/%llu, context read %llu/%llu, "
             "resume %llu/%llu",
             fenced == 2 ? "fence only" : fenced ? "fenced" : "raw", tot.rounds, tot.s_total / tot.rounds, tot.s_max, tot.f_total / tot.rounds,
             tot.f_max, tot.c_total / tot.rounds, tot.c_max, tot.r_total / tot.rounds, tot.r_max);
}

/* ---- the rest ---- */

static void fs_test(void)
{
    const char *dirs[] = {"ux0:", "ux0:data", "ux0:radical-data", "ux0:radical-data/vmprobe", "ux0:data/radical-data",
                          "ur0:data", "ux0:app", "ux0:appmeta", "ux0:user", "ux0:picture", "ux0:temp", "uma0:",
                          "imc0:", "grw0:", "ur0:", "app0:"};
    for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        SceUID d = sceIoDopen(dirs[i]);
        int n = 0;
        char first[64] = "";
        if (d >= 0) {
            SceIoDirent e;
            while (sceIoDread(d, &e) > 0) {
                if (!n)
                    sceClibStrncpy(first, e.d_name, sizeof(first) - 1);
                if (i == 0)
                    plog("fs: ux0: entry '%s'", e.d_name);
                n++;
            }
            sceIoDclose(d);
        }
        SceIoStat st;
        int g = sceIoGetstat(dirs[i], &st);
        plog("fs: dopen %s -> 0x%08x (%d entries, first '%s'), getstat 0x%08x", dirs[i], d, n, first, g);
    }
    SceUID rd = sceIoOpen("ux0:radical-data/vmprobe/read.txt", SCE_O_RDONLY, 0);
    plog("fs: open ux0:radical-data/vmprobe/read.txt -> 0x%08x", rd);
    if (rd >= 0)
        sceIoClose(rd);
    SceUID w = sceIoOpen("ux0:radical-data/vmprobe-write.tmp", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    plog("fs: create ux0:radical-data/vmprobe-write.tmp -> 0x%08x", w);
    if (w >= 0) {
        sceIoClose(w);
        sceIoRemove("ux0:radical-data/vmprobe-write.tmp");
    }
}

static void shacccg_test(void)
{
    SceUID fd = sceIoOpen("ur0:data/libshacccg.suprx", SCE_O_RDONLY, 0);
    plog("ur0:data/libshacccg.suprx open -> 0x%08x", fd);
    if (fd >= 0)
        sceIoClose(fd);
    int status = 0;
    SceUID m = sceKernelLoadStartModule("ur0:data/libshacccg.suprx", 0, NULL, 0, NULL, &status);
    plog("ur0:data/libshacccg.suprx load -> 0x%08x status 0x%08x", m, status);
    if (m >= 0)
        plog("unload -> 0x%08x", sceKernelStopUnloadModule(m, 0, NULL, 0, NULL, NULL));
}

int main(void)
{
    sceIoMkdir("ux0:data/radical-vmprobe", 0777);
    log_fd = sceIoOpen(log_path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (log_fd >= 0)
        sceIoClose(log_fd);
    plog("vmprobe " VARIANT ", built " __DATE__ " " __TIME__ ", log fd 0x%08x, main thread on core %d", log_fd,
         sceKernelGetCpuId());
    creation_matrix();
    plog("matrix done");
    int f = radical_fence_init();
    sceKernelDelayThread(10000);
    plog("core fence: init 0x%08x, helpers on cores %d %d %d", f, radical_fence[0].cpu, radical_fence[1].cpu,
         radical_fence[2].cpu);
    wait_test();
    for (int core = 0; core < 3; core++)
        for (int noise = 0; noise < 2; noise++)
            regs_case(core, (core + 1) % 3, noise);
    if (order_alloc() < 0) {
        plog("order: heap block failed");
        n_fail++;
    } else {
        order_test(0, ORDER_RAW_ROUNDS);
        if (f >= 0) {
            order_test(1, ORDER_FENCED_ROUNDS);
            order_test(2, ORDER_FENCED_ROUNDS);
        } else {
            result("order fenced", 0, 6 * ORDER_FENCED_ROUNDS, 0, "no core fence");
        }
    }
    shacccg_test();
    fs_test();
    plog("SUMMARY: %d PASS, %d FAIL, %d INCOMPLETE", n_pass, n_fail, n_incomplete);
    plog("DONE");
    sceKernelExitProcess(0);
    return 0;
}
