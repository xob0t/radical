/* Radical: page-rounded arena allocator for Boehm's PS Vita GET_MEM (vita_platform.inc).
 * Plain C with no Vita headers so the rounding, overflow checks, chunk carving and fallback can be
 * unit-tested on PC (tests/vita-il2cpp/device_path_test.cpp).
 */
#ifndef RADICAL_VITA_MEM_ARENA_H
#define RADICAL_VITA_MEM_ARENA_H

#include <stddef.h>
#include <stdint.h>

#define RADICAL_ARENA_PAGE_SIZE ((size_t)4096u)
#define RADICAL_ARENA_CHUNK ((size_t)(4u << 20))

typedef struct RadicalMemArena {
    char *next;
    char *end;
} RadicalMemArena;

typedef void *(*RadicalBlockAllocFn)(size_t size, void *ctx);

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
