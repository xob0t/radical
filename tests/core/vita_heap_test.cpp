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
    static inline int next_id = 1;
    struct Block { void* base; size_t bytes; };
    static inline std::map<int, Block> blocks;

    static size_t available() { return remaining; }
    static void* acquire(size_t size, int& uid) {
        check(!(size % 4096) && size <= remaining - user_reserve);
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
    check(!h.allocate(80 * MiB));  // would eat into the kernel reserve
    for (void* ptr : buffers) h.free(ptr);
    check(h.committed() == 0 && h.live() == 0 && h.high_water() == peak);

    // Small objects don't pin the pool of temporary buffers. Idle pool space shouldn't
    // count against optional cache growth, but kernel headroom is always respected.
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
    FakeKernel::remaining = user_reserve;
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
    semantics();
    churn();
}
