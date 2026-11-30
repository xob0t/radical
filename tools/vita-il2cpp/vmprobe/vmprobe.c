/* Which processes the console lets create SCE_KERNEL_THREAD_ATTR_VM threads, and what the GC's thread stop gets
 * from them there. Logs to ux0:data/radical-vmprobe/<VARIANT>.txt. */
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <stdarg.h>
#include <string.h>

#ifndef VARIANT
#define VARIANT "unknown"
#endif

#define ATTR_VM 0x04000000U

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

int probe_spin_regs(SceSize, void *);
int probe_wait_regs(SceSize, void *);
volatile int probe_spin_ready, probe_spin_stop;
volatile unsigned probe_spin_count;
SceUID probe_sema;

static const char log_path[] = "ux0:data/radical-vmprobe/" VARIANT ".txt";
static SceUID log_fd = -1;

static void plog(const char *fmt, ...)
{
    char buf[512];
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

static int empty_entry(SceSize a, void *p)
{
    (void)a;
    (void)p;
    return 0;
}

static const SceUInt32 known[8] = {0x44444444, 0x55555555, 0x66666666, 0x77777777,
                                   0x88888888, 0x99999999, 0xAAAAAAAA, 0xBBBBBBBB};

/* d8..d15 as loaded by load_known (regs.S), as word pairs (low, high). */
static const int d_pairs[8][2] = {{0, 1}, {1, 2}, {2, 3}, {3, 4}, {4, 5}, {5, 6}, {6, 7}, {7, 0}};

static int regs_match(const CpuRegs *c)
{
    int n = 0;
    for (int i = 0; i < 8; i++)
        n += c->reg[4 + i] == known[i];
    return n;
}

static int vfp_match(const VfpRegs *v)
{
    int n = 0;
    for (int i = 0; i < 8; i++) {
        int d = 8 + i;
        n += v->reg[2 * d] == known[d_pairs[i][0]] && v->reg[2 * d + 1] == known[d_pairs[i][1]];
    }
    return n;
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

static void spin_test(void)
{
    probe_spin_ready = probe_spin_stop = 0;
    SceUID t = sceKernelCreateThread("vmspin", probe_spin_regs, 0xA0, 0x10000, ATTR_VM, SCE_KERNEL_CPU_MASK_USER_0, NULL);
    if (t < 0) {
        plog("spin: create 0x%08x", t);
        return;
    }
    sceKernelStartThread(t, 0, NULL);
    for (int w = 0; !probe_spin_ready && w < 2000; w++)
        sceKernelDelayThread(1000);
    if (!probe_spin_ready) {
        plog("spin: thread never ran");
        probe_spin_stop = 1;
        return;
    }
    SceUInt32 lo, hi;
    stack_of(t, &lo, &hi);
    const int rounds = 500;
    SceUInt64 s_total = 0, s_max = 0, c_total = 0, c_max = 0, r_total = 0, r_max = 0;
    int bad_suspend = 0, bad_read = 0, bad_resume = 0, bad_regs = 0, bad_vfp = 0, bad_sp = 0, still_ran = 0;
    int first_suspend = 0x7fffffff, first_read = 0x7fffffff;
    for (int i = 0; i < rounds; i++) {
        unsigned before = probe_spin_count;
        SceUInt64 w0 = sceKernelGetProcessTimeWide();
        while (probe_spin_count == before && sceKernelGetProcessTimeWide() - w0 < 200000) {
        }
        if (probe_spin_count == before) {
            plog("spin: round %d: the thread made no progress in 200 ms after the resume", i);
            break;
        }
        SceUInt64 t0 = sceKernelGetProcessTimeWide();
        int s = sceKernelSuspendThreadForVM(t);
        SceUInt64 t1 = sceKernelGetProcessTimeWide();
        unsigned c0 = probe_spin_count;
        CpuRegs cpu;
        VfpRegs vfp;
        memset(&cpu, 0, sizeof(cpu));
        memset(&vfp, 0, sizeof(vfp));
        cpu.size = sizeof(cpu);
        vfp.size = sizeof(vfp);
        int c = sceKernelGetThreadContextForVM(t, &cpu, &vfp);
        SceUInt64 t2 = sceKernelGetProcessTimeWide();
        if (probe_spin_count != c0)
            still_ran++;
        int r = sceKernelResumeThreadForVM(t);
        SceUInt64 t3 = sceKernelGetProcessTimeWide();
        if (i == 0) {
            first_suspend = s;
            first_read = c;
        }
        if (s < 0) {
            bad_suspend++;
            if (bad_suspend == 1)
                plog("spin: suspend -> 0x%08x", s);
            continue;
        }
        bad_read += c < 0;
        bad_resume += r < 0;
        if (c >= 0) {
            bad_regs += regs_match(&cpu) != 8;
            bad_vfp += vfp_match(&vfp) != 8;
            bad_sp += cpu.reg[13] < lo || cpu.reg[13] > hi;
            if (i == 0)
                plog("spin: first context: pc 0x%08x sp 0x%08x (stack 0x%08x..0x%08x) cpsr 0x%08x fpscr 0x%08x "
                     "r4-r11 %d/8 d8-d15 %d/8",
                     cpu.reg[15], cpu.reg[13], lo, hi, cpu.cpsr, vfp.fpscr, regs_match(&cpu), vfp_match(&vfp));
        }
        s_total += t1 - t0;
        if (t1 - t0 > s_max)
            s_max = t1 - t0;
        c_total += t2 - t1;
        if (t2 - t1 > c_max)
            c_max = t2 - t1;
        r_total += t3 - t2;
        if (t3 - t2 > r_max)
            r_max = t3 - t2;
    }
    probe_spin_stop = 1;
    SceUInt end_timeout = 1000000;
    plog("spin: thread end 0x%08x", sceKernelWaitThreadEnd(t, NULL, &end_timeout));
    sceKernelDeleteThread(t);
    plog("spin: %d rounds, first suspend 0x%08x read 0x%08x; failed suspends %d reads %d resumes %d; r4-r11 wrong %d, "
         "d8-d15 wrong %d, sp off stack %d, ran while suspended %d",
         rounds, first_suspend, first_read, bad_suspend, bad_read, bad_resume, bad_regs, bad_vfp, bad_sp, still_ran);
    int ok = rounds - bad_suspend;
    if (ok > 0)
        plog("spin: suspend avg %llu us max %llu us; context read avg %llu us max %llu us; resume avg %llu us max %llu us",
             s_total / ok, s_max, c_total / ok, c_max, r_total / ok, r_max);
}

static void wait_test(void)
{
    probe_sema = sceKernelCreateSema("vmsema", 0, 0, 1, NULL);
    SceUID t = sceKernelCreateThread("vmwait", probe_wait_regs, 0xA0, 0x10000, ATTR_VM, SCE_KERNEL_CPU_MASK_USER_0, NULL);
    if (t < 0) {
        plog("wait: create 0x%08x", t);
        sceKernelDeleteSema(probe_sema);
        return;
    }
    sceKernelStartThread(t, 0, NULL);
    sceKernelDelayThread(50000);
    SceUInt32 lo, hi;
    stack_of(t, &lo, &hi);
    int s = sceKernelSuspendThreadForVM(t);
    {
        CpuRegs c2;
        VfpRegs v2;
        memset(&c2, 0, sizeof(c2));
        memset(&v2, 0, sizeof(v2));
        c2.size = sizeof(c2);
        v2.size = sizeof(v2);
        plog("wait: _sceKernelGetThreadContextForVM (syscall) -> 0x%08x", _sceKernelGetThreadContextForVM(t, &c2, &v2));
    }
    CpuRegs cpu;
    VfpRegs vfp;
    memset(&cpu, 0, sizeof(cpu));
    memset(&vfp, 0, sizeof(vfp));
    cpu.size = sizeof(cpu);
    vfp.size = sizeof(vfp);
    int c = sceKernelGetThreadContextForVM(t, &cpu, &vfp);
    int in_regs = 0, on_stack = 0;
    if (c >= 0) {
        SceUInt32 sp = cpu.reg[13];
        for (int i = 0; i < 8; i++) {
            int found_reg = 0;
            for (int k = 0; k < 15; k++)
                found_reg |= cpu.reg[k] == known[i];
            in_regs += found_reg;
            int found_stack = 0;
            if (sp >= lo && sp < hi)
                for (SceUInt32 a = sp & ~3u; a < hi; a += 4)
                    if (*(volatile SceUInt32 *)a == known[i]) {
                        found_stack = 1;
                        break;
                    }
            on_stack += found_stack || found_reg;
        }
        plog("wait: suspend 0x%08x read 0x%08x pc 0x%08x lr 0x%08x sp 0x%08x (stack 0x%08x..0x%08x) cpsr 0x%08x "
             "fpscr 0x%08x; r4-r11 in place %d/8, known values in any register %d/8, in a register or on the stack %d/8, "
             "d8-d15 %d/8",
             s, c, cpu.reg[15], cpu.reg[14], sp, lo, hi, cpu.cpsr, vfp.fpscr, regs_match(&cpu), in_regs, on_stack,
             vfp_match(&vfp));
    } else {
        plog("wait: suspend 0x%08x read 0x%08x", s, c);
    }
    int r = sceKernelResumeThreadForVM(t);
    sceKernelSignalSema(probe_sema, 1);
    SceUInt timeout = 1000000;
    int e = sceKernelWaitThreadEnd(t, NULL, &timeout);
    plog("wait: resume 0x%08x, thread end 0x%08x", r, e);
    sceKernelDeleteThread(t);
    sceKernelDeleteSema(probe_sema);
}

static void fs_test(void)
{
    const char *dirs[] = {"ux0:", "ux0:data", "ux0:radical-data", "ux0:radical-data/vmprobe", "ux0:data/radical-data",
                          "ur0:data", "ux0:app", "app0:"};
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
    plog("vmprobe " VARIANT ", built " __DATE__ " " __TIME__ ", log fd 0x%08x", log_fd);
    sceKernelChangeThreadCpuAffinityMask(0, SCE_KERNEL_CPU_MASK_USER_1);
    sceKernelDelayThread(1000);
    creation_matrix();
    plog("matrix done");
    spin_test();
    wait_test();
    shacccg_test();
    fs_test();
    plog("DONE");
    sceKernelExitProcess(0);
    return 0;
}
