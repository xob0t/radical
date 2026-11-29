// Radical Vita gate 1 host: boots IL2CPP from app0:/Data and runs VitaTest.Program.Main.
//
// Managed code runs on its own thread with a large stack (the kernel's main thread stack is small and fixed in the
// eboot), created through pthread so that pthread-embedded and Boehm both know it. Like every thread, it carries
// SCE_KERNEL_THREAD_ATTR_VM (see gc/vita_stop_world.inc), so the collector can stop it.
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
void radical_gc_stop_stats(unsigned long* stops, unsigned long* threads, unsigned long long* total_us,
                           unsigned long long* max_us);
extern char* GC_stackbottom;  // bdwgc: the cold end of the thread that initializes the GC
extern void* __stack_base__;  // bdwgc NOSYS's STACKBOTTOM

// newlib's heap, which also holds the GC heap (gc/vita_stop_world.inc: platform_get_mem).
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
    unsigned long stops, threads;
    unsigned long long total_us, max_us;
    radical_gc_stop_stats(&stops, &threads, &total_us, &max_us);
    logf("HOST GC stop-the-world: %lu stops, %lu thread suspensions, suspend+context total %.2f ms, max %.3f ms",
         stops, threads, total_us / 1000.0, max_us / 1000.0);
    logf("HOST done in %.2f ms, exit code %d", (sceKernelGetSystemTimeWide() - t0) / 1000.0, g_exit_code);
    return NULL;
}

int main(int argc, char* argv[])
{
    rt_log_open();
    logf("HOST radical il2cpp-vita test host, Unity 6000.0.60f1 libil2cpp, built " __DATE__ " " __TIME__);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 4 * 1024 * 1024);
    pthread_t thread;
    if (pthread_create(&thread, &attr, managed_main, NULL) != 0)
    {
        logf("HOST pthread_create failed");
        rt_log_close();
        sceKernelExitProcess(1);
        return 1;
    }
    pthread_join(thread, NULL);
    rt_log_close();
    sceKernelExitProcess(0);
    return 0;
}
