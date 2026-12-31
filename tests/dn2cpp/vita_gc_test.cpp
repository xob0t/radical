// PC unit tests of the PS Vita GC platform layer's pure-C pieces that dn2cpp's Boehm build uses
// (runtime/dn2cpp/gc, included by runtime/dn2cpp/dn2cpp_vita_gc.c through vita_platform.inc):
//   - vita_world_stop.h (the collecting thread's stop-the-world flag)
//   - vita_mem_arena.h (platform_get_mem rounding, overflow, carving, fallback)
// Built on PC (radical_vita_gc_test); run with `ctest --test-dir build` or directly.
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <vector>

#include "dn2cpp/gc/vita_mem_arena.h"
#include "dn2cpp/gc/vita_world_stop.h"
#include "test_runner.h"

namespace {

int failures = 0;

void expect(bool ok, const char* what) {
    if (ok) return;
    std::printf("FAIL: %s\n", what);
    failures++;
}

thread_local int g_fake_tid = 0;
std::atomic<int> g_get_tid_calls{0};
int fake_get_tid() {
    g_get_tid_calls.fetch_add(1, std::memory_order_relaxed);
    return g_fake_tid;
}

void test_world_stop() {
    // 1. RadicalWorldStop basics: idle fast path skips get_tid(); active returns true ONLY on
    //    the collecting thread; leave clears it back to -1.
    {
        RadicalWorldStop ws = RADICAL_WORLD_STOP_INIT;
        g_get_tid_calls.store(0, std::memory_order_relaxed);
        g_fake_tid = 100;
        expect(radical_world_stop_is_stopper(&ws, fake_get_tid) == 0, "idle world stop returns 0");
        expect(g_get_tid_calls.load(std::memory_order_relaxed) == 0,
               "idle world stop skips get_tid() (single atomic load)");

        radical_world_stop_enter(&ws, 100);
        expect(radical_world_stop_is_stopper(&ws, fake_get_tid) == 1,
               "active world stop returns 1 on collecting thread");
        g_fake_tid = 200;
        expect(radical_world_stop_is_stopper(&ws, fake_get_tid) == 0,
               "active world stop returns 0 on non-collecting thread (native or mutator)");

        radical_world_stop_leave(&ws);
        g_fake_tid = 100;
        expect(radical_world_stop_is_stopper(&ws, fake_get_tid) == 0,
               "cleared world stop returns 0 on collecting thread");
    }
}

void test_mem_arena() {
    // Rounding and overflow checks.
    expect(radical_arena_round_pages(0) == 0, "round_pages(0) == 0");
    expect(radical_arena_round_pages(1) == 4096, "round_pages(1) == 4096");
    expect(radical_arena_round_pages(4096) == 4096, "round_pages(4096) == 4096");
    expect(radical_arena_round_pages(4097) == 8192, "round_pages(4097) == 8192");
    const size_t max_sz = std::numeric_limits<size_t>::max();
    expect(radical_arena_round_pages(max_sz) == 0, "round_pages(SIZE_MAX) overflows to 0");
    expect(radical_arena_round_pages(max_sz - 4094) == 0, "round_pages(SIZE_MAX - 4094) overflows to 0");
    expect(radical_arena_round_pages(max_sz - 4095) == max_sz - 4095,
           "round_pages(SIZE_MAX - 4095) is exact max page-aligned size");

    struct FakeBlockAlloc {
        std::vector<size_t> requests;
        size_t max_block = SIZE_MAX;
        std::vector<std::vector<char>> backing;

        static void* alloc(size_t sz, void* ctx) {
            auto* self = static_cast<FakeBlockAlloc*>(ctx);
            self->requests.push_back(sz);
            if (sz > self->max_block) return nullptr;
            self->backing.emplace_back(sz, '\0');
            return self->backing.back().data();
        }
    };

    RadicalMemArena arena = {nullptr, nullptr};
    FakeBlockAlloc ba;
    size_t rounded = 999;

    // Zero and overflow must return NULL without calling the block allocator.
    expect(radical_arena_alloc(&arena, 0, FakeBlockAlloc::alloc, &ba, &rounded) == nullptr, "alloc(0) returns NULL");
    expect(radical_arena_alloc(&arena, max_sz, FakeBlockAlloc::alloc, &ba, &rounded) == nullptr,
           "alloc(SIZE_MAX) returns NULL");
    expect(ba.requests.empty(), "invalid sizes do not call block allocator");

    // Small requests carve from a single 4 MiB chunk.
    void* p1 = radical_arena_alloc(&arena, 100, FakeBlockAlloc::alloc, &ba, &rounded);
    expect(p1 != nullptr && rounded == 4096, "first small alloc rounds to 4096");
    expect(ba.requests.size() == 1 && ba.requests[0] == RADICAL_ARENA_CHUNK, "carves from 4 MiB chunk");
    void* p2 = radical_arena_alloc(&arena, 8000, FakeBlockAlloc::alloc, &ba, &rounded);
    expect(p2 == static_cast<char*>(p1) + 4096 && rounded == 8192, "second small alloc carves contiguously");
    expect(ba.requests.size() == 1, "second small alloc does not allocate a new chunk");
    // NULL out_bytes (used by platform_get_mem once redundant memset is removed) works cleanly.
    void* p3 = radical_arena_alloc(&arena, 4096, FakeBlockAlloc::alloc, &ba, nullptr);
    expect(p3 == static_cast<char*>(p2) + 8192 && ba.requests.size() == 1,
           "alloc with NULL out_bytes carves contiguously");

    // Large request (>= 4 MiB) gets its own block without discarding the current chunk's tail.
    void* big = radical_arena_alloc(&arena, RADICAL_ARENA_CHUNK + 1, FakeBlockAlloc::alloc, &ba, &rounded);
    expect(big != nullptr && rounded == RADICAL_ARENA_CHUNK + 4096, "large alloc rounds up and gets own block");
    expect(ba.requests.size() == 2 && ba.requests[1] == RADICAL_ARENA_CHUNK + 4096, "large alloc requested exact size");

    // Consume most of the 4 MiB chunk so only 16 KiB remains, then simulate 4 MiB OOM while 64 KiB still fits.
    void* fill = radical_arena_alloc(&arena, RADICAL_ARENA_CHUNK - 4096 - 8192 - 4096 - 16384, FakeBlockAlloc::alloc, &ba,
                                     &rounded);
    expect(fill != nullptr && ba.requests.size() == 2, "tail still usable after large alloc");
    ba.max_block = 128 * 1024;
    void* fb = radical_arena_alloc(&arena, 64 * 1024, FakeBlockAlloc::alloc, &ba, &rounded);
    expect(fb != nullptr && rounded == 64 * 1024, "falls back to exact requested size when 4 MiB chunk fails");
    expect(ba.requests.size() == 4 && ba.requests[2] == RADICAL_ARENA_CHUNK && ba.requests[3] == 64 * 1024,
           "tried 4 MiB chunk then fell back to 64 KiB");
    // Remaining 16 KiB tail in the original chunk is still intact and usable without allocating.
    void* tail = radical_arena_alloc(&arena, 16 * 1024, FakeBlockAlloc::alloc, &ba, &rounded);
    expect(tail != nullptr && ba.requests.size() == 4, "fallback preserves remaining tail of current chunk");

    // Finding 8: guard the no-block case (null next/end or inverted end < next) so pointer
    // subtraction never runs on null or invalid ranges.
    {
        char dummy[8192] = {};
        FakeBlockAlloc ba2;
        RadicalMemArena null_next = {nullptr, dummy + sizeof(dummy)};
        size_t r2 = 0;
        void* q1 = radical_arena_alloc(&null_next, 4096, FakeBlockAlloc::alloc, &ba2, &r2);
        expect(q1 != nullptr && r2 == 4096 && ba2.requests.size() == 1,
               "arena with null next allocates a fresh block instead of subtracting from NULL");

        RadicalMemArena inverted = {dummy + sizeof(dummy), dummy + 4096};
        void* q2 = radical_arena_alloc(&inverted, 4096, FakeBlockAlloc::alloc, &ba2, &r2);
        expect(q2 != nullptr && q2 != dummy + sizeof(dummy) && ba2.requests.size() == 2,
               "arena with end < next allocates a fresh block instead of wrapping unsigned diff");
    }

    // Dual-pool phycont-first selector with 6 MiB system reserve: 26 MiB startup phycont leaves
    // a 20 MiB GC budget (5 x 4 MiB chunks, keeping 6 MiB free for system modules / dialogs)
    // before falling back to user RAM without touching phycont past the budget.
    {
        expect(radical_phycont_gc_budget(0) == 0, "phycont budget is 0 when startup free is 0");
        expect(radical_phycont_gc_budget(RADICAL_PHYCONT_RESERVE_BYTES) == 0,
               "phycont budget is 0 when startup free equals the 6 MiB reserve");
        expect(radical_phycont_gc_budget(26u << 20) == (20u << 20),
               "26 MiB startup phycont yields 20 MiB GC budget (6 MiB reserved)");

        struct DualPoolCtx {
            size_t phycont_remaining = 26u << 20;
            size_t user_max_block = SIZE_MAX;
            std::vector<size_t> phycont_reqs;
            std::vector<size_t> user_reqs;
            std::vector<std::vector<char>> backing;

            static void* alloc_phy(size_t sz, void* ctx) {
                auto* self = static_cast<DualPoolCtx*>(ctx);
                self->phycont_reqs.push_back(sz);
                if (sz > self->phycont_remaining) return nullptr;
                self->phycont_remaining -= sz;
                self->backing.emplace_back(sz, '\0');
                return self->backing.back().data();
            }
            static void* alloc_usr(size_t sz, void* ctx) {
                auto* self = static_cast<DualPoolCtx*>(ctx);
                self->user_reqs.push_back(sz);
                if (sz > self->user_max_block) return nullptr;
                self->backing.emplace_back(sz, '\0');
                return self->backing.back().data();
            }
        };

        DualPoolCtx dp;
        const size_t budget = radical_phycont_gc_budget(dp.phycont_remaining);
        RadicalBlockPool pool = {DualPoolCtx::alloc_phy, DualPoolCtx::alloc_usr, &dp, budget, 0, 0, 0, nullptr, nullptr};
        RadicalMemArena a = {nullptr, nullptr};
        size_t r = 0;

        // 5 full 4 MiB chunks = 20 MiB come from phycont (leaving 6 MiB free in phycont).
        for (int i = 0; i < 5; i++) {
            void* p = radical_arena_alloc(&a, RADICAL_ARENA_CHUNK, radical_block_pool_alloc, &pool, &r);
            expect(p != nullptr && r == RADICAL_ARENA_CHUNK, "phycont chunk allocation succeeds within reserve budget");
        }
        expect(pool.phycont_blocks == 5 && pool.phycont_bytes == (20u << 20) &&
                   dp.phycont_remaining == RADICAL_PHYCONT_RESERVE_BYTES,
               "first 20 MiB of 4 MiB chunks come from phycont, leaving exactly 6 MiB reserved");
        expect(dp.user_reqs.empty(), "user pool untouched while within phycont budget");

        // Non-1 MiB-aligned large request (4 MiB + 4 KiB) skips phycont and goes straight to user pool.
        void* unaligned = radical_arena_alloc(&a, RADICAL_ARENA_CHUNK + 4096, radical_block_pool_alloc, &pool, &r);
        expect(unaligned != nullptr && dp.phycont_reqs.size() == 5 && dp.user_reqs.size() == 1,
               "non-1 MiB-aligned block bypasses phycont and goes straight to user pool");

        // 6th 4 MiB chunk would exceed the 20 MiB budget, so it goes straight to user pool without probing phycont.
        void* p6 = radical_arena_alloc(&a, RADICAL_ARENA_CHUNK, radical_block_pool_alloc, &pool, &r);
        expect(p6 != nullptr && dp.phycont_reqs.size() == 5 && dp.user_reqs.size() == 2 &&
                   dp.phycont_remaining == RADICAL_PHYCONT_RESERVE_BYTES,
               "6th 4 MiB chunk respects 6 MiB reserve and goes straight to user pool");

        // Early phycont exhaustion before budget (e.g. fragmentation) falls back to user and caches phycont_failed_min.
        DualPoolCtx dp_frag;
        dp_frag.phycont_remaining = 6u << 20;  // only 6 MiB physically contiguous left despite 12 MiB budget
        RadicalBlockPool frag_pool = {DualPoolCtx::alloc_phy, DualPoolCtx::alloc_usr, &dp_frag, 12u << 20, 0, 0, 0, nullptr, nullptr};
        RadicalMemArena a_frag = {nullptr, nullptr};
        void* f1 = radical_arena_alloc(&a_frag, RADICAL_ARENA_CHUNK, radical_block_pool_alloc, &frag_pool, &r);
        void* f2 = radical_arena_alloc(&a_frag, RADICAL_ARENA_CHUNK, radical_block_pool_alloc, &frag_pool, &r);
        void* f3 = radical_arena_alloc(&a_frag, RADICAL_ARENA_CHUNK, radical_block_pool_alloc, &frag_pool, &r);
        expect(f1 != nullptr && f2 != nullptr && f3 != nullptr && frag_pool.phycont_blocks == 1 &&
                   dp_frag.phycont_reqs.size() == 2 && dp_frag.user_reqs.size() == 2 &&
                   frag_pool.phycont_failed_min == RADICAL_ARENA_CHUNK,
               "phycont failure caches phycont_failed_min so subsequent chunks skip phycont");

        // Small fallback (64 KiB when 4 MiB user chunk fails) never probes phycont (not 1 MiB aligned).
        dp.user_max_block = 128 * 1024;
        void* small_fb = radical_arena_alloc(&a, 64 * 1024, radical_block_pool_alloc, &pool, &r);
        expect(small_fb != nullptr && dp.phycont_reqs.size() == 5,
               "small sub-1 MiB fallback never calls phycont");
    }
}

void test_adaptive_gc_divisor() {
    constexpr size_t MiB = 1u << 20;
    expect(radical_vita_gc_free_space_divisor(0) == 8ul, "free_space_divisor(0) == 8");
    expect(radical_vita_gc_free_space_divisor(24 * MiB - 1) == 8ul, "free_space_divisor(24 MiB - 1) == 8");
    expect(radical_vita_gc_free_space_divisor(24 * MiB) == 6ul, "free_space_divisor(24 MiB) == 6");
    expect(radical_vita_gc_free_space_divisor(48 * MiB - 1) == 6ul, "free_space_divisor(48 MiB - 1) == 6");
    expect(radical_vita_gc_free_space_divisor(48 * MiB) == 3ul, "free_space_divisor(48 MiB) == 3");
    expect(radical_vita_gc_free_space_divisor(200 * MiB) == 3ul, "free_space_divisor(200 MiB) == 3");

    // Env parser (RADICAL_VITA_GC_FREE_SPACE_DIVISOR): auto, valid 1..64, out-of-range, whitespace, garbage.
    unsigned long val = 999ul;
    expect(radical_vita_parse_gc_divisor(nullptr, &val) == RADICAL_VITA_GC_DIVISOR_AUTO && val == 0ul,
           "parse_gc_divisor(NULL) -> AUTO");
    val = 999ul;
    expect(radical_vita_parse_gc_divisor("", &val) == RADICAL_VITA_GC_DIVISOR_AUTO && val == 0ul,
           "parse_gc_divisor(\"\") -> AUTO");
    val = 999ul;
    expect(radical_vita_parse_gc_divisor("auto", &val) == RADICAL_VITA_GC_DIVISOR_AUTO && val == 0ul,
           "parse_gc_divisor(\"auto\") -> AUTO");

    expect(radical_vita_parse_gc_divisor("1", &val) == RADICAL_VITA_GC_DIVISOR_PINNED && val == 1ul,
           "parse_gc_divisor(\"1\") -> PINNED 1");
    expect(radical_vita_parse_gc_divisor("3", &val) == RADICAL_VITA_GC_DIVISOR_PINNED && val == 3ul,
           "parse_gc_divisor(\"3\") -> PINNED 3");
    expect(radical_vita_parse_gc_divisor("64", &val) == RADICAL_VITA_GC_DIVISOR_PINNED && val == 64ul,
           "parse_gc_divisor(\"64\") -> PINNED 64");

    const char* const invalid_cases[] = {
        "0", "00", "-1", "+3", " 3", "3 ", "\t3", "auto ", "AUTO",
        "65", "1048576", "99999999999999999999999999999", "3abc", "garbage",
    };
    for (const char* s : invalid_cases) {
        val = 999ul;
        expect(radical_vita_parse_gc_divisor(s, &val) == RADICAL_VITA_GC_DIVISOR_INVALID && val == 0ul,
               "parse_gc_divisor rejects invalid/out-of-range input");
    }

    // NULL out_divisor is allowed for all outcomes.
    expect(radical_vita_parse_gc_divisor("auto", nullptr) == RADICAL_VITA_GC_DIVISOR_AUTO,
           "parse_gc_divisor(\"auto\", NULL) -> AUTO");
    expect(radical_vita_parse_gc_divisor("16", nullptr) == RADICAL_VITA_GC_DIVISOR_PINNED,
           "parse_gc_divisor(\"16\", NULL) -> PINNED");
    expect(radical_vita_parse_gc_divisor("65", nullptr) == RADICAL_VITA_GC_DIVISOR_INVALID,
           "parse_gc_divisor(\"65\", NULL) -> INVALID");
}

void test_pool_oom_reclaim() {
    struct ReclaimPoolCtx {
        size_t phycont_remaining = 0;
        size_t user_remaining = 0;
        std::vector<size_t> phycont_reqs;
        std::vector<size_t> user_reqs;
        std::vector<size_t> reclaim_chunks;
        size_t reclaim_calls = 0;
        bool reclaim_infinite = false;
        size_t reclaim_infinite_bytes = 64 * 1024;
        std::vector<std::vector<char>> backing;

        static void* alloc_phy(size_t sz, void* ctx) {
            auto* self = static_cast<ReclaimPoolCtx*>(ctx);
            self->phycont_reqs.push_back(sz);
            if (sz > self->phycont_remaining) return nullptr;
            self->phycont_remaining -= sz;
            self->backing.emplace_back(sz, '\0');
            return self->backing.back().data();
        }

        static void* alloc_usr(size_t sz, void* ctx) {
            auto* self = static_cast<ReclaimPoolCtx*>(ctx);
            self->user_reqs.push_back(sz);
            if (sz > self->user_remaining) return nullptr;
            self->user_remaining -= sz;
            self->backing.emplace_back(sz, '\0');
            return self->backing.back().data();
        }

        static size_t reclaim(void* ctx) {
            auto* self = static_cast<ReclaimPoolCtx*>(ctx);
            self->reclaim_calls++;
            if (self->reclaim_infinite) return self->reclaim_infinite_bytes;
            if (self->reclaim_chunks.empty()) return 0;
            const size_t freed = self->reclaim_chunks.front();
            self->reclaim_chunks.erase(self->reclaim_chunks.begin());
            self->user_remaining += freed;
            return freed;
        }
    };

    // 1. Speculative 4 MiB chunk fails, exact small fallback succeeds -> reclaim called 0 times!
    {
        ReclaimPoolCtx ctx;
        ctx.user_remaining = 256 * 1024;  // < 4 MiB chunk, but plenty for 64 KiB fallback
        ctx.reclaim_chunks = {1u << 20};
        RadicalBlockPool pool = {ReclaimPoolCtx::alloc_phy, ReclaimPoolCtx::alloc_usr, &ctx, 0, 0, 0, 0,
                                 ReclaimPoolCtx::reclaim, &ctx};
        RadicalMemArena a = {nullptr, nullptr};
        size_t r = 0;
        void* p = radical_arena_alloc_pool(&a, 64 * 1024, &pool, &r);
        expect(p != nullptr && r == 64 * 1024, "exact small fallback succeeds when 4 MiB chunk fails");
        expect(ctx.reclaim_calls == 0, "speculative 4 MiB chunk failure must NOT invoke reclaim");
        expect(ctx.user_reqs.size() == 2 && ctx.user_reqs[0] == RADICAL_ARENA_CHUNK &&
                   ctx.user_reqs[1] == 64 * 1024,
               "tried speculative 4 MiB then exact 64 KiB");
    }

    // 2. Mandatory exact small fallback fails -> reclaim called across multiple steps, frees memory, retry succeeds.
    {
        ReclaimPoolCtx ctx;
        ctx.user_remaining = 32 * 1024;  // too small for both 4 MiB and 128 KiB
        ctx.reclaim_chunks = {64 * 1024, 64 * 1024};  // 32 + 64 = 96 KiB (still fails), + 64 = 160 KiB (succeeds)
        RadicalBlockPool pool = {ReclaimPoolCtx::alloc_phy, ReclaimPoolCtx::alloc_usr, &ctx, 0, 0, 0, 0,
                                 ReclaimPoolCtx::reclaim, &ctx};
        RadicalMemArena a = {nullptr, nullptr};
        size_t r = 0;
        void* p = radical_arena_alloc_pool(&a, 128 * 1024, &pool, &r);
        expect(p != nullptr && r == 128 * 1024, "mandatory small fallback succeeds after reclaim frees enough RAM");
        expect(ctx.reclaim_calls == 2, "reclaim invoked only until exact small retry succeeds");
        expect(ctx.user_reqs.size() == 4 && ctx.user_reqs[0] == RADICAL_ARENA_CHUNK &&
                   ctx.user_reqs[1] == 128 * 1024 && ctx.user_reqs[2] == 128 * 1024 &&
                   ctx.user_reqs[3] == 128 * 1024,
               "retried exact 128 KiB after each reclaim step");
    }

    // 3. Mandatory large (>= 4 MiB) allocation fails -> reclaim called, frees memory, USER_RW retry succeeds (no phycont retry).
    {
        ReclaimPoolCtx ctx;
        ctx.phycont_remaining = 0;  // phycont fails on first 4 MiB try
        ctx.user_remaining = 2u << 20;
        ctx.reclaim_chunks = {3u << 20};  // 2 + 3 = 5 MiB -> enough for 4 MiB mandatory block
        RadicalBlockPool pool = {ReclaimPoolCtx::alloc_phy, ReclaimPoolCtx::alloc_usr, &ctx, 8u << 20, 0, 0, 0,
                                 ReclaimPoolCtx::reclaim, &ctx};
        RadicalMemArena a = {nullptr, nullptr};
        size_t r = 0;
        void* p = radical_arena_alloc_pool(&a, RADICAL_ARENA_CHUNK, &pool, &r);
        expect(p != nullptr && r == RADICAL_ARENA_CHUNK, "mandatory 4 MiB request succeeds after reclaim");
        expect(ctx.reclaim_calls == 1, "mandatory 4 MiB failure invoked reclaim once");
        expect(ctx.phycont_reqs.size() == 1, "reclaim retry uses USER_RW, not phycont");
        expect(ctx.user_reqs.size() == 2 && ctx.user_reqs[0] == RADICAL_ARENA_CHUNK &&
                   ctx.user_reqs[1] == RADICAL_ARENA_CHUNK,
               "initial USER_RW failed, post-reclaim USER_RW succeeded");
    }

    // 4. reclaim returns 0 -> terminates immediately and returns NULL without extra alloc retries.
    {
        ReclaimPoolCtx ctx;
        ctx.user_remaining = 0;
        ctx.reclaim_chunks = {};  // returns 0 immediately
        RadicalBlockPool pool = {ReclaimPoolCtx::alloc_phy, ReclaimPoolCtx::alloc_usr, &ctx, 0, 0, 0, 0,
                                 ReclaimPoolCtx::reclaim, &ctx};
        RadicalMemArena a = {nullptr, nullptr};
        size_t r = 999;
        void* p = radical_arena_alloc_pool(&a, 64 * 1024, &pool, &r);
        expect(p == nullptr && r == 999, "returns NULL and leaves out_bytes untouched when reclaim returns 0");
        expect(ctx.reclaim_calls == 1, "reclaim returning 0 stops immediately after 1 call");
        expect(ctx.user_reqs.size() == 2 && ctx.user_reqs[0] == RADICAL_ARENA_CHUNK &&
                   ctx.user_reqs[1] == 64 * 1024,
               "no extra alloc_user retry after reclaim returns 0");
    }

    // 5. reclaim returns > 0 every time but alloc never succeeds -> stops cleanly at RADICAL_BLOCK_POOL_MAX_RECLAIM_ATTEMPTS.
    {
        ReclaimPoolCtx ctx;
        ctx.user_remaining = 0;
        ctx.reclaim_infinite = true;
        RadicalBlockPool pool = {ReclaimPoolCtx::alloc_phy, ReclaimPoolCtx::alloc_usr, &ctx, 0, 0, 0, 0,
                                 ReclaimPoolCtx::reclaim, &ctx};
        RadicalMemArena a = {nullptr, nullptr};
        size_t r = 0;
        void* p = radical_arena_alloc_pool(&a, RADICAL_ARENA_CHUNK + 4096, &pool, &r);
        expect(p == nullptr, "bounded reclaim loop returns NULL when alloc never succeeds");
        expect(ctx.reclaim_calls == RADICAL_BLOCK_POOL_MAX_RECLAIM_ATTEMPTS,
               "reclaim loop stops at RADICAL_BLOCK_POOL_MAX_RECLAIM_ATTEMPTS (16)");
        expect(ctx.user_reqs.size() == 1 + RADICAL_BLOCK_POOL_MAX_RECLAIM_ATTEMPTS,
               "alloc_user tried initially plus once per reclaim attempt");
    }

    // 6. reclaim == NULL -> preserves exact existing behavior (no retries, returns NULL cleanly).
    {
        ReclaimPoolCtx ctx;
        ctx.user_remaining = 0;
        RadicalBlockPool pool = {ReclaimPoolCtx::alloc_phy, ReclaimPoolCtx::alloc_usr, &ctx, 0, 0, 0, 0,
                                 nullptr, nullptr};
        RadicalMemArena a = {nullptr, nullptr};
        size_t r = 0;
        void* p = radical_arena_alloc_pool(&a, 64 * 1024, &pool, &r);
        expect(p == nullptr, "NULL reclaim returns NULL on OOM");
        expect(ctx.user_reqs.size() == 2 && ctx.user_reqs[0] == RADICAL_ARENA_CHUNK &&
                   ctx.user_reqs[1] == 64 * 1024,
               "NULL reclaim preserves exact existing 4 MiB + fallback attempt sequence");
    }

    // 7. Invalid inputs on radical_arena_alloc_pool(): bytes == 0, SIZE_MAX overflow, pool == nullptr, arena == nullptr.
    {
        ReclaimPoolCtx ctx;
        ctx.user_remaining = 8u << 20;
        ctx.reclaim_chunks = {1u << 20};
        RadicalBlockPool pool = {ReclaimPoolCtx::alloc_phy, ReclaimPoolCtx::alloc_usr, &ctx, 0, 0, 0, 0,
                                 ReclaimPoolCtx::reclaim, &ctx};
        RadicalMemArena a = {nullptr, nullptr};
        const size_t max_sz = std::numeric_limits<size_t>::max();
        size_t r = 999;

        expect(radical_arena_alloc_pool(&a, 0, &pool, &r) == nullptr && r == 999,
               "alloc_pool(0) returns NULL and leaves out_bytes untouched");
        expect(radical_arena_alloc_pool(&a, max_sz, &pool, &r) == nullptr && r == 999,
               "alloc_pool(SIZE_MAX) returns NULL and leaves out_bytes untouched");
        expect(radical_arena_alloc_pool(&a, max_sz - 4094, &pool, &r) == nullptr && r == 999,
               "alloc_pool(SIZE_MAX - 4094) returns NULL and leaves out_bytes untouched");
        expect(radical_arena_alloc_pool(nullptr, 64 * 1024, &pool, &r) == nullptr && r == 999,
               "alloc_pool(NULL arena) returns NULL and leaves out_bytes untouched");
        expect(ctx.phycont_reqs.empty() && ctx.user_reqs.empty() && ctx.reclaim_calls == 0,
               "invalid sizes / NULL arena never invoke pool allocators or reclaim");

        expect(radical_arena_alloc_pool(&a, 64 * 1024, nullptr, &r) == nullptr && r == 999,
               "alloc_pool(small, NULL pool) returns NULL cleanly");
        expect(radical_arena_alloc_pool(&a, RADICAL_ARENA_CHUNK, nullptr, &r) == nullptr && r == 999,
               "alloc_pool(large, NULL pool) returns NULL cleanly");
    }
}

}  // namespace

RADICAL_TEST_MAIN() {
    test_world_stop();
    test_mem_arena();
    test_adaptive_gc_divisor();
    test_pool_oom_reclaim();
    if (failures) {
        std::printf("%d failures\n", failures);
        return 1;
    }
    std::printf("vita_gc: all checks passed\n");
    return 0;
}
