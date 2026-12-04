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

    // Large request (>= 4 MiB) gets its own block without discarding the current chunk's tail.
    void* big = radical_arena_alloc(&arena, RADICAL_ARENA_CHUNK + 1, FakeBlockAlloc::alloc, &ba, &rounded);
    expect(big != nullptr && rounded == RADICAL_ARENA_CHUNK + 4096, "large alloc rounds up and gets own block");
    expect(ba.requests.size() == 2 && ba.requests[1] == RADICAL_ARENA_CHUNK + 4096, "large alloc requested exact size");

    // Consume most of the 4 MiB chunk so only 16 KiB remains, then simulate 4 MiB OOM while 64 KiB still fits.
    void* fill = radical_arena_alloc(&arena, RADICAL_ARENA_CHUNK - 4096 - 8192 - 16384, FakeBlockAlloc::alloc, &ba,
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
}

}  // namespace

int main() {
    test_world_stop();
    test_mem_arena();
    if (failures) {
        std::printf("%d failures\n", failures);
        return 1;
    }
    std::printf("vita_gc: all checks passed\n");
    return 0;
}
