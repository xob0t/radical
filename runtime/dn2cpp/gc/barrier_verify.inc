/* RADICAL_GC_VERIFY_BARRIERS: finds reference stores into the GC heap that skipped the write barrier.
 *
 * Included after bdwgc's extra/gc.c in the same translation unit (runtime/dn2cpp/dn2cpp_gc_pc.c), for its internals.
 *
 * Boehm's incremental mode with a manual VDB rescans, at each mark's start, only the marked objects on pages a barrier
 * (GC_dirty) marked dirty since the last start. A reference stored into a marked object without a barrier is never
 * seen, and the object it names is freed if nothing else holds it. bdwgc reads the dirty bits only with the world
 * stopped, right after GC_EVENT_MARK_START (alloc.c, GC_stopped_mark -> GC_initiate_gc -> GC_read_dirty). There, and
 * still with the world stopped, this check compares every page of the pointer-holding heap with its copy from the
 * previous check. On a page no barrier dirtied, a word that changed, now holds a pointer into a collectable object and
 * lies past the first word of a marked object is a store that skipped the barrier. (A pointer to an uncollectable
 * object needs none: such an object is never freed.) The first word is skipped: it is a managed
 * object's type, and a free object's free-list link, which the collector writes itself.
 *
 * The copy holds each word inverted, so the collector never takes it for a pointer, and comes from GET_MEM, as the
 * heap's own blocks do, so it is never scanned as a root. It costs the heap's size again in memory and a pass over the
 * heap at each mark's start: a debugging mode.
 *
 * A store made just before a thread was stopped, whose barrier hadn't run yet, is reported too (a race, not a missed
 * barrier): such a report doesn't repeat. A missed barrier repeats at its site, the object's type and the offset.
 *
 * The self-test stores a pointer into an uncollectable (so always marked) object of its own, without a barrier, at the
 * end of the first stop, and the next check must report it: a run shows the check sees what it is for. */

#if !defined(GC_DISABLE_INCREMENTAL)

#include <stdarg.h>
#include <stdio.h>

#define RV_MAX_SITES 256
/* A pointer as the collector won't take it for one (an involution: it also reveals). */
#define RV_HIDE(p) (~(word)(p))
#define RV_MAX_SHADOWS 4096

typedef struct {
    const void* type;   /* the object's first word: a managed object's type */
    size_t offset;      /* of the word in the object */
    unsigned long count;
    unsigned long first_check;
    size_t object_bytes;
    int reported;
    /* The first object seen, its words then, the slot's old and new values, and the words of the object the new
     * value names: all hidden (RV_HIDE), since this table is in scanned static data, and a plain copy of the new
     * value would keep alive the very object whose barrier was missed. */
    word example;
    word example_words[4];
    word old_value, new_value;
    const void* new_type;   /* the first word of the object the new value names (a type: static) */
    word new_words[4];
    size_t new_bytes;
} rv_site;

typedef struct {
    ptr_t start;
    size_t bytes;
    word* copy;         /* ~word of the heap, as of the last check */
    int valid;
} rv_shadow;

static rv_site rv_sites[RV_MAX_SITES];
static unsigned rv_n_sites;
static rv_shadow rv_shadows[RV_MAX_SHADOWS];
static unsigned rv_n_shadows;
static GC_on_collection_event_proc rv_chained;
static void (*rv_report)(const char* line);
static const char* (*rv_describe)(const void* type);
static unsigned long rv_checks, rv_checks_this, rv_missed, rv_missed_this, rv_pages, rv_dirty_pages, rv_changed_words, rv_dropped;
/* Of the changed words: references into the heap, and of those, ones in an unmarked object (not a miss). */
static unsigned long rv_changed_refs, rv_unmarked_refs;
static int rv_out_of_memory;

/* The self-test's object: a word holding a type of its own, then a slot written without a barrier. */
static const char rv_selftest_name[] = "<barrier check self-test>";
static const struct { const char* name; } rv_selftest_type = { rv_selftest_name };
static word* rv_selftest_obj;      /* uncollectable */
static void* rv_selftest_targets[2];
static int rv_selftest_state;      /* 0 off, 1 to write at the next stop, 2 written, 3 caught, 4 reported */
static unsigned long rv_selftest_writes;

static rv_shadow* rv_shadow_for(ptr_t start, size_t bytes)
{
    unsigned i;
    for (i = 0; i < rv_n_shadows; i++)
        if (rv_shadows[i].start == start && rv_shadows[i].bytes == bytes) return &rv_shadows[i];
    if (rv_n_shadows == RV_MAX_SHADOWS) return NULL;
    {
        size_t want = ROUNDUP_PAGESIZE(bytes);
        word* copy = (word*)GET_MEM(want);
        if (copy == NULL) return NULL;
        rv_shadows[rv_n_shadows].start = start;
        rv_shadows[rv_n_shadows].bytes = bytes;
        rv_shadows[rv_n_shadows].copy = copy;
        rv_shadows[rv_n_shadows].valid = 0;
        return &rv_shadows[rv_n_shadows++];
    }
}

static void rv_note(const void* obj, size_t offset, word old_value, word new_value)
{
    const void* type = *(const void* const*)obj;
    unsigned i;
    if (type == (const void*)&rv_selftest_type) {  /* not counted */
        rv_selftest_state = 3;
        return;
    }
    rv_missed++;
    rv_missed_this++;
    for (i = 0; i < rv_n_sites; i++) {
        if (rv_sites[i].type == type && rv_sites[i].offset == offset) {
            rv_sites[i].count++;
            return;
        }
    }
    if (rv_n_sites == RV_MAX_SITES) {
        rv_dropped++;
        return;
    }
    rv_sites[rv_n_sites].type = type;
    rv_sites[rv_n_sites].offset = offset;
    rv_sites[rv_n_sites].count = 1;
    rv_sites[rv_n_sites].first_check = rv_checks;
    rv_sites[rv_n_sites].object_bytes = GC_size(obj);
    rv_sites[rv_n_sites].reported = 0;
    rv_sites[rv_n_sites].example = RV_HIDE(obj);
    {
        size_t w, n = GC_size(obj) / sizeof(word);
        for (w = 0; w < 4; w++) rv_sites[rv_n_sites].example_words[w] = RV_HIDE(w < n ? ((const word*)obj)[w] : 0);
    }
    rv_sites[rv_n_sites].old_value = RV_HIDE(old_value);
    rv_sites[rv_n_sites].new_value = RV_HIDE(new_value);
    {
        void* target = GC_base((void*)new_value);
        size_t w, n = target ? GC_size(target) / sizeof(word) : 0;
        rv_sites[rv_n_sites].new_type = target ? *(const void* const*)target : NULL;
        rv_sites[rv_n_sites].new_bytes = n * sizeof(word);
        for (w = 0; w < 4; w++) rv_sites[rv_n_sites].new_words[w] = RV_HIDE(w < n ? ((const word*)target)[w] : 0);
    }
    rv_n_sites++;
}

/* Words [from, to) of a block no barrier dirtied: compare them with the copy. */
static void rv_compare(word* from, word* to, const word* old)
{
    word* p;
    for (p = from; p < to; p++, old++) {
        word now = *p;
        void* obj;
        if (now == ~*old) continue;
        rv_changed_words++;
        if (now == 0 || GC_base((void*)now) == NULL) continue;       /* not a reference into the heap */
        obj = GC_base(p);
        if (obj == NULL || (ptr_t)p == (ptr_t)obj) continue;         /* a free block; an object's first word */
        rv_changed_refs++;
        if (!GC_is_marked(obj)) {                                   /* unmarked: scanned whole once reached */
            rv_unmarked_refs++;
            continue;
        }
        if (HDR(GC_base((void*)now))->hb_obj_kind == UNCOLLECTABLE) continue; /* never freed, so never lost */
        rv_note(obj, (size_t)((ptr_t)p - (ptr_t)obj), ~*old, now);
    }
}

static void rv_copy(word* dst, const word* src, size_t words)
{
    size_t i;
    for (i = 0; i < words; i++) dst[i] = ~src[i];
}

/* With the world stopped and the lock held, before GC_read_dirty. */
static void rv_check(void)
{
    word i;
    rv_checks++;
    rv_checks_this++;
    for (i = 0; i < GC_n_heap_sects; i++) {
        ptr_t start = GC_heap_sects[i].hs_start;
        size_t bytes = GC_heap_sects[i].hs_bytes;
        rv_shadow* sh = rv_shadow_for(start, bytes);
        struct hblk* h = (struct hblk*)start;
        struct hblk* end = (struct hblk*)(start + bytes);
        if (sh == NULL) {
            rv_out_of_memory = 1;
            continue;
        }
        if (!sh->valid) {
            rv_copy(sh->copy, (const word*)start, bytes / sizeof(word));
            sh->valid = 1;
            continue;
        }
        while (h < end) {
            hdr* hhdr = HDR(h);
            size_t nblocks = 1;
            word* copy = sh->copy + ((ptr_t)h - start) / sizeof(word);
            if (hhdr != NULL && !IS_FORWARDING_ADDR_OR_NIL(hhdr)) {
                nblocks = HBLK_IS_FREE(hhdr) ? divHBLKSZ(hhdr->hb_sz) : OBJ_SZ_TO_BLOCKS(hhdr->hb_sz);
                if (nblocks == 0) nblocks = 1;
                if (h + nblocks > end) nblocks = (size_t)(end - h);
                if (!HBLK_IS_FREE(hhdr) && hhdr->hb_descr != 0 /* holds pointers */) {
                    /* A large object is rescanned whole if any of its pages is dirty (GC_block_was_dirty). */
                    int dirty = 0;
                    size_t b;
                    for (b = 0; b < nblocks; b++) {
                        if (get_pht_entry_from_index(GC_dirty_pages, PHT_HASH(h + b))) {
                            dirty = 1;
                            break;
                        }
                    }
                    rv_pages += nblocks;
                    if (dirty) rv_dirty_pages += nblocks;
                    else rv_compare((word*)h, (word*)(h + nblocks), copy);
                }
            }
            rv_copy(copy, (const word*)h, nblocks * HBLKSIZE / sizeof(word));
            h += nblocks;
        }
    }
}

static void rv_say(const char* fmt, ...)
{
    char line[768];
    va_list ap;
    if (rv_report == NULL) return;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    rv_report(line);
}

static const char* rv_name(const void* type)
{
    const char* name = rv_describe ? rv_describe(type) : NULL;
    return name ? name : "<not a managed object>";
}

/* At each collection's end: one line, and each site seen for the first time. */
static void rv_report_collection(void)
{
    unsigned i;
    rv_say("collection %lu: %lu check(s) (%lu so far), %lu missed barrier(s) (%lu so far, %u site(s)); %lu "
           "pointer-holding pages compared, %lu dirty; %lu changed words, %lu of them references (%lu in unmarked "
           "objects)%s%s",
           (unsigned long)GC_gc_no, rv_checks_this, rv_checks, rv_missed_this, rv_missed, rv_n_sites, rv_pages,
           rv_dirty_pages, rv_changed_words, rv_changed_refs, rv_unmarked_refs, rv_dropped ? "; the site table is full" : "",
           rv_out_of_memory ? "; NO MEMORY for some heap sections' copies: they are not checked" : "");
    rv_checks_this = rv_missed_this = rv_pages = rv_dirty_pages = rv_changed_words = 0;
    rv_changed_refs = rv_unmarked_refs = 0;
    rv_out_of_memory = 0;
    for (i = 0; i < rv_n_sites; i++) {
        if (rv_sites[i].reported) continue;
        rv_sites[i].reported = 1;
        rv_say("MISSED BARRIER: %s (type %p), offset %lu, object %lu bytes (check %lu); e.g. object %p [%p %p %p %p], "
               "the slot %p -> %p, a %s of %lu bytes [%p %p %p %p]", rv_name(rv_sites[i].type), rv_sites[i].type, (unsigned long)rv_sites[i].offset,
               (unsigned long)rv_sites[i].object_bytes, rv_sites[i].first_check, (void*)RV_HIDE(rv_sites[i].example),
               (void*)RV_HIDE(rv_sites[i].example_words[0]), (void*)RV_HIDE(rv_sites[i].example_words[1]),
               (void*)RV_HIDE(rv_sites[i].example_words[2]), (void*)RV_HIDE(rv_sites[i].example_words[3]),
               (void*)RV_HIDE(rv_sites[i].old_value), (void*)RV_HIDE(rv_sites[i].new_value), rv_name(rv_sites[i].new_type),
               (unsigned long)rv_sites[i].new_bytes, (void*)RV_HIDE(rv_sites[i].new_words[0]),
               (void*)RV_HIDE(rv_sites[i].new_words[1]), (void*)RV_HIDE(rv_sites[i].new_words[2]),
               (void*)RV_HIDE(rv_sites[i].new_words[3]));
    }
}

static void GC_CALLBACK rv_on_event(GC_EventType ev)
{
    if (ev == GC_EVENT_MARK_START && GC_incremental) {
        rv_check();
        /* Not seen: a barrier on another object dirtied its page since. Write again at this stop's end. */
        if (rv_selftest_state == 2) rv_selftest_state = 1;
    }
    if (rv_chained) rv_chained(ev);
    if (ev == GC_EVENT_PRE_START_WORLD && GC_incremental && rv_selftest_state == 1) {
        /* Still stopped: a store into a marked (uncollectable) object, without its barrier. */
        rv_selftest_obj[1] = (word)rv_selftest_targets[rv_selftest_writes++ & 1];
        rv_selftest_state = 2;
    }
    if (ev == GC_EVENT_RECLAIM_END) {  /* the end of every collection, incremental ones included */
        if (rv_selftest_state == 3) {
            rv_say("self-test: the check found the self-test's missed barrier (after %lu write(s))", rv_selftest_writes);
            rv_selftest_state = 4;
        }
        rv_report_collection();
    }
}

/* Starts the check. `report` gets each line, and `describe` names an object's type from its first word, or returns
 * NULL if that word isn't a type. Both are called with the GC's lock held: they must not allocate on the GC heap. */
GC_API int GC_CALL radical_gc_verify_barriers_start(void (*report)(const char* line),
                                                    const char* (*describe)(const void* type))
{
    word* obj;
    if (!GC_is_incremental_mode()) return 0;
    /* Always marked; of a size nothing else allocates, so no other store dirties its page and hides the test. */
    obj = (word*)GC_MALLOC_UNCOLLECTABLE(23 * sizeof(word));
    /* Collectable (a store of an uncollectable one needs no barrier); this TU's data, a root, keeps them. */
    rv_selftest_targets[0] = GC_MALLOC(16);
    rv_selftest_targets[1] = GC_MALLOC(16);
    if (obj == NULL || rv_selftest_targets[0] == NULL || rv_selftest_targets[1] == NULL) return 0;
    obj[0] = (word)&rv_selftest_type;
    GC_end_stubborn_change(obj);
    LOCK();
    rv_report = report;
    rv_describe = describe;
    rv_selftest_obj = obj;
    rv_selftest_state = 1;
    rv_chained = GC_on_collection_event;
    GC_on_collection_event = rv_on_event;
    UNLOCK();
    return 1;
}

#endif /* !GC_DISABLE_INCREMENTAL */
