/* The missed-barrier check (runtime/dn2cpp/gc/barrier_verify.inc) against real bdwgc, built as PC dn2cpp builds build
 * it (runtime/dn2cpp/dn2cpp_gc_pc.c: upstream bdwgc, manual VDB, incremental):
 * - references stored into a marked object without a barrier are reported at the next mark's start;
 * - the reports don't keep the objects they name alive: those stores' referents are collected by the same partial
 *   collection, as they would be with no check running (each site record holds its values hidden);
 * - stored with the barrier first (GC_end_stubborn_change, then the store), they are neither reported nor lost;
 * - the check's own self-test is found.
 * Counts, not single objects: the allocator's last result or two can stay reachable from its own state. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <gc.h>

int radical_gc_verify_barriers_start(void (*report)(const char* line), const char* (*describe)(const void* type));
int radical_gc_has_fast_dirty_scan(void);
extern volatile uintptr_t *GC_manual_vdb_dirty_pages;

enum { kSlots = 64 };

static int g_failed, g_passed;
static int g_missed_lines, g_selftest_found;

static void expect(int ok, const char* what)
{
    if (ok) {
        g_passed++;
    } else {
        g_failed++;
        printf("FAILED: %s\n", what);
    }
}

static void report(const char* line)
{
    if (getenv("GC_VERIFY_TEST_VERBOSE")) printf("  %s\n", line);
    if (strstr(line, "MISSED BARRIER")) g_missed_lines++;
    if (strstr(line, "self-test: the check found")) g_selftest_found = 1;
}

/* The holders. */
static void** g_missed;
static void** g_barriered;
static void** g_large_holder;
static void** g_multi_bi_holders[64];
/* Hidden weak references (bdwgc clears one when its object is collected). */
static GC_hidden_pointer g_weak_missed[kSlots], g_weak_barriered[kSlots];
static GC_hidden_pointer g_weak_large[kSlots], g_weak_multi_bi[kSlots];

/* Stores referents into continuation pages of a multi-page object (leaving page 0 clean), with write barriers on
 * the written continuation pages. Exercises GC_next_dirty_block's forwarding-header walkback. */
static __attribute__((noinline)) void publish_large_tail(void** holder, size_t start_slot, GC_hidden_pointer* weak)
{
    int i;
    for (i = 0; i < kSlots; i++) {
        void* v = GC_MALLOC(32);
        weak[i] = GC_HIDE_POINTER(v);
        GC_general_register_disappearing_link((void**)&weak[i], v);
        GC_end_stubborn_change(&holder[start_slot + (size_t)i]);
        holder[start_slot + (size_t)i] = v;
    }
}

/* Stores referents into a holder located in a later bottom_index (> 4 MiB apart from earlier clean blocks). */
static __attribute__((noinline)) void publish_sparse(void** holder, GC_hidden_pointer* weak)
{
    int i;
    for (i = 0; i < kSlots; i++) {
        void* v = GC_MALLOC(32);
        weak[i] = GC_HIDE_POINTER(v);
        GC_general_register_disappearing_link((void**)&weak[i], v);
        GC_end_stubborn_change(&holder[i]);
        holder[i] = v;
    }
}

/* Allocates an object per slot, keeps only a hidden weak reference to it and stores it into holder[slot], with or
 * without the barrier first; nothing else holds them once this returns. */
static __attribute__((noinline)) void publish(void** holder, int barrier_first, GC_hidden_pointer* weak)
{
    int i;
    for (i = 0; i < kSlots; i++) {
        void* v = GC_MALLOC(32);
        weak[i] = GC_HIDE_POINTER(v);
        GC_general_register_disappearing_link((void**)&weak[i], v);
        if (barrier_first) GC_end_stubborn_change(holder);
        holder[i] = v;
    }
}

/* Clears the stack below the caller, so no stale copy of a published pointer survives there. */
static __attribute__((noinline)) void scrub(void)
{
    volatile char junk[64 * 1024];
    memset((void*)junk, 0, sizeof junk);
}

/* One whole incremental (partial) collection. */
static void incremental_cycle(void)
{
    GC_start_incremental_collection();
    while (GC_collect_a_little()) {}
}

static int collected(const GC_hidden_pointer* weak)
{
    int i, n = 0;
    for (i = 0; i < kSlots; i++) n += weak[i] == 0;
    return n;
}

int main(void)
{
    int reported;
    GC_INIT();
    expect(GC_manual_vdb_dirty_pages == NULL, "GC_manual_vdb_dirty_pages is NULL before incremental mode");
    GC_enable_incremental();
    expect(GC_is_incremental_mode(), "the collector is incremental (manual VDB)");
    expect(GC_manual_vdb_dirty_pages != NULL, "GC_manual_vdb_dirty_pages is exported once manual VDB is active");
    expect(radical_gc_has_fast_dirty_scan(), "fast dirty-page bitmap scan (GC_next_dirty_block) is active");
    expect(radical_gc_verify_barriers_start(report, NULL), "the check starts");

    /* The holders are uncollectable (always marked, rescanned only when dirty, like any marked object), so no block
     * of bdwgc's own tables (the disappearing links' hash table, which dirties its pages as it changes) shares their
     * pages; and of very different sizes, so they don't share one with each other. */
    g_missed = (void**)GC_MALLOC_UNCOLLECTABLE(kSlots * sizeof(void*));
    g_barriered = (void**)GC_MALLOC_UNCOLLECTABLE(4 * kSlots * sizeof(void*));
    GC_gcollect();  /* the holders are marked, and every dirty bit read */
    incremental_cycle();

    /* Verify inline dirty-page bitmap indexing matches GC_end_stubborn_change when the lock-free
     * bitmap pointer (not the `(uintptr_t)1` slow-path sentinel) is published: after a fresh
     * GC_read_dirty the holder's page bit is 0, and GC_end_stubborn_change sets the exact bit read
     * by the inline barrier. */
    if ((uintptr_t)GC_manual_vdb_dirty_pages > (uintptr_t)1) {
        const unsigned word_shift = sizeof(uintptr_t) == 4 ? 5u : 6u;
        const uintptr_t word_mask = sizeof(uintptr_t) * 8u - 1u;
        const uintptr_t idx = ((uintptr_t)g_barriered >> 12) & (uintptr_t)0x3FFFFu;
        const uintptr_t bit = (uintptr_t)1 << (idx & word_mask);
        expect((GC_manual_vdb_dirty_pages[idx >> word_shift] & bit) == 0,
               "holder page dirty bit is 0 right after incremental cycle");
        GC_end_stubborn_change(g_barriered);
        expect((GC_manual_vdb_dirty_pages[idx >> word_shift] & bit) != 0,
               "GC_end_stubborn_change sets the exact bit read by inline barrier");
        /* Re-dirtying an already-dirty page hits the read-before-RMW fast path and leaves the bit set. */
        GC_end_stubborn_change(g_barriered);
        expect((GC_manual_vdb_dirty_pages[idx >> word_shift] & bit) != 0,
               "repeated GC_end_stubborn_change keeps dirty bit set");
        incremental_cycle();
    }

    /* Stores without their barrier. */
    publish(g_missed, 0, g_weak_missed);
    scrub();
    incremental_cycle();
    printf("without barriers: %d site(s) reported, %d of %d referents collected\n", g_missed_lines,
           collected(g_weak_missed), (int)kSlots);
    expect(g_missed_lines >= kSlots - 2, "each store without a barrier is reported");
    expect(collected(g_weak_missed) >= kSlots - 2, "their referents are collected: the reports keep none alive");

    /* The same stores with the barrier first. */
    reported = g_missed_lines;
    publish(g_barriered, 1, g_weak_barriered);
    scrub();
    incremental_cycle();
    incremental_cycle();
    printf("with barriers first: %d more site(s) reported, %d of %d referents collected\n",
           g_missed_lines - reported, collected(g_weak_barriered), (int)kSlots);
    expect(g_missed_lines == reported, "stores with their barrier first aren't reported");
    expect(collected(g_weak_barriered) == 0, "and their referents stay");

    /* Multi-page large object (64 KiB = 16 HBLKs): dirty ONLY continuation pages (offset >= 48 KiB, leaving page 0
     * clean) to verify GC_next_dirty_block walks forwarding headers back to the block start. */
    {
        const size_t n_slots = (64 * 1024) / sizeof(void*);
        const size_t tail_slot = (48 * 1024) / sizeof(void*);
        int reported_large;
        g_large_holder = (void**)GC_MALLOC_UNCOLLECTABLE(n_slots * sizeof(void*));
        GC_gcollect();
        incremental_cycle();
        reported_large = g_missed_lines;
        publish_large_tail(g_large_holder, tail_slot, g_weak_large);
        scrub();
        incremental_cycle();
        incremental_cycle();
        printf("large multi-page tail barrier: %d more site(s) reported, %d of %d referents collected\n",
               g_missed_lines - reported_large, collected(g_weak_large), (int)kSlots);
        expect(g_missed_lines == reported_large, "large multi-page tail barriers aren't reported");
        expect(collected(g_weak_large) == 0, "large multi-page tail referents survive incremental GC");
    }

    /* Multi-bottom_index scan: allocate > 8 MiB of clean blocks spanning multiple 4 MiB bottom_index buckets and
     * dirty only the last holder to verify GC_next_dirty_block walks GC_all_bottom_indices cleanly. */
    {
        int i, reported_sparse;
        for (i = 0; i < 64; i++) {
            g_multi_bi_holders[i] = (void**)GC_MALLOC_UNCOLLECTABLE(160 * 1024);
        }
        GC_gcollect();
        incremental_cycle();
        reported_sparse = g_missed_lines;
        publish_sparse(g_multi_bi_holders[63], g_weak_multi_bi);
        scrub();
        incremental_cycle();
        incremental_cycle();
        printf("multi-bottom_index sparse barrier: %d more site(s) reported, %d of %d referents collected\n",
               g_missed_lines - reported_sparse, collected(g_weak_multi_bi), (int)kSlots);
        expect(g_missed_lines == reported_sparse, "sparse multi-bottom_index barriers aren't reported");
        expect(collected(g_weak_multi_bi) == 0, "sparse multi-bottom_index referents survive incremental GC");
    }

    /* Transition sweep with raised GC_rate drains a collection cleanly even with a tight stop limit. */
    {
        struct GC_timeval_s prev_tv = GC_get_time_limit_tv();
        struct GC_timeval_s tight = {1, 0};
        int prev_rate = GC_get_rate();
        int steps = 0;
        GC_set_time_limit_tv(tight);
        GC_set_rate(128);
        GC_start_incremental_collection();
        while (GC_collect_a_little() && steps < 4096) steps++;
        GC_set_rate(prev_rate);
        GC_set_time_limit_tv(prev_tv);
        expect(steps > 0 && steps < 4096, "raised-rate transition sweep finishes cleanly under tight stop limit");
    }

    expect(g_selftest_found, "the check's self-test was found");
    printf("%d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
