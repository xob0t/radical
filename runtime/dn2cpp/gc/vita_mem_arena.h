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

typedef struct RadicalMemArena {
    char *next;
    char *end;
} RadicalMemArena;

typedef void *(*RadicalBlockAllocFn)(size_t size, void *ctx);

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
 * repeat failing kernel calls on subsequent 4 MiB chunks. */
typedef struct RadicalBlockPool {
    RadicalBlockAllocFn alloc_phycont;
    RadicalBlockAllocFn alloc_user;
    void *ctx;
    size_t phycont_budget_bytes; /* max phycont bytes GC may take (startup free - 6 MiB reserve) */
    size_t phycont_failed_min;   /* 0 while no phycont allocation has failed */
    unsigned long phycont_blocks;
    unsigned long long phycont_bytes;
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

/* Rounds `bytes` up to a 4 KiB page boundary. Returns 0 for 0 or on size_t overflow. */
static inline size_t radical_arena_round_pages(size_t bytes)
{
    if (bytes == 0 || bytes > (size_t)-1 - (RADICAL_ARENA_PAGE_SIZE - 1u))
        return 0;
    return (bytes + (RADICAL_ARENA_PAGE_SIZE - 1u)) & ~(RADICAL_ARENA_PAGE_SIZE - 1u);
}

/* Allocates `bytes` (rounded up to 4 KiB) from `arena`, carving small requests from 4 MiB blocks.
 * If a 4 MiB chunk cannot be allocated, falls back to allocating the exact requested size without
 * discarding any remaining tail in the current chunk. Sets *out_bytes to the rounded size on
 * success. Returns NULL on invalid size or out-of-memory. */
static inline void *radical_arena_alloc(RadicalMemArena *arena, size_t bytes,
                                        RadicalBlockAllocFn alloc_block, void *ctx,
                                        size_t *out_bytes)
{
    size_t rounded = radical_arena_round_pages(bytes);
    char *p;
    if (!arena || rounded == 0)
        return NULL;
    if (rounded >= RADICAL_ARENA_CHUNK) {
        p = (char *)alloc_block(rounded, ctx);
    } else if (arena->next && arena->end && arena->end > arena->next &&
               (size_t)(arena->end - arena->next) >= rounded) {
        p = arena->next;
        arena->next += rounded;
    } else {
        char *base = (char *)alloc_block(RADICAL_ARENA_CHUNK, ctx);
        if (base) {
            arena->next = base + rounded;
            arena->end = base + RADICAL_ARENA_CHUNK;
            p = base;
        } else {
            p = (char *)alloc_block(rounded, ctx);
        }
    }
    if (p && out_bytes)
        *out_bytes = rounded;
    return p;
}

#endif
