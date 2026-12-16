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
    std::vector<size_t> attempted_sizes;

    BlockHandle alloc_block(size_t size, bool own, bool /*quiet*/) override {
        alloc_calls++;
        attempted_sizes.push_back(size);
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

}  // namespace

int main() {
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
    std::printf("gxm memory: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
