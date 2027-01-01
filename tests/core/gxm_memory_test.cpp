// Unit tests for GxmHeap (runtime/gfx/gxm/gxm_memory.h), including prewarm() and empty-block reclamation.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "gfx/gxm/gxm_memory.h"
#include "test_runner.h"

namespace {

using namespace radical::gfx::gxm;
using radical::gfx::ReclaimMode;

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
    int shared_alloc_calls = 0;
    int free_calls = 0;
    int shared_free_calls = 0;
    int bad_frees = 0;
    int32_t next_uid = 1;
    std::vector<size_t> attempted_sizes;

    BlockHandle alloc_block(size_t size, bool own, bool /*quiet*/) override {
        alloc_calls++;
        attempted_sizes.push_back(size);
        if (own) own_alloc_calls++;
        else shared_alloc_calls++;
        if (live_bytes + size > max_bytes) return {};
        auto* mem = static_cast<uint8_t*>(std::malloc(size));
        if (!mem) return {};
        live_bytes += size;
        return BlockHandle{next_uid++, mem};
    }

    void free_block(BlockHandle handle, size_t size, bool own) override {
        free_calls++;
        if (!own) shared_free_calls++;
        live_bytes -= size;
        std::free(handle.base);
    }

    void log_bad_free(const char* /*name*/, void* /*ptr*/) override { bad_frees++; }
};

void test_upload_reserve() {
    constexpr size_t unit = 1024, block = 16 * unit;
    FakeBackend be;
    GxmHeap heap(be, block, 256, "CDRAM");
    size_t got = 0;
    std::vector<uint8_t*> held;
    for (int i = 0; i < 8; ++i) held.push_back(heap.alloc(unit, 16, got));
    expect(heap.stats().used == block / 2 && be.alloc_calls == 1, "upload reserve setup");

    // Half a shared block is free. The forecast includes slack for one more upload.
    expect(!heap.reserve_upload_block(7 * unit, unit, 26 * unit), "listed uploads already fit with slack");
    expect(!heap.reserve_upload_block(8 * unit, unit, 24 * unit - 1), "preserve kernel headroom");
    expect(!heap.reserve_upload_block(8 * unit, unit, 32 * unit), "only predict the last shared block");
    expect(!heap.reserve_upload_block(8 * unit, block / 2, 26 * unit), "dedicated texture in list");
    expect(!heap.reserve_upload_block(24 * unit + 1, unit, 26 * unit), "one more block cannot cover list");
    expect(be.alloc_calls == 1, "rejected forecasts never allocate");

    be.max_bytes = block;
    expect(!heap.reserve_upload_block(8 * unit, unit, 26 * unit) && be.alloc_calls == 2 && !be.free_calls,
           "kernel refusal does not evict or retry");
    be.max_bytes = 3 * block;
    expect(heap.reserve_upload_block(8 * unit, unit, 24 * unit) && heap.stats().used == block / 2,
           "forecast within slack creates one empty block");
    expect(!heap.reserve_upload_block(8 * unit, unit, 26 * unit), "do not stack reserves");
    heap.drop_upload_reserve();
    expect(be.live_bytes == block, "a new scene releases an unused reserve");

    expect(heap.reserve_upload_block(8 * unit, unit, 26 * unit), "reserve before a dedicated allocation");
    size_t own_size = 0;
    auto* own = heap.alloc(block / 2, 16, own_size);
    expect(own && be.live_bytes == block + own_size, "dedicated allocation supersedes the reserve");
    heap.free(own, own_size);

    expect(heap.reserve_upload_block(8 * unit, unit, 26 * unit), "reserve before the listed uploads");
    const int calls = be.alloc_calls;
    for (int i = 0; i < 8; ++i) held.push_back(heap.alloc(unit, 16, got));
    expect(heap.can_fit_shared(unit, 16) && !heap.can_fit_shared(unit, 16, false),
           "an empty reserve permits uploads but cannot unlock optional renames");
    held.push_back(heap.alloc(unit, 16, got));
    heap.drop_upload_reserve();
    expect(held.back() && heap.stats().blocks == 2 && be.alloc_calls == calls && heap.can_fit_shared(unit, 16, false),
           "first normal use adopts the reserve without another kernel allocation");
    for (auto* p : held) heap.free(p, unit);
    expect(heap.release_empty_shared() == 2 * block && !be.live_bytes && !be.bad_frees, "all storage reclaimable");
}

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

void test_can_fit_shared() {
    constexpr size_t kBlock = 16 * 1024 * 1024;
    constexpr size_t kGranule = 256 * 1024;
    constexpr size_t kM = 1024 * 1024;
    FakeBackend be;
    be.max_bytes = 32 * kM;
    GxmHeap heap(be, kBlock, kGranule, "CDRAM");

    expect(!heap.can_fit_shared(1 * kM, 256), "empty heap with no blocks cannot fit in existing shared");
    expect(heap.prewarm(32 * kM) == 32 * kM, "prewarm 2x16 MiB shared blocks");
    expect(heap.can_fit_shared(7 * kM, 256), "7 MiB fits in empty 16 MiB shared block");
    expect(!heap.can_fit_shared(8 * kM, 256), "dedicated >= 8 MiB never fits in shared block");

    // Fill both blocks to 12 MiB used (4 MiB free each = 8 MiB total free, max contiguous 4 MiB).
    size_t g0 = 0, g1 = 0, g2 = 0, g3 = 0;
    uint8_t* a0 = heap.alloc(6 * kM, 256, g0);
    uint8_t* a1 = heap.alloc(6 * kM, 256, g1);
    uint8_t* a2 = heap.alloc(6 * kM, 256, g2);
    uint8_t* a3 = heap.alloc(6 * kM, 256, g3);
    expect(a0 && a1 && a2 && a3 && heap.stats().blocks == 2, "4x6 MiB fills 2 shared blocks to 12/16 each");
    expect(heap.can_fit_shared(4 * kM, 256), "4 MiB fits in remaining 4 MiB span");
    expect(!heap.can_fit_shared(5 * kM, 256), "5 MiB does not fit across fragmented 4+4 MiB spans");

    heap.set_limit(26 * kM);  // only 2 MiB under limit (24 MiB used)
    expect(heap.can_fit_shared(2 * kM, 256), "2 MiB respects heap limit");
    expect(!heap.can_fit_shared(3 * kM, 256), "3 MiB rejected by heap limit");
    heap.set_limit(0);

    heap.free(a0, g0);
    heap.free(a1, g1);
    heap.free(a2, g2);
    heap.free(a3, g3);
    expect(heap.stats().used == 0 && be.bad_frees == 0, "can_fit_shared test frees cleanly");
}

void test_can_prewarm_cdram() {
    constexpr size_t kM = 1024u * 1024u;
    constexpr size_t kBlock = 16 * kM;
    constexpr size_t kGranule = 256 * 1024;
    constexpr size_t kActiveFloor = 24 * kM;
    constexpr size_t kInactiveFloor = 32 * kM;

    // Typical PS Vita CDRAM geometry after GXM init + display ring: 90 MiB total = 5x16 MiB
    // reserved + 10 MiB unallocatable kernel tail. With 74 MiB used, heap_free = 6 MiB and
    // kernel_free = 10 MiB, so usable shared CDRAM is 6 MiB (NOT 6+10 = 16 MiB). Must reject
    // even 0-byte and 1-MiB requests.
    expect(!can_prewarm_cdram(0, 6 * kM, 10 * kM, true, 16 * kM, kBlock, kGranule),
           "unusable 10 MiB kernel tail is never counted toward 16 MiB floor");
    expect(!can_prewarm_cdram(1 * kM, 6 * kM, 10 * kM, true, kActiveFloor, kBlock, kGranule),
           "6 MiB usable free rejects 1 MiB under 24 MiB active floor");

    // 48 MiB reserved (44 MiB used, 4 MiB heap_free), 42 MiB kernel_free -> 4 + 32 = 36 MiB usable.
    expect(can_prewarm_cdram(4 * kM, 4 * kM, 42 * kM, true, kActiveFloor, kBlock, kGranule),
           "active 4 MiB fitting existing block admitted with 36 MiB usable");
    expect(can_prewarm_cdram(6 * kM, 4 * kM, 42 * kM, false, kActiveFloor, kBlock, kGranule),
           "active 6 MiB opening 4th 16 MiB block admitted (leaves 30 MiB >= 24 MiB)");
    expect(can_prewarm_cdram(4 * kM, 4 * kM, 42 * kM, true, kInactiveFloor, kBlock, kGranule),
           "inactive 4 MiB admitted right down to 32 MiB floor");
    expect(!can_prewarm_cdram(5 * kM, 4 * kM, 42 * kM, false, kInactiveFloor, kBlock, kGranule),
           "inactive 5 MiB rejected below 32 MiB floor (would leave 31 MiB)");

    // Fragmented shared heap: 28 MiB total heap_free, but next_bytes=2 MiB doesn't fit any span,
    // and kernel_free=10 MiB cannot open a new 16 MiB shared block -> must reject!
    expect(!can_prewarm_cdram(2 * kM, 28 * kM, 10 * kM, false, kActiveFloor, kBlock, kGranule),
           "fragmented heap requiring new 16 MiB block rejected when kernel_free < 16 MiB");
    expect(can_prewarm_cdram(2 * kM, 28 * kM, 10 * kM, true, kActiveFloor, kBlock, kGranule),
           "2 MiB fitting an existing span admitted when 28 - 2 >= 24 MiB");

    // Dedicated allocation (>= 8 MiB) consumes kernel_free directly and may strand a kernel block.
    // heap_free=12 MiB, kernel_free=24 MiB (usable=28 MiB): a 10 MiB dedicated alloc leaves
    // kernel_free=14 MiB (0 shared blocks), dropping usable shared to 12 MiB < 24 MiB -> reject.
    expect(!can_prewarm_cdram(10 * kM, 12 * kM, 24 * kM, false, kActiveFloor, kBlock, kGranule),
           "10 MiB dedicated alloc that strands 14 MiB kernel tail below floor is rejected");
    // With kernel_free=26 MiB, 10 MiB dedicated leaves 16 MiB kernel_free -> 12+16=28 >= 24 MiB.
    expect(can_prewarm_cdram(10 * kM, 12 * kM, 26 * kM, false, kActiveFloor, kBlock, kGranule),
           "10 MiB dedicated alloc keeping a full 16 MiB kernel block admitted");

    // Reload cliff regression: PS Vita scene reload with 5x16 = 80 MiB reserved, 58 MiB used
    // (heap_free = 22 MiB inside already-allocated shared blocks) + 10 MiB kernel tail
    // (total real CDRAM free = 32 MiB). With the GXM floors (16 MiB active / 24 MiB inactive),
    // active prewarm admits textures fitting existing shared blocks down to 16 MiB heap_free
    // (keeping 16 + 10 = 26 MiB real free and NEVER touching the 10 MiB kernel tail), while
    // fragmented requests needing a new block and speculative inactive prewarm stay blocked.
    expect(kPrewarmMinUsableCdramActive == 16 * kM && kPrewarmMinUsableCdramInactive == 24 * kM,
           "GXM prewarm floors are 16 MiB active / 24 MiB inactive");
    expect(can_prewarm_cdram(0, 22 * kM, 10 * kM, true, kPrewarmMinUsableCdramActive, kBlock, kGranule),
           "58/80 MiB + 10 MiB tail reload keeps active prewarm open");
    expect(can_prewarm_cdram(96 * 1024, 22 * kM, 10 * kM, true, kPrewarmMinUsableCdramActive, kBlock, kGranule),
           "58/80 MiB + 10 MiB tail reload admits 96 KiB texture in existing shared block");
    expect(can_prewarm_cdram(6 * kM, 22 * kM, 10 * kM, true, kPrewarmMinUsableCdramActive, kBlock, kGranule),
           "58/80 MiB + 10 MiB tail reload admits up to 6 MiB in existing shared blocks (leaves 16+10=26 MiB)");
    expect(!can_prewarm_cdram(6 * kM + 16, 22 * kM, 10 * kM, true, kPrewarmMinUsableCdramActive, kBlock, kGranule),
           "58/80 MiB + 10 MiB tail reload stops at 16 MiB usable floor");
    expect(!can_prewarm_cdram(2 * kM, 22 * kM, 10 * kM, false, kPrewarmMinUsableCdramActive, kBlock, kGranule),
           "58/80 MiB + 10 MiB tail reload still refuses new block when fragmented (never eats 10 MiB tail)");
    expect(!can_prewarm_cdram(0, 22 * kM, 10 * kM, true, kPrewarmMinUsableCdramInactive, kBlock, kGranule),
           "58/80 MiB + 10 MiB tail reload holds speculative inactive prewarm above 24 MiB floor");
    expect(can_prewarm_cdram(1 * kM, 26 * kM, 10 * kM, true, kPrewarmMinUsableCdramInactive, kBlock, kGranule),
           "54/80 MiB + 10 MiB tail reload admits 1 MiB inactive prewarm inside existing shared block");
}

void test_may_rename_upload() {
    constexpr size_t kBlock = 16 * 1024 * 1024;
    constexpr size_t kGranule = 256 * 1024;
    constexpr size_t kM = 1024 * 1024;
    constexpr size_t kCap = 4 * kM;
    constexpr size_t kVignette = 64 * 36 * 4;  // a 64x36 RGBA8 texture re-baked every frame of a tween
    FakeBackend be;
    be.max_bytes = 16 * kM;
    GxmHeap heap(be, kBlock, kGranule, "CDRAM");

    // No shared block yet: renaming would open a kernel block, so the upload waits.
    expect(!may_rename_upload(false, kVignette, 0, kCap, heap.can_fit_shared(kVignette, 16)),
           "no existing shared CDRAM block: no rename");
    expect(heap.prewarm(16 * kM) == 16 * kM, "one 16 MiB shared block");
    const int blocks_before = be.alloc_calls;
    expect(may_rename_upload(false, kVignette, 0, kCap, heap.can_fit_shared(kVignette, 16)),
           "small texture fits a shared block: rename");
    size_t got = 0;
    uint8_t* p = heap.alloc(kVignette, 16, got);
    expect(p && be.alloc_calls == blocks_before, "the rename's memory comes from the existing block, no new kernel block");
    heap.free(p, got);

    // Render targets never rename; over the frame's cap waits; a texture of half a block or more would need its own
    // kernel block, so it waits.
    expect(!may_rename_upload(true, kVignette, 0, kCap, true), "render target: no rename");
    expect(!may_rename_upload(false, 1 * kM, 3 * kM + 1, kCap, true), "over this frame's rename cap: no rename");
    expect(may_rename_upload(false, 1 * kM, 3 * kM, kCap, true), "exactly at the cap: rename");
    expect(!may_rename_upload(false, kVignette, kCap + 1, kCap, true), "cap already passed: no rename");
    expect(!may_rename_upload(false, 0, 0, kCap, true), "empty texture: no rename");
    expect(!heap.can_fit_shared(8 * kM, 16) &&
               !may_rename_upload(false, 8 * kM, 0, 16 * kM, heap.can_fit_shared(8 * kM, 16)),
           "half a block or more (own kernel block): no rename");

    // CDRAM full (the heap's limit reached): no rename, so no LPDDR spill and no eviction; the upload waits.
    size_t held_got = 0;
    uint8_t* held = heap.alloc(1 * kM, 16, held_got);
    heap.set_limit(heap.stats().used);  // used > 0, so this is a real limit (0 means none)
    expect(held && !may_rename_upload(false, kVignette, 0, kCap, heap.can_fit_shared(kVignette, 16)),
           "CDRAM at its limit: no rename");
    heap.set_limit(0);
    heap.free(held, held_got);
}

void test_shared_block_stepdown_uses_kernel_tail() {
    constexpr size_t kBlock = 16 * 1024 * 1024;
    constexpr size_t kGranule = 256 * 1024;
    constexpr size_t kM = 1024 * 1024;
    // Simulate Vita CDRAM with 42 MiB available: two 16 MiB blocks leave a 10 MiB tail (< 16 MiB).
    FakeBackend be;
    be.max_bytes = 42 * kM;
    GxmHeap heap(be, kBlock, kGranule, "CDRAM");

    size_t g0 = 0, g1 = 0, g2 = 0, g3 = 0;
    // Fill two 16 MiB blocks with 15 MiB each (only 1 MiB free in each, so neither fits >=1.5 MiB).
    uint8_t* a0 = heap.alloc(7500 * 1024, 64, g0);
    uint8_t* a1 = heap.alloc(7500 * 1024, 64, g1);
    uint8_t* b0 = heap.alloc(7500 * 1024, 64, g2);
    uint8_t* b1 = heap.alloc(7500 * 1024, 64, g3);
    expect(a0 && a1 && b0 && b1 && heap.stats().blocks == 2 && heap.stats().reserved == 32 * kM,
           "two 16 MiB blocks hold four 7.3 MiB allocations");

    // Request a 3.52 MiB RenderTexture (< 8 MiB own threshold): 16 MiB fails, step-down opens 8 MiB shared block.
    be.attempted_sizes.clear();
    size_t rt_got = 0;
    uint8_t* rt = heap.alloc(3600 * 1024, 64, rt_got);
    expect(rt != nullptr && rt_got == 3600 * 1024, "3.52 MiB RT succeeds from 10 MiB tail via 8 MiB step-down block");
    expect(be.attempted_sizes == std::vector<size_t>({16 * kM, 8 * kM}),
           "8 MiB step-down tries 16 MiB then 8 MiB");
    expect(heap.stats().blocks == 3 && heap.stats().reserved == 40 * kM, "opened 8 MiB shared block cleanly");

    // A second 3.52 MiB RT fits inside the same 8 MiB shared block with zero extra kernel blocks.
    const int calls_before = be.alloc_calls;
    size_t rt2_got = 0;
    uint8_t* rt2 = heap.alloc(3600 * 1024, 64, rt2_got);
    expect(rt2 != nullptr && be.alloc_calls == calls_before, "second 3.52 MiB RT fits inside the 8 MiB shared block");

    // Freeing one stepped-down allocation allows reuse of that span without opening another kernel block.
    heap.free(rt, rt_got);
    rt = nullptr;
    size_t rt3_got = 0;
    uint8_t* rt3 = heap.alloc(3600 * 1024, 64, rt3_got);
    expect(rt3 != nullptr && be.alloc_calls == calls_before, "freed stepped-down span is reused with no new block");

    // Freeing all allocations in the stepped-down block marks it empty and releasable.
    heap.free(rt2, rt2_got);
    heap.free(rt3, rt3_got);
    expect(heap.release_empty_shared() == 8 * kM && heap.stats().blocks == 2,
           "empty stepped-down shared block releases cleanly back to backend");

    // Exact granule-aligned tail fallback: 3600 KiB aligns up to 3840 KiB (15 * 256 KiB).
    // With 3840 KiB left above the two 16 MiB blocks, 16 -> 8 -> 4 MiB all fail and 3840 KiB succeeds.
    be.max_bytes = 32 * kM + 3840 * 1024;
    be.attempted_sizes.clear();
    size_t exact_got = 0;
    uint8_t* exact = heap.alloc(3600 * 1024, 64, exact_got);
    expect(exact != nullptr && exact_got == 3600 * 1024, "3600 KiB succeeds via exact granule-aligned 3840 KiB tail");
    expect(be.attempted_sizes == std::vector<size_t>({16 * kM, 8 * kM, 4 * kM, 3840 * 1024}),
           "exact-tail fallback tries 16 MiB -> 8 MiB -> 4 MiB -> 3840 KiB");
    expect(heap.stats().blocks == 3 && heap.stats().reserved == 32 * kM + 3840 * 1024,
           "exact-tail block reserved exact 3840 KiB");

    // Free and reallocate inside the exact-tail block to verify reuse before releasing it.
    const int calls_exact = be.alloc_calls;
    heap.free(exact, exact_got);
    size_t exact2_got = 0;
    uint8_t* exact2 = heap.alloc(3600 * 1024, 64, exact2_got);
    expect(exact2 != nullptr && be.alloc_calls == calls_exact, "freed exact-tail block is reused without new backend alloc");
    heap.free(exact2, exact2_got);
    expect(heap.release_empty_shared() == 3840 * 1024 && heap.stats().blocks == 2,
           "empty exact-tail block releases cleanly");

    // Terminal failure: only 3584 KiB remains (< 3840 KiB aligned request). All step-down attempts fail
    // and leave heap stats and backend live bytes unchanged.
    be.max_bytes = 32 * kM + 3584 * 1024;
    const HeapStats st_before = heap.stats();
    const size_t live_before = be.live_bytes;
    be.attempted_sizes.clear();
    size_t fail_got = 1234;
    uint8_t* fail = heap.alloc(3600 * 1024, 64, fail_got);
    expect(fail == nullptr, "3600 KiB fails when kernel tail is only 3584 KiB");
    expect(be.attempted_sizes == std::vector<size_t>({16 * kM, 8 * kM, 4 * kM, 3840 * 1024}),
           "terminal failure exhausts 16 MiB -> 8 MiB -> 4 MiB -> 3840 KiB");
    expect(heap.stats().blocks == st_before.blocks && heap.stats().reserved == st_before.reserved &&
               heap.stats().used == st_before.used && be.live_bytes == live_before,
           "terminal failure leaves heap stats and backend allocations unchanged");

    heap.free(a0, g0);
    heap.free(a1, g1);
    heap.free(b0, g2);
    heap.free(b1, g3);
    expect(heap.release_empty_shared() == 32 * kM && be.live_bytes == 0 && be.bad_frees == 0,
           "all memory freed cleanly");
}

void test_should_reclaim_before_grow_and_deficit() {
    constexpr size_t kM = 1024u * 1024u;
    constexpr size_t kTarget = 16 * kM;
    constexpr size_t kBlock = 16 * kM;

    // Disabled when target == 0.
    expect(!should_reclaim_before_grow(kBlock, 0, 0) && headroom_deficit(kBlock, 0, 0) == 0,
           "target 0 disables proactive reclaim");

    // Vita shared-block progression (90 -> 74 -> 58 -> 42 -> 26 MiB free).
    expect(!should_reclaim_before_grow(kBlock, 74 * kM, kTarget) && headroom_deficit(kBlock, 74 * kM, kTarget) == 0,
           "74 MiB free -> 16 MiB grow stays above 16 MiB headroom");
    expect(!should_reclaim_before_grow(kBlock, 42 * kM, kTarget) && headroom_deficit(kBlock, 42 * kM, kTarget) == 0,
           "42 MiB free -> 16 MiB grow leaves 26 MiB >= 16 MiB");
    expect(!should_reclaim_before_grow(kBlock, 32 * kM, kTarget) && headroom_deficit(kBlock, 32 * kM, kTarget) == 0,
           "32 MiB free -> 16 MiB grow leaves exact 16 MiB headroom");
    expect(should_reclaim_before_grow(kBlock, 31 * kM, kTarget) && headroom_deficit(kBlock, 31 * kM, kTarget) == 1 * kM,
           "31 MiB free -> 16 MiB grow breaches 16 MiB headroom by 1 MiB");
    expect(should_reclaim_before_grow(kBlock, 26 * kM, kTarget) && headroom_deficit(kBlock, 26 * kM, kTarget) == 6 * kM,
           "Vita 4->5 block (26 MiB free) triggers proactive reclaim with 6 MiB deficit");
    expect(should_reclaim_before_grow(kBlock, 16 * kM, kTarget) && headroom_deficit(kBlock, 16 * kM, kTarget) == 16 * kM,
           "16 MiB free at target triggers proactive reclaim");
    expect(should_reclaim_before_grow(kBlock, 10 * kM, kTarget) && headroom_deficit(kBlock, 10 * kM, kTarget) == 22 * kM,
           "10 MiB free below target triggers proactive reclaim");
    expect(should_reclaim_before_grow(kBlock, 0, kTarget) && headroom_deficit(kBlock, 0, kTarget) == 32 * kM,
           "0 MiB free triggers proactive reclaim without underflow");

    // Dedicated allocations (>= 8 MiB).
    expect(!should_reclaim_before_grow(10 * kM, 26 * kM, kTarget) && headroom_deficit(10 * kM, 26 * kM, kTarget) == 0,
           "10 MiB dedicated at 26 MiB free leaves exact 16 MiB headroom");
    expect(should_reclaim_before_grow(10 * kM, 25 * kM, kTarget) && headroom_deficit(10 * kM, 25 * kM, kTarget) == 1 * kM,
           "10 MiB dedicated at 25 MiB free breaches headroom by 1 MiB");
}

void test_try_alloc_existing_vs_grow_and_alloc() {
    constexpr size_t kM = 1024u * 1024u;
    constexpr size_t kBlock = 16 * kM;
    constexpr size_t kGranule = 256 * 1024;
    FakeBackend be;
    be.max_bytes = 64 * kM;
    GxmHeap heap(be, kBlock, kGranule, "CDRAM");

    size_t got = 0;
    // Empty heap: try_alloc_existing never allocates a kernel block.
    expect(heap.try_alloc_existing(1 * kM, 64, got) == nullptr && be.alloc_calls == 0,
           "try_alloc_existing on empty heap allocates no kernel block");

    // grow_and_alloc opens one shared block and fits the request.
    uint8_t* p0 = heap.grow_and_alloc(4 * kM, 64, got);
    expect(p0 != nullptr && got == 4 * kM && be.alloc_calls == 1, "grow_and_alloc opens shared block");

    // Subsequent shared alloc fits via try_alloc_existing with zero kernel calls.
    uint8_t* p1 = heap.try_alloc_existing(4 * kM, 64, got);
    expect(p1 != nullptr && got == 4 * kM && be.alloc_calls == 1, "try_alloc_existing reuses existing shared block");

    // Dedicated request (>= 8 MiB) never fits in existing shared blocks.
    expect(heap.try_alloc_existing(8 * kM, 64, got) == nullptr && be.alloc_calls == 1,
           "try_alloc_existing refuses dedicated size without growing");
    uint8_t* ded = heap.grow_and_alloc(8 * kM, 64, got);
    expect(ded != nullptr && got == 8 * kM && be.alloc_calls == 2 && be.own_alloc_calls == 1,
           "grow_and_alloc opens dedicated block for >= 8 MiB");

    heap.free(ded, 8 * kM);
    heap.free(p1, 4 * kM);
    heap.free(p0, 4 * kM);
    expect(heap.release_empty_shared() == kBlock && be.live_bytes == 0 && be.bad_frees == 0,
           "try_alloc_existing vs grow_and_alloc frees cleanly");
}

void test_proactive_reclaim_vita_geometry_and_headroom() {
    constexpr size_t kM = 1024u * 1024u;
    constexpr size_t kBlock = 16 * kM;
    constexpr size_t kGranule = 256 * 1024;
    // Simulate PS Vita post-init CDRAM: 90 MiB total free in kernel.
    FakeBackend be;
    be.max_bytes = 90 * kM;
    GxmHeap heap(be, kBlock, kGranule, "CDRAM");

    HeadroomReclaimConfig cfg;
    cfg.target_kernel_free = 16 * kM;
    cfg.min_reclaim_bytes = 4 * kM;
    cfg.max_attempts = 4;
    cfg.empty_cooldown_frames = 60;
    HeadroomReclaimState st;

    auto kfree = [&] { return be.max_bytes - be.live_bytes; };

    struct FakeTex {
        uint8_t* ptr = nullptr;
        size_t size = 0;
        bool reclaimable = false;
    };
    std::vector<FakeTex> live_textures;
    int reclaim_calls = 0;
    int kernel_queries = 0;
    auto query_kfree = [&] {
        kernel_queries++;
        return kfree();
    };
    auto reclaim_fn = [&](size_t need, ReclaimMode rmode) -> size_t {
        expect(rmode == ReclaimMode::SoftProactive, "4->5 block reclaim uses SoftProactive");
        reclaim_calls++;
        size_t freed = 0;
        for (auto it = live_textures.begin(); it != live_textures.end();) {
            if (!it->reclaimable) {
                ++it;
                continue;
            }
            heap.free(it->ptr, it->size);
            freed += it->size;
            it = live_textures.erase(it);
            if (need > 0 && freed >= need) break;
        }
        return freed;
    };

    // Allocate 64 MiB (4 x 16 MiB blocks: 32 x 2 MiB textures, half live and half unused prewarmed).
    // Kernel free drops 90 -> 74 -> 58 -> 42 -> 26 MiB: all >= 16 MiB headroom, so zero reclaims.
    for (int i = 0; i < 32; ++i) {
        size_t got = 0;
        uint8_t* p = alloc_with_reclaim(heap, 2 * kM, 256, got, true, 1, cfg, st, query_kfree, reclaim_fn, [] {});
        expect(p != nullptr && got == 2 * kM, "initial 64 MiB fill alloc " + std::to_string(i));
        live_textures.push_back({p, got, (i % 2) == 1});
    }
    expect(be.alloc_calls == 4 && kfree() == 26 * kM, "4 shared blocks allocated, 26 MiB kernel CDRAM free");
    expect(reclaim_calls == 0 && st.proactive_triggers == 0, "growth above headroom never triggers reclaim");
    expect(kernel_queries == 4, "normal allocs from existing blocks never query kernel memory");

    // Next 2 MiB allocation would require opening a 5th 16 MiB block (dropping kernel_free 26 -> 10 < 16 MiB).
    // Proactive reclaim must fire FIRST, reclaim a 4 MiB batch (2 x 2 MiB unused prewarmed textures),
    // and satisfy the 2 MiB allocation inside the existing 4 blocks without growing kernel memory!
    size_t got = 0;
    uint8_t* p_next = alloc_with_reclaim(heap, 2 * kM, 256, got, true, 2, cfg, st, query_kfree, reclaim_fn, [] {});
    expect(p_next != nullptr && got == 2 * kM, "2 MiB alloc succeeds after proactive reclaim");
    expect(be.alloc_calls == 4 && kfree() == 26 * kM, "5th kernel block avoided; kernel CDRAM stays at 26 MiB");
    expect(reclaim_calls == 1 && st.proactive_triggers == 1 && st.proactive_satisfied == 1,
           "exactly one proactive reclaim pass satisfied the allocation");
    expect(st.proactive_bytes_reclaimed == 4 * kM, "proactive reclaim requested 4 MiB minimum cushion");
    live_textures.push_back({p_next, got, false});

    // Another 2 MiB allocation now fits inside the remaining 2 MiB cushion with zero reclaim and zero kernel queries.
    const int queries_before = kernel_queries;
    uint8_t* p_cushion = alloc_with_reclaim(heap, 2 * kM, 256, got, true, 2, cfg, st, query_kfree, reclaim_fn, [] {});
    expect(p_cushion != nullptr && be.alloc_calls == 4 && reclaim_calls == 1 && kernel_queries == queries_before,
           "reclaimed 4 MiB cushion absorbs follow-up allocation without rescanning or growing");
    live_textures.push_back({p_cushion, got, false});

    for (const auto& t : live_textures) heap.free(t.ptr, t.size);
    expect(heap.release_empty_shared() == 64 * kM && be.live_bytes == 0 && be.bad_frees == 0,
           "vita geometry test frees cleanly");
}

void test_proactive_reclaim_fragmentation_and_retired_fences() {
    constexpr size_t kM = 1024u * 1024u;
    constexpr size_t kBlock = 16 * kM;
    constexpr size_t kGranule = 256 * 1024;
    // 1. Fragmentation retry: first 4 MiB reclaim frees non-adjacent 2 MiB spans across 2 blocks
    //    (cannot fit 4 MiB contiguous); second pass frees adjacent 2 MiB spans that coalesce into 4 MiB.
    {
        FakeBackend be;
        be.max_bytes = 42 * kM;  // 2 x 16 MiB = 32 MiB reserved, 10 MiB kernel free (< 16 MiB headroom)
        GxmHeap heap(be, kBlock, kGranule, "CDRAM");
        HeadroomReclaimConfig cfg;
        cfg.target_kernel_free = 16 * kM;
        cfg.min_reclaim_bytes = 4 * kM;
        cfg.max_attempts = 4;
        HeadroomReclaimState st;

        // Fill 2 blocks with 16 x 2 MiB allocations: [0..7] in block 0, [8..15] in block 1.
        std::vector<uint8_t*> ptrs;
        for (int i = 0; i < 16; ++i) {
            size_t g = 0;
            ptrs.push_back(heap.alloc(2 * kM, 64, g));
        }
        expect(be.alloc_calls == 2 && (be.max_bytes - be.live_bytes) == 10 * kM, "fragmentation setup");

        // Pass 0 frees ptrs[0] (block 0) and ptrs[8] (block 1): 4 MiB freed, max contiguous 2 MiB.
        // Pass 1 frees ptrs[1] (block 0, adjacent to ptrs[0] -> coalesces to 4 MiB!) and ptrs[9].
        int pass = 0;
        auto reclaim_fn = [&](size_t /*need*/, ReclaimMode /*mode*/) -> size_t {
            if (pass == 0) {
                pass++;
                heap.free(ptrs[0], 2 * kM);
                ptrs[0] = nullptr;
                heap.free(ptrs[8], 2 * kM);
                ptrs[8] = nullptr;
                return 4 * kM;
            }
            if (pass == 1) {
                pass++;
                heap.free(ptrs[1], 2 * kM);
                ptrs[1] = nullptr;
                heap.free(ptrs[9], 2 * kM);
                ptrs[9] = nullptr;
                return 4 * kM;
            }
            return 0;
        };

        size_t got = 0;
        uint8_t* big = alloc_with_reclaim(
            heap, 4 * kM, 64, got, true, 10, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn, [] {});
        expect(big != nullptr && got == 4 * kM && be.alloc_calls == 2 && pass == 2 && st.proactive_satisfied == 1,
               "fragmentation retry coalesces freed spans across 2 passes without growing kernel memory");
        heap.free(big, got);
        for (uint8_t* p : ptrs)
            if (p) heap.free(p, 2 * kM);
        expect(heap.release_empty_shared() == 32 * kM && be.live_bytes == 0, "fragmentation test frees cleanly");
    }

    // 2. GPU fence safety: reclaimed textures still in flight stay in RetiredQueue and are NEVER freed
    //    prematurely; alloc_with_reclaim safely grows instead of corrupting in-flight GPU memory.
    {
        FakeBackend be;
        be.max_bytes = 42 * kM;
        GxmHeap heap(be, kBlock, kGranule, "CDRAM");
        HeadroomReclaimConfig cfg;
        cfg.target_kernel_free = 16 * kM;
        cfg.min_reclaim_bytes = 4 * kM;
        cfg.max_attempts = 4;
        HeadroomReclaimState st;

        std::vector<uint8_t*> ptrs;
        for (int i = 0; i < 8; ++i) {
            size_t g = 0;
            ptrs.push_back(heap.alloc(4 * kM, 64, g));
        }
        expect(be.alloc_calls == 2 && (be.max_bytes - be.live_bytes) == 10 * kM, "retired fence setup");

        RetiredQueue<std::pair<uint8_t*, size_t>> retired;
        uint64_t gpu_done_scene = 5;
        bool in_flight_retired = false;
        auto reclaim_fn = [&](size_t /*need*/, ReclaimMode /*mode*/) -> size_t {
            if (in_flight_retired) return 0;
            in_flight_retired = true;
            // Texture still read by in-flight scene 6 (> gpu_done_scene == 5).
            retired.push({ptrs[0], 4 * kM}, 6);
            ptrs[0] = nullptr;
            return 4 * kM;
        };
        auto collect_fn = [&] {
            retired.collect([&](uint64_t s) { return s <= gpu_done_scene; },
                            [&](std::pair<uint8_t*, size_t> a) { heap.free(a.first, a.second); });
        };

        size_t got = 0;
        uint8_t* p = alloc_with_reclaim(
            heap, 4 * kM, 64, got, true, 20, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn,
            collect_fn);
        expect(p != nullptr && got == 4 * kM && heap.stats().blocks == 3 && heap.stats().reserved == 40 * kM &&
                   retired.size() == 1,
               "in-flight retired allocation is NOT freed prematurely; heap grows cleanly via 8 MiB step-down");

        // Once scene 6 completes, collect_retired frees it cleanly.
        gpu_done_scene = 6;
        collect_fn();
        expect(retired.empty(), "retired allocation freed once GPU fence completes");

        heap.free(p, got);
        for (uint8_t* q : ptrs)
            if (q) heap.free(q, 4 * kM);
        expect(heap.release_empty_shared() == 40 * kM && be.live_bytes == 0 && be.bad_frees == 0,
               "retired fence test frees cleanly");
    }
}

void test_proactive_reclaim_no_thrash_cooldown_and_oom_fallback() {
    constexpr size_t kM = 1024u * 1024u;
    constexpr size_t kBlock = 16 * kM;
    constexpr size_t kGranule = 256 * 1024;
    FakeBackend be;
    be.max_bytes = 90 * kM;
    GxmHeap heap(be, kBlock, kGranule, "CDRAM");

    HeadroomReclaimConfig cfg;
    cfg.target_kernel_free = 16 * kM;
    cfg.min_reclaim_bytes = 4 * kM;
    cfg.max_attempts = 4;
    cfg.empty_cooldown_frames = 60;
    HeadroomReclaimState st;

    std::vector<std::pair<uint8_t*, size_t>> live;
    // Fill 4 x 16 MiB = 64 MiB with 100% live (non-reclaimable) allocations -> 26 MiB kernel free.
    for (int i = 0; i < 16; ++i) {
        size_t g = 0;
        uint8_t* p = heap.alloc(4 * kM, 64, g);
        live.push_back({p, g});
    }
    expect(be.alloc_calls == 4 && (be.max_bytes - be.live_bytes) == 26 * kM, "cooldown test setup");

    int reclaim_calls = 0;
    int soft_calls = 0;
    int hard_calls = 0;
    int oom_calls = 0;
    bool oom_can_reclaim = false;
    auto reclaim_fn = [&](size_t /*need*/, ReclaimMode rmode) -> size_t {
        reclaim_calls++;
        if (rmode == ReclaimMode::SoftProactive) soft_calls++;
        else if (rmode == ReclaimMode::HardProactive) hard_calls++;
        else oom_calls++;
        if (rmode == ReclaimMode::Oom && oom_can_reclaim && !live.empty()) {
            auto [p, s] = live.back();
            live.pop_back();
            heap.free(p, s);
            return s;
        }
        return 0;
    };

    // Frame 10: 4 MiB alloc triggers SoftProactive once (26 - 16 = 10 >= 6 MiB emergency floor),
    // gets 0, sets soft cooldown [10..70), grows 5th 16 MiB block.
    size_t got = 0;
    uint8_t* p0 = alloc_with_reclaim(
        heap, 4 * kM, 64, got, true, 10, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn, [] {});
    expect(p0 != nullptr && be.alloc_calls == 5 && soft_calls == 1 && hard_calls == 0 && st.cooldown_until_frame == 70,
           "empty SoftProactive reclaim falls through to clean growth and sets soft cooldown");
    live.push_back({p0, got});

    // Fill the rest of the 5th block (12 MiB): zero reclaims (existing block).
    for (int i = 0; i < 3; ++i) {
        uint8_t* p = alloc_with_reclaim(
            heap, 4 * kM, 64, got, true, 15, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn, [] {});
        expect(p != nullptr, "fill 5th block " + std::to_string(i));
        live.push_back({p, got});
    }
    expect(reclaim_calls == 1 && be.alloc_calls == 5, "allocs inside new 5th block trigger zero reclaims");

    // Frame 20 (still in soft cooldown < 70): next 4 MiB needs step-down 8 MiB block (kernel_free = 10 MiB;
    // post-grow breaches 6 MiB emergency floor). Soft cooldown MUST NOT suppress escalating to HardProactive!
    // HardProactive runs once, gets 0, arms emergency cooldown [20..80), and step-down succeeds cleanly.
    uint8_t* p1 = alloc_with_reclaim(
        heap, 4 * kM, 64, got, true, 20, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn, [] {});
    expect(p1 != nullptr && hard_calls == 1 && st.proactive_emergency_triggers == 1 &&
               st.emergency_cooldown_until_frame == 80,
           "entering emergency zone escalates to HardProactive even while soft cooldown is active");
    live.push_back({p1, got});

    // Fill remaining 4 MiB of the 8 MiB step-down block (now 88 MiB reserved, 2 MiB kernel free).
    uint8_t* p2 = alloc_with_reclaim(
        heap, 4 * kM, 64, got, true, 25, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn, [] {});
    expect(p2 != nullptr && reclaim_calls == 2, "remaining 4 MiB of step-down block fits");
    live.push_back({p2, got});

    // Frame 30 (still in emergency cooldown < 80!), true OOM: 4 MiB won't fit in 2 MiB kernel tail.
    // HardProactive is skipped by emergency cooldown, grow_and_alloc fails, and OOM reclaim MUST STILL RUN!
    oom_can_reclaim = true;
    uint8_t* p3 = alloc_with_reclaim(
        heap, 4 * kM, 64, got, true, 30, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn, [] {});
    expect(p3 != nullptr && st.proactive_skipped_cooldown == 1 && st.oom_reclaims == 1 && oom_calls == 1,
           "OOM reclaim still fires on true OOM even while emergency proactive cooldown is active");
    live.push_back({p3, got});

    // Once emergency cooldown expires (frame 80), HardProactive is active again, and on-demand OOM reclaim
    // STILL runs after grow_and_alloc fails (so a cold texture becoming fence-ready on OOM is recovered).
    oom_can_reclaim = false;
    uint8_t* p4 = alloc_with_reclaim(
        heap, 4 * kM, 64, got, true, 80, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn, [] {});
    expect(p4 == nullptr && hard_calls == 2 && oom_calls == 2 && st.proactive_triggers == 3 && st.oom_reclaims == 1,
           "expired emergency cooldown re-enables HardProactive and still attempts OOM reclaim on failed grow");

    for (auto [p, s] : live) heap.free(p, s);
    expect(heap.release_empty_shared() == 88 * kM && be.live_bytes == 0 && be.bad_frees == 0,
           "cooldown and OOM fallback test frees cleanly");
}

void test_proactive_zero_does_not_skip_recoverable_oom() {
    constexpr size_t kM = 1024u * 1024u;
    constexpr size_t kBlock = 16 * kM;
    constexpr size_t kGranule = 256 * 1024;
    FakeBackend be;
    be.max_bytes = 32 * kM;  // 2 x 16 MiB = full CDRAM, 0 MiB kernel free
    GxmHeap heap(be, kBlock, kGranule, "CDRAM");

    std::vector<std::pair<uint8_t*, size_t>> live;
    for (int i = 0; i < 8; ++i) {
        size_t g = 0;
        live.push_back({heap.alloc(4 * kM, 64, g), g});
    }
    expect(be.live_bytes == 32 * kM, "recoverable OOM setup fills CDRAM");

    HeadroomReclaimConfig cfg;
    cfg.target_kernel_free = 16 * kM;
    cfg.min_reclaim_bytes = 4 * kM;
    HeadroomReclaimState st;

    // Simulate a cold texture whose GPU fence is not yet done during proactive reclaim (call #1 returns 0),
    // then finishes by the time grow_and_alloc fails with true OOM (call #2 frees 4 MiB).
    int calls = 0;
    auto reclaim_fn = [&](size_t /*need*/, ReclaimMode /*mode*/) -> size_t {
        calls++;
        if (calls == 1) return 0;  // proactive pass: fence still in flight
        auto [p, s] = live.back();
        live.pop_back();
        heap.free(p, s);
        return s;
    };

    size_t got = 0;
    uint8_t* p = alloc_with_reclaim(
        heap, 4 * kM, 64, got, true, 10, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn, [] {});
    expect(p != nullptr && got == 4 * kM && calls == 2 && st.proactive_triggers == 1 && st.oom_reclaims == 1,
           "zero proactive reclaim never skips on-demand OOM reclaim when cold texture becomes fence-ready");
    live.push_back({p, got});

    for (auto [q, s] : live) heap.free(q, s);
    expect(heap.release_empty_shared() == 32 * kM && be.live_bytes == 0 && be.bad_frees == 0,
           "recoverable OOM test frees cleanly");
}

void test_shared_alloc_stops_evicting_when_headroom_restored() {
    constexpr size_t kM = 1024u * 1024u;
    constexpr size_t kBlock = 16 * kM;
    constexpr size_t kGranule = 256 * 1024;
    // 90 MiB capacity: 2 x 16 MiB full shared blocks (32 MiB) + 4 x 8 MiB reclaimable dedicated textures (32 MiB)
    // = 64 MiB used, 26 MiB kernel free. Requesting a 4 MiB shared texture needs a 16 MiB shared block (26 - 16 = 10 < 16).
    // Evicting ONE 8 MiB dedicated texture restores kernel_free to 34 MiB (34 - 16 = 18 >= 16), so eviction MUST stop!
    FakeBackend be;
    be.max_bytes = 90 * kM;
    GxmHeap heap(be, kBlock, kGranule, "CDRAM");

    std::vector<std::pair<uint8_t*, size_t>> shared_live;
    for (int i = 0; i < 8; ++i) {
        size_t g = 0;
        shared_live.push_back({heap.alloc(4 * kM, 64, g), g});
    }
    std::vector<std::pair<uint8_t*, size_t>> ded_reclaimable;
    for (int i = 0; i < 4; ++i) {
        size_t g = 0;
        ded_reclaimable.push_back({heap.alloc(8 * kM, 64, g), g});
    }
    expect(be.live_bytes == 64 * kM && (be.max_bytes - be.live_bytes) == 26 * kM,
           "shared headroom-restored setup: 32 MiB shared + 4x8 MiB dedicated = 26 MiB kernel free");

    HeadroomReclaimConfig cfg;
    cfg.target_kernel_free = 16 * kM;
    cfg.min_reclaim_bytes = 4 * kM;
    cfg.max_attempts = 4;
    HeadroomReclaimState st;

    int reclaim_calls = 0;
    auto reclaim_fn = [&](size_t /*need*/, ReclaimMode /*mode*/) -> size_t {
        reclaim_calls++;
        if (ded_reclaimable.empty()) return 0;
        auto [p, s] = ded_reclaimable.back();
        ded_reclaimable.pop_back();
        heap.free(p, s);
        return s;
    };

    size_t got = 0;
    uint8_t* p = alloc_with_reclaim(
        heap, 4 * kM, 64, got, true, 5, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn, [] {});
    expect(p != nullptr && got == 4 * kM, "4 MiB shared alloc succeeds after restoring kernel headroom");
    expect(reclaim_calls == 1 && ded_reclaimable.size() == 3 && st.proactive_satisfied == 1 && !st.cooldown_active,
           "stops after evicting ONE 8 MiB dedicated texture once post-grow headroom (18 MiB) >= 16 MiB");
    expect((be.max_bytes - be.live_bytes) == 18 * kM, "post-grow kernel free is 18 MiB >= 16 MiB target");
    shared_live.push_back({p, got});

    for (auto [q, s] : ded_reclaimable) heap.free(q, s);
    for (auto [q, s] : shared_live) heap.free(q, s);
    expect(heap.release_empty_shared() == 48 * kM && be.live_bytes == 0 && be.bad_frees == 0,
           "shared headroom-restored test frees cleanly");
}

void test_fragmented_max_attempts_sets_cooldown() {
    constexpr size_t kM = 1024u * 1024u;
    constexpr size_t kBlock = 16 * kM;
    constexpr size_t kGranule = 256 * 1024;
    // 90 MiB capacity: 4 x 16 MiB full shared blocks (32 x 2 MiB) -> 26 MiB kernel free.
    // 4 fragmented reclaim passes each free two non-adjacent 2 MiB holes (4 MiB per pass, never contiguous 4 MiB).
    // After hitting max_attempts == 4 without fitting or restoring headroom, cooldown MUST be set (even at frame 0!).
    FakeBackend be;
    be.max_bytes = 90 * kM;
    GxmHeap heap(be, kBlock, kGranule, "CDRAM");

    std::vector<uint8_t*> slots;
    for (int i = 0; i < 32; ++i) {
        size_t g = 0;
        slots.push_back(heap.alloc(2 * kM, 64, g));
    }
    expect(be.live_bytes == 64 * kM && (be.max_bytes - be.live_bytes) == 26 * kM, "4-pass fragmented cooldown setup");

    // Non-adjacent indices (even indices in each block) so no two freed 2 MiB slots ever coalesce into 4 MiB.
    const int victims[10] = {0, 2, 8, 10, 16, 18, 24, 26, 4, 12};
    int next_victim = 0;
    int reclaim_calls = 0;
    auto reclaim_fn = [&](size_t need, ReclaimMode /*mode*/) -> size_t {
        reclaim_calls++;
        size_t freed = 0;
        while (next_victim < 10 && freed < need) {
            const int idx = victims[next_victim++];
            heap.free(slots[idx], 2 * kM);
            slots[idx] = nullptr;
            freed += 2 * kM;
        }
        return freed;
    };

    HeadroomReclaimConfig cfg;
    cfg.target_kernel_free = 16 * kM;
    cfg.emergency_kernel_free = 0;  // single-tier soft cooldown check across repeated growths
    cfg.min_reclaim_bytes = 4 * kM;
    cfg.max_attempts = 4;
    cfg.empty_cooldown_frames = 60;
    HeadroomReclaimState st;

    // Frame 0: 4 MiB contiguous alloc hits all 4 fragmented reclaim passes without fitting, sets cooldown, grows 5th block.
    size_t got = 0;
    uint8_t* p0 = alloc_with_reclaim(
        heap, 4 * kM, 64, got, true, 0, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn, [] {});
    expect(p0 != nullptr && reclaim_calls == 4 && st.proactive_triggers == 1 && st.cooldown_active &&
               st.cooldown_until_frame == 60,
           "hitting max_attempts due to fragmentation sets cooldown even at frame 0");

    // Fill the rest of the 5th block, then request another 4 MiB on frame 0 (requiring 8 MiB step-down):
    // cooldown MUST suppress another 4-pass scan in the same frame!
    std::vector<std::pair<uint8_t*, size_t>> extra = {{p0, got}};
    for (int i = 0; i < 3; ++i) {
        size_t g = 0;
        extra.push_back({heap.alloc(4 * kM, 64, g), g});
    }
    size_t got1 = 0;
    uint8_t* p1 = alloc_with_reclaim(
        heap, 4 * kM, 64, got1, true, 0, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn, [] {});
    expect(p1 != nullptr && reclaim_calls == 4 && st.proactive_skipped_cooldown == 1,
           "same-frame growth after fragmented 4-pass miss skips proactive reclaim via cooldown");
    extra.push_back({p1, got1});

    for (auto [q, s] : extra) heap.free(q, s);
    for (uint8_t* q : slots)
        if (q) heap.free(q, 2 * kM);
    expect(heap.release_empty_shared() == 88 * kM && be.live_bytes == 0 && be.bad_frees == 0,
           "fragmented 4-pass cooldown test frees cleanly");
}

void test_proactive_reclaim_dedicated_alloc() {
    constexpr size_t kM = 1024u * 1024u;
    constexpr size_t kBlock = 16 * kM;
    constexpr size_t kGranule = 256 * 1024;

    // 1. Dedicated alloc with empty shared blocks already present: preserves recently-emptied/prewarmed
    //    blocks during idle hysteresis, and once continuously idle >= empty_shared_idle_frames releases
    //    ONLY 1 empty shared block to recover kernel headroom with zero texture evictions.
    {
        FakeBackend be;
        be.max_bytes = 68 * kM;
        GxmHeap heap(be, kBlock, kGranule, "CDRAM");
        expect(heap.prewarm(48 * kM) == 48 * kM, "prewarm 3 x 16 MiB shared blocks (20 MiB kernel free)");
        HeadroomReclaimConfig cfg;
        cfg.target_kernel_free = 16 * kM;
        cfg.empty_shared_idle_frames = 180;
        HeadroomReclaimState st;

        int reclaim_calls = 0;
        size_t got = 0;
        // Frame 1: blocks were never observed idle yet -> preserved (stamps idle timer), dedicated fits in 20 MiB.
        uint8_t* ded0 = alloc_with_reclaim(
            heap, 10 * kM, 256, got, true, 1, cfg, st, [&] { return be.max_bytes - be.live_bytes; },
            [&](size_t, ReclaimMode) {
                reclaim_calls++;
                return size_t(0);
            },
            [] {});
        expect(ded0 != nullptr && got == 10 * kM && heap.stats().blocks == 4 && be.shared_free_calls == 0,
               "recently prewarmed empty shared blocks are preserved under idle hysteresis");
        heap.free(ded0, got);
        st.reset_cooldown();
        reclaim_calls = 0;

        // Frame 181 (180 continuous idle frames later): 10 MiB dedicated at 20 MiB kernel free -> deficit = 6 MiB ->
        // releases ONLY 1 x 16 MiB idle shared block -> 36 MiB free -> 0 texture evictions!
        uint8_t* ded = alloc_with_reclaim(
            heap, 10 * kM, 256, got, true, 181, cfg, st, [&] { return be.max_bytes - be.live_bytes; },
            [&](size_t, ReclaimMode) {
                reclaim_calls++;
                return size_t(0);
            },
            [] {});
        expect(ded != nullptr && got == 10 * kM && reclaim_calls == 0,
               "dedicated alloc recovers headroom from one idle empty shared block with zero texture evictions");
        expect(heap.stats().blocks == 3 && (be.max_bytes - be.live_bytes) == 26 * kM,
               "kept 2 warm shared blocks (32 MiB) + 10 MiB dedicated, 26 MiB kernel free >= 16 MiB");
        heap.free(ded, got);
        expect(heap.release_empty_shared() == 32 * kM && be.live_bytes == 0, "dedicated empty-shared test clean");
    }

    // 2. Dedicated alloc when all shared blocks hold reclaimable textures: proactive reclaim empties a
    //    shared block, releases it back to kernel CDRAM, and preserves headroom.
    {
        FakeBackend be;
        be.max_bytes = 48 * kM;
        GxmHeap heap(be, kBlock, kGranule, "CDRAM");
        std::vector<uint8_t*> b0, b1;
        for (int i = 0; i < 4; ++i) {
            size_t g = 0;
            b0.push_back(heap.alloc(4 * kM, 64, g));
        }
        for (int i = 0; i < 4; ++i) {
            size_t g = 0;
            b1.push_back(heap.alloc(4 * kM, 64, g));
        }
        expect((be.max_bytes - be.live_bytes) == 16 * kM, "2 full blocks leave 16 MiB kernel free");

        HeadroomReclaimConfig cfg;
        cfg.target_kernel_free = 16 * kM;
        cfg.min_reclaim_bytes = 4 * kM;
        cfg.max_attempts = 4;
        HeadroomReclaimState st;

        auto reclaim_fn = [&](size_t need, ReclaimMode /*mode*/) -> size_t {
            size_t freed = 0;
            while (!b1.empty() && freed < need) {
                heap.free(b1.back(), 4 * kM);
                b1.pop_back();
                freed += 4 * kM;
            }
            return freed;
        };

        size_t got = 0;
        // Frame 200 (>= 180 frames after frame-0 prewarm in b1): proactive reclaim empties b1 and trims it.
        uint8_t* ded = alloc_with_reclaim(
            heap, 10 * kM, 256, got, true, 200, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn, [] {});
        expect(ded != nullptr && got == 10 * kM && st.proactive_satisfied == 1,
               "dedicated alloc reclaims and releases emptied shared block to preserve headroom");
        expect(b1.empty() && (be.max_bytes - be.live_bytes) == 22 * kM,
               "emptied shared block returned to kernel; 22 MiB kernel free >= 16 MiB after 10 MiB dedicated alloc");
        heap.free(ded, got);
        for (uint8_t* p : b0) heap.free(p, 4 * kM);
        expect(heap.release_empty_shared() == 16 * kM && be.live_bytes == 0, "dedicated reclaim test clean");
    }
}

void test_mixed_per_frame_rt_and_dedicated_no_thrash() {
    constexpr size_t kM = 1024u * 1024u;
    constexpr size_t kBlock = 16 * kM;
    constexpr size_t kGranule = 256 * 1024;
    // Fragmented 32 x 2 MiB heap (4 blocks, every 8th freed -> four 2 MiB holes = 8 MiB aggregate free)
    // + 4 MiB per-frame RT (opens 5th 16 MiB shared block, leaving 10 MiB kernel free)
    // + 8 MiB per-frame dedicated allocation (fits in 10 MiB kernel free, breaches 16 MiB headroom).
    // Over 300 frames, proactive trim MUST NOT release the recently active 5th shared block (0 thrashing!).
    FakeBackend be;
    be.max_bytes = 90 * kM;
    GxmHeap heap(be, kBlock, kGranule, "CDRAM");

    std::vector<uint8_t*> slots;
    for (int i = 0; i < 32; ++i) {
        size_t g = 0;
        slots.push_back(heap.alloc(2 * kM, 64, g));
    }
    for (int i = 0; i < 32; i += 8) {
        heap.free(slots[i], 2 * kM);
        slots[i] = nullptr;
    }
    expect(heap.stats().blocks == 4 && (be.max_bytes - be.live_bytes) == 26 * kM, "mixed thrash setup");

    HeadroomReclaimConfig cfg;
    cfg.target_kernel_free = 16 * kM;
    cfg.min_reclaim_bytes = 4 * kM;
    cfg.max_attempts = 4;
    cfg.empty_cooldown_frames = 60;
    cfg.empty_shared_idle_frames = 180;
    HeadroomReclaimState st;

    // Include two unrelated non-adjacent 2 MiB reclaimable slots in block 0 (slots[2] and slots[4],
    // separated from freed slots[0] and each other by live odd slots so no 4 MiB hole ever forms):
    // frame 1 RT growth evicts slots[2] (opens block 4), and frame 61 dedicated alloc (after cooldown
    // expires) evicts slots[4], verifying trim_newly_emptied_shared never releases recently active block 4!
    const int unrelated[2] = {2, 4};
    int next_unrelated = 0;
    auto reclaim_fn = [&](size_t /*need*/, ReclaimMode /*mode*/) -> size_t {
        if (next_unrelated < 2) {
            const int idx = unrelated[next_unrelated++];
            heap.free(slots[idx], 2 * kM);
            slots[idx] = nullptr;
            return 2 * kM;
        }
        return 0;
    };

    const int shared_allocs_before = be.shared_alloc_calls;
    const int shared_frees_before = be.shared_free_calls;
    for (uint64_t frame = 1; frame <= 300; ++frame) {
        size_t rt_got = 0;
        uint8_t* rt = alloc_with_reclaim(
            heap, 4 * kM, 64, rt_got, true, frame, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn,
            [] {});
        expect(rt != nullptr && rt_got == 4 * kM, "mixed per-frame 4 MiB RT alloc frame " + std::to_string(frame));
        heap.free(rt, rt_got);

        size_t ded_got = 0;
        uint8_t* ded = alloc_with_reclaim(
            heap, 8 * kM, 256, ded_got, true, frame, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn,
            [] {});
        expect(ded != nullptr && ded_got == 8 * kM, "mixed per-frame 8 MiB dedicated alloc frame " + std::to_string(frame));
        heap.free(ded, ded_got);

        const size_t kfree = be.max_bytes - be.live_bytes;
        if (kfree < cfg.target_kernel_free) {
            expect(heap.trim_empty_shared(cfg.target_kernel_free - kfree, frame, cfg.empty_shared_idle_frames, false) == 0,
                   "mixed end-of-frame trim keeps active 5th shared block");
        }
    }
    expect(be.shared_alloc_calls == shared_allocs_before + 1 && be.shared_free_calls == shared_frees_before,
           "mixed fragmented 4 MiB RT + 8 MiB dedicated opens 5th shared block ONCE and never thrashes over 300 frames");

    for (uint8_t* q : slots)
        if (q) heap.free(q, 2 * kM);
    expect(heap.release_empty_shared() == 80 * kM && be.live_bytes == 0 && be.bad_frees == 0,
           "mixed per-frame RT + dedicated test frees cleanly");
}

void test_pooled_rt_and_dedicated_no_thrash_across_capacities() {
    constexpr size_t kM = 1024u * 1024u;
    constexpr size_t kBlock = 16 * kM;
    constexpr size_t kGranule = 256 * 1024;
    const size_t capacities_mib[4] = {90, 96, 100, 103};

    // Test both layers across 90, 96, 100, and 103 MiB capacities over 300 frames:
    //   mode 0 (Layer 1): pooled-RT reclaim honors `proactive` (preserves pooled RTs idle < 60 frames).
    //   mode 1 (Layer 2): adversarial reclaim handler IGNORES `proactive` and ALWAYS evicts the pooled
    //                     4 MiB RT every time proactive reclaim runs; GxmHeap's `last_alloc_stamp` age
    //                     guard in `trim_newly_emptied_shared()` must STILL prevent shared block thrashing!
    for (int mode = 0; mode < 2; ++mode) {
        for (size_t cap_mib : capacities_mib) {
            FakeBackend be;
            be.max_bytes = cap_mib * kM;
            GxmHeap heap(be, kBlock, kGranule, "CDRAM");

            std::vector<uint8_t*> slots;
            for (int i = 0; i < 32; ++i) {
                size_t g = 0;
                slots.push_back(heap.alloc(2 * kM, 64, g));
            }
            for (int i = 0; i < 32; i += 8) {
                heap.free(slots[i], 2 * kM);
                slots[i] = nullptr;
            }
            expect(heap.stats().blocks == 4 && be.live_bytes == 64 * kM,
                   "pooled RT thrash setup cap=" + std::to_string(cap_mib) + " mode=" + std::to_string(mode));

            HeadroomReclaimConfig cfg;
            cfg.target_kernel_free = 16 * kM;
            cfg.min_reclaim_bytes = 4 * kM;
            cfg.max_attempts = 4;
            cfg.empty_cooldown_frames = 60;
            cfg.empty_shared_idle_frames = 180;
            HeadroomReclaimState st;

            uint8_t* pooled_rt = nullptr;
            size_t pooled_rt_size = 0;
            uint64_t pooled_rt_last_used = 0;
            int pooled_rt_evictions = 0;
            uint64_t cur_frame = 0;

            auto reclaim_fn = [&](size_t /*need*/, ReclaimMode rmode) -> size_t {
                if (!pooled_rt) return 0;
                if (mode == 0 && rmode != ReclaimMode::Oom && cur_frame >= pooled_rt_last_used &&
                    (cur_frame - pooled_rt_last_used) < 60) {
                    return 0;
                }
                const size_t sz = pooled_rt_size;
                heap.free(pooled_rt, sz);
                pooled_rt = nullptr;
                pooled_rt_size = 0;
                pooled_rt_evictions++;
                return sz;
            };

            const int shared_allocs_before = be.shared_alloc_calls;
            const int shared_frees_before = be.shared_free_calls;
            for (uint64_t frame = 1; frame <= 300; ++frame) {
                cur_frame = frame;
                if (!pooled_rt) {
                    pooled_rt = alloc_with_reclaim(
                        heap, 4 * kM, 64, pooled_rt_size, true, frame, cfg, st,
                        [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn, [] {});
                    expect(pooled_rt != nullptr && pooled_rt_size == 4 * kM,
                           "pooled 4 MiB RT alloc cap=" + std::to_string(cap_mib));
                }
                // Release RT back to temporary pool (stays allocated, marked used on this frame).
                pooled_rt_last_used = frame;

                // Per-frame 8 MiB dedicated allocation (breaches 16 MiB headroom at 90/96/100/103 MiB!).
                size_t ded_got = 0;
                uint8_t* ded = alloc_with_reclaim(
                    heap, 8 * kM, 256, ded_got, true, frame, cfg, st,
                    [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn, [] {});
                expect(ded != nullptr && ded_got == 8 * kM,
                       "per-frame 8 MiB dedicated alloc cap=" + std::to_string(cap_mib));
                heap.free(ded, ded_got);

                const size_t kfree = be.max_bytes - be.live_bytes;
                if (kfree < cfg.target_kernel_free) {
                    expect(heap.trim_empty_shared(cfg.target_kernel_free - kfree, frame, cfg.empty_shared_idle_frames,
                                                  false) == 0,
                           "end-of-frame trim keeps active 5th shared block cap=" + std::to_string(cap_mib));
                }
            }
            expect(be.shared_alloc_calls == shared_allocs_before + 1 && be.shared_free_calls == shared_frees_before,
                   "pooled 4 MiB RT + 8 MiB dedicated zero shared thrash over 300 frames cap=" +
                       std::to_string(cap_mib) + " mode=" + std::to_string(mode));
            if (mode == 0) {
                expect(pooled_rt_evictions == 0,
                       "Layer 1 preserves active per-frame pooled RT with 0 evictions cap=" + std::to_string(cap_mib));
            }

            if (pooled_rt) heap.free(pooled_rt, pooled_rt_size);
            for (uint8_t* q : slots)
                if (q) heap.free(q, 2 * kM);
            expect(heap.release_empty_shared() == 80 * kM && be.live_bytes == 0 && be.bad_frees == 0,
                   "pooled RT thrash test frees cleanly cap=" + std::to_string(cap_mib));
        }
    }
}

void test_dedicated_alloc_sizes_reclaim_to_deficit_not_size() {
    constexpr size_t kM = 1024u * 1024u;
    constexpr size_t kBlock = 16 * kM;
    constexpr size_t kGranule = 256 * 1024;
    // 90 MiB capacity: 2 x 16 MiB full shared blocks (32 MiB) + 4 x 8 MiB reclaimable dedicated textures (32 MiB)
    // = 64 MiB used, 26 MiB kernel free. A 16 MiB dedicated request has only a 6 MiB headroom deficit
    // (26 - 16 = 10; 16 - 10 = 6 MiB). Proactive reclaim must request 6 MiB (not 16 MiB) and evict ONLY ONE
    // 8 MiB dedicated texture (restoring 34 - 16 = 18 MiB >= 16 MiB headroom), keeping the other 3 textures!
    FakeBackend be;
    be.max_bytes = 90 * kM;
    GxmHeap heap(be, kBlock, kGranule, "CDRAM");

    std::vector<std::pair<uint8_t*, size_t>> shared_live;
    for (int i = 0; i < 8; ++i) {
        size_t g = 0;
        shared_live.push_back({heap.alloc(4 * kM, 64, g), g});
    }
    std::vector<std::pair<uint8_t*, size_t>> ded_reclaimable;
    for (int i = 0; i < 4; ++i) {
        size_t g = 0;
        ded_reclaimable.push_back({heap.alloc(8 * kM, 64, g), g});
    }
    expect(be.live_bytes == 64 * kM && (be.max_bytes - be.live_bytes) == 26 * kM,
           "dedicated deficit-sizing setup: 32 MiB shared + 4x8 MiB dedicated = 26 MiB kernel free");

    HeadroomReclaimConfig cfg;
    cfg.target_kernel_free = 16 * kM;
    cfg.min_reclaim_bytes = 4 * kM;
    cfg.max_attempts = 4;
    HeadroomReclaimState st;

    int reclaim_calls = 0;
    size_t last_req = 0;
    auto reclaim_fn = [&](size_t need, ReclaimMode /*mode*/) -> size_t {
        reclaim_calls++;
        last_req = need;
        size_t freed = 0;
        while (!ded_reclaimable.empty() && freed < need) {
            auto [p, s] = ded_reclaimable.back();
            ded_reclaimable.pop_back();
            heap.free(p, s);
            freed += s;
        }
        return freed;
    };

    size_t got = 0;
    uint8_t* ded16 = alloc_with_reclaim(
        heap, 16 * kM, 256, got, true, 10, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn, [] {});
    expect(ded16 != nullptr && got == 16 * kM, "16 MiB dedicated alloc succeeds");
    expect(reclaim_calls == 1 && last_req == 6 * kM && ded_reclaimable.size() == 3 && st.proactive_satisfied == 1,
           "16 MiB dedicated with 6 MiB deficit requests 6 MiB and evicts ONLY 1 of 4 dedicated textures");
    expect((be.max_bytes - be.live_bytes) == 18 * kM && !st.cooldown_active,
           "post-grow kernel free is 18 MiB >= 16 MiB target with no cooldown armed");

    heap.free(ded16, got);
    for (auto [q, s] : ded_reclaimable) heap.free(q, s);
    for (auto [q, s] : shared_live) heap.free(q, s);
    expect(heap.release_empty_shared() == 32 * kM && be.live_bytes == 0 && be.bad_frees == 0,
           "dedicated deficit-sizing test frees cleanly");
}

void test_proactive_reclaim_allow_flag_and_limit() {
    constexpr size_t kM = 1024u * 1024u;
    constexpr size_t kBlock = 16 * kM;
    constexpr size_t kGranule = 256 * 1024;
    FakeBackend be;
    be.max_bytes = 42 * kM;
    GxmHeap heap(be, kBlock, kGranule, "CDRAM");

    size_t g0 = 0, g1 = 0;
    uint8_t* a0 = heap.alloc(4 * kM, 64, g0);
    // Fill rest of block 0 and block 1 so kernel_free = 10 MiB (< 16 MiB target).
    std::vector<std::pair<uint8_t*, size_t>> filler;
    for (int i = 0; i < 7; ++i) {
        size_t g = 0;
        filler.push_back({heap.alloc(4 * kM, 64, g), g});
    }
    expect((be.max_bytes - be.live_bytes) == 10 * kM, "allow_reclaim setup");

    HeadroomReclaimConfig cfg;
    cfg.target_kernel_free = 16 * kM;
    HeadroomReclaimState st;
    int reclaim_calls = 0;
    size_t last_req = 0;
    auto reclaim_fn = [&](size_t need, ReclaimMode /*mode*/) -> size_t {
        reclaim_calls++;
        last_req = need;
        if (!filler.empty()) {
            auto [p, s] = filler.back();
            filler.pop_back();
            heap.free(p, s);
            return s;
        }
        return 0;
    };

    // allow_reclaim == false never invokes reclaim even below headroom.
    uint8_t* a1 = alloc_with_reclaim(
        heap, 2 * kM, 64, g1, false, 1, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn, [] {});
    expect(a1 != nullptr && reclaim_calls == 0 && st.proactive_triggers == 0,
           "allow_reclaim=false skips proactive reclaim");

    // Explicit heap limit (limit_cdram_for_tests): bypasses proactive reclaim and uses exact `size` in OOM reclaim.
    heap.set_limit(heap.stats().used + 1024);
    size_t g2 = 0;
    uint8_t* a2 = alloc_with_reclaim(
        heap, 64 * 1024, 64, g2, true, 2, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn, [] {});
    expect(a2 != nullptr && st.proactive_triggers == 0 && st.oom_reclaims == 1 && last_req == 64 * 1024,
           "explicit heap limit bypasses proactive reclaim and passes exact size to OOM reclaim");
    heap.set_limit(0);

    heap.free(a2, g2);
    heap.free(a1, g1);
    heap.free(a0, g0);
    for (auto [p, s] : filler) heap.free(p, s);
    expect(heap.release_empty_shared() == 40 * kM && be.live_bytes == 0 && be.bad_frees == 0,
           "allow_reclaim and limit test frees cleanly");
}

void test_trim_empty_shared_recovery_and_anti_thrash() {
    constexpr size_t kM = 1024u * 1024u;
    constexpr size_t kBlock = 16 * kM;
    constexpr size_t kGranule = 256 * 1024;
    FakeBackend be;
    be.max_bytes = 90 * kM;
    GxmHeap heap(be, kBlock, kGranule, "CDRAM");

    // 1. Scene unload recovery: 5 x 16 MiB + 1 x 8 MiB stepped-down block = 88 MiB reserved (2 MiB kernel free).
    //    Blocks 0..1 stay live (24 MiB used); blocks 2, 3, 4 (16 MiB each) and 5 (8 MiB stepped-down) become empty.
    std::vector<std::pair<uint8_t*, size_t>> keep, unload;
    for (int i = 0; i < 6; ++i) {
        size_t g = 0;
        keep.push_back({heap.alloc(4 * kM, 64, g), g});
    }
    for (int i = 0; i < 16; ++i) {
        size_t g = 0;
        unload.push_back({heap.alloc(4 * kM, 64, g), g});
    }
    expect(heap.stats().blocks == 6 && heap.stats().reserved == 88 * kM && (be.max_bytes - be.live_bytes) == 2 * kM,
           "trim setup reaches 5x16 + 8 MiB step-down (2 MiB kernel free)");

    for (auto [p, s] : unload) heap.free(p, s);
    unload.clear();

    // Need 14 MiB to restore 16 MiB headroom: idle hysteresis prevents immediate release on frame 10,
    // then after 180 continuous idle frames (frame 190) releases 8 MiB stepped-down FIRST then 1 x 16 MiB = 24 MiB.
    expect(heap.trim_empty_shared(14 * kM, 10, 180, false) == 0 && heap.stats().blocks == 6,
           "end-of-frame trim enforces idle hysteresis before releasing emptied blocks");
    expect(heap.trim_empty_shared(14 * kM, 189, 180, false) == 0 && heap.stats().blocks == 6,
           "end-of-frame trim keeps emptied blocks at 179 idle frames");
    const size_t rel = heap.trim_empty_shared(14 * kM, 190, 180, false);
    expect(rel == 24 * kM && (be.max_bytes - be.live_bytes) == 26 * kM && heap.stats().blocks == 4,
           "trim releases stepped-down 8 MiB block first then 16 MiB block after 180 idle frames, restoring 26 MiB free");
    for (const auto& bi : heap.block_infos())
        expect(bi.size == kBlock, "stepped-down tail block was released first");

    // 2. Fragmented per-frame RT anti-thrash (reproduces 32 x 2 MiB with four 2 MiB holes = 8 MiB aggregate free
    //    + a 4 MiB RT allocated/freed every frame in block 4): MUST perform zero kernel releases/reallocs!
    {
        FakeBackend fb;
        fb.max_bytes = 90 * kM;
        GxmHeap fh(fb, kBlock, kGranule, "CDRAM");
        std::vector<uint8_t*> slots;
        for (int i = 0; i < 32; ++i) {
            size_t g = 0;
            slots.push_back(fh.alloc(2 * kM, 64, g));
        }
        // Free every 8th 2 MiB allocation -> 4 separate 2 MiB holes (8 MiB aggregate free, max contiguous 2 MiB).
        for (int i = 0; i < 32; i += 8) {
            fh.free(slots[i], 2 * kM);
            slots[i] = nullptr;
        }
        expect(fh.stats().blocks == 4 && (fh.stats().reserved - fh.stats().used) == 8 * kM,
               "fragmented anti-thrash setup: 4 blocks with 8 MiB aggregate free in 2 MiB holes");
        const int allocs_before = fb.alloc_calls;
        const int frees_before = fb.free_calls;
        for (uint64_t frame = 1; frame <= 300; ++frame) {
            size_t rt_got = 0;
            uint8_t* rt = fh.alloc(4 * kM, 64, rt_got);
            expect(rt != nullptr && rt_got == 4 * kM, "fragmented per-frame 4 MiB RT alloc frame " + std::to_string(frame));
            fh.free(rt, rt_got);
            const size_t trimmed = fh.trim_empty_shared(6 * kM, frame, 180, false);
            expect(trimmed == 0, "fragmented per-frame RT never trims active 5th block");
        }
        expect(fb.alloc_calls == allocs_before + 1 && fb.free_calls == frees_before,
               "fragmented 32x2 MiB + 4 MiB per-frame RT opens 5th block ONCE and never thrashes across 300 frames");
        // After 180 frames without the RT, the 5th block cleanly releases.
        expect(fh.trim_empty_shared(6 * kM, 301, 180, false) == 0, "first idle frame after RT stops starts timer");
        expect(fh.trim_empty_shared(6 * kM, 481, 180, false) == 16 * kM && fh.stats().blocks == 4,
               "5th block releases once continuously idle for 180 frames");
        for (uint8_t* q : slots)
            if (q) fh.free(q, 2 * kM);
        expect(fh.release_empty_shared() == 64 * kM && fb.live_bytes == 0 && fb.bad_frees == 0,
               "fragmented per-frame RT test frees cleanly");
    }

    // 3. Anti-thrash timer reset: fill remaining 4 blocks to 64 MiB, open 5th block with a transient 2 MiB RT.
    std::vector<std::pair<uint8_t*, size_t>> full4;
    for (int i = 0; i < 10; ++i) {
        size_t g = 0;
        full4.push_back({heap.alloc(4 * kM, 64, g), g});
    }
    size_t rt_g = 0;
    uint8_t* rt = heap.alloc(2 * kM, 64, rt_g);
    expect(heap.stats().blocks == 5 && (be.max_bytes - be.live_bytes) == 10 * kM, "5th block holds transient RT");
    heap.free(rt, rt_g);

    // Frame 100: first observed empty -> kept (0 idle frames).
    expect(heap.trim_empty_shared(6 * kM, 100, 180, false) == 0 && heap.stats().blocks == 5,
           "anti-thrash keeps empty block on frame 0 of idleness");
    // Frame 279 (179 frames later): still kept.
    expect(heap.trim_empty_shared(6 * kM, 279, 180, false) == 0 && heap.stats().blocks == 5,
           "anti-thrash keeps empty block at 179 idle frames");
    // Reallocating into block 4 resets the idle timer.
    rt = heap.alloc(2 * kM, 64, rt_g);
    expect(rt != nullptr && heap.stats().blocks == 5, "transient RT reuses kept block without kernel alloc");
    heap.free(rt, rt_g);
    expect(heap.trim_empty_shared(6 * kM, 280, 180, false) == 0 && heap.stats().blocks == 5,
           "reusing block resets idle timer");
    // Staying continuously empty for 180 frames (280 -> 460) finally releases it to recover kernel CDRAM!
    expect(heap.trim_empty_shared(6 * kM, 460, 180, false) == 16 * kM && heap.stats().blocks == 4 &&
               (be.max_bytes - be.live_bytes) == 26 * kM,
           "continuously empty block releases after 180 idle frames to recover kernel CDRAM");

    // 4. upload_reserve block is protected from trim unless include_upload_reserve == true.
    //    Free 4 MiB in block 3 so reserve_upload_block can open block 4 as upload_reserve (kernel_free = 26 MiB).
    heap.free(full4.back().first, full4.back().second);
    full4.pop_back();
    expect(heap.reserve_upload_block(6 * kM, 2 * kM, be.max_bytes - be.live_bytes), "open upload_reserve block");
    expect(heap.stats().blocks == 5 && (be.max_bytes - be.live_bytes) == 10 * kM, "upload_reserve active");
    expect(heap.trim_empty_shared(6 * kM, 500, 0, false) == 0 && heap.stats().blocks == 5,
           "trim with include_upload_reserve=false protects upload_reserve block");
    expect(heap.trim_empty_shared(6 * kM, 500, 0, true) == 16 * kM && heap.stats().blocks == 4,
           "trim with include_upload_reserve=true releases upload_reserve block for dedicated demand");

    for (auto [p, s] : full4) heap.free(p, s);
    for (auto [p, s] : keep) heap.free(p, s);
    expect(heap.release_empty_shared() == 64 * kM && be.live_bytes == 0 && be.bad_frees == 0,
           "trim anti-thrash test frees cleanly");
}

void test_two_tier_soft_opens_5th_block_zero_cold_evictions() {
    constexpr size_t kM = 1024u * 1024u;
    constexpr size_t kBlock = 16 * kM;
    constexpr size_t kGranule = 256 * 1024;
    // Vita post-init 90 MiB CDRAM: 54 MiB drawn (cold-LRU eligible) + 10 MiB unused prewarmed = 64 MiB
    // across 4 x 16 MiB blocks (26 MiB kernel free). Active working set then grows by 16 MiB to 70 MiB:
    //   1. SoftProactive (16 MiB floor) first reclaims all 10 MiB of never-drawn prewarmed textures.
    //   2. Once unused prewarmed is exhausted, SoftProactive NEVER evicts drawn cold-LRU textures.
    //   3. Heap cleanly opens the 5th 16 MiB block (80 MiB reserved, 10 MiB kernel free) with 0 cold evictions!
    FakeBackend be;
    be.max_bytes = 90 * kM;
    GxmHeap heap(be, kBlock, kGranule, "CDRAM");

    HeadroomReclaimConfig cfg;
    cfg.target_kernel_free = 16 * kM;
    cfg.emergency_kernel_free = 6 * kM;
    cfg.min_reclaim_bytes = 4 * kM;
    cfg.max_attempts = 4;
    cfg.empty_cooldown_frames = 60;
    HeadroomReclaimState st;

    std::vector<std::pair<uint8_t*, size_t>> drawn_cold;
    std::vector<std::pair<uint8_t*, size_t>> unused_prewarm;
    std::vector<std::pair<uint8_t*, size_t>> active_new;
    int prewarm_evictions = 0;
    int cold_evictions = 0;

    auto reclaim_fn = [&](size_t need, ReclaimMode rmode) -> size_t {
        size_t freed = 0;
        while (!unused_prewarm.empty() && (need == 0 || freed < need)) {
            auto [p, s] = unused_prewarm.back();
            unused_prewarm.pop_back();
            heap.free(p, s);
            freed += s;
            prewarm_evictions++;
        }
        if (rmode != ReclaimMode::SoftProactive) {
            while (!drawn_cold.empty() && (need == 0 || freed < need)) {
                auto [p, s] = drawn_cold.back();
                drawn_cold.pop_back();
                heap.free(p, s);
                freed += s;
                cold_evictions++;
            }
        }
        return freed;
    };

    for (int i = 0; i < 27; ++i) {
        size_t g = 0;
        drawn_cold.push_back({heap.alloc(2 * kM, 64, g), g});
    }
    for (int i = 0; i < 5; ++i) {
        size_t g = 0;
        unused_prewarm.push_back({heap.alloc(2 * kM, 64, g), g});
    }
    expect(heap.stats().blocks == 4 && heap.stats().used == 64 * kM && (be.max_bytes - be.live_bytes) == 26 * kM,
           "70 MiB working-set setup: 54 MiB drawn + 10 MiB unused prewarmed = 64 MiB (26 MiB free)");

    // Grow active working set by 16 MiB (8 x 2 MiB -> 70 MiB total live drawn textures).
    for (int i = 0; i < 8; ++i) {
        size_t g = 0;
        uint8_t* p = alloc_with_reclaim(
            heap, 2 * kM, 64, g, true, uint64_t(100 + i), cfg, st, [&] { return be.max_bytes - be.live_bytes; },
            reclaim_fn, [] {});
        expect(p != nullptr && g == 2 * kM, "70 MiB active alloc " + std::to_string(i));
        active_new.push_back({p, g});
    }

    expect(unused_prewarm.empty() && prewarm_evictions == 5,
           "SoftProactive reclaimed all 10 MiB of never-drawn prewarmed textures before growing");
    expect(cold_evictions == 0, "SoftProactive evicted ZERO drawn cold-LRU textures for 70 MiB active working set");
    expect(st.proactive_emergency_triggers == 0 && st.oom_reclaims == 0,
           "70 MiB working set triggered 0 emergency reclaims and 0 OOM reclaims");
    expect(heap.stats().blocks == 5 && heap.stats().reserved == 80 * kM && heap.stats().used == 70 * kM &&
               (be.max_bytes - be.live_bytes) == 10 * kM,
           "70 MiB working set cleanly opened 5th 16 MiB block with 10 MiB kernel CDRAM free");

    for (auto [p, s] : active_new) heap.free(p, s);
    for (auto [p, s] : drawn_cold) heap.free(p, s);
    expect(heap.release_empty_shared() == 80 * kM && be.live_bytes == 0 && be.bad_frees == 0,
           "70 MiB active working-set test frees cleanly");
}

void test_two_tier_hard_emergency_and_oom_evict_cold_lru() {
    constexpr size_t kM = 1024u * 1024u;
    constexpr size_t kBlock = 16 * kM;
    constexpr size_t kGranule = 256 * 1024;
    // Vita 90 MiB CDRAM: scene fills 4 blocks (64 MiB drawn), opens 5th block via SoftProactive
    // (arming soft cooldown [100..160)), then fills all 80 MiB (10 MiB kernel free).
    // Next 4 MiB allocation on frame 110 (still inside soft cooldown!) would step down an 8 MiB
    // block (leaving 2 MiB < 6 MiB emergency floor): MUST escalate to HardProactive and evict cold LRU!
    FakeBackend be;
    be.max_bytes = 90 * kM;
    GxmHeap heap(be, kBlock, kGranule, "CDRAM");

    HeadroomReclaimConfig cfg;
    cfg.target_kernel_free = 16 * kM;
    cfg.emergency_kernel_free = 6 * kM;
    cfg.min_reclaim_bytes = 4 * kM;
    cfg.max_attempts = 4;
    cfg.empty_cooldown_frames = 60;
    HeadroomReclaimState st;

    std::vector<std::pair<uint8_t*, size_t>> cold_drawn;
    std::vector<std::pair<uint8_t*, size_t>> pinned_live;
    std::vector<std::pair<uint8_t*, size_t>> same_frame_temp_rt;
    int soft_calls = 0, hard_calls = 0, oom_calls = 0;

    auto reclaim_fn = [&](size_t need, ReclaimMode rmode) -> size_t {
        if (rmode == ReclaimMode::SoftProactive) {
            soft_calls++;
            return 0;  // no unused prewarmed or idle>=60 temp RTs
        }
        if (rmode == ReclaimMode::HardProactive) hard_calls++;
        else oom_calls++;
        size_t freed = 0;
        if (rmode == ReclaimMode::Oom) {
            while (!same_frame_temp_rt.empty() && (need == 0 || freed < need)) {
                auto [p, s] = same_frame_temp_rt.back();
                same_frame_temp_rt.pop_back();
                heap.free(p, s);
                freed += s;
            }
        }
        while (!cold_drawn.empty() && (need == 0 || freed < need)) {
            auto [p, s] = cold_drawn.back();
            cold_drawn.pop_back();
            heap.free(p, s);
            freed += s;
        }
        return freed;
    };

    // Fill 4 blocks = 64 MiB: 14 x 4 MiB pinned live + 2 x 4 MiB cold-LRU drawn (8 MiB cold).
    for (int i = 0; i < 14; ++i) {
        size_t g = 0;
        pinned_live.push_back({heap.alloc(4 * kM, 64, g), g});
    }
    for (int i = 0; i < 2; ++i) {
        size_t g = 0;
        cold_drawn.push_back({heap.alloc(4 * kM, 64, g), g});
    }
    expect(heap.stats().blocks == 4 && (be.max_bytes - be.live_bytes) == 26 * kM, "emergency test 4-block setup");

    // Frame 100: open 5th block with 4 x 4 MiB live allocations (one of them a same-frame pooled RT).
    for (int i = 0; i < 4; ++i) {
        size_t g = 0;
        uint8_t* p = alloc_with_reclaim(
            heap, 4 * kM, 64, g, true, 100, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn, [] {});
        expect(p != nullptr && g == 4 * kM, "fill 5th block alloc " + std::to_string(i));
        if (i == 3) same_frame_temp_rt.push_back({p, g});
        else pinned_live.push_back({p, g});
    }
    expect(heap.stats().blocks == 5 && (be.max_bytes - be.live_bytes) == 10 * kM && soft_calls == 1 &&
               hard_calls == 0 && cold_drawn.size() == 2 && st.cooldown_active && st.cooldown_until_frame == 160,
           "5th block opened via SoftProactive (0 cold evictions, soft cooldown armed)");

    // Frame 110 (still inside soft cooldown!): next 4 MiB threatens 6th block (< 6 MiB emergency floor).
    // HardProactive MUST fire, evict one 4 MiB cold-LRU texture, and keep kernel_free at 10 MiB (no 6th block)!
    size_t g = 0;
    uint8_t* e0 = alloc_with_reclaim(
        heap, 4 * kM, 64, g, true, 110, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn, [] {});
    expect(e0 != nullptr && g == 4 * kM && hard_calls == 1 && st.proactive_emergency_triggers == 1 &&
               cold_drawn.size() == 1 && heap.stats().blocks == 5 && (be.max_bytes - be.live_bytes) == 10 * kM &&
               same_frame_temp_rt.size() == 1,
           "HardProactive evicts cold LRU at <= 6 MiB floor, preserves same-frame RT, and avoids 6th block");
    pinned_live.push_back({e0, g});

    // Frame 111: evict second 4 MiB cold-LRU texture via HardProactive (still 5 blocks, 10 MiB free).
    uint8_t* e1 = alloc_with_reclaim(
        heap, 4 * kM, 64, g, true, 111, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn, [] {});
    expect(e1 != nullptr && hard_calls == 2 && cold_drawn.empty() && heap.stats().blocks == 5 &&
               (be.max_bytes - be.live_bytes) == 10 * kM,
           "second HardProactive pass drains remaining cold LRU and still avoids 6th block");
    pinned_live.push_back({e1, g});

    // Frame 112: cold LRU is now empty! HardProactive returns 0, arms emergency cooldown [112..172),
    // and opens the 8 MiB stepped-down block cleanly (2 MiB kernel free).
    uint8_t* e2 = alloc_with_reclaim(
        heap, 4 * kM, 64, g, true, 112, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn, [] {});
    expect(e2 != nullptr && hard_calls == 3 && st.emergency_cooldown_active &&
               st.emergency_cooldown_until_frame == 172 && heap.stats().blocks == 6 &&
               (be.max_bytes - be.live_bytes) == 2 * kM,
           "exhausted HardProactive sets emergency cooldown and opens 8 MiB step-down block");
    pinned_live.push_back({e2, g});

    // Fill remaining 4 MiB of the 8 MiB step-down block (88 MiB used, 2 MiB kernel free).
    uint8_t* e3 = alloc_with_reclaim(
        heap, 4 * kM, 64, g, true, 113, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn, [] {});
    expect(e3 != nullptr && heap.stats().used == 88 * kM, "step-down block filled to 88 MiB");
    pinned_live.push_back({e3, g});

    // Frame 114 (inside emergency cooldown!): genuine OOM (4 MiB won't fit in 2 MiB tail).
    // OOM reclaim MUST STILL RUN and evict the same-frame temp RT to avoid LPDDR spill!
    uint8_t* oom_p = alloc_with_reclaim(
        heap, 4 * kM, 64, g, true, 114, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn, [] {});
    expect(oom_p != nullptr && oom_calls == 1 && st.oom_reclaims == 1 && same_frame_temp_rt.empty() &&
               st.proactive_skipped_cooldown == 1,
           "genuine OOM still runs ReclaimMode::Oom during emergency cooldown and reclaims same-frame RT");
    pinned_live.push_back({oom_p, g});

    for (auto [p, s] : pinned_live) heap.free(p, s);
    expect(heap.release_empty_shared() == 88 * kM && be.live_bytes == 0 && be.bad_frees == 0,
           "emergency + OOM test frees cleanly");
}

void test_two_tier_empty_shared_recovery_downgrades_emergency_to_soft() {
    constexpr size_t kM = 1024u * 1024u;
    constexpr size_t kBlock = 16 * kM;
    constexpr size_t kGranule = 256 * 1024;
    // 4 x 16 MiB live + 1 x 8 MiB empty stepped-down shared block (idle >= 180 frames) out of 82 MiB
    // (10 MiB kernel free). A 10 MiB dedicated request starts at 10 - 10 = 0 (< 6 MiB emergency!),
    // releases the idle 8 MiB block -> 18 MiB free -> 18 - 10 = 8 MiB (>= 6 MiB emergency, < 16 MiB soft).
    // Must downgrade to SoftProactive (NOT HardProactive)!
    FakeBackend be;
    be.max_bytes = 82 * kM;
    GxmHeap heap(be, kBlock, kGranule, "CDRAM");

    std::vector<std::pair<uint8_t*, size_t>> live;
    for (int i = 0; i < 16; ++i) {
        size_t g = 0;
        live.push_back({heap.alloc(4 * kM, 64, g), g});
    }
    size_t tmp_ded_g = 0, tmp_sh_g = 0;
    uint8_t* tmp_ded = heap.alloc(10 * kM, 256, tmp_ded_g);
    uint8_t* tmp_sh = heap.alloc(4 * kM, 64, tmp_sh_g);
    heap.free(tmp_sh, tmp_sh_g);
    heap.free(tmp_ded, tmp_ded_g);
    expect(heap.stats().blocks == 5 && heap.stats().reserved == 72 * kM && (be.max_bytes - be.live_bytes) == 10 * kM,
           "downgrade setup: 4x16 live + 1x8 empty stepped-down block, 10 MiB kernel free");

    // Stamp the empty 8 MiB block as idle on frame 1 so by frame 200 it is eligible for trim_empty_shared.
    expect(heap.trim_empty_shared(1 * kM, 1, 180, false) == 0, "stamp idle timer on empty 8 MiB block");

    HeadroomReclaimConfig cfg;
    cfg.target_kernel_free = 16 * kM;
    cfg.emergency_kernel_free = 6 * kM;
    cfg.empty_shared_idle_frames = 180;
    HeadroomReclaimState st;

    int soft_calls = 0, hard_calls = 0;
    auto reclaim_fn = [&](size_t /*need*/, ReclaimMode rmode) -> size_t {
        if (rmode == ReclaimMode::SoftProactive) soft_calls++;
        else if (rmode == ReclaimMode::HardProactive) hard_calls++;
        return 0;
    };

    size_t got = 0;
    uint8_t* ded = alloc_with_reclaim(
        heap, 10 * kM, 256, got, true, 200, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn, [] {});
    expect(ded != nullptr && got == 10 * kM && soft_calls == 1 && hard_calls == 0 &&
               st.proactive_emergency_triggers == 0 && (be.max_bytes - be.live_bytes) == 8 * kM,
           "releasing idle 8 MiB shared block lifts post-grow free to 8 MiB and downgrades HardProactive to SoftProactive");

    heap.free(ded, got);
    for (auto [p, s] : live) heap.free(p, s);
    expect(heap.release_empty_shared() == 64 * kM && be.live_bytes == 0 && be.bad_frees == 0,
           "emergency-to-soft downgrade test frees cleanly");
}

void test_two_tier_stepdown_uses_effective_grow_bytes() {
    constexpr size_t kM = 1024u * 1024u;
    constexpr size_t kBlock = 16 * kM;
    constexpr size_t kGranule = 256 * 1024;

    // Direct helper checks for effective_grow_bytes_for() against new_shared_block() halving.
    {
        FakeBackend be;
        be.max_bytes = 90 * kM;
        GxmHeap heap(be, kBlock, kGranule, "CDRAM");
        expect(heap.effective_grow_bytes_for(4 * kM, 26 * kM) == 16 * kM, "26 MiB free -> full 16 MiB block");
        expect(heap.effective_grow_bytes_for(4 * kM, 16 * kM) == 16 * kM, "16 MiB free -> full 16 MiB block");
        expect(heap.effective_grow_bytes_for(4 * kM, 15 * kM) == 8 * kM, "15 MiB free -> 8 MiB step-down");
        expect(heap.effective_grow_bytes_for(4 * kM, 14 * kM) == 8 * kM, "14 MiB free -> 8 MiB step-down");
        expect(heap.effective_grow_bytes_for(4 * kM, 8 * kM) == 8 * kM, "8 MiB free -> 8 MiB step-down");
        expect(heap.effective_grow_bytes_for(4 * kM, 7 * kM) == 4 * kM, "7 MiB free, 4 MiB req -> 4 MiB step-down");
        expect(heap.effective_grow_bytes_for(4 * kM, 2 * kM) == 4 * kM,
               "2 MiB free, 4 MiB req -> returns min_block 4 MiB so emergency still fires");
        expect(heap.effective_grow_bytes_for(3600 * 1024, 3840 * 1024) == 3840 * 1024,
               "exact granule-aligned tail 3840 KiB");
        expect(heap.effective_grow_bytes_for(10 * kM, 14 * kM) == 10 * kM,
               "dedicated >= 8 MiB never steps down");
    }

    // Case 1 & 2: 90 MiB capacity, 32 x 2 MiB shared (64 MiB) + one dedicated (12 MiB -> 14 MiB free,
    // or 11 MiB -> 15 MiB free). Requesting 4 MiB shared steps down to 8 MiB, leaving 6 MiB or 7 MiB
    // (>= 6 MiB emergency floor!): MUST use SoftProactive with ZERO cold-LRU evictions!
    for (size_t ded_mib : {size_t(12), size_t(11)}) {
        FakeBackend be;
        be.max_bytes = 90 * kM;
        GxmHeap heap(be, kBlock, kGranule, "CDRAM");

        std::vector<std::pair<uint8_t*, size_t>> cold_drawn;
        for (int i = 0; i < 32; ++i) {
            size_t g = 0;
            cold_drawn.push_back({heap.alloc(2 * kM, 64, g), g});
        }
        size_t ded_g = 0;
        uint8_t* ded = heap.alloc(ded_mib * kM, 256, ded_g);
        const size_t expected_free_before = (90 - 64 - ded_mib) * kM;  // 14 MiB or 15 MiB
        expect(ded != nullptr && (be.max_bytes - be.live_bytes) == expected_free_before,
               "step-down soft setup free=" + std::to_string(expected_free_before / kM) + " MiB");

        HeadroomReclaimConfig cfg;
        cfg.target_kernel_free = 16 * kM;
        cfg.emergency_kernel_free = 6 * kM;
        cfg.min_reclaim_bytes = 4 * kM;
        cfg.max_attempts = 4;
        HeadroomReclaimState st;

        int soft_calls = 0, hard_calls = 0, cold_evictions = 0;
        auto reclaim_fn = [&](size_t need, ReclaimMode rmode) -> size_t {
            if (rmode == ReclaimMode::SoftProactive) {
                soft_calls++;
                return 0;  // no unused prewarmed / idle temp RTs
            }
            hard_calls++;
            size_t freed = 0;
            while (!cold_drawn.empty() && (need == 0 || freed < need)) {
                auto [p, s] = cold_drawn.back();
                cold_drawn.pop_back();
                heap.free(p, s);
                freed += s;
                cold_evictions++;
            }
            return freed;
        };

        size_t got = 0;
        uint8_t* p = alloc_with_reclaim(
            heap, 4 * kM, 64, got, true, 50, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn, [] {});
        expect(p != nullptr && got == 4 * kM, "4 MiB alloc succeeds via 8 MiB step-down");
        expect(soft_calls == 1 && hard_calls == 0 && cold_evictions == 0 && st.proactive_emergency_triggers == 0,
               "step-down leaving >= 6 MiB free uses SoftProactive with 0 cold evictions (free_before=" +
                   std::to_string(expected_free_before / kM) + " MiB)");
        expect((be.max_bytes - be.live_bytes) == expected_free_before - 8 * kM,
               "stepped down to 8 MiB block leaving >= 6 MiB kernel free");

        heap.free(p, got);
        heap.free(ded, ded_g);
        for (auto [q, s] : cold_drawn) heap.free(q, s);
        expect(heap.release_empty_shared() == 72 * kM && be.live_bytes == 0 && be.bad_frees == 0,
               "step-down soft test frees cleanly");
    }

    // Case 3: 13 MiB free (13 MiB dedicated): 4 MiB shared steps down to 8 MiB -> 13 - 8 = 5 MiB < 6 MiB!
    // MUST escalate to HardProactive and evict cold-LRU textures!
    {
        FakeBackend be;
        be.max_bytes = 90 * kM;
        GxmHeap heap(be, kBlock, kGranule, "CDRAM");

        std::vector<std::pair<uint8_t*, size_t>> cold_drawn;
        for (int i = 0; i < 16; ++i) {
            size_t g = 0;
            cold_drawn.push_back({heap.alloc(4 * kM, 64, g), g});
        }
        size_t ded_g = 0;
        uint8_t* ded = heap.alloc(13 * kM, 256, ded_g);
        expect(ded != nullptr && (be.max_bytes - be.live_bytes) == 13 * kM, "step-down emergency setup: 13 MiB free");

        HeadroomReclaimConfig cfg;
        cfg.target_kernel_free = 16 * kM;
        cfg.emergency_kernel_free = 6 * kM;
        cfg.min_reclaim_bytes = 4 * kM;
        cfg.max_attempts = 4;
        HeadroomReclaimState st;

        int soft_calls = 0, hard_calls = 0, cold_evictions = 0;
        auto reclaim_fn = [&](size_t need, ReclaimMode rmode) -> size_t {
            if (rmode == ReclaimMode::SoftProactive) {
                soft_calls++;
                return 0;
            }
            hard_calls++;
            size_t freed = 0;
            while (!cold_drawn.empty() && (need == 0 || freed < need)) {
                auto [p, s] = cold_drawn.back();
                cold_drawn.pop_back();
                heap.free(p, s);
                freed += s;
                cold_evictions++;
            }
            return freed;
        };

        size_t got = 0;
        uint8_t* p = alloc_with_reclaim(
            heap, 4 * kM, 64, got, true, 50, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn, [] {});
        expect(p != nullptr && got == 4 * kM, "4 MiB alloc succeeds via HardProactive cold-LRU eviction");
        expect(soft_calls == 0 && hard_calls == 1 && cold_evictions == 1 && st.proactive_emergency_triggers == 1 &&
                   (be.max_bytes - be.live_bytes) == 13 * kM,
               "13 MiB free (step-down 8 MiB -> 5 MiB < 6 MiB) escalates to HardProactive and avoids growth");

        heap.free(p, got);
        heap.free(ded, ded_g);
        for (auto [q, s] : cold_drawn) heap.free(q, s);
        expect(heap.release_empty_shared() == 64 * kM && be.live_bytes == 0 && be.bad_frees == 0,
               "step-down emergency test frees cleanly");
    }

    // Case 4: 90 MiB capacity, 64 MiB occupied shared + 12 MiB dedicated + 1 empty 2 MiB stepped-down
    // shared block (raw kernel_free = 12 MiB). Requesting 4 MiB shared triggers new_block_with_retry(),
    // which releases the empty 2 MiB block (avail = 14 MiB), steps down to 8 MiB, and leaves
    // 14 - 8 = 6 MiB (>= 6 MiB emergency floor!): MUST stay in SoftProactive with 0 cold evictions!
    {
        FakeBackend be;
        be.max_bytes = 90 * kM;
        GxmHeap heap(be, kBlock, kGranule, "CDRAM");

        std::vector<std::pair<uint8_t*, size_t>> cold_drawn;
        for (int i = 0; i < 32; ++i) {
            size_t g = 0;
            cold_drawn.push_back({heap.alloc(2 * kM, 64, g), g});
        }
        // Temporarily pin 24 MiB in dedicated blocks (leaving 2 MiB free) to force a 2 MiB stepped-down
        // shared block, then free the 2 MiB alloc and replace the 24 MiB dedicated with 12 MiB dedicated ->
        // 64 MiB shared + 12 MiB dedicated + 2 MiB empty shared = 78 MiB live, 12 MiB raw kernel_free!
        size_t tmp_d1_g = 0, tmp_d2_g = 0, tmp_s_g = 0, ded_g = 0;
        uint8_t* tmp_d1 = heap.alloc(12 * kM, 256, tmp_d1_g);
        uint8_t* tmp_d2 = heap.alloc(12 * kM, 256, tmp_d2_g);
        uint8_t* tmp_s = heap.alloc(2 * kM, 64, tmp_s_g);
        heap.free(tmp_s, tmp_s_g);
        heap.free(tmp_d2, tmp_d2_g);
        uint8_t* ded = tmp_d1;
        ded_g = tmp_d1_g;
        expect(ded != nullptr && heap.has_empty_shared() && heap.stats().blocks == 6 &&
                   (be.max_bytes - be.live_bytes) == 12 * kM,
               "empty-2MiB setup: 64 MiB shared + 12 MiB dedicated + 2 MiB empty shared (12 MiB raw free)");

        const GxmHeap::GrowProjection proj = heap.project_grow(4 * kM, 12 * kM);
        expect(proj.grow_bytes == 8 * kM && proj.kernel_free == 14 * kM,
               "project_grow includes 2 MiB empty shared recovery (8 MiB grow from 14 MiB avail -> 6 MiB free)");

        HeadroomReclaimConfig cfg;
        cfg.target_kernel_free = 16 * kM;
        cfg.emergency_kernel_free = 6 * kM;
        cfg.min_reclaim_bytes = 4 * kM;
        cfg.max_attempts = 4;
        HeadroomReclaimState st;

        int soft_calls = 0, hard_calls = 0, cold_evictions = 0;
        auto reclaim_fn = [&](size_t need, ReclaimMode rmode) -> size_t {
            if (rmode == ReclaimMode::SoftProactive) {
                soft_calls++;
                return 0;
            }
            hard_calls++;
            size_t freed = 0;
            while (!cold_drawn.empty() && (need == 0 || freed < need)) {
                auto [p, s] = cold_drawn.back();
                cold_drawn.pop_back();
                heap.free(p, s);
                freed += s;
                cold_evictions++;
            }
            return freed;
        };

        size_t got = 0;
        uint8_t* p = alloc_with_reclaim(
            heap, 4 * kM, 64, got, true, 60, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn, [] {});
        expect(p != nullptr && got == 4 * kM, "4 MiB alloc succeeds after releasing empty 2 MiB block + 8 MiB step-down");
        expect(soft_calls == 1 && hard_calls == 0 && cold_evictions == 0 && st.proactive_emergency_triggers == 0,
               "empty 2 MiB shared block recovery keeps post-grow free at 6 MiB -> SoftProactive only (0 cold evictions)");
        expect((be.max_bytes - be.live_bytes) == 6 * kM, "post-grow kernel free is exact 6 MiB");

        heap.free(p, got);
        heap.free(ded, ded_g);
        for (auto [q, s] : cold_drawn) heap.free(q, s);
        expect(heap.release_empty_shared() == 72 * kM && be.live_bytes == 0 && be.bad_frees == 0,
               "empty 2 MiB shared recovery test frees cleanly");
    }

    // Case 5: Dedicated request exceeding raw kernel_free vs fitting in raw kernel_free with a recently
    // emptied 16 MiB shared block (90 MiB capacity: 64 MiB occupied shared + 16 MiB recently emptied shared
    // -> 10 MiB raw free):
    //   - 10 MiB dedicated request fits in raw 10 MiB free -> project_grow keeps raw 10 MiB (preserves idle
    //     hysteresis on the recently emptied 16 MiB shared block without releasing it).
    //   - 12 MiB dedicated request exceeds raw 10 MiB free -> new_block_with_retry() is guaranteed to release
    //     the 16 MiB empty shared block (10 + 16 = 26 MiB, 26 - 12 = 14 MiB >= 6 MiB emergency floor):
    //     MUST stay in SoftProactive with 0 cold evictions and leave 14 MiB kernel free!
    {
        FakeBackend be;
        be.max_bytes = 90 * kM;
        GxmHeap heap(be, kBlock, kGranule, "CDRAM");

        std::vector<std::pair<uint8_t*, size_t>> cold_drawn;
        for (int i = 0; i < 32; ++i) {
            size_t g = 0;
            cold_drawn.push_back({heap.alloc(2 * kM, 64, g), g});
        }
        // Open 5th 16 MiB shared block and immediately free its allocation (recently emptied, idle = 0).
        size_t tmp_g = 0;
        uint8_t* tmp = heap.alloc(2 * kM, 64, tmp_g);
        heap.free(tmp, tmp_g);
        expect(heap.stats().blocks == 5 && heap.has_empty_shared() && (be.max_bytes - be.live_bytes) == 10 * kM,
               "dedicated empty-16MiB setup: 64 MiB occupied + 16 MiB recently emptied shared (10 MiB raw free)");

        // 10 MiB dedicated fits in raw 10 MiB: project_grow does NOT count the recently emptied shared block,
        // and allocating it preserves idle hysteresis (5th shared block stays alive!).
        const GxmHeap::GrowProjection proj10 = heap.project_grow(10 * kM, 10 * kM);
        expect(proj10.grow_bytes == 10 * kM && proj10.kernel_free == 10 * kM,
               "10 MiB dedicated fitting in 10 MiB raw free preserves raw kernel_free in project_grow");
        HeadroomReclaimConfig cfg;
        cfg.target_kernel_free = 16 * kM;
        cfg.emergency_kernel_free = 6 * kM;
        cfg.empty_shared_idle_frames = 180;
        HeadroomReclaimState st10;
        size_t ded10_g = 0;
        uint8_t* ded10 = alloc_with_reclaim(
            heap, 10 * kM, 256, ded10_g, true, 5, cfg, st10, [&] { return be.max_bytes - be.live_bytes; },
            [](size_t, ReclaimMode) { return size_t(0); }, [] {});
        expect(ded10 != nullptr && ded10_g == 10 * kM && heap.stats().blocks == 6 && be.shared_free_calls == 0,
               "10 MiB dedicated fitting in raw free preserves recently emptied 16 MiB shared block under idle hysteresis");
        heap.free(ded10, ded10_g);

        // 12 MiB dedicated exceeds raw 10 MiB: project_grow includes guaranteed 16 MiB release (26 MiB avail ->
        // 14 MiB post-grow >= 6 MiB), so SoftProactive runs with 0 cold evictions and leaves 14 MiB free!
        const GxmHeap::GrowProjection proj12 = heap.project_grow(12 * kM, 10 * kM);
        expect(proj12.grow_bytes == 12 * kM && proj12.kernel_free == 26 * kM,
               "12 MiB dedicated exceeding 10 MiB raw free projects 26 MiB avail via guaranteed empty-shared release");
        HeadroomReclaimState st12;
        int soft_calls = 0, hard_calls = 0, cold_evictions = 0;
        auto reclaim_fn = [&](size_t need, ReclaimMode rmode) -> size_t {
            if (rmode == ReclaimMode::SoftProactive) {
                soft_calls++;
                return 0;
            }
            hard_calls++;
            size_t freed = 0;
            while (!cold_drawn.empty() && (need == 0 || freed < need)) {
                auto [p, s] = cold_drawn.back();
                cold_drawn.pop_back();
                heap.free(p, s);
                freed += s;
                cold_evictions++;
            }
            return freed;
        };

        size_t ded12_g = 0;
        uint8_t* ded12 = alloc_with_reclaim(
            heap, 12 * kM, 256, ded12_g, true, 6, cfg, st12, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn,
            [] {});
        expect(ded12 != nullptr && ded12_g == 12 * kM, "12 MiB dedicated alloc succeeds");
        expect(soft_calls == 1 && hard_calls == 0 && cold_evictions == 0 && st12.proactive_emergency_triggers == 0,
               "12 MiB dedicated with guaranteed 16 MiB empty-shared release uses SoftProactive only (0 cold evictions)");
        expect((be.max_bytes - be.live_bytes) == 14 * kM && heap.stats().blocks == 5,
               "final kernel free is exact 14 MiB after releasing empty 16 MiB shared block and allocating 12 MiB");

        heap.free(ded12, ded12_g);
        for (auto [q, s] : cold_drawn) heap.free(q, s);
        expect(heap.release_empty_shared() == 64 * kM && be.live_bytes == 0 && be.bad_frees == 0,
               "dedicated empty-16MiB recovery test frees cleanly");
    }

    // Case 6: Upload reserve + separate recently emptied shared block (10 MiB raw free + 16 MiB
    // upload_reserve + 16 MiB recently emptied shared + 24 MiB dedicated request).
    // grow_and_alloc() drops upload_reserve first (10 + 16 = 26 MiB >= 24 MiB) and succeeds WITHOUT
    // releasing the second empty shared block, leaving only 2 MiB (< 6 MiB emergency!).
    // project_grow() must NOT over-project 10+16+16=42 MiB; alloc_with_reclaim drops upload_reserve,
    // enters HardProactive, evicts an 8 MiB cold dedicated block (26+8=34 -> 10 MiB free >= 6 MiB)!
    {
        FakeBackend be;
        be.max_bytes = 90 * kM;
        GxmHeap heap(be, kBlock, kGranule, "CDRAM");

        // 2 x 16 MiB occupied shared (32 MiB) + 2 x 8 MiB cold dedicated (16 MiB) = 48 MiB -> 42 MiB free.
        std::vector<std::pair<uint8_t*, size_t>> shared_live;
        for (int i = 0; i < 8; ++i) {
            size_t g = 0;
            shared_live.push_back({heap.alloc(4 * kM, 64, g), g});
        }
        std::vector<std::pair<uint8_t*, size_t>> cold_ded;
        for (int i = 0; i < 2; ++i) {
            size_t g = 0;
            cold_ded.push_back({heap.alloc(8 * kM, 256, g), g});
        }
        // Open a 3rd 16 MiB shared block with 12 MiB used (4 MiB free in block 2 -> 26 MiB kernel free),
        // call reserve_upload_block() (opens 4th 16 MiB shared block marked upload_reserve -> 10 MiB free),
        // then free the 12 MiB in block 2 so block 2 is a recently emptied non-reserve 16 MiB shared block!
        std::vector<std::pair<uint8_t*, size_t>> tmp_blk2;
        for (int i = 0; i < 3; ++i) {
            size_t g = 0;
            tmp_blk2.push_back({heap.alloc(4 * kM, 64, g), g});
        }
        expect(heap.reserve_upload_block(6 * kM, 2 * kM, be.max_bytes - be.live_bytes),
               "upload_reserve opened at 26 MiB free -> 10 MiB raw free");
        for (auto [q, s] : tmp_blk2) heap.free(q, s);
        tmp_blk2.clear();
        expect(heap.stats().blocks == 6 && (be.max_bytes - be.live_bytes) == 10 * kM,
               "Case 6 setup: 32 MiB shared + 16 MiB cold ded + 16 MiB empty shared + 16 MiB upload_reserve (10 MiB raw free)");

        // project_grow(24 MiB, 10 MiB) must add ONLY upload_reserve (10+16=26 >= 24), NOT the second empty block!
        const GxmHeap::GrowProjection proj24 = heap.project_grow(24 * kM, 10 * kM);
        expect(proj24.grow_bytes == 24 * kM && proj24.kernel_free == 26 * kM,
               "project_grow stops at 26 MiB after upload_reserve drop instead of over-projecting 42 MiB");

        HeadroomReclaimConfig cfg;
        cfg.target_kernel_free = 16 * kM;
        cfg.emergency_kernel_free = 6 * kM;
        cfg.empty_shared_idle_frames = 180;
        HeadroomReclaimState st;

        int soft_calls = 0, hard_calls = 0;
        auto reclaim_fn = [&](size_t need, ReclaimMode rmode) -> size_t {
            if (rmode == ReclaimMode::SoftProactive) {
                soft_calls++;
                return 0;
            }
            hard_calls++;
            size_t freed = 0;
            while (!cold_ded.empty() && (need == 0 || freed < need)) {
                auto [p, s] = cold_ded.back();
                cold_ded.pop_back();
                heap.free(p, s);
                freed += s;
            }
            return freed;
        };

        size_t ded24_g = 0;
        uint8_t* ded24 = alloc_with_reclaim(
            heap, 24 * kM, 256, ded24_g, true, 10, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn,
            [] {});
        expect(ded24 != nullptr && ded24_g == 24 * kM, "24 MiB dedicated alloc succeeds");
        expect(soft_calls == 0 && hard_calls == 1 && st.proactive_emergency_triggers == 1 && cold_ded.size() == 1,
               "24 MiB dedicated drops upload_reserve, enters HardProactive, and evicts 1x8 MiB cold block");
        expect((be.max_bytes - be.live_bytes) == 10 * kM,
               "post-grow kernel free is 10 MiB (>= 6 MiB emergency floor), not 2 MiB");

        heap.free(ded24, ded24_g);
        for (auto [q, s] : cold_ded) heap.free(q, s);
        for (auto [q, s] : shared_live) heap.free(q, s);
        expect(heap.release_empty_shared() == 48 * kM && be.live_bytes == 0 && be.bad_frees == 0,
               "upload_reserve + empty shared test frees cleanly");
    }

    // Case 7: Dynamic soft -> emergency escalation within one allocation!
    // 90 MiB capacity: 48 MiB live shared + 8 MiB soft-reclaimable dedicated + 8 MiB cold dedicated +
    // 16 MiB recently emptied shared = 80 MiB reserved (10 MiB raw free). Requesting 16 MiB dedicated:
    //   - Initially 16 > 10 projects 10+16=26 MiB (26-16=10 >= 6 MiB) -> starts in SoftProactive.
    //   - SoftProactive frees the 8 MiB soft dedicated block -> raw free becomes 18 MiB (>= 16 MiB!).
    //   - Updated projection is 18 MiB (no empty-shared release!) -> 18-16=2 MiB (< 6 MiB emergency!).
    //   - Loop MUST escalate dynamically to HardProactive, evict the 8 MiB cold dedicated block (26 MiB free),
    //     and allocate 16 MiB leaving 10 MiB kernel free (>= 6 MiB)!
    {
        FakeBackend be;
        be.max_bytes = 90 * kM;
        GxmHeap heap(be, kBlock, kGranule, "CDRAM");

        std::vector<std::pair<uint8_t*, size_t>> shared_live;
        for (int i = 0; i < 12; ++i) {
            size_t g = 0;
            shared_live.push_back({heap.alloc(4 * kM, 64, g), g});
        }
        size_t soft_ded_g = 0, cold_ded_g = 0;
        uint8_t* soft_ded = heap.alloc(8 * kM, 256, soft_ded_g);
        uint8_t* cold_ded = heap.alloc(8 * kM, 256, cold_ded_g);
        // Open 4th 16 MiB shared block and immediately free its allocation (recently emptied, idle = 0).
        size_t tmp_g = 0;
        uint8_t* tmp = heap.alloc(4 * kM, 64, tmp_g);
        heap.free(tmp, tmp_g);
        expect(heap.stats().blocks == 6 && heap.has_empty_shared() && (be.max_bytes - be.live_bytes) == 10 * kM,
               "Case 7 setup: 48 MiB shared + 8 MiB soft ded + 8 MiB cold ded + 16 MiB empty shared (10 MiB raw free)");

        HeadroomReclaimConfig cfg;
        cfg.target_kernel_free = 16 * kM;
        cfg.emergency_kernel_free = 6 * kM;
        cfg.empty_shared_idle_frames = 180;
        HeadroomReclaimState st;

        int soft_calls = 0, hard_calls = 0;
        auto reclaim_fn = [&](size_t /*need*/, ReclaimMode rmode) -> size_t {
            if (rmode == ReclaimMode::SoftProactive) {
                soft_calls++;
                if (soft_ded) {
                    heap.free(soft_ded, soft_ded_g);
                    soft_ded = nullptr;
                    return soft_ded_g;
                }
                return 0;
            }
            hard_calls++;
            if (cold_ded) {
                heap.free(cold_ded, cold_ded_g);
                cold_ded = nullptr;
                return cold_ded_g;
            }
            return 0;
        };

        size_t ded16_g = 0;
        uint8_t* ded16 = alloc_with_reclaim(
            heap, 16 * kM, 256, ded16_g, true, 20, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn,
            [] {});
        expect(ded16 != nullptr && ded16_g == 16 * kM, "16 MiB dedicated alloc succeeds");
        expect(soft_calls == 1 && hard_calls == 1 && st.proactive_emergency_triggers == 1 &&
                   soft_ded == nullptr && cold_ded == nullptr,
               "SoftProactive -> HardProactive dynamic escalation fires after raw free crosses 16 MiB");
        expect((be.max_bytes - be.live_bytes) == 10 * kM && !st.cooldown_active && !st.emergency_cooldown_active,
               "post-grow kernel free is 10 MiB (>= 6 MiB emergency floor) with neither cooldown spuriously armed");

        heap.free(ded16, ded16_g);
        for (auto [q, s] : shared_live) heap.free(q, s);
        expect(heap.release_empty_shared() == 64 * kM && be.live_bytes == 0 && be.bad_frees == 0,
               "dynamic soft->emergency escalation test frees cleanly");
    }

    // Case 8: Single allocation-wide `max_attempts` cap across soft -> emergency escalation!
    // Fragmented 90 MiB heap where SoftProactive runs 2 passes (pass 1 frees non-emptying shared
    // allocations, pass 2 frees an 8 MiB soft dedicated block flipping raw free 10 -> 18 MiB and
    // triggering HardProactive), and HardProactive frees non-emptying fragmented cold shared
    // allocations: total reclaim passes MUST cap at `cfg.max_attempts` (4), NOT 4 + 4 = 8!
    {
        FakeBackend be;
        be.max_bytes = 90 * kM;
        GxmHeap heap(be, kBlock, kGranule, "CDRAM");

        // 3 x 16 MiB shared (24 x 2 MiB) + 8 MiB soft dedicated + 8 MiB pinned dedicated +
        // 16 MiB recently emptied shared = 80 MiB reserved (10 MiB raw free).
        std::vector<uint8_t*> slots;
        for (int i = 0; i < 24; ++i) {
            size_t g = 0;
            slots.push_back(heap.alloc(2 * kM, 64, g));
        }
        size_t soft_ded_g = 0, pinned_ded_g = 0, tmp_g = 0;
        uint8_t* soft_ded = heap.alloc(8 * kM, 256, soft_ded_g);
        uint8_t* pinned_ded = heap.alloc(8 * kM, 256, pinned_ded_g);
        uint8_t* tmp = heap.alloc(4 * kM, 64, tmp_g);
        heap.free(tmp, tmp_g);
        expect(heap.stats().blocks == 6 && (be.max_bytes - be.live_bytes) == 10 * kM,
               "Case 8 setup: fragmented 90 MiB heap with 10 MiB raw free");

        HeadroomReclaimConfig cfg;
        cfg.target_kernel_free = 16 * kM;
        cfg.emergency_kernel_free = 6 * kM;
        cfg.min_reclaim_bytes = 4 * kM;
        cfg.max_attempts = 4;
        cfg.empty_cooldown_frames = 60;
        cfg.empty_shared_idle_frames = 180;
        HeadroomReclaimState st;

        // Non-emptying fragmented victims across the 3 shared blocks (odd indices stay live so no block empties).
        const int soft_shared[3] = {0, 8, 16};
        const int hard_shared[8] = {2, 10, 18, 4, 12, 20, 6, 14};
        int next_hard = 0;
        int soft_calls = 0, hard_calls = 0;
        auto reclaim_fn = [&](size_t need, ReclaimMode rmode) -> size_t {
            if (rmode == ReclaimMode::SoftProactive) {
                soft_calls++;
                if (soft_calls == 1) {
                    size_t freed = 0;
                    for (int idx : soft_shared) {
                        heap.free(slots[idx], 2 * kM);
                        slots[idx] = nullptr;
                        freed += 2 * kM;
                    }
                    return freed;  // 6 MiB freed inside shared blocks; raw kernel_free still 10 MiB
                }
                if (soft_ded) {
                    heap.free(soft_ded, soft_ded_g);
                    soft_ded = nullptr;
                    return soft_ded_g;  // 8 MiB dedicated -> raw free jumps 10 -> 18 MiB -> emergency!
                }
                return 0;
            }
            hard_calls++;
            size_t freed = 0;
            while (next_hard < 8 && freed < need) {
                const int idx = hard_shared[next_hard++];
                heap.free(slots[idx], 2 * kM);
                slots[idx] = nullptr;
                freed += 2 * kM;
            }
            return freed;
        };

        size_t ded16_g = 0;
        uint8_t* ded16 = alloc_with_reclaim(
            heap, 16 * kM, 256, ded16_g, true, 30, cfg, st, [&] { return be.max_bytes - be.live_bytes; }, reclaim_fn,
            [] {});
        expect(ded16 != nullptr && ded16_g == 16 * kM, "Case 8: 16 MiB dedicated alloc succeeds");
        expect(soft_calls == 2 && hard_calls == 2 && (soft_calls + hard_calls) == int(cfg.max_attempts),
               "Case 8: combined soft + emergency passes strictly bounded by single allocation-wide max_attempts (4)");
        expect(st.emergency_cooldown_active && st.emergency_cooldown_until_frame == 90 && !st.cooldown_active,
               "Case 8: emergency cooldown armed after exhausting budget, soft cooldown not spuriously armed");

        heap.free(ded16, ded16_g);
        heap.free(pinned_ded, pinned_ded_g);
        for (uint8_t* q : slots)
            if (q) heap.free(q, 2 * kM);
        expect(heap.release_empty_shared() == 64 * kM && be.live_bytes == 0 && be.bad_frees == 0,
               "Case 8 budget-cap test frees cleanly");
    }
}

void test_flat_freelist_splits_and_coalescing() {
    constexpr size_t kBlock = 64 * 1024;
    constexpr size_t kGranule = 4 * 1024;
    FakeBackend be;
    be.max_bytes = 256 * 1024;
    GxmHeap heap(be, kBlock, kGranule, "CDRAM");

    // Exercise suffix-only split, prefix+suffix split (alignment padding), prefix-only split, and exact fit.
    size_t g0 = 0, g1 = 0, g2 = 0, g3 = 0;
    uint8_t* p0 = heap.alloc(16, 16, g0);       // [0, 16), suffix [16, 65536)
    uint8_t* p1 = heap.alloc(256, 256, g1);     // [256, 512), prefix [16, 256), suffix [512, 65536)
    uint8_t* p2 = heap.alloc(240, 16, g2);      // exact fit into prefix [16, 256)
    uint8_t* p3 = heap.alloc(1024, 16, g3);     // [512, 1536), suffix [1536, 65536)
    expect(p0 && p1 && p2 && p3 && p2 == p0 + 16 && p1 == p0 + 256 && p3 == p0 + 512,
           "flat freelist: exact first-fit placement with alignment prefix/suffix split");
    auto infos = heap.block_infos();
    expect(infos.size() == 1 && infos[0].free_spans == 1 && infos[0].free_bytes == kBlock - (16 + 240 + 256 + 1024),
           "flat freelist: free_bytes and free_spans match after exact-fit fill");

    // Exercise all 4 coalescing cases: neither neighbor, merge-next, merge-prev, merge-both.
    heap.free(p2, g2);  // isolated [16, 256) -> 2 spans: [16, 256), [1536, 65536)
    infos = heap.block_infos();
    expect(infos[0].free_spans == 2, "flat freelist: isolated free inserts sorted span");
    heap.free(p0, g0);  // merge-next with [16, 256) -> [0, 256), [1536, 65536)
    infos = heap.block_infos();
    expect(infos[0].free_spans == 2 && infos[0].largest_free == kBlock - 1536,
           "flat freelist: merge-next coalesces with successor span");
    heap.free(p3, g3);  // merge-next with [1536, 65536) -> [0, 256), [512, 65536)
    infos = heap.block_infos();
    expect(infos[0].free_spans == 2, "flat freelist: second merge-next keeps 2 spans");
    heap.free(p1, g1);  // merge-both bridging [0, 256) and [512, 65536) -> single [0, 65536)
    infos = heap.block_infos();
    expect(infos[0].free_spans == 1 && infos[0].free_bytes == kBlock && infos[0].largest_free == kBlock &&
               heap.has_empty_shared(),
           "flat freelist: merge-both restores full empty shared block");

    // Prefix-only split (`pad > 0 && tail == 0`): keep [0, 16) and barrier [4096, 4112) allocated,
    // leave hole [16, 4096), and allocate 2048 aligned to 2048 -> [2048, 4096) leaving prefix [16, 2048).
    size_t gp0 = 0, ga = 0, gb = 0, gc = 0;
    uint8_t* pa0 = heap.alloc(16, 16, gp0);     // [0, 16)
    uint8_t* a = heap.alloc(4080, 16, ga);      // [16, 4096)
    uint8_t* b = heap.alloc(16, 16, gb);        // [4096, 4112)
    uint8_t* c = heap.alloc(4096, 16, gc);      // [4112, 8208)
    heap.free(a, ga);                           // hole [16, 4096)
    size_t gd = 0;
    uint8_t* d = heap.alloc(2048, 2048, gd);    // takes [2048, 4096): pad=2032, tail=0 (prefix-only split!)
    expect(d && d == pa0 + 2048, "flat freelist: prefix-only split takes aligned tail of hole");
    infos = heap.block_infos();
    expect(infos[0].free_spans == 2 && infos[0].free_bytes == (kBlock - 8208) + 2032,
           "flat freelist: prefix-only split leaves [16, 2048) and [8208, 65536)");
    heap.free(d, gd);   // merge-prev with [16, 2048) -> [16, 4096)
    heap.free(pa0, gp0);// merge-next with [16, 4096) -> [0, 4096)
    heap.free(b, gb);   // merge-prev -> [0, 4112)
    heap.free(c, gc);   // merge-both with [8208, 65536) -> [0, 65536)
    expect(heap.release_empty_shared() == kBlock && be.live_bytes == 0 && be.bad_frees == 0,
           "flat freelist: full drain and release succeeds cleanly");
}

void test_rename_would_lose_mips() {
    expect(!rename_would_lose_mips(1, 0, 0), "single-level texture allows rename before first write");
    expect(!rename_would_lose_mips(1, 0, 1u), "single-level texture allows rename after mip 0 write");
    expect(!rename_would_lose_mips(9, 0, 0), "multi-level texture with no written mips allows mip 0 rename");
    expect(!rename_would_lose_mips(9, 0, 1u),
           "multi-level texture with only mip 0 written (no-op generate_mips) allows mip 0 rename");
    expect(rename_would_lose_mips(9, 0, 0b11u), "multi-level texture with mip 1 written blocks mip 0 rename");
    expect(rename_would_lose_mips(9, 1, 1u), "uploading non-base mip 1 blocks rename");
    expect(rename_would_lose_mips(9, 2, 0b111u), "uploading non-base mip 2 blocks rename");
}

void test_detach_empty_shared_for_oom() {
    constexpr size_t kBlock = 4 * 1024 * 1024;
    constexpr size_t kGranule = 4096;
    FakeBackend be;
    be.max_bytes = 32 * 1024 * 1024;
    GxmHeap heap(be, kBlock, kGranule, "LPDDR");

    // Prewarm 4 shared blocks (16 MiB), keep 1 live alloc in block #0 and 1 dedicated own block (3 MiB).
    expect(heap.prewarm(4 * kBlock) == 4 * kBlock, "detach OOM: prewarms 4x4 MiB shared blocks");
    size_t g_live = 0, g_own = 0;
    uint8_t* p_live = heap.alloc(512 * 1024, 256, g_live);
    uint8_t* p_own = heap.alloc(3 * 1024 * 1024, 256, g_own);
    expect(p_live && p_own && heap.stats().blocks == 5 && heap.stats().reserved == 4 * kBlock + g_own,
           "detach OOM: setup has 1 live shared, 3 empty shared, 1 dedicated own block");

    // Drain with a small batch size (max_out = 2) to verify multi-batch draining, zero backend callbacks
    // inside detach_empty_shared(), and exact accounting.
    GxmHeap::DetachedBlock batch[2];
    const int frees_before = be.free_calls;
    const size_t n1 = heap.detach_empty_shared(batch, 2);
    expect(n1 == 2 && be.free_calls == frees_before,
           "detach OOM: batch #1 detaches 2 empty shared blocks without calling backend::free_block");
    expect(heap.stats().blocks == 3 && heap.stats().reserved == 2 * kBlock + g_own &&
               heap.stats().used == g_live + g_own && heap.stats().allocations == 2,
           "detach OOM: batch #1 updates reserved/blocks while keeping live stats intact");
    for (size_t i = 0; i < n1; ++i) {
        expect(batch[i].size == kBlock && batch[i].handle && batch[i].meta != nullptr,
               "detach OOM: detached block descriptor is valid");
        be.free_block(batch[i].handle, batch[i].size, false);
        GxmHeap::destroy_detached(batch[i]);
        expect(batch[i].meta == nullptr, "detach OOM: destroy_detached clears meta");
    }

    const size_t n2 = heap.detach_empty_shared(batch, 2);
    expect(n2 == 1, "detach OOM: batch #2 detaches remaining 1 empty shared block");
    for (size_t i = 0; i < n2; ++i) {
        be.free_block(batch[i].handle, batch[i].size, false);
        GxmHeap::destroy_detached(batch[i]);
    }
    expect(heap.detach_empty_shared(batch, 2) == 0 && !heap.has_empty_shared(),
           "detach OOM: preserves live shared block and dedicated own block");
    expect(heap.stats().blocks == 2 && heap.stats().reserved == kBlock + g_own,
           "detach OOM: 1 live shared + 1 own block remain");

    // Heap remains fully usable after detached blocks are released.
    size_t g_next = 0;
    uint8_t* p_next = heap.alloc(256 * 1024, 256, g_next);
    expect(p_next != nullptr, "detach OOM: subsequent allocation succeeds");
    heap.free(p_next, g_next);
    heap.free(p_live, g_live);
    heap.free(p_own, g_own);
    expect(heap.release_empty_shared() == kBlock && be.live_bytes == 0 && be.bad_frees == 0,
           "detach OOM: final cleanup releases all blocks cleanly");
}

void test_lpddr_periodic_idle_trim_policy() {
    constexpr size_t kBlock = 4 * 1024 * 1024;
    constexpr size_t kGranule = 4096;
    FakeBackend be;
    be.max_bytes = 32 * 1024 * 1024;
    GxmHeap heap(be, kBlock, kGranule, "LPDDR");

    // Simulate 3x 4 MiB LPDDR blocks: 2 pinned live, 3rd holds a transient spike that frees at frame 10.
    std::vector<std::pair<uint8_t*, size_t>> pinned;
    for (int i = 0; i < 4; ++i) {
        size_t g = 0;
        uint8_t* p = heap.alloc(1536 * 1024, 256, g);  // 1.5 MiB each -> 2 per 4 MiB block (blocks #0 and #1)
        expect(p != nullptr, "LPDDR trim: pinned alloc fits");
        pinned.push_back({p, g});
    }
    size_t g_spike = 0;
    uint8_t* p_spike = heap.alloc(1536 * 1024, 256, g_spike);  // opens 3rd 4 MiB block
    expect(p_spike != nullptr && heap.stats().blocks == 3 && heap.stats().reserved == 3 * kBlock,
           "LPDDR trim: transient spike opens 3rd 4 MiB LPDDR block");
    heap.free(p_spike, g_spike);
    expect(heap.has_empty_shared(), "LPDDR trim: 3rd block is now empty");

    // Kernel user RAM low (< kLpddrTrimUserHeadroom = 24 MiB): 3rd block stays resident through idle_frames - 1
    // (no thrash), then releases at frame 10 + kLpddrTrimIdleFrames (60).
    const size_t low_user_free = kLpddrTrimUserHeadroom - 2 * kBlock;
    const size_t need = kLpddrTrimUserHeadroom - low_user_free;
    for (uint64_t f = 10; f < 10 + kLpddrTrimIdleFrames; ++f) {
        const size_t rel = heap.trim_empty_shared(need, f, kLpddrTrimIdleFrames, false);
        expect(rel == 0, "LPDDR trim: holds empty block before idle hysteresis expires");
    }
    const size_t rel_at_60 = heap.trim_empty_shared(need, 10 + kLpddrTrimIdleFrames, kLpddrTrimIdleFrames, false);
    expect(rel_at_60 == kBlock && heap.stats().blocks == 2 && heap.stats().reserved == 2 * kBlock,
           "LPDDR trim: releases 4 MiB idle empty block after 60 frames when kernel_user < 24 MiB");

    // Deferred OOM trim (idle_frames == 0) releases a freshly emptied 3rd block immediately.
    p_spike = heap.alloc(1536 * 1024, 256, g_spike);
    expect(p_spike != nullptr && heap.stats().blocks == 3, "LPDDR trim: second spike opens 3rd block");
    heap.free(p_spike, g_spike);
    const size_t rel_oom = heap.trim_empty_shared(SIZE_MAX, 100, /*idle_frames=*/0, /*include_upload_reserve=*/true);
    expect(rel_oom == kBlock && heap.stats().blocks == 2,
           "LPDDR trim: deferred OOM request releases empty block immediately");

    for (auto [p, g] : pinned) heap.free(p, g);
    expect(heap.release_empty_shared() == 2 * kBlock && be.live_bytes == 0 && be.bad_frees == 0,
           "LPDDR trim: final cleanup succeeds");
}

}  // namespace

RADICAL_TEST_MAIN() {
    test_upload_reserve();
    test_prewarm_and_zero_midframe_blocks();
    test_prewarm_reclaimable_for_dedicated_alloc();
    test_prewarm_respects_backend_and_limit();
    test_clamp_kernel_free_bytes();
    test_prewarm_target_headroom();
    test_lpddr_prewarm_and_zero_midframe_blocks();
    test_dedicated_threshold_bypasses_prewarm();
    test_can_fit_shared();
    test_can_prewarm_cdram();
    test_may_rename_upload();
    test_shared_block_stepdown_uses_kernel_tail();
    test_should_reclaim_before_grow_and_deficit();
    test_try_alloc_existing_vs_grow_and_alloc();
    test_proactive_reclaim_vita_geometry_and_headroom();
    test_proactive_reclaim_fragmentation_and_retired_fences();
    test_proactive_reclaim_no_thrash_cooldown_and_oom_fallback();
    test_proactive_zero_does_not_skip_recoverable_oom();
    test_shared_alloc_stops_evicting_when_headroom_restored();
    test_fragmented_max_attempts_sets_cooldown();
    test_proactive_reclaim_dedicated_alloc();
    test_mixed_per_frame_rt_and_dedicated_no_thrash();
    test_pooled_rt_and_dedicated_no_thrash_across_capacities();
    test_dedicated_alloc_sizes_reclaim_to_deficit_not_size();
    test_proactive_reclaim_allow_flag_and_limit();
    test_trim_empty_shared_recovery_and_anti_thrash();
    test_two_tier_soft_opens_5th_block_zero_cold_evictions();
    test_two_tier_hard_emergency_and_oom_evict_cold_lru();
    test_two_tier_empty_shared_recovery_downgrades_emergency_to_soft();
    test_two_tier_stepdown_uses_effective_grow_bytes();
    test_flat_freelist_splits_and_coalescing();
    test_rename_would_lose_mips();
    test_detach_empty_shared_for_oom();
    test_lpddr_periodic_idle_trim_policy();
    std::printf("gxm memory: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
