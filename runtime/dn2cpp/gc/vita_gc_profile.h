/* Radical: the GC's stop profile (vita_platform.inc), shared with the host that logs it.
 *
 * Opt-in (RADICAL_GC_PROFILE, read by the host, which calls radical_gc_profile_set): each stop of the world is timed
 * in the phases of bdwgc's GC_stopped_mark, and its record kept for the end of the run. Mode 1 only takes the times at
 * the phases' edges, so a phase holds what it pushed and the marking it did on the way. Mode 2 also empties the mark
 * stack at each edge, so each phase holds the marking of what it pushed: marking is the same work in any order, and
 * the stop's total stays about the same. Off (0), nothing is recorded and a stop costs one branch more.
 */
#ifndef RADICAL_VITA_GC_PROFILE_H
#define RADICAL_VITA_GC_PROFILE_H

#ifdef __cplusplus
extern "C" {
#endif

enum {
    RADICAL_GC_PROFILE_ROOTS = 1,      /* the stop reached the roots (GC_push_roots) */
    RADICAL_GC_PROFILE_FINISHED = 2,   /* the mark was finished in this stop (not abandoned at the time limit) */
    RADICAL_GC_PROFILE_FULL = 4,       /* a full collection: every mark bit cleared at its start */
    RADICAL_GC_PROFILE_STACK_GREW = 8, /* the mark stack grew during the stop, or the stop left it asking to grow
                                          (GC_mark_stack_too_small). Not an overflow count: Boehm also asks when the
                                          dirty pages' rescan nears the stack's end, and a growth that fails isn't
                                          seen. */
};

/* Stops kept for the list: the first of the run. Every stop is in the summary. */
#define RADICAL_GC_PROFILE_KEPT 512

typedef struct RadicalGcStopProfile {
    unsigned long long at_us;     /* the stop's start, process time */
    unsigned suspend_us;          /* suspending the other threads and reading their registers (the last attempt) */
    unsigned fence_us;            /* the core fence (vita_core_fence.h) */
    unsigned dirty_us;            /* to the registered roots: the dirty bits read, the marked objects on dirty pages
                                     pushed, the static roots pushed */
    unsigned roots_us;            /* the runtime's registered roots (each strong GC handle block, and the others) and its
                                     ephemeron list */
    unsigned stacks_us;           /* every thread's stack and saved registers */
    unsigned rest_us;             /* from the stacks to the world's start: the rest of the mark */
    unsigned ephemeron_us;        /* of rest_us, the runtime's mark-stack-empty proc (ephemerons) */
    unsigned resume_us;           /* resuming the threads */
    unsigned dirty_pages;         /* heap blocks rescanned for being dirty (GC_n_rescuing_pages) */
    unsigned static_root_bytes;   /* bdwgc's static roots (GC_add_roots) */
    unsigned stack_bytes;         /* the stacks scanned (GC_total_stacksize) */
    unsigned mark_stack_entries;  /* the mark stack's size at the stop's end */
    unsigned flags;               /* RADICAL_GC_PROFILE_* */
} RadicalGcStopProfile;

/* Every stop of the run, whether the list kept it or not. */
typedef struct RadicalGcProfileSummary {
    unsigned stops;               /* stops recorded */
    unsigned kept;                /* of them, in the list (the first RADICAL_GC_PROFILE_KEPT) */
    unsigned finished;            /* stops with RADICAL_GC_PROFILE_FINISHED */
    unsigned stack_grew;          /* stops with RADICAL_GC_PROFILE_STACK_GREW */
    unsigned long long suspend_us, fence_us, dirty_us, roots_us, stacks_us, rest_us, ephemeron_us, resume_us;
    RadicalGcStopProfile worst;   /* the longest stop (the last of equals) */
    unsigned worst_index;         /* its number in the run, from 0 */
} RadicalGcProfileSummary;

/* 0 off, 1 times at the edges, 2 also empties the mark stack at each edge. Set before the first collection. */
void radical_gc_profile_set(int mode);
/* The stops kept so far (the first RADICAL_GC_PROFILE_KEPT of the run), one of them, and the summary of every stop.
 * Call under the allocation lock (GC_call_with_alloc_lock). */
unsigned radical_gc_profile_count(void);
int radical_gc_profile_get(unsigned i, RadicalGcStopProfile *out);
void radical_gc_profile_summary(RadicalGcProfileSummary *out);

#ifdef __cplusplus
}
#endif

#endif
