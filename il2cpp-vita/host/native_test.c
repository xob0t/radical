/* Radical Vita gate 1: the native side of tests/vita-il2cpp/VitaTest.cs. Its [DllImport("__Internal")] functions
 * link straight to these. Built with -fexceptions so a managed exception thrown in a callback can unwind through
 * rt_call_callback's frame (IL2CPP raises managed exceptions as C++ exceptions). */
#include <malloc.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <psp2/io/fcntl.h>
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

void radical_gc_stats(unsigned long *stops, unsigned long *threads, unsigned long long *suspend_us_total,
                      unsigned long long *suspend_us_max, unsigned long long *world_us_total,
                      unsigned long long *world_us_max, unsigned long *arena_blocks, unsigned long long *arena_bytes);
void radical_gc_reset_max(void);

typedef struct GcPauses {
    int64_t pauses, world_us_total, world_us_max, suspend_us_max, threads_suspended, arena_bytes;
} GcPauses;

/* Stop-the-world pauses so far (gc/vita_platform.inc); reset clears the maxima. */
void rt_gc_pauses(GcPauses *out, int32_t reset)
{
    unsigned long stops, threads, blocks;
    unsigned long long suspend_total, suspend_max, world_total, world_max, arena;
    radical_gc_stats(&stops, &threads, &suspend_total, &suspend_max, &world_total, &world_max, &blocks, &arena);
    out->pauses = stops;
    out->world_us_total = world_total;
    out->world_us_max = world_max;
    out->suspend_us_max = suspend_max;
    out->threads_suspended = threads;
    out->arena_bytes = arena;
    if (reset)
        radical_gc_reset_max();
}

typedef int32_t (*IntCallback)(int32_t);

/* A native frame between two managed ones: the callback's exception has to unwind through here. */
int32_t rt_call_callback(IntCallback callback, int32_t value)
{
    volatile int32_t r = callback(value);
    return r + 1;
}

void *GC_malloc(size_t);
#include <pthread.h>

/* Native micro-benchmarks, to split managed costs into their native parts. Returns microseconds for n operations.
 * kind 0: an empty counted loop; 1: GC_malloc(32); 2: newlib malloc+free of 32 bytes; 3: an uncontended
 * pthread_mutex lock+unlock; 4: pthread_getspecific; 5: sceKernelGetThreadId. */
static pthread_key_t bench_key;
int64_t rt_bench_native(int32_t kind, int32_t n)
{
    volatile int sink = 0;
    pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    if (kind == 4 && !bench_key)
        pthread_key_create(&bench_key, NULL);
    SceUInt64 t0 = sceKernelGetProcessTimeWide();
    for (int32_t i = 0; i < n; i++) {
        switch (kind) {
        case 0: sink += i; break;
        case 1: sink += (int)(uintptr_t)GC_malloc(32); break;
        case 2: { void *p = malloc(32); sink += (int)(uintptr_t)p; free(p); } break;
        case 3: pthread_mutex_lock(&m); pthread_mutex_unlock(&m); break;
        case 4: sink += (int)(uintptr_t)pthread_getspecific(bench_key); break;
        case 5: sink += sceKernelGetThreadId(); break;
        }
    }
    return (int64_t)(sceKernelGetProcessTimeWide() - t0);
}

void radical_gc_inject_context_faults(int n);
unsigned long radical_gc_stop_retries(void);
int radical_gc_enter_reused_rep_gap(int uid_only);
int radical_gc_finish_reused_rep_gap(void);

/* Test switch: the next n thread-context reads of the GC's stop-the-world fail (gc/vita_platform.inc). */
void rt_gc_inject_context_faults(int32_t n)
{
    radical_gc_inject_context_faults(n);
}

/* How many times a stop-the-world has been retried after resuming everything. */
int64_t rt_gc_stop_retries(void)
{
    return (int64_t)radical_gc_stop_retries();
}

int32_t rt_gc_enter_reused_rep_gap(int32_t uid_only)
{
    return radical_gc_enter_reused_rep_gap(uid_only);
}

int32_t rt_gc_finish_reused_rep_gap(void)
{
    return radical_gc_finish_reused_rep_gap();
}

/* The fault scenario for this run: emu.sh --scenario writes its name to ux0:data/radical-il2cpp-test/scenario.txt.
 * 0: none (the normal test), 1: gc-context-abort, 2: sema-invalid-abort, 3: fixed-dt-random, -1: an unknown name. */
int32_t rt_scenario(void)
{
    char name[64] = { 0 };
    FILE *f = fopen(LOG_DIR "/scenario.txt", "r");
    if (!f)
        return 0;
    if (!fgets(name, sizeof(name), f))
        name[0] = 0;
    fclose(f);
    name[strcspn(name, "\r\n")] = 0;
    if (strcmp(name, "gc-context-abort") == 0)
        return 1;
    if (strcmp(name, "sema-invalid-abort") == 0)
        return 2;
    if (strcmp(name, "fixed-dt-random") == 0)
        return 3;
    return name[0] ? -1 : 0;
}

int64_t rt_ticks_us(void)
{
    return (int64_t)sceKernelGetProcessTimeWide();
}

/* Exercises --wrap=rename directly from managed tests (e.g. directory case-variant / reserved names). */
int32_t rt_rename(const char *from, const char *to)
{
    return (int32_t)rename(from, to);
}

/* Writes a file directly through sceIo, bypassing the POSIX --wrap layer, so tests can stage simulated
 * crash-recovery `.radical-replace` backups or external `.radical-replace.prev` files. */
int32_t rt_write_raw_file(const char *path, const char *text)
{
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0)
        return (int32_t)fd;
    int len = (int)strlen(text);
    int w = len > 0 ? sceIoWrite(fd, text, len) : 0;
    sceIoClose(fd);
    return w == len ? 0 : -1;
}

int32_t rt_remove_raw_file(const char *path)
{
    return (int32_t)sceIoRemove(path);
}
