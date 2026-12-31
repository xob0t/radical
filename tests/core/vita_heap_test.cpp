// Exercise the game allocator with a bounded, page-aligned kernel memory provider.
#include "heap.h"

#include <cstdio>
#include <cstdlib>
#include <map>
#include <random>
#include <vector>
#include "test_runner.h"

namespace {
using namespace radical::vita;

void verify(bool condition, const char* expression, int line) {
    if (!condition) {
        std::fprintf(stderr, "Vita heap invariant failed at line %d: %s\n", line, expression);
        std::abort();
    }
}

#define check(test) verify(bool(test), #test, __LINE__)

struct FakeKernel {
    static inline size_t remaining = 320 * MiB;
    static inline size_t max_block = SIZE_MAX;
    static inline size_t min_reserve = emergency_reserve;
    static inline size_t available_calls = 0;
    static inline size_t release_calls = 0;
    static inline size_t drain_on_fail = 0;
    static inline int next_id = 1;
    struct Block { void* base; size_t bytes; };
    static inline std::map<int, Block> blocks;

    static size_t available() {
        ++available_calls;
        return remaining;
    }
    static void* acquire(size_t size, int& uid) {
        check(!(size % 4096) && remaining >= min_reserve && size <= remaining - min_reserve);
        if (size > max_block) {
            if (drain_on_fail) {
                remaining = remaining > drain_on_fail ? remaining - drain_on_fail : 0;
                drain_on_fail = 0;
            }
            return nullptr;
        }
        void* p = ::operator new(size, std::align_val_t(4096));
        remaining -= size;
        uid = next_id++;
        blocks.emplace(uid, Block{p, size});
        return p;
    }
    static void release(int uid, void* base) {
        ++release_calls;
        auto block = blocks.at(uid);
        check(block.base == base);
        ::operator delete(base, std::align_val_t(4096));
        remaining += block.bytes;
        blocks.erase(uid);
    }
};

using NativeHeap = Heap<FakeKernel>;
static_assert(std::is_trivially_destructible<NativeHeap>::value);
constexpr NativeHeap static_heap_check{};

void growth() {
    NativeHeap h;
    std::vector<void*> buffers;
    for (int i = 0; i < 40; ++i) {
        void* p = h.allocate(5 * MiB);
        check(p && h.usable(p) >= 5 * MiB);
        buffers.push_back(p);
    }
    check(h.live() >= 200 * MiB && h.high_water() == h.committed());
    const size_t peak = h.high_water();
    check(!h.allocate(112 * MiB));  // would eat into the emergency reserve (120 MiB left - 12 MiB floor = 108 MiB)
    for (void* ptr : buffers) h.free(ptr);
    check(h.committed() == 0 && h.live() == 0 && h.high_water() == peak);

    // Small objects don't pin the pool of temporary buffers. Idle pool space shouldn't
    // count against optional cache growth, and reusable pool space counts toward headroom.
    auto tiny = h.allocate(64);
    auto temp = h.allocate(256 * 1024);
    check(tiny && temp && FakeKernel::blocks.size() == 2);
    h.free(temp);
    check(h.committed() == 4 * MiB && h.headroom(32 * MiB) > 31 * MiB);
    check(h.headroom(32) == 0 &&
          h.headroom(SIZE_MAX) == (FakeKernel::remaining - user_reserve) + h.reusable_pool_bytes());
    h.free(tiny);

    // An older pool can be returned while allocations in a newer one remain live.
    auto a = h.allocate(MiB);
    auto b = h.allocate(MiB);
    auto c = h.allocate(MiB);
    auto d = h.allocate(MiB);
    check(a && b && c && d && FakeKernel::blocks.size() == 2);
    h.free(b);
    h.free(a);
    check(FakeKernel::blocks.size() == 2);
    h.free(c);
    check(FakeKernel::blocks.size() == 1 && h.usable(d) >= MiB);
    h.shutdown();
    check(FakeKernel::blocks.empty());

    FakeKernel::max_block = MiB;
    a = h.allocate(1024);
    check(a && h.committed() <= MiB);
    h.free(a);
    FakeKernel::max_block = SIZE_MAX;
}

void large_reuses_existing_tlsf_pool() {
    NativeHeap h;
    // Commit a 4 MiB buffers pool, pin it with a small buffer, and leave > 3 MiB free inside it.
    void* pin = h.allocate(64 * 1024);
    void* tmp = h.allocate(1 * MiB);
    check(pin && tmp && FakeKernel::blocks.size() == 1);
    h.free(tmp);
    check(FakeKernel::blocks.size() == 1 && h.committed() == 4 * MiB);

    // Simulate the exact Vita crash state: 45 MiB free kernel RAM (below 48 MiB soft user_reserve)
    // while existing TLSF pools hold plenty of free space, and a 2.39 MiB (2,510,440 B) mesh buffer
    // is requested. It must reuse the existing TLSF pool with ZERO new kernel blocks.
    const size_t saved_remaining = FakeKernel::remaining;
    FakeKernel::remaining = 45 * MiB;
    check(h.growth_room() == 0 && h.headroom(192 * MiB) == 0);
    constexpr size_t kMeshBytes = 2510440;
    auto* mesh = static_cast<unsigned char*>(h.allocate(kMeshBytes));
    check(mesh && h.usable(mesh) >= kMeshBytes);
    check(FakeKernel::blocks.size() == 1 && FakeKernel::remaining == 45 * MiB);
    mesh[0] = 0x5a;
    mesh[kMeshBytes - 1] = 0xa5;
    h.free(mesh);
    check(FakeKernel::blocks.size() == 1);  // pin still holds the pool
    h.free(pin);
    check(FakeKernel::blocks.empty() && h.committed() == 0 && h.live() == 0);
    FakeKernel::remaining = saved_remaining;
}

void emergency_reserve_and_oom_recovery() {
    NativeHeap h;
    const size_t saved_remaining = FakeKernel::remaining;

    // 1. Cross-class pool reuse before crossing soft_reserve: a small pool with > 3 MiB free
    //    satisfies a 2.39 MiB request without dipping into the kernel below soft_reserve.
    void* small_pin = h.allocate(64);
    check(small_pin && FakeKernel::blocks.size() == 1);
    FakeKernel::remaining = 45 * MiB;
    check(h.growth_room() == 0 && h.headroom(192 * MiB) == 0);
    constexpr size_t kMeshBytes = 2510440;
    void* borrowed = h.allocate(kMeshBytes);
    check(borrowed && h.usable(borrowed) >= kMeshBytes);
    check(FakeKernel::blocks.size() == 1 && FakeKernel::remaining == 45 * MiB);
    h.free(borrowed);
    h.free(small_pin);
    check(FakeKernel::blocks.empty());

    // 2. When no existing pool fits and kernel free is 45 MiB (< 48 MiB soft reserve, > 12 MiB
    //    emergency floor), optional headroom() is 0 (caches back off), while mandatory allocate()
    //    succeeds via the emergency reserve instead of crashing with 45 MiB free!
    FakeKernel::remaining = 45 * MiB;
    check(h.headroom(192 * MiB) == 0 && h.emergency_growth_room() == 45 * MiB - emergency_reserve);
    void* large_emerg = h.allocate(kMeshBytes);
    check(large_emerg && h.usable(large_emerg) >= kMeshBytes && FakeKernel::blocks.size() == 1);
    void* small_emerg = h.allocate(128);
    check(small_emerg && FakeKernel::blocks.size() == 2);
    // Emergency pool is capped at 1 MiB (not a full 4 MiB pool) to conserve emergency kernel RAM.
    check(h.committed() < kMeshBytes + 2 * MiB);
    h.free(large_emerg);
    h.free(small_emerg);
    check(FakeKernel::blocks.empty() && FakeKernel::remaining == 45 * MiB);

    // 3. Hard emergency floor is strictly respected; freeing a cached block allows an OOM retry
    //    (modeling on_new_failed() dropping caches) to immediately succeed.
    FakeKernel::remaining = emergency_reserve + 4 * MiB;
    void* cache_buf = h.allocate(1 * MiB);  // commits a 1 MiB emergency pool (3 MiB above floor left)
    check(cache_buf && FakeKernel::blocks.size() == 1);
    void* too_big = h.allocate(3500 * 1024);  // needs > 3 MiB: fails at emergency floor
    check(!too_big);
    // Simulated on_new_failed(): dropping cache_buf releases its empty pool back to the kernel.
    h.free(cache_buf);
    check(FakeKernel::blocks.empty() && FakeKernel::remaining == emergency_reserve + 4 * MiB);
    void* retry_ok = h.allocate(3500 * 1024);
    check(retry_ok && h.usable(retry_ok) >= 3500 * 1024);
    h.free(retry_ok);
    check(FakeKernel::blocks.empty());

    // 4. Configurable soft & hard reserves (hard clamps to soft when soft < hard).
    h.set_soft_reserve(24 * MiB);
    h.set_hard_reserve(8 * MiB);
    FakeKernel::min_reserve = 8 * MiB;
    FakeKernel::remaining = 30 * MiB;
    check(h.soft_reserve() == 24 * MiB && h.hard_reserve() == 8 * MiB);
    check(h.growth_room() == 6 * MiB && h.headroom(192 * MiB) == 6 * MiB);
    FakeKernel::remaining = 8 * MiB;
    check(!h.allocate(1));
    h.set_soft_reserve(6 * MiB);
    check(h.hard_reserve() == 6 * MiB);

    FakeKernel::min_reserve = emergency_reserve;
    FakeKernel::remaining = saved_remaining;
}

void semantics() {
    NativeHeap h;
    check(!h.allocate(SIZE_MAX) && !h.calloc(SIZE_MAX / 2 + 1, 2));
    check(!h.allocate(1, 3) && !h.allocate(1, SIZE_MAX));
    h.free(nullptr);
    check(!h.usable(nullptr));
    for (size_t align = 1; align <= 65536; align *= 2) {
        void* p = h.allocate(31, align);
        check(p && uintptr_t(p) % align == 0 && h.usable(p) >= 31);
        h.free(p);
    }
    void* zero = h.allocate(0);
    check(zero && h.usable(zero));
    h.free(zero);

    auto p = static_cast<unsigned char*>(h.calloc(256, 4));
    check(p && !p[0] && !p[1023]);
    std::memset(p, 0xab, 1024);
    check(!h.resize(p, SIZE_MAX) && p[0] == 0xab && p[1023] == 0xab);
    p = static_cast<unsigned char*>(h.resize(p, 3 * MiB));
    check(p && p[0] == 0xab && p[1023] == 0xab);
    p = static_cast<unsigned char*>(h.resize(p, 32));
    check(p && p[31] == 0xab && !h.resize(p, 0));
    check(!h.live() && !h.committed());
    FakeKernel::remaining = emergency_reserve;
    check(!h.allocate(1));
    FakeKernel::remaining = 0;
    check(!h.allocate(1));
    FakeKernel::remaining = 320 * MiB;
}

void churn() {
    NativeHeap h;
    std::mt19937 rng(123);
    struct Slot { unsigned char* ptr; size_t size; };
    Slot slots[512]{};
    for (int i = 0; i < 50000; ++i) {
        const size_t id = rng() % 512;
        auto& slot = slots[id];
        const auto tag = static_cast<unsigned char>(id);
        if (slot.ptr) {
            check(slot.ptr[0] == tag && slot.ptr[slot.size - 1] == tag);
            if (rng() % 2) {
                h.free(slot.ptr);
                slot = {};
                continue;
            }
        }
        const size_t n = 1 + rng() % 65536;
        auto p = static_cast<unsigned char*>(h.resize(slot.ptr, n));
        check(p && !(uintptr_t(p) % alignof(std::max_align_t)) && h.usable(p) >= n);
        if (slot.ptr) check(p[0] == tag);
        p[0] = p[n - 1] = tag;
        slot = {p, n};
        check(h.live() <= h.committed());
    }
    for (auto s : slots) h.free(s.ptr);
    check(!h.live() && !h.committed() && FakeKernel::blocks.empty());
}
}  // namespace

void headroom_reusable_pools_and_late_vita_state() {
    NativeHeap h;
    const size_t saved_remaining = FakeKernel::remaining;

    // 1. Large non-pooled allocations add equally to committed() and live(), so they contribute
    //    zero reusable TLSF pool space.
    void* big = h.allocate(5 * MiB);
    check(big && h.committed() == h.live() && h.reusable_pool_bytes() == 0);
    h.free(big);
    check(h.committed() == 0 && h.live() == 0);

    // 2. Late-session Vita state: ~152 MiB committed across 4 MiB TLSF pools with ~100 MiB live
    //    and ~52 MiB idle inside existing pools, 74 MiB free kernel RAM (26 MiB above soft_reserve),
    //    192 MiB soft budget. Headroom must include reusable TLSF pool space and 8 x 1 MiB chunks
    //    (BlockCache's 8 MiB scene-load arena) must reuse existing pools with ZERO kernel allocs.
    std::vector<void*> pins;
    std::vector<void*> temps;
    constexpr int kPools = 38;  // 38 * 4 MiB = 152 MiB committed
    for (int i = 0; i < kPools; ++i) {
        // 2.6 MiB pinned + 1.1 MiB temporary per 4 MiB buffers pool -> forces a fresh 4 MiB pool
        // each iteration, then freeing temps leaves ~1.3+ MiB free in every pool (~52 MiB idle total).
        void* p1 = h.allocate(1300 * 1024);
        void* p2 = h.allocate(1300 * 1024);
        void* t = h.allocate(1100 * 1024);
        check(p1 && p2 && t);
        pins.push_back(p1);
        pins.push_back(p2);
        temps.push_back(t);
    }
    for (void* t : temps) h.free(t);
    temps.clear();

    const size_t committed_late = h.committed();
    const size_t live_late = h.live();
    check(committed_late >= 150 * MiB && live_late >= 95 * MiB && live_late <= 105 * MiB);
    check(committed_late - live_late >= 48 * MiB);

    FakeKernel::remaining = 74 * MiB;
    const size_t growth = h.growth_room();
    const size_t reusable = h.reusable_pool_bytes();
    check(growth == 26 * MiB);
    check(reusable >= 36 * MiB && reusable <= committed_late - live_late);
    const size_t hr = h.headroom(192 * MiB);
    check(hr == growth + reusable && hr >= 62 * MiB && hr <= 192 * MiB - live_late);

    // Budget cap is strictly respected even when growth + reusable exceeds budget - live.
    check(h.headroom(live_late + 10 * MiB) == 10 * MiB);
    check(h.headroom(live_late) == 0);

    // 8 x 1 MiB pool-eligible chunks fit directly in existing TLSF pools with zero kernel growth.
    const size_t blocks_before = FakeKernel::blocks.size();
    std::vector<void*> chunks;
    for (int i = 0; i < 8; ++i) {
        void* c = h.allocate(1 * MiB);
        check(c && h.usable(c) >= 1 * MiB);
        chunks.push_back(c);
    }
    check(FakeKernel::blocks.size() == blocks_before && FakeKernel::remaining == 74 * MiB);
    for (void* c : chunks) h.free(c);

    // When kernel free drops to or below soft_reserve (45 MiB < 48 MiB), headroom() MUST return 0
    // even when ~50 MiB is idle across committed TLSF pools, so optional caches back off and evict
    // instead of risking fragmented or non-poolable fallbacks into the emergency reserve.
    FakeKernel::remaining = 45 * MiB;
    check(h.growth_room() == 0 && h.reusable_pool_bytes() >= 36 * MiB && h.headroom(192 * MiB) == 0);
    FakeKernel::remaining = user_reserve;
    check(h.growth_room() == 0 && h.headroom(192 * MiB) == 0);
    // Just above soft_reserve (49 MiB -> 1 MiB growth_room), reusable pool space is active again.
    FakeKernel::remaining = user_reserve + 1 * MiB;
    check(h.growth_room() == 1 * MiB && h.headroom(192 * MiB) == 1 * MiB + h.reusable_pool_bytes());
    check(h.headroom(live_late + 8 * MiB) == 8 * MiB);

    // At or below hard_reserve (12 MiB), headroom() also reports 0.
    FakeKernel::remaining = emergency_reserve;
    check(h.headroom(192 * MiB) == 0);

    for (void* p : pins) h.free(p);
    check(h.committed() == 0 && h.live() == 0 && FakeKernel::blocks.empty());
    FakeKernel::remaining = saved_remaining;
}

void soft_alloc_and_soft_headroom() {
    NativeHeap h;
    const size_t saved_remaining = FakeKernel::remaining;

    // 1. Reproduce PlagueRootLevel #8 state: ~188 MiB committed, ~98 MiB live, ~90 MiB idle
    //    across 4 MiB TLSF pools, kernel free = 47 MiB (< 48 MiB soft_reserve, > 12 MiB hard_reserve).
    std::vector<void*> pins;
    std::vector<void*> temps;
    constexpr int kPools = 47;  // 47 * 4 MiB = 188 MiB committed
    for (int i = 0; i < kPools; ++i) {
        // ~2.0 MiB pinned + ~1.7 MiB temporary per 4 MiB buffers pool -> forces a fresh 4 MiB pool
        // each iteration, then freeing temps leaves ~1.9 MiB free in every pool (~90 MiB idle total).
        void* p1 = h.allocate(1024 * 1024);
        void* p2 = h.allocate(1024 * 1024);
        void* t = h.allocate(1700 * 1024);
        check(p1 && p2 && t);
        pins.push_back(p1);
        pins.push_back(p2);
        temps.push_back(t);
    }
    for (void* t : temps) h.free(t);
    temps.clear();

    const size_t committed_late = h.committed();
    const size_t live_late = h.live();
    check(committed_late == 47 * 4 * MiB);
    check(live_late >= 92 * MiB && live_late <= 104 * MiB);
    check(committed_late - live_late >= 84 * MiB);

    // At 47 MiB (< 48 MiB soft_reserve): headroom() returns 0 for plain-malloc callers, while
    // soft_headroom() exposes reusable TLSF pool space (~65+ MiB) for allocate_soft() callers.
    FakeKernel::remaining = 47 * MiB;
    const size_t blocks_at_47 = FakeKernel::blocks.size();
    check(h.growth_room() == 0 && h.headroom(192 * MiB) == 0);
    const size_t sh_47 = h.soft_headroom(192 * MiB);
    const size_t expected_sh = std::min(192 * MiB - live_late, h.reusable_pool_bytes());
    check(sh_47 == expected_sh && sh_47 >= 60 * MiB);

    // At 48 MiB (== soft_reserve): same behavior (headroom == 0, soft_headroom == reusable).
    FakeKernel::remaining = user_reserve;
    check(h.headroom(192 * MiB) == 0 && h.soft_headroom(192 * MiB) == expected_sh);

    // At 49 MiB (> soft_reserve): headroom() and soft_headroom() match exactly.
    FakeKernel::remaining = user_reserve + 1 * MiB;
    const size_t expected_49 = std::min(192 * MiB - live_late, 1 * MiB + h.reusable_pool_bytes());
    check(h.headroom(192 * MiB) == expected_49 && h.soft_headroom(192 * MiB) == expected_49);

    // At 12 MiB (== hard_reserve): both return 0. At live >= budget: both return 0.
    FakeKernel::remaining = emergency_reserve;
    check(h.headroom(192 * MiB) == 0 && h.soft_headroom(192 * MiB) == 0);
    FakeKernel::remaining = 47 * MiB;
    check(h.soft_headroom(live_late) == 0 && h.soft_headroom(live_late - 1) == 0);

    // 2. allocate_soft() at 47 MiB succeeds for 8 x 1 MiB chunks out of existing idle TLSF pools
    //    with ZERO kernel allocations (committed() and FakeKernel::remaining completely unchanged).
    std::vector<void*> soft_chunks;
    for (int i = 0; i < 8; ++i) {
        void* c = h.allocate_soft(1 * MiB);
        check(c && h.usable(c) >= 1 * MiB);
        soft_chunks.push_back(c);
    }
    check(FakeKernel::blocks.size() == blocks_at_47 && h.committed() == committed_late &&
          FakeKernel::remaining == 47 * MiB);
    // Cross-class reuse (small request borrowing from idle buffers pool) also works below soft_reserve.
    void* soft_small = h.allocate_soft(256);
    check(soft_small && FakeKernel::blocks.size() == blocks_at_47 && FakeKernel::remaining == 47 * MiB);
    h.free(soft_small);
    for (void* c : soft_chunks) h.free(c);
    soft_chunks.clear();

    // 3. allocate_soft() at 47 MiB / 45 MiB REFUSES non-poolable >= 4 MiB requests with ZERO kernel
    //    allocations (emergency reserve strictly untouched), whereas mandatory allocate() succeeds.
    FakeKernel::remaining = 45 * MiB;
    check(!h.allocate_soft(4 * MiB));
    check(!h.allocate_soft(5 * MiB));
    check(FakeKernel::blocks.size() == blocks_at_47 && FakeKernel::remaining == 45 * MiB);

    for (void* p : pins) h.free(p);
    pins.clear();
    check(h.committed() == 0 && h.live() == 0 && FakeKernel::blocks.empty());

    // 4. Fragmented TLSF pools at 47 MiB where 1 MiB cannot fit: allocate_soft(1 MiB) returns nullptr
    //    with ZERO kernel emergency allocations, leaving FakeKernel::remaining untouched.
    std::vector<void*> frag_pins;
    for (int i = 0; i < 10; ++i) {
        // Fill ~3.1 MiB in each 4 MiB pool, leaving ~0.85 MiB free per pool (< 1 MiB).
        void* a = h.allocate(1600 * 1024);
        void* b = h.allocate(1600 * 1024);
        check(a && b);
        frag_pins.push_back(a);
        frag_pins.push_back(b);
    }
    FakeKernel::remaining = 47 * MiB;
    const size_t frag_blocks = FakeKernel::blocks.size();
    check(h.reusable_pool_bytes() > 5 * MiB && h.soft_headroom(192 * MiB) > 5 * MiB);
    check(!h.allocate_soft(1 * MiB));
    check(FakeKernel::blocks.size() == frag_blocks && FakeKernel::remaining == 47 * MiB);
    for (void* p : frag_pins) h.free(p);
    frag_pins.clear();
    check(FakeKernel::blocks.empty());

    // 5. Normal kernel growth via allocate_soft() stops strictly at soft_reserve (48 MiB).
    FakeKernel::remaining = user_reserve + 6 * MiB;
    void* g1 = h.allocate_soft(1 * MiB);  // acquires one 4 MiB pool (2 MiB above soft_reserve left)
    check(g1 && FakeKernel::remaining == user_reserve + 2 * MiB);
    void* g2 = h.allocate_soft(1 * MiB);  // fits in same 4 MiB pool
    void* g3 = h.allocate_soft(1 * MiB);  // fits in same 4 MiB pool
    check(g2 && g3 && FakeKernel::remaining == user_reserve + 2 * MiB);
    // Next 1 MiB needs a new pool: 4 MiB > 2 MiB above soft_reserve, falls back to minimum (~1.125 MiB)
    // which fits inside the remaining 2 MiB above soft_reserve without crossing soft_reserve.
    void* g4 = h.allocate_soft(1 * MiB);
    check(g4 && FakeKernel::remaining >= user_reserve);
    // Now < 1 MiB remains above soft_reserve: another 1 MiB MUST fail without crossing soft_reserve!
    check(!h.allocate_soft(1 * MiB));
    check(FakeKernel::remaining >= user_reserve);
    h.free(g1);
    h.free(g2);
    h.free(g3);
    h.free(g4);
    check(FakeKernel::blocks.empty());

    FakeKernel::remaining = saved_remaining;
}

void oldest_first_pool_packing_and_tail_rollback() {
    NativeHeap h;
    const size_t saved_remaining = FakeKernel::remaining;

    // 1. Direct oldest-first invariant: after Pool 0 has space freed while Pool 1 is a newer spike
    //    pool, a subsequent long-lived allocation MUST pack into Pool 0 so freeing the spike in
    //    Pool 1 releases Pool 1 back to the kernel immediately.
    void* p0_keep = h.allocate(1 * MiB);
    void* p0_temp = h.allocate(2 * MiB);
    void* p1_spike = h.allocate(1 * MiB);  // forces Pool 1 at tail
    check(p0_keep && p0_temp && p1_spike && FakeKernel::blocks.size() == 2);
    h.free(p0_temp);  // leaves > 2 MiB free in Pool 0
    void* persistent = h.allocate(1 * MiB);  // must pack into Pool 0 (oldest), NOT Pool 1 (tail)
    check(persistent && FakeKernel::blocks.size() == 2);
    h.free(p1_spike);
    check(FakeKernel::blocks.size() == 1 && h.committed() == 4 * MiB);
    h.free(persistent);
    h.free(p0_keep);
    check(FakeKernel::blocks.empty());

    // 2. 20-cycle scene-reload + temporary-spike workload: permanent boot objects + per-scene
    //    objects + temporary 8 MiB spike + small persistent trickle. Oldest-first packing keeps
    //    temporary tail pools clean so committed() returns to baseline each cycle instead of ratcheting.
    std::vector<void*> boot_pins;
    for (int i = 0; i < 64; ++i) {
        void* s = h.allocate(128 * 1024);  // 8 MiB buffers
        void* t = h.allocate(4096);        // 256 KiB small
        check(s && t);
        boot_pins.push_back(s);
        boot_pins.push_back(t);
    }
    std::vector<void*> long_lived_trickle;
    size_t committed_after_cycle1 = 0;
    for (int cycle = 0; cycle < 20; ++cycle) {
        std::vector<void*> scene_objs;
        for (int i = 0; i < 16; ++i) {
            scene_objs.push_back(h.allocate(512 * 1024));  // 8 MiB scene buffers
            scene_objs.push_back(h.allocate(4096));        // small scene objects
        }
        // Temporary 8 MiB spike (e.g., transient scene-load / BlockCache / decode burst).
        std::vector<void*> spike;
        for (int i = 0; i < 8; ++i) spike.push_back(h.allocate(1 * MiB));
        for (void* s : spike) check(s);
        // Free scene objects first, then allocate a small persistent object (simulating a cache/log
        // entry created right after a spike), then free the spike. With head-prepend + move-to-front,
        // the persistent object landed in the newest spike pool and pinned it forever!
        for (void* o : scene_objs) h.free(o);
        void* sticky = h.allocate(64 * 1024);
        check(sticky);
        long_lived_trickle.push_back(sticky);
        for (void* s : spike) h.free(s);

        if (cycle == 0) committed_after_cycle1 = h.committed();
    }
    // 20 * 64 KiB = 1.25 MiB of sticky growth: committed() must stay within +4 MiB of cycle 1
    // (NOT ratchet by 20 * 4 MiB = 80 MiB of pinned spike pools!).
    check(h.committed() <= committed_after_cycle1 + 4 * MiB);
    for (void* p : long_lived_trickle) h.free(p);
    for (void* p : boot_pins) h.free(p);
    check(h.committed() == 0 && h.live() == 0 && FakeKernel::blocks.empty());

    // 3. Tail-append fallback and failure preserve the existing head pool intact.
    //    Allocate two < 2 MiB buffers to fill ~3 MiB of Pool 0 (a 4 MiB buffers pool), so the
    //    next 1 MiB request must append a new pool at the tail of `buffers`.
    auto* head_pin1 = static_cast<unsigned char*>(h.allocate(1600 * 1024));
    auto* head_pin2 = static_cast<unsigned char*>(h.allocate(1600 * 1024));
    check(head_pin1 && head_pin2 && FakeKernel::blocks.size() == 1 && h.committed() == 4 * MiB);
    std::memset(head_pin1, 0x3c, 4096);
    std::memset(head_pin2, 0x5d, 4096);

    // Force acquire(4 MiB) to fail and acquire(minimum) to succeed at the tail.
    FakeKernel::max_block = 1500 * 1024;
    auto* tail_buf = static_cast<unsigned char*>(h.allocate(1 * MiB));
    check(tail_buf && FakeKernel::blocks.size() == 2);
    std::memset(tail_buf, 0x7e, 4096);

    // Force both acquire(target) and acquire(minimum) to fail: head & tail pools stay untouched.
    FakeKernel::max_block = 32 * 1024;
    const size_t committed_before_fail = h.committed();
    check(!h.allocate(1 * MiB));
    check(FakeKernel::blocks.size() == 2 && h.committed() == committed_before_fail);
    check(head_pin1[0] == 0x3c && head_pin1[4095] == 0x3c);
    check(head_pin2[0] == 0x5d && head_pin2[4095] == 0x5d);
    check(tail_buf[0] == 0x7e && tail_buf[4095] == 0x7e);

    h.free(tail_buf);
    check(FakeKernel::blocks.size() == 1 && h.committed() == 4 * MiB);
    check(head_pin1[0] == 0x3c && head_pin1[4095] == 0x3c);
    check(head_pin2[0] == 0x5d && head_pin2[4095] == 0x5d);
    h.free(head_pin1);
    h.free(head_pin2);
    check(FakeKernel::blocks.empty() && h.committed() == 0 && h.live() == 0);

    FakeKernel::max_block = SIZE_MAX;
    FakeKernel::remaining = saved_remaining;
}

void min_failed_skip_and_single_available_read() {
    NativeHeap h;
    const size_t saved_remaining = FakeKernel::remaining;

    // 1. Monotonicity: after a 1 MiB request fails in Pool 0 (latching min_failed ~1 MiB) and
    //    spills to Pool 1, a smaller 256 KiB request still packs into Pool 0 instead of Pool 1.
    void* p0_a = h.allocate(1600 * 1024);
    void* p0_b = h.allocate(1600 * 1024);
    check(p0_a && p0_b && FakeKernel::blocks.size() == 1);
    void* p1_big = h.allocate(1 * MiB);  // fails in Pool 0 (latches min_failed), allocates Pool 1
    check(p1_big && FakeKernel::blocks.size() == 2);
    void* p0_small = h.allocate(256 * 1024);  // smaller than min_failed: must still fit in Pool 0
    check(p0_small && FakeKernel::blocks.size() == 2);
    h.free(p1_big);  // Pool 1 must release immediately, proving p0_small landed in Pool 0
    check(FakeKernel::blocks.size() == 1 && h.committed() == 4 * MiB);

    // 2. Freeing in Pool 0 resets min_failed so a previously failed 1 MiB request now re-packs
    //    into Pool 0 rather than spilling to a new pool.
    void* p1_spill = h.allocate(1 * MiB);  // latches Pool 0 min_failed again
    check(p1_spill && FakeKernel::blocks.size() == 2);
    h.free(p0_b);  // resets Pool 0 min_failed and opens > 1.5 MiB in Pool 0
    void* p0_repacked = h.allocate(1 * MiB);  // must pack into Pool 0 (oldest), not Pool 1
    check(p0_repacked && FakeKernel::blocks.size() == 2);
    h.free(p1_spill);  // Pool 1 must release immediately, proving p0_repacked landed in Pool 0
    check(FakeKernel::blocks.size() == 1 && h.committed() == 4 * MiB);
    h.free(p0_repacked);
    h.free(p0_small);
    h.free(p0_a);
    check(FakeKernel::blocks.empty());

    // 3. Over-aligned failure must NOT poison default-aligned allocations of the same size.
    //    Fill Pool 0 with 68 KiB blocks until one spills to Pool 1, free the spilled block and
    //    free one interior 68 KiB block in Pool 0: Pool 0 now has a ~68 KiB hole that cannot fit
    //    a 4096-byte aligned 64 KiB request (needs > 68 KiB for alignment+gap), but CAN fit a
    //    default-aligned 64 KiB request.
    std::vector<void*> slabs;
    while (FakeKernel::blocks.size() < 2) {
        void* s = h.allocate(68 * 1024);
        check(s);
        slabs.push_back(s);
    }
    h.free(slabs.back());  // drop Pool 1
    slabs.pop_back();
    check(FakeKernel::blocks.size() == 1 && slabs.size() >= 10);
    h.free(slabs[slabs.size() / 2]);  // open one 64 KiB hole in Pool 0
    slabs[slabs.size() / 2] = nullptr;

    void* over_aligned = h.allocate(64 * 1024, 4096);  // fails in Pool 0, spills to Pool 1
    check(over_aligned && uintptr_t(over_aligned) % 4096 == 0 && FakeKernel::blocks.size() == 2);
    void* default_aligned = h.allocate(64 * 1024);  // must NOT be skipped; fits Pool 0's 64 KiB hole
    check(default_aligned && FakeKernel::blocks.size() == 2);
    h.free(over_aligned);  // Pool 1 must release immediately, proving default_aligned landed in Pool 0
    check(FakeKernel::blocks.size() == 1 && h.committed() == 4 * MiB);
    h.free(default_aligned);
    for (void* s : slabs) h.free(s);
    check(FakeKernel::blocks.empty());

    // 4. soft_headroom() reads Backend::available() at most once (0 times when live >= budget).
    void* pin = h.allocate(1 * MiB);
    check(pin && FakeKernel::blocks.size() == 1);
    for (size_t rem : {47 * MiB, user_reserve, user_reserve + 1 * MiB, emergency_reserve}) {
        FakeKernel::remaining = rem;
        FakeKernel::available_calls = 0;
        const size_t sh = h.soft_headroom(192 * MiB);
        check(FakeKernel::available_calls == 1);
        check((rem <= emergency_reserve) ? (sh == 0) : (sh > 0));
    }
    FakeKernel::remaining = 47 * MiB;
    FakeKernel::available_calls = 0;
    check(h.soft_headroom(h.live()) == 0 && FakeKernel::available_calls == 0);
    h.free(pin);
    check(FakeKernel::blocks.empty());

    FakeKernel::remaining = saved_remaining;
}

void region_index_and_overflow_fallback() {
    NativeHeap h;
    const size_t saved_remaining = FakeKernel::remaining;

    // Exceed index_capacity with a mix of small pools, buffers pools, and over-aligned large blocks
    // so both the sorted flat index and the linked-list overflow fallback are exercised together.
    struct Entry {
        unsigned char* ptr;
        size_t size;
        unsigned char tag;
    };
    std::vector<Entry> entries;

    // 1. Create a few small and buffers pools first.
    for (int i = 0; i < 4; ++i) {
        auto* s = static_cast<unsigned char*>(h.allocate(128));
        auto* b = static_cast<unsigned char*>(h.allocate(1800 * 1024));  // ~2 per 4 MiB buffers pool
        check(s && b);
        const auto tag_s = static_cast<unsigned char>(0x10 + i);
        const auto tag_b = static_cast<unsigned char>(0x40 + i);
        s[0] = s[127] = tag_s;
        b[0] = b[1800 * 1024 - 1] = tag_b;
        entries.push_back({s, 128, tag_s});
        entries.push_back({b, 1800 * 1024, tag_b});
    }
    const size_t pool_blocks = FakeKernel::blocks.size();
    check(pool_blocks >= 3 && h.indexed_regions() == pool_blocks && h.overflow_regions() == 0);

    // 2. Allocate enough 8 KiB-aligned large regions to saturate the flat index and push 64 regions
    //    into the overflow linked-list fallback (each block is 16 KiB -> ~5 MiB total).
    constexpr size_t kOverflow = 64;
    const size_t large_to_alloc = NativeHeap::index_capacity - pool_blocks + kOverflow;
    for (size_t i = 0; i < large_to_alloc; ++i) {
        auto* p = static_cast<unsigned char*>(h.allocate(4096, 8192));
        check(p && uintptr_t(p) % 8192 == 0);
        const auto tag = static_cast<unsigned char>(0x80 + (i & 0x7f));
        p[0] = p[4095] = tag;
        entries.push_back({p, 4096, tag});
    }
    check(h.indexed_regions() == NativeHeap::index_capacity);
    check(h.overflow_regions() == kOverflow);
    check(FakeKernel::blocks.size() == NativeHeap::index_capacity + kOverflow);

    // Verify owner lookup (usable) and payload integrity across every indexed and overflowed region.
    for (const auto& e : entries) {
        check(h.usable(e.ptr) >= e.size);
        check(e.ptr[0] == e.tag && e.ptr[e.size - 1] == e.tag);
    }

    // 3. Free half of the indexed large regions, leaving overflowed regions still live, then allocate
    //    new regions into the vacated index slots and resize both indexed and overflowed entries.
    size_t freed_indexed = 0;
    for (size_t i = 8; i < 8 + (NativeHeap::index_capacity - pool_blocks); i += 2) {
        h.free(entries[i].ptr);
        entries[i].ptr = nullptr;
        ++freed_indexed;
    }
    check(h.indexed_regions() == NativeHeap::index_capacity - freed_indexed);
    check(h.overflow_regions() == kOverflow);

    // Refill 16 index slots while overflowed regions remain in fallback.
    for (size_t i = 0; i < 16; ++i) {
        auto* p = static_cast<unsigned char*>(h.allocate(4096, 8192));
        check(p && uintptr_t(p) % 8192 == 0);
        const auto tag = static_cast<unsigned char>(0x20 + i);
        p[0] = p[4095] = tag;
        entries.push_back({p, 4096, tag});
    }
    check(h.indexed_regions() == NativeHeap::index_capacity - freed_indexed + 16);
    check(h.overflow_regions() == kOverflow);

    // Resize one overflowed entry into a smaller pooled allocation (frees its overflowed large block).
    const size_t overflow_idx = 8 + (NativeHeap::index_capacity - pool_blocks) + 5;
    check(entries[overflow_idx].ptr != nullptr);
    const unsigned char overflow_tag = entries[overflow_idx].tag;
    auto* moved = static_cast<unsigned char*>(h.resize(entries[overflow_idx].ptr, 256));
    check(moved && moved[0] == overflow_tag && h.usable(moved) >= 256);
    moved[255] = overflow_tag;
    entries[overflow_idx] = {moved, 256, overflow_tag};
    check(h.overflow_regions() == kOverflow - 1);

    // Verify all remaining entries (indexed + overflowed + pools) and free in reverse order.
    for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
        if (!it->ptr) continue;
        check(h.usable(it->ptr) >= it->size);
        check(it->ptr[0] == it->tag && it->ptr[it->size - 1] == it->tag);
        h.free(it->ptr);
    }
    check(h.indexed_regions() == 0 && h.overflow_regions() == 0);
    check(h.committed() == 0 && h.live() == 0 && FakeKernel::blocks.empty());
    FakeKernel::remaining = saved_remaining;
}

void detached_release_outside_lock() {
    NativeHeap h;
    const size_t saved_remaining = FakeKernel::remaining;

    // 1. free_detached(nullptr) is a no-op with zero backend release calls.
    FakeKernel::release_calls = 0;
    auto rel = h.free_detached(nullptr);
    check(!rel && FakeKernel::release_calls == 0);

    // 2. Pooled allocation: freeing while another allocation pins the pool returns empty ReleasedBlock;
    //    freeing the final allocation detaches the pool WITHOUT calling Backend::release().
    void* a = h.allocate(128);
    void* b = h.allocate(128);
    check(a && b && FakeKernel::blocks.size() == 1);
    const int pool_uid = FakeKernel::blocks.begin()->first;
    void* const pool_base = FakeKernel::blocks.begin()->second.base;

    FakeKernel::release_calls = 0;
    rel = h.free_detached(a);
    check(!rel && FakeKernel::release_calls == 0 && FakeKernel::blocks.size() == 1);
    check(h.committed() == 4 * MiB && h.live() > 0 && h.indexed_regions() == 1);

    rel = h.free_detached(b);
    check(bool(rel) && rel.uid == pool_uid && rel.base == pool_base);
    check(FakeKernel::release_calls == 0);  // Backend::release must NOT run inside free_detached!
    check(FakeKernel::blocks.size() == 1);  // Kernel still owns the block until caller releases it.
    check(h.committed() == 0 && h.live() == 0 && h.indexed_regions() == 0);
    FakeKernel::release(rel.uid, rel.base);
    check(FakeKernel::release_calls == 1 && FakeKernel::blocks.empty());

    // 3. Large (non-pooled) allocation: free_detached returns exact uid/base without releasing.
    void* big = h.allocate(5 * MiB);
    check(big && FakeKernel::blocks.size() == 1);
    const int big_uid = FakeKernel::blocks.begin()->first;
    void* const big_base = FakeKernel::blocks.begin()->second.base;

    FakeKernel::release_calls = 0;
    rel = h.free_detached(big);
    check(bool(rel) && rel.uid == big_uid && rel.base == big_base);
    check(FakeKernel::release_calls == 0 && FakeKernel::blocks.size() == 1);
    check(h.committed() == 0 && h.live() == 0);
    FakeKernel::release(rel.uid, rel.base);
    check(FakeKernel::release_calls == 1 && FakeKernel::blocks.empty());

    // 4. resize_detached:
    //    - growing sole pooled alloc into a large block detaches the empty 4 MiB pool;
    //    - in-place keep returns empty ReleasedBlock;
    //    - shrinking large block into a pool detaches the large block;
    //    - resize to 0 detaches the pool and returns nullptr.
    auto* p = static_cast<unsigned char*>(h.allocate(256));
    check(p && FakeKernel::blocks.size() == 1);
    std::memset(p, 0xcd, 256);
    const int first_pool_uid = FakeKernel::blocks.begin()->first;
    void* const first_pool_base = FakeKernel::blocks.begin()->second.base;

    FakeKernel::release_calls = 0;
    NativeHeap::ReleasedBlock resize_rel;
    auto* grown = static_cast<unsigned char*>(h.resize_detached(p, 5 * MiB, resize_rel));
    check(grown && grown[0] == 0xcd && grown[255] == 0xcd);
    check(bool(resize_rel) && resize_rel.uid == first_pool_uid && resize_rel.base == first_pool_base);
    check(FakeKernel::release_calls == 0 && FakeKernel::blocks.size() == 2);
    FakeKernel::release(resize_rel.uid, resize_rel.base);
    check(FakeKernel::release_calls == 1 && FakeKernel::blocks.size() == 1);

    const int grown_uid = FakeKernel::blocks.begin()->first;
    void* const grown_base = FakeKernel::blocks.begin()->second.base;
    // In-place keep (within (old/2, old]).
    void* same = h.resize_detached(grown, 4 * MiB, resize_rel);
    check(same == grown && !resize_rel && FakeKernel::release_calls == 1);

    // Shrink large block into a small pool: detaches large block without calling Backend::release.
    auto* shrunk = static_cast<unsigned char*>(h.resize_detached(grown, 64, resize_rel));
    check(shrunk && shrunk[0] == 0xcd && shrunk[63] == 0xcd);
    check(bool(resize_rel) && resize_rel.uid == grown_uid && resize_rel.base == grown_base);
    check(FakeKernel::release_calls == 1 && FakeKernel::blocks.size() == 2);
    FakeKernel::release(resize_rel.uid, resize_rel.base);
    check(FakeKernel::release_calls == 2 && FakeKernel::blocks.size() == 1);

    // Resize to 0 detaches the remaining pool without calling Backend::release.
    const int shrunk_pool_uid = FakeKernel::blocks.begin()->first;
    void* const shrunk_pool_base = FakeKernel::blocks.begin()->second.base;
    void* zeroed = h.resize_detached(shrunk, 0, resize_rel);
    check(!zeroed && bool(resize_rel) && resize_rel.uid == shrunk_pool_uid && resize_rel.base == shrunk_pool_base);
    check(FakeKernel::release_calls == 2 && FakeKernel::blocks.size() == 1);
    FakeKernel::release(resize_rel.uid, resize_rel.base);
    check(FakeKernel::release_calls == 3 && FakeKernel::blocks.empty());
    check(h.committed() == 0 && h.live() == 0 && h.indexed_regions() == 0);

    FakeKernel::remaining = saved_remaining;
}

void allocate_single_available_syscall() {
    NativeHeap h;
    const size_t saved_remaining = FakeKernel::remaining;

    // 1. First allocation queries Backend::available() once; subsequent pool hits query it 0 times.
    FakeKernel::available_calls = 0;
    void* p0 = h.allocate(64 * 1024);
    check(p0 && FakeKernel::available_calls == 1);
    FakeKernel::available_calls = 0;
    void* p1 = h.allocate(64 * 1024);
    check(p1 && FakeKernel::available_calls == 0);
    h.free(p0);
    h.free(p1);
    check(FakeKernel::blocks.empty());

    // 2. Emergency fallback path (remaining = 45 MiB < 48 MiB soft_reserve): pool growth at soft
    //    misses, large at soft misses, secondary misses, then emergency pool at hard succeeds —
    //    all using ONE Backend::available() call instead of 4+.
    FakeKernel::remaining = 45 * MiB;
    FakeKernel::available_calls = 0;
    void* emerg = h.allocate(1 * MiB);
    check(emerg && FakeKernel::available_calls == 1);
    h.free(emerg);
    check(FakeKernel::blocks.empty());

    // 3. Soft-capped allocation failing below soft_reserve (soft target + soft min + soft large):
    //    queries Backend::available() only ONCE.
    FakeKernel::remaining = 47 * MiB;
    FakeKernel::available_calls = 0;
    check(!h.allocate_soft(1 * MiB));
    check(FakeKernel::available_calls == 1);

    // 4. Mandatory allocation failing all the way to OOM at hard_reserve (soft target + soft min +
    //    soft large + hard target + hard min + hard large): queries Backend::available() only ONCE.
    FakeKernel::remaining = emergency_reserve;
    FakeKernel::available_calls = 0;
    check(!h.allocate(1 * MiB));
    check(FakeKernel::available_calls == 1);

    // 5. Fragmented kernel partition (max_block forces target->minimum fallback): an actual
    //    Backend::acquire() failure invalidates AvailCache so concurrent kernel allocations
    //    (e.g. GXM) are observed before retrying a smaller block.
    FakeKernel::remaining = saved_remaining;
    FakeKernel::max_block = 1500 * 1024;
    FakeKernel::available_calls = 0;
    void* min_fallback = h.allocate(1 * MiB);
    check(min_fallback && FakeKernel::available_calls == 2);
    h.free(min_fallback);

    // 6. Concurrent drop below soft_reserve between a failed 4 MiB acquire and its smaller retry:
    //    allocate_soft() must re-query available() and refuse rather than crossing soft_reserve.
    FakeKernel::remaining = user_reserve + 5 * MiB;
    FakeKernel::max_block = 2 * MiB;
    FakeKernel::drain_on_fail = 5 * MiB;
    FakeKernel::min_reserve = user_reserve;
    FakeKernel::available_calls = 0;
    check(!h.allocate_soft(1 * MiB));
    check(FakeKernel::available_calls == 2);
    check(FakeKernel::remaining == user_reserve);

    FakeKernel::min_reserve = emergency_reserve;
    FakeKernel::max_block = SIZE_MAX;
    FakeKernel::drain_on_fail = 0;
    FakeKernel::remaining = saved_remaining;
    check(FakeKernel::blocks.empty());

    // 7. Nonempty secondary-pool scan invalidates AvailCache before emergency growth so
    //    concurrent kernel allocations during the scan are observed before dipping below soft_reserve.
    void* filler = h.allocate(1024);  // creates a 4 MiB small pool
    check(filler);
    std::vector<void*> pack;
    while (void* q = h.allocate(8 * 1024)) {
        pack.push_back(q);
        if (h.committed() > 4 * MiB) break;  // stop before spilling to a second small pool
    }
    // Free the last allocation if it opened a second small pool; leave 1 nearly full small pool.
    if (!pack.empty() && h.committed() > 4 * MiB) {
        h.free(pack.back());
        pack.pop_back();
    }
    check(h.committed() == 4 * MiB);
    FakeKernel::remaining = 45 * MiB;  // below soft_reserve (48 MiB), above hard_reserve (12 MiB)
    FakeKernel::available_calls = 0;
    void* emerg_after_sec = h.allocate(1 * MiB);  // primary=buffers (empty), secondary=small (full)
    check(emerg_after_sec && FakeKernel::available_calls == 2);
    h.free(emerg_after_sec);
    for (void* q : pack) h.free(q);
    h.free(filler);
    FakeKernel::remaining = saved_remaining;
    check(FakeKernel::blocks.empty());
}

void auto_budget_size_max_headroom() {
    NativeHeap h;
    const size_t saved_remaining = FakeKernel::remaining;

    // 1. Automatic budget (SIZE_MAX, corresponding to RADICAL_VITA_HEAP_MB=0) with live() > 192 MiB
    //    and ample user RAM: speculative headroom is purely reserve-driven instead of collapsing to 0
    //    at 192 MiB.
    FakeKernel::remaining = 360 * MiB;
    std::vector<void*> pins;
    std::vector<void*> temps;
    // 60 x 4 MiB buffers pools = 240 MiB committed: ~3.3 MiB pinned + ~0.5 MiB temporary per pool
    // -> ~198 MiB live (> 192 MiB) and ~42 MiB idle inside pools, ~120 MiB kernel RAM free.
    constexpr int kPools = 60;
    for (int i = 0; i < kPools; ++i) {
        void* p1 = h.allocate(1700 * 1024);
        void* p2 = h.allocate(1700 * 1024);
        void* t = h.allocate(500 * 1024);
        check(p1 && p2 && t);
        pins.push_back(p1);
        pins.push_back(p2);
        temps.push_back(t);
    }
    for (void* t : temps) h.free(t);
    temps.clear();

    const size_t live_over_192 = h.live();
    const size_t reusable = h.reusable_pool_bytes();
    check(live_over_192 > 192 * MiB && reusable >= 24 * MiB);
    check(FakeKernel::remaining == 360 * MiB - kPools * 4 * MiB);
    const size_t free_ample = FakeKernel::remaining;  // 120 MiB (> 48 MiB soft_reserve)

    // Explicit 192 MiB cap reports 0 (live > 192 MiB), while automatic SIZE_MAX reports full
    // kernel growth above soft_reserve plus reusable pool space.
    check(h.headroom(192 * MiB) == 0 && h.soft_headroom(192 * MiB) == 0);
    const size_t expected_ample = (free_ample - user_reserve) + reusable;
    check(h.headroom(SIZE_MAX) == expected_ample);
    check(h.soft_headroom(SIZE_MAX) == expected_ample);
    // Explicit positive cap above live() still clamps headroom cleanly.
    check(h.headroom(live_over_192 + 10 * MiB) == 10 * MiB);
    check(h.soft_headroom(live_over_192 + 10 * MiB) == 10 * MiB);

    // 2. Reserve-boundary behavior with budget == SIZE_MAX:
    //    - Just above soft_reserve: both headroom and soft_headroom include growth + reusable.
    FakeKernel::remaining = user_reserve + 1 * MiB;
    check(h.headroom(SIZE_MAX) == 1 * MiB + reusable);
    check(h.soft_headroom(SIZE_MAX) == 1 * MiB + reusable);

    //    - Exactly at soft_reserve (free == soft_reserve): headroom drops to 0, while
    //      soft_headroom still exposes reusable pool space.
    FakeKernel::remaining = user_reserve;
    check(h.headroom(SIZE_MAX) == 0);
    check(h.soft_headroom(SIZE_MAX) == reusable && reusable > 0);

    //    - Between hard_reserve and soft_reserve: headroom stays 0, soft_headroom stays reusable.
    FakeKernel::remaining = emergency_reserve + 1 * MiB;
    check(h.headroom(SIZE_MAX) == 0);
    check(h.soft_headroom(SIZE_MAX) == reusable);

    //    - Exactly at hard_reserve (free == hard_reserve) and below: both return 0.
    FakeKernel::remaining = emergency_reserve;
    check(h.headroom(SIZE_MAX) == 0 && h.soft_headroom(SIZE_MAX) == 0);
    FakeKernel::remaining = emergency_reserve - 1 * MiB;
    check(h.headroom(SIZE_MAX) == 0 && h.soft_headroom(SIZE_MAX) == 0);
    FakeKernel::remaining = 0;
    check(h.headroom(SIZE_MAX) == 0 && h.soft_headroom(SIZE_MAX) == 0);

    // 3. Overflow-safety with SIZE_MAX budget and extreme available() value: returns SIZE_MAX - live().
    FakeKernel::remaining = SIZE_MAX;
    check(h.headroom(SIZE_MAX) == SIZE_MAX - live_over_192);
    check(h.soft_headroom(SIZE_MAX) == SIZE_MAX - live_over_192);

    // Clean up pools.
    FakeKernel::remaining = free_ample;
    for (void* p : pins) h.free(p);
    pins.clear();
    check(h.committed() == 0 && h.live() == 0 && FakeKernel::blocks.empty());

    // 4. Non-pooled large allocations > 192 MiB (zero reusable pool space): both headroom(SIZE_MAX)
    //    and soft_headroom(SIZE_MAX) drop to 0 once free <= soft_reserve.
    FakeKernel::remaining = 360 * MiB;
    std::vector<void*> bigs;
    for (int i = 0; i < 40; ++i) {
        void* b = h.allocate(5 * MiB);
        check(b);
        bigs.push_back(b);
    }
    check(h.live() > 192 * MiB && h.reusable_pool_bytes() == 0);
    check(h.headroom(192 * MiB) == 0 && h.soft_headroom(192 * MiB) == 0);
    check(h.headroom(SIZE_MAX) == FakeKernel::remaining - user_reserve);
    check(h.soft_headroom(SIZE_MAX) == FakeKernel::remaining - user_reserve);
    FakeKernel::remaining = user_reserve;
    check(h.headroom(SIZE_MAX) == 0 && h.soft_headroom(SIZE_MAX) == 0);
    FakeKernel::remaining = 160 * MiB;
    for (void* b : bigs) h.free(b);
    bigs.clear();
    check(h.committed() == 0 && h.live() == 0 && FakeKernel::blocks.empty());

    // 5. Fragmented pools with budget == SIZE_MAX below soft_reserve: soft_headroom(SIZE_MAX)
    //    reports reusable pool space, headroom(SIZE_MAX) is 0, and allocate_soft(1 MiB) refuses
    //    without touching the kernel emergency reserve.
    FakeKernel::remaining = 360 * MiB;
    std::vector<void*> frag_pins;
    for (int i = 0; i < 12; ++i) {
        void* a = h.allocate(1600 * 1024);
        void* b = h.allocate(1600 * 1024);
        check(a && b);
        frag_pins.push_back(a);
        frag_pins.push_back(b);
    }
    FakeKernel::remaining = user_reserve - 1 * MiB;
    const size_t frag_blocks = FakeKernel::blocks.size();
    check(h.headroom(SIZE_MAX) == 0);
    check(h.soft_headroom(SIZE_MAX) == h.reusable_pool_bytes() && h.reusable_pool_bytes() > 5 * MiB);
    check(!h.allocate_soft(1 * MiB));
    check(FakeKernel::blocks.size() == frag_blocks && FakeKernel::remaining == user_reserve - 1 * MiB);
    for (void* p : frag_pins) h.free(p);
    frag_pins.clear();
    check(h.committed() == 0 && h.live() == 0 && FakeKernel::blocks.empty());

    FakeKernel::remaining = saved_remaining;
}

RADICAL_TEST_MAIN() {
    check(static_heap_check.committed() == 0 && static_heap_check.indexed_regions() == 0);
    growth();
    large_reuses_existing_tlsf_pool();
    emergency_reserve_and_oom_recovery();
    headroom_reusable_pools_and_late_vita_state();
    soft_alloc_and_soft_headroom();
    auto_budget_size_max_headroom();
    oldest_first_pool_packing_and_tail_rollback();
    min_failed_skip_and_single_available_read();
    region_index_and_overflow_fallback();
    detached_release_outside_lock();
    allocate_single_available_syscall();
    semantics();
    churn();
    return 0;
}
