/* Radical: the Boehm GC of PC dn2cpp builds (tools/recovered/build.py builds it as dn2cpp's dn2cpp_gc, through the
 * patch's DN2CPP_GC_SOURCE): upstream bdwgc's single-file build, with dn2cpp's own configuration (MANUAL_VDB), and the
 * missed-barrier check (gc/barrier_verify.inc, RADICAL_GC_VERIFY_BARRIERS), which needs bdwgc's internals and so
 * this translation unit. */
#if defined(GC_THREADS) && !defined(PARALLEL_MARK)
#define PARALLEL_MARK 1
#endif
#include "extra/gc.c"

#include "gc/barrier_verify.inc"

/* The static roots' bytes (on Windows, every loaded image's writable sections, re-registered at each collection),
 * for RADICAL_GC_PROFILE's lines (dn2cpp_radical.cpp). */
GC_API size_t GC_CALL radical_gc_root_bytes(void)
{
    return (size_t)GC_root_size;
}
