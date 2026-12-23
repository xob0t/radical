// Exercise the game allocator with a bounded, page-aligned kernel memory provider.
#include "heap.h"

#include <cstdio>
#include <cstdlib>
#include <map>
#include <random>
#include <vector>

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
    static inline int next_id = 1;
    struct Block { void* base; size_t bytes; };
    static inline std::map<int, Block> blocks;

    static size_t available() { return remaining; }
    static void* acquire(size_t size, int& uid) {
        check(!(size % 4096) && remaining >= min_reserve && size <= remaining - min_reserve);
        if (size > max_block) return nullptr;
        void* p = ::operator new(size, std::align_val_t(4096));
        remaining -= size;
        uid = next_id++;
        blocks.emplace(uid, Block{p, size});
        return p;
    }
    static void release(int uid, void* base) {
        auto block = blocks.at(uid);
        check(block.base == base);
        ::operator delete(base, std::align_val_t(4096));
        remaining += block.bytes;
        blocks.erase(uid);
    }
};

using NativeHeap = Heap<FakeKernel>;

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
    // count against optional cache growth, but soft kernel headroom is always respected.
    auto tiny = h.allocate(64);
    auto temp = h.allocate(256 * 1024);
    check(tiny && temp && FakeKernel::blocks.size() == 2);
    h.free(temp);
    check(h.committed() == 4 * MiB && h.headroom(32 * MiB) > 31 * MiB);
    check(h.headroom(32) == 0 && h.headroom(SIZE_MAX) == FakeKernel::remaining - user_reserve);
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

int main() {
    growth();
    large_reuses_existing_tlsf_pool();
    emergency_reserve_and_oom_recovery();
    semantics();
    churn();
}
