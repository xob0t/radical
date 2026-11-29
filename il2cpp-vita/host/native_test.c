/* Radical Vita gate 1: the native side of tests/vita-il2cpp/VitaTest.cs. Its [DllImport("__Internal")] functions
 * link straight to these. Built with -fexceptions so a managed exception thrown in a callback can unwind through
 * rt_call_callback's frame (IL2CPP raises managed exceptions as C++ exceptions). */
#include <malloc.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>

int64_t il2cpp_gc_get_heap_size(void);
int64_t il2cpp_gc_get_used_size(void);

#define LOG_DIR "ux0:data/radical-il2cpp-test"
#define LOG_PATH LOG_DIR "/log.txt"

static FILE *log_file;

void rt_log_open(void)
{
    sceIoMkdir(LOG_DIR, 0777);
    log_file = fopen(LOG_PATH, "w");
}

void rt_log_close(void)
{
    if (log_file)
        fclose(log_file);
    log_file = NULL;
}

void rt_log(const char *line)
{
    /* sceClibPrintf has no %f, so the line is formatted with newlib first. */
    char buf[1100];
    snprintf(buf, sizeof(buf), "[%10.3f] %s\n", sceKernelGetProcessTimeWide() / 1000.0, line);
    sceClibPrintf("radical %s", buf);
    if (log_file) {
        fputs(buf, log_file);
        fflush(log_file);
    }
}

typedef struct Vec3 { float x, y, z; } Vec3;

Vec3 rt_make_vec3(float x, float y, float z)
{
    Vec3 v = { x, y, z };
    return v;
}

typedef struct Mixed {
    int32_t a;
    double b;
    int64_t c;
    uint8_t d;
} Mixed;

Mixed rt_make_mixed(int32_t a, double b, int64_t c)
{
    Mixed m;
    m.a = a;
    m.b = b;
    m.c = c;
    m.d = 0xAB;
    return m;
}

int32_t rt_strlen(const char *s)
{
    return (int32_t)strlen(s);
}

typedef struct MemStats {
    int64_t gc_heap, gc_used, malloc_used, malloc_total, free_user, free_cdram, free_phycont;
} MemStats;

void rt_mem_stats(MemStats *out)
{
    struct mallinfo mi = mallinfo();
    SceKernelFreeMemorySizeInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    sceKernelGetFreeMemorySize(&info);
    out->gc_heap = il2cpp_gc_get_heap_size();
    out->gc_used = il2cpp_gc_get_used_size();
    out->malloc_used = mi.uordblks;
    out->malloc_total = mi.arena;
    out->free_user = info.size_user;
    out->free_cdram = info.size_cdram;
    out->free_phycont = info.size_phycont;
}

typedef int32_t (*IntCallback)(int32_t);

/* A native frame between two managed ones: the callback's exception has to unwind through here. */
int32_t rt_call_callback(IntCallback callback, int32_t value)
{
    volatile int32_t r = callback(value);
    return r + 1;
}

int64_t rt_ticks_us(void)
{
    return (int64_t)sceKernelGetProcessTimeWide();
}
