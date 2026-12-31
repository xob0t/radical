/* Radical: page-rounded arena allocator for Boehm's PS Vita GET_MEM (vita_platform.inc).
 * Plain C with no Vita headers so the rounding, overflow checks, chunk carving and fallback can be
 * unit-tested on PC (tests/dn2cpp/vita_gc_test.cpp).
 */
#ifndef RADICAL_VITA_MEM_ARENA_H
#define RADICAL_VITA_MEM_ARENA_H

#include <stddef.h>
#include <stdint.h>

#define RADICAL_ARENA_PAGE_SIZE ((size_t)4096u)
#define RADICAL_ARENA_CHUNK ((size_t)(4u << 20))
/* PS Vita SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_RW requires 1 MiB-aligned block sizes. */
#define RADICAL_PHYCONT_ALIGN ((size_t)(1u << 20))
/* Leave at least 6 MiB of phycont free for system modules and common dialogs. */
#define RADICAL_PHYCONT_RESERVE_BYTES ((size_t)(6u << 20))
/* Adaptive Boehm GC free_space_divisor tiers based on PS Vita kernel USER_RW free bytes. */
#define RADICAL_VITA_GC_DIVISOR_NORMAL 3ul
#define RADICAL_VITA_GC_DIVISOR_MODERATE 6ul
#define RADICAL_VITA_GC_DIVISOR_TIGHT 8ul
#define RADICAL_VITA_GC_DIVISOR_MODERATE_BELOW ((size_t)(48u << 20))
#define RADICAL_VITA_GC_DIVISOR_TIGHT_BELOW ((size_t)(24u << 20))
/* Accepted pinned range for RADICAL_VITA_GC_FREE_SPACE_DIVISOR (far below ULONG_MAX / 4096 so
 * bdwgc's HBLKSIZE * GC_free_space_divisor cannot overflow or divide by zero on 32-bit Vita). */
#define RADICAL_VITA_GC_DIVISOR_MIN 1ul
#define RADICAL_VITA_GC_DIVISOR_MAX 64ul
/* Bounded retry cap for non-blocking C-heap cache reclaim on mandatory GC block-alloc failure. */
#define RADICAL_BLOCK_POOL_MAX_RECLAIM_ATTEMPTS 16u

typedef enum RadicalVitaGcDivisorParseStatus {
    RADICAL_VITA_GC_DIVISOR_AUTO = 0,
    RADICAL_VITA_GC_DIVISOR_PINNED = 1,
    RADICAL_VITA_GC_DIVISOR_INVALID = -1
} RadicalVitaGcDivisorParseStatus;

typedef struct RadicalMemArena {
    char *next;
    char *end;
} RadicalMemArena;

typedef void *(*RadicalBlockAllocFn)(size_t size, void *ctx);
typedef size_t (*RadicalReclaimFn)(void *ctx);

/* Adaptive Boehm GC free_space_divisor for PS Vita based on kernel USER_RW free bytes:
 *   >= 48 MiB : 3 (bdwgc default: zero extra collections during boot/menus/small rooms)
 *   24..48 MiB: 6 (~16% heap slack instead of 33%)
 *   < 24 MiB  : 8 (~12% heap slack under tight RAM pressure, avoiding runaway idle heap jumps) */
static inline unsigned long radical_vita_gc_free_space_divisor(size_t free_user_bytes)
{
    if (free_user_bytes < RADICAL_VITA_GC_DIVISOR_TIGHT_BELOW)
        return RADICAL_VITA_GC_DIVISOR_TIGHT;
    if (free_user_bytes < RADICAL_VITA_GC_DIVISOR_MODERATE_BELOW)
        return RADICAL_VITA_GC_DIVISOR_MODERATE;
    return RADICAL_VITA_GC_DIVISOR_NORMAL;
}

/* Parses RADICAL_VITA_GC_FREE_SPACE_DIVISOR:
 *   NULL / "" / "auto" -> RADICAL_VITA_GC_DIVISOR_AUTO (*out_divisor = 0 if non-NULL)
 *   "1".."64" (strict decimal digits, no sign or whitespace) -> RADICAL_VITA_GC_DIVISOR_PINNED
 *   anything else -> RADICAL_VITA_GC_DIVISOR_INVALID (*out_divisor = 0 if non-NULL) */
static inline int radical_vita_parse_gc_divisor(const char *str, unsigned long *out_divisor)
{
    unsigned long v = 0ul;
    const char *p;
    if (out_divisor)
        *out_divisor = 0ul;
    if (!str || !*str)
        return RADICAL_VITA_GC_DIVISOR_AUTO;
    if (str[0] == 'a' && str[1] == 'u' && str[2] == 't' && str[3] == 'o' && str[4] == '\0')
        return RADICAL_VITA_GC_DIVISOR_AUTO;
    for (p = str; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9')
            return RADICAL_VITA_GC_DIVISOR_INVALID;
        v = v * 10ul + (unsigned long)(*p - '0');
        if (v > RADICAL_VITA_GC_DIVISOR_MAX)
            return RADICAL_VITA_GC_DIVISOR_INVALID;
    }
    if (v < RADICAL_VITA_GC_DIVISOR_MIN)
        return RADICAL_VITA_GC_DIVISOR_INVALID;
    if (out_divisor)
        *out_divisor = v;
    return RADICAL_VITA_GC_DIVISOR_PINNED;
}

/* Given the kernel's free phycont bytes at startup, return how many bytes the GC may claim while
 * leaving RADICAL_PHYCONT_RESERVE_BYTES (6 MiB) free for system modules and common dialogs. */
static inline size_t radical_phycont_gc_budget(size_t free_phycont_bytes)
{
    if (free_phycont_bytes <= RADICAL_PHYCONT_RESERVE_BYTES)
        return 0;
    return free_phycont_bytes - RADICAL_PHYCONT_RESERVE_BYTES;
}

/* Dual-pool block allocator state for PS Vita GC heap blocks: prefers cached physically contiguous
 * main RAM (USER_MAIN_PHYCONT_RW) for 1 MiB-aligned chunks up to `phycont_budget_bytes` before
 * falling back to USER_RW. Tracks the smallest failing phycont size so exhausted phycont does not
 * repeat failing kernel calls on subsequent 4 MiB chunks. Optional `reclaim` evicts C-heap caches
 * (returning empty TLSF USER_RW pools to the kernel) on mandatory allocation failure. */
typedef struct RadicalBlockPool {
    RadicalBlockAllocFn alloc_phycont;
    RadicalBlockAllocFn alloc_user;
    void *ctx;
    size_t phycont_budget_bytes; /* max phycont bytes GC may take (startup free - 6 MiB reserve) */
    size_t phycont_failed_min;   /* 0 while no phycont allocation has failed */
    unsigned long phycont_blocks;
    unsigned long long phycont_bytes;
    RadicalReclaimFn reclaim;    /* optional non-blocking cache evictor for mandatory USER_RW OOM */
    void *reclaim_ctx;
} RadicalBlockPool;

static inline void *radical_block_pool_alloc(size_t size, void *ctx)
{
    RadicalBlockPool *pool = (RadicalBlockPool *)ctx;
    if (!pool || size == 0)
        return NULL;
    if (pool->alloc_phycont && size >= RADICAL_PHYCONT_ALIGN &&
        (size & (RADICAL_PHYCONT_ALIGN - 1u)) == 0 &&
        size <= pool->phycont_budget_bytes &&
        pool->phycont_bytes <= (unsigned long long)(pool->phycont_budget_bytes - size) &&
        (pool->phycont_failed_min == 0 || size < pool->phycont_failed_min)) {
        void *p = pool->alloc_phycont(size, pool->ctx);
        if (p) {
            pool->phycont_blocks++;
            pool->phycont_bytes += size;
            return p;
        }
        pool->phycont_failed_min = size;
    }
    return pool->alloc_user ? pool->alloc_user(size, pool->ctx) : NULL;
}

/* Mandatory-allocation variant of radical_block_pool_alloc(): when initial allocation fails and
 * `pool->reclaim` is set, invokes `reclaim(reclaim_ctx)` up to RADICAL_BLOCK_POOL_MAX_RECLAIM_ATTEMPTS
 * times and retries `alloc_user(size, ctx)` (C-heap caches release USER_RW TLSF blocks, not phycont).
 * Stops immediately if reclaim returns 0. */
static inline void *radical_block_pool_alloc_reclaim(size_t size, void *ctx)
{
    RadicalBlockPool *pool = (RadicalBlockPool *)ctx;
    void *p;
    unsigned attempt;
    if (!pool || size == 0)
        return NULL;
    p = radical_block_pool_alloc(size, pool);
    if (p || !pool->reclaim || !pool->alloc_user)
        return p;
    for (attempt = 0; attempt < RADICAL_BLOCK_POOL_MAX_RECLAIM_ATTEMPTS; ++attempt) {
        if (pool->reclaim(pool->reclaim_ctx) == 0)
            return NULL;
        p = pool->alloc_user(size, pool->ctx);
        if (p)
            return p;
    }
    return NULL;
}

/* Rounds `bytes` up to a 4 KiB page boundary. Returns 0 for 0 or on size_t overflow. */
static inline size_t radical_arena_round_pages(size_t bytes)
{
    if (bytes == 0 || bytes > (size_t)-1 - (RADICAL_ARENA_PAGE_SIZE - 1u))
        return 0;
    return (bytes + (RADICAL_ARENA_PAGE_SIZE - 1u)) & ~(RADICAL_ARENA_PAGE_SIZE - 1u);
}

/* Allocates `bytes` (rounded up to 4 KiB) from `arena`, carving small requests from 4 MiB blocks.
 * Uses `alloc_speculative` for the 4 MiB chunk try on requests < 4 MiB (so speculative chunking
 * does not evict C-heap caches when an exact smaller block succeeds) and `alloc_mandatory` for
 * requests >= 4 MiB or the exact-size fallback after a 4 MiB chunk fails. Does not discard any
 * remaining tail in the current chunk on fallback. Sets *out_bytes to the rounded size on success.
 * Returns NULL on invalid size or out-of-memory. */
static inline void *radical_arena_alloc_ex(RadicalMemArena *arena, size_t bytes,
                                           RadicalBlockAllocFn alloc_speculative,
                                           RadicalBlockAllocFn alloc_mandatory, void *ctx,
                                           size_t *out_bytes)
{
    size_t rounded = radical_arena_round_pages(bytes);
    char *p;
    if (!arena || rounded == 0 || !alloc_mandatory)
        return NULL;
    if (rounded >= RADICAL_ARENA_CHUNK) {
        p = (char *)alloc_mandatory(rounded, ctx);
    } else if (arena->next && arena->end && arena->end > arena->next &&
               (size_t)(arena->end - arena->next) >= rounded) {
        p = arena->next;
        arena->next += rounded;
    } else {
        char *base = alloc_speculative ? (char *)alloc_speculative(RADICAL_ARENA_CHUNK, ctx) : NULL;
        if (base) {
            arena->next = base + rounded;
            arena->end = base + RADICAL_ARENA_CHUNK;
            p = base;
        } else {
            p = (char *)alloc_mandatory(rounded, ctx);
        }
    }
    if (p && out_bytes)
        *out_bytes = rounded;
    return p;
}

/* Allocates `bytes` (rounded up to 4 KiB) from `arena`, carving small requests from 4 MiB blocks.
 * If a 4 MiB chunk cannot be allocated, falls back to allocating the exact requested size without
 * discarding any remaining tail in the current chunk. Sets *out_bytes to the rounded size on
 * success. Returns NULL on invalid size or out-of-memory. */
static inline void *radical_arena_alloc(RadicalMemArena *arena, size_t bytes,
                                        RadicalBlockAllocFn alloc_block, void *ctx,
                                        size_t *out_bytes)
{
    return radical_arena_alloc_ex(arena, bytes, alloc_block, alloc_block, ctx, out_bytes);
}

/* Allocates from `arena` backed by `pool`: speculative 4 MiB chunks use radical_block_pool_alloc
 * (never evicting C-heap caches), while mandatory allocations (>= 4 MiB or the exact fallback
 * after 4 MiB fails) use radical_block_pool_alloc_reclaim. */
static inline void *radical_arena_alloc_pool(RadicalMemArena *arena, size_t bytes,
                                             RadicalBlockPool *pool, size_t *out_bytes)
{
    return radical_arena_alloc_ex(arena, bytes, radical_block_pool_alloc,
                                  radical_block_pool_alloc_reclaim, pool, out_bytes);
}

#endif
