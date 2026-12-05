/* RADICAL_GC_VERIFY_ROOTS: finds globals the collector doesn't scan that hold references into the GC heap.
 *
 * Included after bdwgc's extra/gc.c in the Vita's GC translation unit (runtime/dn2cpp/dn2cpp_vita_gc.c).
 *
 * The Vita registers only the dn2cpp_roots section as static roots (DN2CPP_GC_STATIC_ROOT), not the whole data
 * segment. A global outside that section that holds the only reference to an object lets the collector free it. At
 * the end of every finished mark, with the world stopped, this scans the rest of the data segment: a word that points
 * into an object the mark left unmarked is such a global, about to dangle. Each one is reported once, by its offset
 * from __data_start (the link map names it). The collector's own globals are left out: its free lists point at free,
 * unmarked objects by design.
 *
 * A stale pointer in a global nobody reads again (a cache of freed objects' addresses) is reported too, and so is
 * data that happens to look like a heap address (a CRC table's entry); the map tells them apart.
 *
 * The self-test keeps an object only in a global of its own, outside the roots: the first finished mark must find it,
 * so a run shows the check sees what it is for. */

#include <stdarg.h>
#include <stdio.h>

#define RR_MAX 64

static word* rr_lo;
static word* rr_hi;
static word* rr_roots_lo;
static word* rr_roots_hi;
static void (*rr_report)(const char* line);
static GC_on_collection_event_proc rr_chained;
static word* rr_seen[RR_MAX];
static word rr_target[RR_MAX];  /* inverted: a copy the check itself would find otherwise */
static size_t rr_target_bytes[RR_MAX];
static unsigned rr_n_seen, rr_n_reported;
static unsigned long rr_marks, rr_hits, rr_dropped;
static word rr_selftest_slot;  /* the self-test's object, held only here */
static int rr_selftest_state;  /* 1 armed, 2 found, 3 reported */

static void rr_say(const char* fmt, ...)
{
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    rr_report(line);
}

static int rr_collector_own(const word* p)
{
    return ((ptr_t)p >= (ptr_t)&GC_arrays && (ptr_t)p < (ptr_t)(&GC_arrays + 1))
           || ((ptr_t)p >= (ptr_t)GC_obj_kinds && (ptr_t)p < (ptr_t)(GC_obj_kinds + MAXOBJKINDS));
}

/* With the world stopped, at a finished mark's end. */
static void rr_check(void)
{
    word* p;
    rr_marks++;
    for (p = rr_lo; p < rr_hi; p++) {
        void* base;
        unsigned i;
        if (p >= rr_roots_lo && p < rr_roots_hi) continue;
        if (*p == 0 || (base = GC_base((void*)*p)) == NULL || GC_is_marked(base) || rr_collector_own(p)) continue;
        if (p == &rr_selftest_slot) {
            if (rr_selftest_state == 1) rr_selftest_state = 2;
            rr_selftest_slot = 0;  /* its object is freed by this collection */
            continue;
        }
        rr_hits++;
        for (i = 0; i < rr_n_seen && rr_seen[i] != p; i++) {}
        if (i < rr_n_seen) continue;
        if (rr_n_seen == RR_MAX) {
            rr_dropped++;
            continue;
        }
        rr_seen[rr_n_seen] = p;
        rr_target[rr_n_seen] = ~*p;
        rr_target_bytes[rr_n_seen] = GC_size(base);
        rr_n_seen++;
    }
}

static void GC_CALLBACK rr_on_event(GC_EventType ev)
{
    if (ev == GC_EVENT_MARK_END) rr_check();
    if (rr_chained) rr_chained(ev);
    if (ev == GC_EVENT_RECLAIM_END) {
        if (rr_selftest_state == 2) {
            rr_say("self-test: the check found the self-test's unscanned global");
            rr_selftest_state = 3;
        }
        for (; rr_n_reported < rr_n_seen; rr_n_reported++)
            rr_say("UNSCANNED ROOT: __data_start+0x%lx holds %p (%lu bytes), unmarked at mark %lu",
                   (unsigned long)((ptr_t)rr_seen[rr_n_reported] - (ptr_t)rr_lo), (void*)~rr_target[rr_n_reported],
                   (unsigned long)rr_target_bytes[rr_n_reported], rr_marks);
        rr_say("mark %lu: %lu unscanned-root hit(s) so far, %u global(s)%s%s", rr_marks, rr_hits, rr_n_seen,
               rr_dropped ? " (more than the table holds)" : "",
               rr_selftest_state == 1 ? "; self-test NOT found yet" : "");
    }
}

/* Starts the check over the data segment [lo, hi), less the registered roots [roots_lo, roots_hi). `report` gets
 * each line, with the GC's lock held. */
GC_API void GC_CALL radical_gc_verify_roots_start(void* lo, void* hi, void* roots_lo, void* roots_hi,
                                                  void (*report)(const char* line))
{
    void* obj = GC_MALLOC(16);
    LOCK();
    rr_selftest_slot = (word)obj;
    rr_selftest_state = obj != NULL;
    rr_lo = (word*)(((word)lo + sizeof(word) - 1) & ~(word)(sizeof(word) - 1));
    rr_hi = (word*)((word)hi & ~(word)(sizeof(word) - 1));
    rr_roots_lo = (word*)((word)roots_lo & ~(word)(sizeof(word) - 1));
    rr_roots_hi = (word*)(((word)roots_hi + sizeof(word) - 1) & ~(word)(sizeof(word) - 1));
    rr_report = report;
    rr_chained = GC_on_collection_event;
    GC_on_collection_event = rr_on_event;
    UNLOCK();
}
