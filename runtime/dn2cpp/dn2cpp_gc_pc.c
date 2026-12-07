/* Radical: the Boehm GC of PC dn2cpp builds (tools/recovered/build.py builds it as dn2cpp's dn2cpp_gc, through the
 * patch's DN2CPP_GC_SOURCE): upstream bdwgc's single-file build, with dn2cpp's own configuration (MANUAL_VDB), and the
 * missed-barrier check (gc/barrier_verify.inc, RADICAL_GC_VERIFY_BARRIERS), which needs bdwgc's internals and so
 * this translation unit. */
#if defined(GC_THREADS) && !defined(PARALLEL_MARK)
#define PARALLEL_MARK 1
#endif
#if defined(_WIN32) && !defined(WINXP_USE_PERF_COUNTER)
/* Use QueryPerformanceCounter (sub-microsecond) instead of GetTickCount (~15.6 ms ticks) so tight incremental
 * world-stop limits (2-3 ms) are enforced accurately on Windows. */
# define WINXP_USE_PERF_COUNTER 1
#endif
#include "extra/gc.c"

#include "gc/barrier_verify.inc"

/* The static roots' bytes (on Windows, every loaded image's writable sections, re-registered at each collection),
 * for RADICAL_GC_PROFILE's lines (dn2cpp_radical.cpp). */
GC_API size_t GC_CALL radical_gc_root_bytes(void)
{
    return (size_t)GC_root_size;
}

/* Exposed for gc_verify_test to confirm the fast dirty-page bitmap scan patch is compiled in. */
GC_API int GC_CALL radical_gc_has_fast_dirty_scan(void)
{
#ifdef RADICAL_GC_NEXT_DIRTY_BLOCK
    return 1;
#else
    return 0;
#endif
}
