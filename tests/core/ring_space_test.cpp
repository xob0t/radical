// Unit tests of the batcher's ring placement (render/ring_space.h) against a model GPU: no byte is
// handed out again while a draw that may read it is unfinished; a lap whose old ranges are done
// writes in place; a fence not yet done is waited for; a frame that writes more than the ring holds,
// or a fence that can't be waited for, asks for a new buffer.
#include <cstdio>
#include <string>
#include <vector>

#include "gfx/gxm/gxm_memory.h"
#include "render/ring_space.h"
#include "test_runner.h"

using radical::gfx::gxm::BlockBackend;
using radical::gfx::gxm::BlockHandle;
using radical::gfx::gxm::GxmHeap;
using radical::gfx::gxm::RetiredQueue;
using radical::render::RingFences;
using radical::render::RingSpace;

namespace {

int g_failed = 0, g_passed = 0;

void expect(bool ok, const std::string& what) {
    if (ok) {
        g_passed++;
    } else {
        g_failed++;
        std::printf("FAILED: %s\n", what.c_str());
    }
}

// Fences numbered from 1; `finished` is the last one the model GPU is done with.
struct Model final : RingFences {
    uint64_t next = 1, finished = 0;
    bool waitable = true;
    int waited = 0;
    uint64_t insert() override { return next++; }
    bool done(uint64_t f) override { return f <= finished; }
    bool wait(uint64_t f) override {
        waited++;
        if (!waitable) return false;
        if (f > finished) finished = f;
        return true;
    }
};

// Every byte of the ring: the fence after the last frame that wrote it (0: free), or "open" (this frame).
struct Owners {
    explicit Owners(size_t n) : fence(n, 0), open(n, false) {}
    std::vector<uint64_t> fence;
    std::vector<bool> open;
};

}  // namespace

RADICAL_TEST_MAIN() {
    // Laps of a frame-sized write each: in place, never on bytes an unfinished frame wrote.
    {
        const size_t cap = 1000;
        RingSpace ring(cap);
        Model gpu;
        Owners own(cap);
        bool safe = true, never_new = true;
        for (int frame = 0; frame < 200; frame++) {
            for (int w = 0; w < 3; w++) {
                const size_t n = 16 * size_t(1 + (frame + w) % 5);
                const size_t at = ring.place(n, gpu);
                if (at == RingSpace::kNoRoom) {
                    never_new = false;
                    continue;
                }
                for (size_t i = at; i < at + n; i++) {
                    if (own.open[i] || (own.fence[i] && !gpu.done(own.fence[i]))) safe = false;
                    own.open[i] = true;
                }
            }
            ring.end_frame(gpu);
            const uint64_t f = gpu.next - 1;
            for (size_t i = 0; i < cap; i++)
                if (own.open[i]) {
                    own.open[i] = false;
                    own.fence[i] = f;
                }
            gpu.finished = f > 2 ? f - 2 : 0;  // the GPU two frames behind
        }
        expect(safe, "no byte is placed while a draw in flight may read it");
        expect(never_new, "frames smaller than the ring never need a new buffer");
        expect(ring.waits() == 0, "a GPU two frames behind is never waited for");
    }

    // The GPU behind the ring: the oldest range's fence is waited for, then reused.
    {
        RingSpace ring(256);
        Model gpu;
        expect(ring.place(128, gpu) == 0, "first range at 0");
        ring.end_frame(gpu);  // fence 1, not done
        expect(ring.place(128, gpu) == 128, "second range after it");
        ring.end_frame(gpu);  // fence 2
        const size_t at = ring.place(64, gpu);
        expect(at == 0 && gpu.waited == 1 && gpu.finished >= 1, "the next lap waits for the oldest range's fence");
    }

    // A wait the device can't do: a new buffer.
    {
        RingSpace ring(256);
        Model gpu;
        gpu.waitable = false;
        ring.place(200, gpu);
        ring.end_frame(gpu);
        expect(ring.place(100, gpu) == RingSpace::kNoRoom, "an unwaitable fence asks for a new buffer");
        ring.reset();
        expect(ring.place(100, gpu) == 0, "a new buffer starts at 0");
    }

    // One frame that writes more than the ring holds: a new buffer, never its own bytes again.
    {
        RingSpace ring(256);
        Model gpu;
        expect(ring.place(160, gpu) == 0, "first part");
        expect(ring.place(160, gpu) == RingSpace::kNoRoom, "the frame's own data fills the ring: a new buffer");
    }

    // The skipped tail is held with its range: the next range starts at 0, and the tail is free once that range is.
    {
        RingSpace ring(256);
        Model gpu;
        ring.place(64, gpu);    // 0..64
        ring.end_frame(gpu);    // fence 1
        ring.place(160, gpu);   // 64..224
        ring.end_frame(gpu);    // fence 2
        gpu.finished = 1;
        ring.end_frame(gpu);
        expect(ring.contiguous_free() == 64, "prefer the free prefix over the shorter tail");
        expect(ring.place(64, gpu) == 0, "too short a tail is skipped");  // 224..256 skipped, then 0..64
        expect(ring.contiguous_free() == 0, "a skipped tail is unavailable");
        expect(ring.live() == 256 && gpu.waited == 0, "the skipped tail counts as written; the free range is reused");
        ring.end_frame(gpu);
        gpu.finished = gpu.next - 1;
        ring.end_frame(gpu);
        expect(ring.live() == 0, "all free once the fences are done");
        expect(ring.contiguous_free() == 256, "empty ring can use its entire capacity");
        expect(ring.place(256, gpu) == 0, "a whole-ring write fits when everything is free");
    }

    // A head at the very end goes round to 0.
    {
        RingSpace ring(256);
        Model gpu;
        ring.place(64, gpu);
        ring.end_frame(gpu);  // fence 1
        ring.place(192, gpu);  // 64..256
        ring.end_frame(gpu);  // fence 2
        gpu.finished = 1;
        expect(ring.place(32, gpu) == 0, "a full head wraps to 0");
    }

    // Sizes it can never hold.
    {
        RingSpace ring(64);
        Model gpu;
        expect(ring.place(65, gpu) == RingSpace::kNoRoom && ring.place(0, gpu) == RingSpace::kNoRoom,
               "over capacity, or nothing: no room");
    }

    // --- GXM heap & retired queue (gfx/gxm/gxm_memory.h) ---
    {
        // Fake CDRAM backend with a fixed total capacity (no real memory allocated: synthetic
        // non-overlapping virtual address slices suffice since GxmHeap never dereferences base).
        struct FakeBackend final : BlockBackend {
            explicit FakeBackend(size_t cap) : capacity(cap) {}
            size_t capacity = 0;
            size_t allocated = 0;
            int32_t next_uid = 1;
            uintptr_t next_addr = 0x10000000u;
            int alloc_calls = 0, alloc_ok = 0, free_calls = 0, bad_frees = 0;
            std::vector<bool> quiet_calls;
            BlockHandle alloc_block(size_t size, bool, bool quiet) override {
                alloc_calls++;
                quiet_calls.push_back(quiet);
                if (allocated + size > capacity) return {};
                allocated += size;
                alloc_ok++;
                BlockHandle h;
                h.uid = next_uid++;
                h.base = reinterpret_cast<uint8_t*>(next_addr);
                next_addr += size + 0x100000u;
                return h;
            }
            void free_block(BlockHandle, size_t size, bool) override {
                free_calls++;
                allocated -= size;
            }
            void log_bad_free(const char*, void*) override { bad_frees++; }
        };

        constexpr size_t MiB = size_t(1) << 20;
        constexpr size_t kBlock = 16 * MiB;
        constexpr size_t kGranule = 256 * 1024;

        // Finding 1a: six shared 16 MiB blocks fill 96 MiB CDRAM; after freeing pages so blocks
        // are empty, a 32 MiB dedicated allocation releases empty shared blocks and succeeds on
        // retry (on the old code, empty shared blocks were never released and this failed forever).
        {
            FakeBackend bk(96 * MiB);
            GxmHeap heap(bk, kBlock, kGranule, "CDRAM");
            std::vector<std::pair<uint8_t*, size_t>> smalls;
            for (int i = 0; i < 6 * 4; i++) {
                size_t got = 0;
                uint8_t* p = heap.alloc(4 * MiB, 16, got);
                if (p) smalls.push_back({p, got});
            }
            expect(smalls.size() == 24 && heap.stats().blocks == 6 && bk.allocated == 96 * MiB,
                   "gxm heap: 24 x 4 MiB fills 6 shared 16 MiB blocks (96 MiB)");
            // Free all pages (as make_room(0, true) does when cache is wiped).
            for (auto [p, sz] : smalls) heap.free(p, sz);
            expect(heap.stats().used == 0 && heap.has_empty_shared(), "gxm heap: all shared blocks are now empty");
            size_t got32 = 0;
            uint8_t* p32 = heap.alloc(32 * MiB, 16, got32);
            expect(p32 != nullptr && got32 == 32 * MiB && bk.bad_frees == 0,
                   "gxm heap: 32 MiB dedicated alloc releases empty shared blocks and succeeds");
            expect(heap.stats().blocks == 1 && bk.allocated == 32 * MiB,
                   "gxm heap: empty shared blocks were returned to the backend");
            heap.free(p32, got32);
            expect(heap.stats().blocks == 0 && bk.allocated == 0, "gxm heap: freeing 32 MiB own block releases it");
        }

        // Finding 1b (review): mixed-size allocations must not strand small live allocations across
        // multiple shared 16 MiB blocks. With a 48 MiB contiguous backing store, allocating 4, 8, 8
        // and 6 MiB then freeing both 8 MiB allocations leaves 4 and 6 MiB in one shared 16 MiB
        // block (because >= block_size/2 gets its own right-sized block), so a 32 MiB request
        // succeeds.
        {
            struct ContiguousBackend final : BlockBackend {
                explicit ContiguousBackend(size_t mib_cap) : used(mib_cap, false) {}
                std::vector<bool> used;
                int alloc_ok = 0, freed = 0, bad_frees = 0;
                BlockHandle alloc_block(size_t size, bool, bool) override {
                    const size_t count = size / MiB;
                    if (!count || count * MiB != size) return {};
                    for (size_t i = 0; i + count <= used.size(); i++) {
                        bool busy = false;
                        for (size_t j = 0; j < count; j++)
                            if (used[i + j]) {
                                busy = true;
                                break;
                            }
                        if (busy) continue;
                        for (size_t j = 0; j < count; j++) used[i + j] = true;
                        alloc_ok++;
                        return {int32_t(i), reinterpret_cast<uint8_t*>(uintptr_t(0x20000000u) + i * MiB)};
                    }
                    return {};
                }
                void free_block(BlockHandle handle, size_t size, bool) override {
                    for (size_t j = 0; j < size / MiB; j++) used[size_t(handle.uid) + j] = false;
                    freed++;
                }
                void log_bad_free(const char*, void*) override { bad_frees++; }
            };

            ContiguousBackend bk(48);
            GxmHeap heap(bk, kBlock, kGranule, "CDRAM");
            expect(!heap.needs_own_block(4 * MiB) && heap.needs_own_block(8 * MiB) && heap.needs_own_block(16 * MiB),
                   "gxm heap: cutoff is block_size / 2 (8 MiB and up get dedicated blocks)");
            size_t gs1 = 0, gl1 = 0, gl2 = 0, gs2 = 0, g32 = 0;
            uint8_t* small_first = heap.alloc(4 * MiB, 16, gs1);
            uint8_t* large_first = heap.alloc(8 * MiB, 16, gl1);
            uint8_t* large_second = heap.alloc(8 * MiB, 16, gl2);
            uint8_t* small_second = heap.alloc(6 * MiB, 16, gs2);
            expect(small_first && large_first && large_second && small_second,
                   "gxm heap: 4, 8, 8, 6 MiB all allocate in 48 MiB contiguous CDRAM");
            heap.free(large_first, gl1);
            heap.free(large_second, gl2);
            expect(heap.stats().used == 10 * MiB && heap.stats().reserved == 16 * MiB && !heap.has_empty_shared(),
                   "gxm heap: after freeing both 8 MiB own blocks, 4 + 6 MiB share one 16 MiB block");
            uint8_t* p32 = heap.alloc(32 * MiB, 16, g32);
            expect(p32 != nullptr && g32 == 32 * MiB && bk.bad_frees == 0,
                   "gxm heap: 32 MiB request succeeds beside 4 + 6 MiB in one shared block");
            heap.free(p32, g32);
            heap.free(small_first, gs1);
            heap.free(small_second, gs2);
            expect(heap.has_empty_shared() && heap.release_empty_shared() == 16 * MiB && bk.bad_frees == 0,
                   "gxm heap: remaining shared block releases cleanly when emptied");

            // Shared block with a retired suballocation: released only after the remaining scene passes.
            struct Alloc { uint8_t* ptr = nullptr; size_t size = 0; };
            ContiguousBackend bk2(48);
            GxmHeap heap2(bk2, kBlock, kGranule, "CDRAM");
            RetiredQueue<Alloc> retired;
            Alloc pending, freed_early;
            pending.ptr = heap2.alloc(4 * MiB, 16, pending.size);
            freed_early.ptr = heap2.alloc(4 * MiB, 16, freed_early.size);
            expect(pending.ptr && freed_early.ptr, "gxm heap: two 4 MiB suballocations in shared block");
            retired.push(pending, 9);
            retired.push(freed_early, 4);
            auto collect = [&](uint64_t complete) {
                return retired.collect([&](uint64_t scene) { return scene <= complete; },
                                       [&](Alloc a) { heap2.free(a.ptr, a.size); });
            };
            expect(collect(4) == 1 && heap2.release_empty_shared() == 0 && bk2.freed == 0,
                   "gxm heap: shared block stays reserved while one suballocation's scene is still in flight");
            expect(collect(9) == 1 && heap2.release_empty_shared() == 16 * MiB && bk2.freed == 1,
                   "gxm heap: shared block releases once the remaining scene passes");
        }

        // Finding 1c: explicit release_empty_shared during reclaim returns only empty shared blocks.
        {
            FakeBackend bk(64 * MiB);
            GxmHeap heap(bk, kBlock, kGranule, "CDRAM");
            size_t g1 = 0, g2 = 0, g3 = 0;
            uint8_t* p1 = heap.alloc(6 * MiB, 16, g1);
            uint8_t* p2 = heap.alloc(6 * MiB, 16, g2);
            uint8_t* p3 = heap.alloc(6 * MiB, 16, g3);  // spills to second shared 16 MiB block
            expect(p1 && p2 && p3 && heap.stats().blocks == 2 && bk.allocated == 32 * MiB,
                   "gxm heap: three 6 MiB allocations span two shared 16 MiB blocks");
            heap.free(p3, g3);
            const size_t returned = heap.release_empty_shared();
            expect(returned == 16 * MiB && heap.stats().blocks == 1 && bk.allocated == 16 * MiB,
                   "gxm heap: release_empty_shared returns only empty shared blocks");
            heap.free(p1, g1);
            heap.free(p2, g2);
        }

        // Finding 1d (review): new_block_with_retry when the second attempt also fails:
        // attempt 1 fails (quiet=true), empty shared blocks are released, attempt 2 fails
        // (quiet=false), returns nullptr, alloc_calls == 2, and stats() stay consistent.
        {
            FakeBackend bk(32 * MiB);
            GxmHeap heap(bk, kBlock, kGranule, "CDRAM");
            size_t g1 = 0, g2 = 0, g3 = 0;
            uint8_t* p1 = heap.alloc(6 * MiB, 16, g1);
            uint8_t* p2 = heap.alloc(6 * MiB, 16, g2);
            uint8_t* p3 = heap.alloc(6 * MiB, 16, g3);  // spills to second shared 16 MiB block
            expect(p1 && p2 && p3 && heap.stats().blocks == 2 && bk.allocated == 32 * MiB,
                   "gxm heap retry fail: two shared blocks fill 32 MiB");
            heap.free(p3, g3);  // second shared block is now empty
            expect(heap.has_empty_shared() && heap.stats().blocks == 2 && heap.stats().used == 12 * MiB &&
                       heap.stats().allocations == 2,
                   "gxm heap retry fail: second shared block is empty");
            bk.alloc_calls = 0;
            bk.free_calls = 0;
            bk.quiet_calls.clear();
            size_t g48 = 0;
            uint8_t* p48 = heap.alloc(48 * MiB, 16, g48);  // exceeds 32 MiB even after releasing empty shared block
            expect(p48 == nullptr && bk.alloc_calls == 2 && bk.quiet_calls == std::vector<bool>({true, false}) &&
                       bk.free_calls == 1 && !heap.has_empty_shared(),
                   "gxm heap retry fail: 2 alloc attempts, empty shared block released, returns nullptr");
            expect(heap.stats().blocks == 1 && heap.stats().reserved == 16 * MiB && heap.stats().used == 12 * MiB &&
                       heap.stats().allocations == 2 && bk.allocated == 16 * MiB && bk.bad_frees == 0,
                   "gxm heap retry fail: stats() stay consistent with remaining live allocations");
            // Same when all shared blocks are empty and the retry still fails.
            heap.free(p1, g1);
            heap.free(p2, g2);
            bk.alloc_calls = 0;
            bk.free_calls = 0;
            bk.quiet_calls.clear();
            uint8_t* p48b = heap.alloc(48 * MiB, 16, g48);
            expect(p48b == nullptr && bk.alloc_calls == 2 && bk.quiet_calls == std::vector<bool>({true, false}) &&
                       bk.free_calls == 1 && !heap.has_empty_shared() && heap.stats().blocks == 0 &&
                       heap.stats().reserved == 0 && heap.stats().used == 0 && heap.stats().allocations == 0 &&
                       bk.allocated == 0 && bk.bad_frees == 0,
                   "gxm heap retry fail: all-empty retry releases final shared block and leaves stats zeroed");
        }

        // Finding 2: RetiredQueue frees finished entries even when an active-scene entry was
        // pushed ahead of them (no head-of-line blocking).
        {
            RetiredQueue<int> q;
            q.push(100, 10);  // active scene 10
            q.push(50, 5);    // older finished scene 5
            q.push(70, 7);    // older finished scene 7
            q.push(60, 6);    // older finished scene 6
            q.push(90, 9);    // ended but not yet done
            std::vector<int> freed;
            const uint64_t scene_number = 10;
            const uint64_t done_scene = 7;
            const size_t n = q.collect([&](uint64_t s) { return s < scene_number && s <= done_scene; },
                                       [&](int v) { freed.push_back(v); });
            expect(n == 3 && freed.size() == 3 && freed[0] == 50 && freed[1] == 60 && freed[2] == 70 && q.size() == 2,
                   "retired queue: active scene 10 does not head-of-line block freeing finished scenes 5, 6, 7");
            freed.clear();
            const size_t n2 = q.collect([&](uint64_t s) { return s < 11 && s <= 10; }, [&](int v) { freed.push_back(v); });
            expect(n2 == 2 && freed.size() == 2 && freed[0] == 90 && freed[1] == 100 && q.empty(),
                   "retired queue: remaining entries free in scene order once their scenes finish");
        }
    }

    std::printf("ring_space: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
