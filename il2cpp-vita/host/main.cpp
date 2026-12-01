// Radical Vita gate 1 host: boots IL2CPP from app0:/Data and runs VitaTest.Program.Main.
//
// Managed code runs on its own thread with a large stack (the kernel's main thread stack is small and fixed in the
// eboot), created through pthread so that pthread-embedded and Boehm both know it. Like every thread, it carries
// SCE_KERNEL_THREAD_ATTR_VM (see gc/vita_platform.inc), so the collector can stop it.
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#include "il2cpp-api.h"

extern "C" {
void rt_log(const char* line);
void rt_log_open(void);
void rt_log_close(void);
int32_t rt_scenario(void);
void radical_gc_stats(unsigned long* stops, unsigned long* threads, unsigned long long* suspend_us_total,
                      unsigned long long* suspend_us_max, unsigned long long* world_us_total,
                      unsigned long long* world_us_max, unsigned long* arena_blocks, unsigned long long* arena_bytes);
void radical_gc_fence_stats(unsigned long* count, unsigned long long* us_total, unsigned long long* us_max);
extern char* GC_stackbottom;  // bdwgc: the cold end of the thread that initializes the GC
extern void* __stack_base__;  // bdwgc NOSYS's STACKBOTTOM

// newlib's heap: libil2cpp's own allocations (metadata, caches). The GC heap is separate, in kernel memory blocks
// (gc/vita_platform.inc: platform_get_mem).
unsigned int _newlib_heap_size_user = RADICAL_HEAP_MB * 1024 * 1024;
}

void* __stack_base__ = 0;

static int g_exit_code = -1;

static void logf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf(const char* fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    rt_log(buf);
}

// ---- Diagnostics: bdwgc's own messages go nowhere on a NOSYS build, and abort() leaves no trace ----

extern "C" {
typedef void (*GC_abort_func)(const char*);
void GC_set_abort_func(GC_abort_func);
typedef int _Unwind_Reason_Code;
struct _Unwind_Context;
_Unwind_Reason_Code _Unwind_Backtrace(_Unwind_Reason_Code (*)(struct _Unwind_Context*, void*), void*);
int _Unwind_VRS_Get(struct _Unwind_Context*, int, uint32_t, int, void*);
void __real_abort(void) __attribute__((noreturn));
void __wrap_abort(void) __attribute__((noreturn));
}

static _Unwind_Reason_Code print_frame(struct _Unwind_Context* context, void* arg)
{
    int* n = (int*)arg;
    uint32_t pc = 0;
    _Unwind_VRS_Get(context, 0, 15, 0, &pc);
    sceClibPrintf("  #%02d 0x%08X\n", *n, pc & ~1u);
    return ++*n < 40 ? 0 : 5;
}

static void print_backtrace(const char* why)
{
    sceClibPrintf("HOST %s on thread 0x%08X, backtrace:\n", why, sceKernelGetThreadId());
    int n = 0;
    _Unwind_Backtrace(print_frame, &n);
}

void __wrap_abort(void)
{
    rt_log("HOST abort() called");
    print_backtrace("abort()");
    rt_log_close();
    __real_abort();
}

static void gc_abort(const char* msg)
{
    char line[512];
    snprintf(line, sizeof(line), "HOST GC abort: %s", msg ? msg : "(null)");
    rt_log(line);
}

static void* stack_top_of_current_thread()
{
    SceKernelThreadInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    sceKernelGetThreadInfo(sceKernelGetThreadId(), &info);
    return (char*)info.stack + info.stackSize;
}

static void* managed_main(void*)
{
    void* top = stack_top_of_current_thread();
    GC_stackbottom = (char*)top;
    __stack_base__ = top;
    GC_set_abort_func(gc_abort);

    SceUInt64 t0 = sceKernelGetSystemTimeWide();
    if (rt_scenario() == 3)
        setenv("RADICAL_FIXED_DT", "1", 1);
    il2cpp_set_data_dir("app0:/Data");
    const char* argv[] = { "app0:/eboot.bin" };
    il2cpp_set_commandline_arguments(1, argv, NULL);
    if (!il2cpp_init("VitaTest"))
    {
        logf("HOST il2cpp_init failed");
        return NULL;
    }
    SceUInt64 t1 = sceKernelGetSystemTimeWide();
    logf("HOST il2cpp_init took %.2f ms", (t1 - t0) / 1000.0);

    Il2CppDomain* domain = il2cpp_domain_get();
    const Il2CppAssembly* assembly = il2cpp_domain_assembly_open(domain, "VitaTest");
    if (!assembly)
    {
        logf("HOST VitaTest assembly not found");
        return NULL;
    }
    Il2CppClass* klass = il2cpp_class_from_name(il2cpp_assembly_get_image(assembly), "VitaTest", "Program");
    const MethodInfo* main = klass ? il2cpp_class_get_method_from_name(klass, "Main", 0) : NULL;
    if (!main)
    {
        logf("HOST VitaTest.Program.Main not found");
        return NULL;
    }
    logf("HOST running VitaTest.Program.Main");
    Il2CppException* exc = NULL;
    Il2CppObject* ret = il2cpp_runtime_invoke(main, NULL, NULL, &exc);
    if (exc)
    {
        char message[2048];
        il2cpp_format_exception(exc, message, sizeof(message));
        logf("HOST Main threw: %s", message);
        g_exit_code = 1000;
    }
    else if (ret)
    {
        g_exit_code = *(int*)il2cpp_object_unbox(ret);
    }
    unsigned long stops, threads, blocks;
    unsigned long long suspend_total, suspend_max, world_total, world_max, arena;
    radical_gc_stats(&stops, &threads, &suspend_total, &suspend_max, &world_total, &world_max, &blocks, &arena);
    logf("HOST GC: %lu stop-the-world pauses, %lu thread suspensions; suspending+reading registers %.2f ms in all "
         "(max %.3f ms); world stopped %.1f ms in all (max %.2f ms); GC heap blocks %lu, %.1f MB",
         stops, threads, suspend_total / 1000.0, suspend_max / 1000.0, world_total / 1000.0, world_max / 1000.0,
         blocks, arena / 1048576.0);
    unsigned long fences;
    unsigned long long fence_total, fence_max;
    radical_gc_fence_stats(&fences, &fence_total, &fence_max);
    logf("HOST GC core fences: %lu, %.2f ms in all (max %.3f ms), part of suspending+reading", fences,
         fence_total / 1000.0, fence_max / 1000.0);
    logf("HOST done in %.2f ms, exit code %d", (sceKernelGetSystemTimeWide() - t0) / 1000.0, g_exit_code);
    return NULL;
}

extern "C" SceUID __real_sceKernelCreateThread(const char* name, SceKernelThreadEntry entry, int initPriority,
                                               int stackSize, SceUInt attr, int cpuAffinityMask,
                                               const SceKernelThreadOptParam* option);

static int probe_entry(SceSize, void*)
{
    return 0;
}

// What the kernel answers to thread creation with and without the VM attribute (0x04000000) and at a few stack sizes,
// logged before the managed thread is made, so a refusal on a console shows its code.
static void probe_thread_creation()
{
    const SceUInt attrs[] = {0, 0x04000000U};
    const int stacks[] = {64 * 1024, 4 * 1024 * 1024};
    for (SceUInt attr : attrs)
        for (int stack : stacks)
        {
            SceUID uid = __real_sceKernelCreateThread("radical_probe", probe_entry, 0x10000100, stack, attr, 0, NULL);
            logf("HOST thread probe: attr 0x%08x stack %d KiB -> 0x%08x", (unsigned)attr, stack / 1024, (unsigned)uid);
            if (attr && uid == (SceUID)0x8002000E)
                logf("HOST the kernel refuses VM threads: is this eboot UNSAFE? The GC needs a safe one");
            if (uid >= 0)
                sceKernelDeleteThread(uid);
        }
}

int main(int argc, char* argv[])
{
    rt_log_open();
    logf("HOST radical il2cpp-vita test host, Unity 6000.0.60f1 libil2cpp, built " __DATE__ " " __TIME__);
    probe_thread_creation();

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 4 * 1024 * 1024);
    pthread_t thread;
    if (int err = pthread_create(&thread, &attr, managed_main, NULL))
    {
        logf("HOST pthread_create failed: %d", err);
        rt_log_close();
        sceKernelExitProcess(1);
        return 1;
    }
    pthread_join(thread, NULL);
    rt_log_close();
    sceKernelExitProcess(0);
    return 0;
}
