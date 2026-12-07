// Unit tests for GxmHeap (runtime/gfx/gxm/gxm_memory.h), including prewarm() and empty-block reclamation.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "gfx/gxm/gxm_memory.h"

namespace {

using namespace radical::gfx::gxm;

int g_passed = 0, g_failed = 0;

void expect(bool ok, const std::string& what) {
    if (ok) {
        g_passed++;
    } else {
        g_failed++;
        std::printf("FAILED: %s\n", what.c_str());
    }
}

class FakeBackend final : public BlockBackend {
public:
    size_t max_bytes = 64 * 1024 * 1024;
    size_t live_bytes = 0;
    int alloc_calls = 0;
    int own_alloc_calls = 0;
    int free_calls = 0;
    int bad_frees = 0;
    int32_t next_uid = 1;

    BlockHandle alloc_block(size_t size, bool own, bool /*quiet*/) override {
        alloc_calls++;
        if (own) own_alloc_calls++;
        if (live_bytes + size > max_bytes) return {};
        auto* mem = static_cast<uint8_t*>(std::malloc(size));
        if (!mem) return {};
        live_bytes += size;
        return BlockHandle{next_uid++, mem};
    }

    void free_block(BlockHandle handle, size_t size, bool /*own*/) override {
        free_calls++;
        live_bytes -= size;
        std::free(handle.base);
    }

    void log_bad_free(const char* /*name*/, void* /*ptr*/) override { bad_frees++; }
};

void test_prewarm_and_zero_midframe_blocks() {
    constexpr size_t kBlock = 16 * 1024 * 1024;
    constexpr size_t kGranule = 256 * 1024;
    FakeBackend be;
    be.max_bytes = 64 * 1024 * 1024;
    GxmHeap heap(be, kBlock, kGranule, "CDRAM");

    // Allocate one initial block (simulating init) then prewarm to 64 MiB.
    size_t got = 0;
    uint8_t* p0 = heap.alloc(1024 * 1024, 64, got);
    expect(p0 != nullptr && heap.stats().blocks == 1 && heap.stats().reserved == kBlock, "initial alloc reserves 1 block");

    const size_t res = heap.prewarm(64 * 1024 * 1024);
    expect(res == 64 * 1024 * 1024, "prewarm reserves full 64 MiB");
    expect(heap.stats().blocks == 4 && be.alloc_calls == 4, "prewarm allocated 3 more shared blocks (4 total)");

    // Idempotent when already at or above target.
    expect(heap.prewarm(48 * 1024 * 1024) == 64 * 1024 * 1024 && be.alloc_calls == 4, "prewarm is idempotent");

    // Subsequent suballocations across all 64 MiB perform zero kernel block allocations.
    std::vector<std::pair<uint8_t*, size_t>> allocs;
    for (int i = 0; i < 60; i++) {
        size_t g = 0;
        uint8_t* p = heap.alloc(1024 * 1024, 64, g);
        expect(p != nullptr, "suballocation " + std::to_string(i) + " succeeds");
        if (p) allocs.push_back({p, g});
    }
    expect(be.alloc_calls == 4, "zero mid-frame kernel block allocations after prewarm");

    for (auto [p, g] : allocs) heap.free(p, g);
    heap.free(p0, got);
    expect(heap.stats().used == 0 && heap.has_empty_shared(), "all prewarmed blocks return to empty shared state");
    expect(be.bad_frees == 0, "no bad frees");
}

void test_prewarm_reclaimable_for_dedicated_alloc() {
    constexpr size_t kBlock = 16 * 1024 * 1024;
    constexpr size_t kGranule = 256 * 1024;
    FakeBackend be;
    be.max_bytes = 64 * 1024 * 1024;
    GxmHeap heap(be, kBlock, kGranule, "CDRAM");

    expect(heap.prewarm(64 * 1024 * 1024) == 64 * 1024 * 1024, "prewarm fills 64 MiB backend");

    // A dedicated allocation (>= block_size/2 = 8 MiB) fails on the full backend, automatically
    // releases empty prewarmed shared blocks, and succeeds on retry.
    size_t got = 0;
    uint8_t* big = heap.alloc(10 * 1024 * 1024, 64, got);
    expect(big != nullptr && got == 10 * 1024 * 1024, "dedicated alloc reclaims empty prewarmed shared blocks");
    expect(be.free_calls == 4, "all 4 empty prewarmed blocks released on retry");
    heap.free(big, got);
    expect(be.live_bytes == 0 && be.bad_frees == 0, "all blocks freed cleanly");
}

void test_prewarm_respects_backend_and_limit() {
    constexpr size_t kBlock = 16 * 1024 * 1024;
    constexpr size_t kGranule = 256 * 1024;
    FakeBackend be;
    be.max_bytes = 32 * 1024 * 1024;
    GxmHeap heap(be, kBlock, kGranule, "CDRAM");

    expect(heap.prewarm(64 * 1024 * 1024) == 32 * 1024 * 1024, "prewarm stops cleanly when backend runs out");
    expect(heap.stats().blocks == 2, "2 blocks reserved up to backend cap");

    FakeBackend be2;
    be2.max_bytes = 64 * 1024 * 1024;
    GxmHeap limited(be2, kBlock, kGranule, "CDRAM");
    limited.set_limit(32 * 1024 * 1024);
    expect(limited.prewarm(64 * 1024 * 1024) == 32 * 1024 * 1024, "prewarm respects explicit test limit");
}

void test_clamp_kernel_free_bytes() {
    expect(clamp_kernel_free_bytes(0u) == 0, "clamp 0 -> 0");
    expect(clamp_kernel_free_bytes(51u * 1024u * 1024u) == 51u * 1024u * 1024u, "clamp 51 MiB unchanged");
    expect(clamp_kernel_free_bytes(0xFFF00000u) == 0, "clamp -1 MiB (4095 MiB wrapped) -> 0");
    expect(clamp_kernel_free_bytes(0xFFFFFFFFu) == 0, "clamp -1 -> 0");
    expect(clamp_kernel_free_bytes(0x80000000u) == 0, "clamp INT32_MIN -> 0");
    expect(clamp_kernel_free_bytes(0x7FFFFFFFu) == 0x7FFFFFFFu, "clamp INT32_MAX unchanged");
}

void test_prewarm_target_headroom() {
    constexpr size_t kM = 1024u * 1024u;
    // CDRAM: 16 MiB reserved, 74 MiB free, keep 32 MiB free -> 42 MiB headroom -> 2x16 = 32 MiB -> 48 MiB.
    expect(prewarm_target(48 * kM, 16 * kM, 74 * kM, 32 * kM, 16 * kM) == 48 * kM,
           "prewarm_target CDRAM reaches 48 MiB with 42 MiB headroom");
    // Already above desired (e.g. texture pack prewarmed 64 MiB): no-op.
    expect(prewarm_target(48 * kM, 64 * kM, 42 * kM, 32 * kM, 16 * kM) == 64 * kM,
           "prewarm_target no-op when already at or above desired");
    // Disabled (desired == 0): no-op.
    expect(prewarm_target(0, 16 * kM, 74 * kM, 32 * kM, 16 * kM) == 16 * kM,
           "prewarm_target disabled when desired is 0");
    // LPDDR: 4 MiB reserved, 175 MiB user free, keep 64 MiB -> reaches 16 MiB (4x4 MiB).
    expect(prewarm_target(16 * kM, 4 * kM, 175 * kM, 64 * kM, 4 * kM) == 16 * kM,
           "prewarm_target LPDDR reaches 16 MiB with ample user memory");
    // Tight user memory (51 MiB free <= 64 MiB keep_free): skips prewarm completely.
    expect(prewarm_target(16 * kM, 4 * kM, 51 * kM, 64 * kM, 4 * kM) == 4 * kM,
           "prewarm_target LPDDR skips when kernel_free <= keep_free");
    // Partial headroom (70 MiB free - 64 MiB keep = 6 MiB -> 1x4 MiB block = 8 MiB).
    expect(prewarm_target(16 * kM, 4 * kM, 70 * kM, 64 * kM, 4 * kM) == 8 * kM,
           "prewarm_target LPDDR rounds down to whole blocks within headroom");
}

void test_lpddr_prewarm_and_zero_midframe_blocks() {
    constexpr size_t kBlock = 4 * 1024 * 1024;
    constexpr size_t kGranule = 4096;
    FakeBackend be;
    be.max_bytes = 32 * 1024 * 1024;
    GxmHeap heap(be, kBlock, kGranule, "LPDDR");

    size_t got = 0;
    uint8_t* transient = heap.alloc(1024 * 1024, 16, got);
    expect(transient != nullptr && heap.stats().blocks == 1, "initial LPDDR transient alloc takes 1 block");

    const size_t res = heap.prewarm(16 * 1024 * 1024);
    expect(res == 16 * 1024 * 1024 && be.alloc_calls == 4, "LPDDR prewarm reserves 4x4 MiB shared blocks");

    // Simulate 5x 2040 KiB depth surfaces + small vertex/index buffers: zero new kernel blocks.
    std::vector<std::pair<uint8_t*, size_t>> allocs;
    for (int i = 0; i < 5; i++) {
        size_t g = 0;
        uint8_t* p = heap.alloc(2040 * 1024, 256, g);
        expect(p != nullptr, "depth surface " + std::to_string(i) + " fits in prewarmed LPDDR");
        if (p) allocs.push_back({p, g});
    }
    expect(be.alloc_calls == 4, "zero mid-frame LPDDR block allocations after prewarm");
    for (auto [p, g] : allocs) heap.free(p, g);
    heap.free(transient, got);
    expect(heap.stats().used == 0 && be.bad_frees == 0, "LPDDR prewarmed blocks freed cleanly");
}

void test_dedicated_threshold_bypasses_prewarm() {
    // LPDDR: 4 MiB shared blocks -> requests >= 2 MiB bypass prewarmed shared blocks into dedicated blocks.
    {
        constexpr size_t kBlock = 4 * 1024 * 1024;
        constexpr size_t kGranule = 4096;
        constexpr size_t kThreshold = kBlock / 2;  // 2 MiB
        FakeBackend be;
        be.max_bytes = 32 * 1024 * 1024;
        GxmHeap heap(be, kBlock, kGranule, "LPDDR");

        expect(heap.prewarm(16 * 1024 * 1024) == 16 * 1024 * 1024, "LPDDR prewarms 4x4 MiB shared blocks");
        expect(be.alloc_calls == 4 && be.own_alloc_calls == 0, "prewarm allocates only shared blocks");

        // Just below threshold: served from prewarmed shared blocks (zero new kernel blocks).
        size_t got_small = 0;
        expect(!heap.needs_own_block(kThreshold - 16), "LPDDR 2 MiB - 16 B uses shared heap");
        uint8_t* p_small = heap.alloc(kThreshold - 16, 256, got_small);
        expect(p_small != nullptr && be.alloc_calls == 4 && be.own_alloc_calls == 0,
               "LPDDR request below 2 MiB hits prewarmed shared block");

        // At threshold (2 MiB): bypasses prewarmed shared heap into a dedicated block.
        size_t got_ded = 0;
        expect(heap.needs_own_block(kThreshold), "LPDDR 2 MiB meets dedicated-block threshold");
        uint8_t* p_ded = heap.alloc(kThreshold, 256, got_ded);
        expect(p_ded != nullptr && got_ded == kThreshold, "LPDDR 2 MiB dedicated alloc succeeds");
        expect(be.alloc_calls == 5 && be.own_alloc_calls == 1 && heap.stats().blocks == 5,
               "LPDDR 2 MiB bypasses prewarmed shared blocks into a dedicated kernel block");

        heap.free(p_ded, got_ded);
        expect(be.free_calls == 1 && heap.stats().blocks == 4,
               "freeing dedicated LPDDR block releases it while keeping shared prewarmed blocks");
        heap.free(p_small, got_small);
        expect(heap.stats().used == 0 && be.bad_frees == 0, "LPDDR threshold test frees cleanly");
    }

    // CDRAM: 16 MiB shared blocks -> requests >= 8 MiB bypass prewarmed shared blocks into dedicated blocks.
    {
        constexpr size_t kBlock = 16 * 1024 * 1024;
        constexpr size_t kGranule = 256 * 1024;
        constexpr size_t kThreshold = kBlock / 2;  // 8 MiB
        FakeBackend be;
        be.max_bytes = 64 * 1024 * 1024;
        GxmHeap heap(be, kBlock, kGranule, "CDRAM");

        expect(heap.prewarm(48 * 1024 * 1024) == 48 * 1024 * 1024, "CDRAM prewarms 3x16 MiB shared blocks");
        expect(be.alloc_calls == 3 && be.own_alloc_calls == 0, "CDRAM prewarm allocates only shared blocks");

        // Just below threshold: served from prewarmed shared blocks.
        size_t got_small = 0;
        expect(!heap.needs_own_block(kThreshold - 16), "CDRAM 8 MiB - 16 B uses shared heap");
        uint8_t* p_small = heap.alloc(kThreshold - 16, 64, got_small);
        expect(p_small != nullptr && be.alloc_calls == 3 && be.own_alloc_calls == 0,
               "CDRAM request below 8 MiB hits prewarmed shared block");

        // At threshold (8 MiB): bypasses prewarmed shared heap into a dedicated block.
        size_t got_ded = 0;
        expect(heap.needs_own_block(kThreshold), "CDRAM 8 MiB meets dedicated-block threshold");
        uint8_t* p_ded = heap.alloc(kThreshold, 64, got_ded);
        expect(p_ded != nullptr && got_ded == kThreshold, "CDRAM 8 MiB dedicated alloc succeeds");
        expect(be.alloc_calls == 4 && be.own_alloc_calls == 1 && heap.stats().blocks == 4,
               "CDRAM 8 MiB bypasses prewarmed shared blocks into a dedicated kernel block");

        heap.free(p_ded, got_ded);
        expect(be.free_calls == 1 && heap.stats().blocks == 3,
               "freeing dedicated CDRAM block releases it while keeping shared prewarmed blocks");
        heap.free(p_small, got_small);
        expect(heap.stats().used == 0 && be.bad_frees == 0, "CDRAM threshold test frees cleanly");
    }
}

}  // namespace

int main() {
    test_prewarm_and_zero_midframe_blocks();
    test_prewarm_reclaimable_for_dedicated_alloc();
    test_prewarm_respects_backend_and_limit();
    test_clamp_kernel_free_bytes();
    test_prewarm_target_headroom();
    test_lpddr_prewarm_and_zero_midframe_blocks();
    test_dedicated_threshold_bypasses_prewarm();
    std::printf("gxm memory: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
