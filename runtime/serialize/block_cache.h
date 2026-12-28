// The serialized files' small reads (objects, their headers, inline blobs), through one LRU of 4 KiB blocks that
// every file shares.
//
// Loading a large prefab reads tens of thousands of small objects in the order its references go, which hops
// between the regions of the file that hold each class (GameObjects, RectTransforms, MonoBehaviours, ...). One
// read-ahead window per file refilled 256 KiB for almost every object: Rubinite's start-up read 9.4 GiB that way
// for 30 MiB of objects, which a PC's file cache hides and a Vita's memory card takes most of 20 minutes over.
// Blocks keep each miss small, and a miss right after the previous run of the same file reads ahead, doubling up
// to 256 KiB, so a sequential scan still takes few reads. The budget is fixed, whatever the number of files.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "serialize/io.h"
#include "core/mutex.h"

namespace radical::serialize {

class BlockCache {
public:
    static constexpr size_t kBlock = 4096;
    // Chunked block arena so boosted arenas stay manageable without demanding a contiguous 8-16 MiB
    // allocation. On Vita, 2 MiB chunks (512 x 4 KiB blocks) hit Heap::RegionKind::Large so startup
    // and scene-load boosts return 100% of their memory to the kernel immediately on shrink instead
    // of getting pinned inside 4 MiB shared TLSF Buffers pools.
#ifdef __vita__
    static constexpr size_t kChunkBlocks = 512;
#else
    static constexpr size_t kChunkBlocks = 256;
#endif
    static constexpr size_t kChunkBytes = kChunkBlocks * kBlock;
    // Start-up budget so large prefab loads stay resident without thrashing, then shrunk to 1 MiB at frame 0 end
    // (configurable via RADICAL_IO_CACHE_BLOCKS / RADICAL_IO_CACHE_POST_STARTUP_BLOCKS or set_initial_blocks()).
    // Vita wires kVitaStartupBlocks (12 MiB: 1,368 vs 995 frame-0 reads on Rubinite, saving 4 MiB startup peak).
    static constexpr size_t kDefaultBlocks = 4096;
    static constexpr size_t kVitaStartupBlocks = 3072;
    static constexpr size_t kSceneLoadBlocks = 2048;
    static constexpr size_t kPostStartupBlocks = 256;
    static constexpr size_t kFrameMissBurstThreshold = 8;  // post-startup misses in one frame before auto-boosting
    static constexpr size_t kFrameBoostQuietFrames = 4;    // consecutive quiet frames before shrinking a frame boost
    // Minimum headroom kept when boosting, on top of any platform-level kernel reserve already
    // deducted by FreeHeapProbe (such as Vita's 48 MiB soft_reserve).
    static constexpr size_t kBoostHeadroomBytes = 4 * 1024 * 1024;
    static constexpr uint32_t kMaxRun = 64;         // read-ahead: at most 64 blocks (256 KiB) per read
    static constexpr size_t kReadAheadStreams = 6;  // concurrent sequential/band streams tracked per file

    // Aligned multi-block cluster size for non-sequential misses inside an active dense band.
    // Scales smoothly down with capacity so halved or post-startup caches degrade gracefully
    // instead of cliffing straight to 4 KiB single-block reads.
    static constexpr size_t band_cluster_blocks(size_t capacity) {
        if (capacity >= 3072) return 16;  // 64 KiB clusters for >= 12 MiB cache
        if (capacity >= 1024) return 8;   // 32 KiB clusters for >= 4 MiB cache
        if (capacity >= 512) return 4;    // 16 KiB clusters for >= 2 MiB cache
        if (capacity >= 64) return 2;     // 8 KiB clusters for >= 256 KiB cache (e.g. 1 MiB post-startup)
        return 1;                         // tiny caches stay single-block to avoid self-eviction
    }

    // One file's read-ahead state; the cache's lock guards it.
    struct ReadAhead {
        struct Stream {
            uint64_t next = UINT64_MAX;    // the block after the last sequential run read
            uint64_t anchor = UINT64_MAX;  // recent miss block in this band
            uint32_t run = 0;              // that run's length
        };
        Stream streams[kReadAheadStreams];
    };
    struct Stats {
        uint64_t hits = 0, misses = 0;  // blocks found, and runs read
        uint64_t bytes = 0;             // read from the files
        uint64_t frame_boosts = 0;      // post-startup frame boosts that grew the cache
        size_t blocks = 0, capacity = 0;
    };

    explicit BlockCache(size_t blocks);
    ~BlockCache();
    BlockCache(const BlockCache&) = delete;
    BlockCache& operator=(const BlockCache&) = delete;

    // Reads [offset, offset + len) of `file` (`total` bytes long; its blocks are keyed by `owner`), taking the
    // blocks it has and reading the rest. `io` is held around each read of `file`.
    bool read(uint64_t owner, IFile& file, uint64_t total, uint64_t offset, void* dst, size_t len, ReadAhead& ra,
              platform::Mutex& io);
    // Drops owner's blocks (its file is closing).
    void forget(uint64_t owner);
    // Resizes the cache to `blocks` (at least 1). Shrinking keeps the most recently used blocks and frees the
    // surplus arena and scratch read buffer back to the heap; if the shrink allocation fails under memory pressure,
    // the existing arena is freed and cached blocks are dropped so memory is always released. Allocates via
    // std::malloc (never operator new) and returns false (leaving the cache unchanged) only if growing fails.
    bool set_capacity(size_t blocks);
    // Releases any cached multi-block scratch read buffer.
    void release_scratch();
    // Shrinks shared() after start-up (frame 0 end) unless overridden by environment knobs.
    static void shrink_after_startup();
    // Temporarily boosts the cache for bursty post-startup loads (Resources.Load, Resources.LoadAll, lazy prefab
    // loads, or LoadScene followed by Awake/OnEnable asset loads) so they share one warm boosted cache with band
    // clustering, and shrinks once after kFrameBoostQuietFrames consecutive quiet frames in end_frame() to avoid
    // grow/shrink thrashing under steady miss rates. Respects FreeHeapProbe and kBoostHeadroomBytes; probes at
    // most once per frame.
    void boost_for_frame(size_t min_blocks = kSceneLoadBlocks);
    void end_frame();
    bool is_post_startup() const { return post_startup_.load(std::memory_order_acquire); }
    void set_post_startup_for_tests(bool on);
    static void boost_shared_for_frame(size_t min_blocks = kSceneLoadBlocks);
    static void end_shared_frame();
    // Non-blocking, zero-allocation emergency release for an out-of-memory handler (e.g. Vita's std::new_handler):
    // uses try_lock so it can never deadlock, drops the arena/slots/scratch buffers, cancels any active frame boost
    // so subsequent lazy reallocation uses the baseline capacity, and returns the bytes freed (0 if nothing was
    // held or the cache lock is contended).
    size_t try_release_for_oom() noexcept;
    static size_t try_release_shared_for_oom() noexcept;
    // Optional probe returning available C heap headroom bytes (on platforms with a kernel reserve
    // such as Vita, soft-allocator headroom that preserves the hard emergency floor and includes
    // reusable pool space; boosts preserve kBoostHeadroomBytes on top of this headroom). Null means unprobed.
    using FreeHeapProbe = size_t (*)();
    static void set_free_heap_probe(FreeHeapProbe fn);
    // Optional soft-capped allocator for speculative boost growth (returned pointers must be freeable
    // with std::free). Platforms with a kernel reserve wire a soft-reserve-capped allocator here so
    // boost growth reuses idle heap pools without ever dipping into the emergency reserve. Null falls
    // back to std::malloc. Test hook set_alloc_for_tests() takes precedence over this.
    using AllocFn = void* (*)(size_t);
    static void set_soft_alloc(AllocFn fn);
    // Test hook: overrides std::malloc (and soft_alloc) inside BlockCache (returned pointers must be
    // freeable with std::free). Null restores normal allocation.
    static void set_alloc_for_tests(AllocFn fn);
    // RAII temporary capacity boost for bulk loads (e.g. scene loads) after start-up; refcounted so overlapping
    // boosts across threads do not shrink the cache until the last boost exits.
    class ScopedBoost {
    public:
        ScopedBoost() = default;
        explicit ScopedBoost(BlockCache& cache, size_t min_blocks);
        ScopedBoost(ScopedBoost&& o) noexcept;
        ScopedBoost& operator=(ScopedBoost&& o) noexcept;
        ~ScopedBoost();
        ScopedBoost(const ScopedBoost&) = delete;
        ScopedBoost& operator=(const ScopedBoost&) = delete;
        static ScopedBoost for_scene_load();

    private:
        BlockCache* cache_ = nullptr;
    };
    Stats stats() const;
    // For the memory breakdown: owner's blocks, the arena's bytes (0 until first use), the scratch read buffer's
    // bytes, and how many owners hold blocks.
    size_t blocks_of(uint64_t owner) const;
    size_t arena_bytes() const;
    size_t scratch_bytes() const;
    size_t owners() const;

    // Sets the block count used when shared() is first constructed (unless RADICAL_IO_CACHE_BLOCKS overrides it).
    static void set_initial_blocks(size_t blocks);
    // The process's cache, kDefaultBlocks unless configured via RADICAL_IO_CACHE_BLOCKS or set_initial_blocks().
    static BlockCache& shared();
    // An owner key no other file has had.
    static uint64_t new_owner();

private:
    struct Key {
        uint64_t owner, block;
        bool operator==(const Key& o) const { return owner == o.owner && block == o.block; }
    };
    struct KeyHash {
        size_t operator()(const Key& k) const { return size_t(k.owner * 0x9E3779B97F4A7C15ull ^ k.block); }
    };
    struct Slot {
        Key key{};
        uint32_t len = 0;
        int prev = -1, next = -1;  // LRU list, most recent at head_
        bool used = false;
    };
    struct ScratchBuf {
        uint8_t* data = nullptr;
        size_t cap = 0;
    };

    void unlink(int i);
    void push_front(int i);
    uint8_t* block_ptr(size_t i) const noexcept {
        return chunks_[i / kChunkBlocks] + (i % kChunkBlocks) * kBlock;
    }
    size_t grow_peak_bytes_locked(size_t target) const noexcept;
    bool ensure_arena_locked();
    void drop_arena_locked(size_t new_cap) noexcept;
    bool resize_locked(size_t blocks, bool soft = false);
    void begin_boost(size_t min_blocks);
    void end_boost();
    void begin_boost_locked(size_t min_blocks, size_t free_bytes);
    void end_boost_locked();
    void reset_frame_counters_locked() noexcept;
    void insert_locked(const Key& k, const uint8_t* data, uint32_t len);
    // Plans the [start_block, start_block + run) read for a miss at `k` (spanning through `last`).
    void plan_read_locked(uint64_t owner, uint64_t k, uint64_t last, uint64_t file_blocks, ReadAhead& ra,
                          uint64_t& start_block, uint64_t& run);
    ScratchBuf take_scratch_locked(size_t n);
    void return_scratch_locked(ScratchBuf buf, size_t tracked_cap);
    void clear_scratch_pool_locked();

    size_t capacity_;
    mutable platform::Mutex m_;
    // Allocated via std::malloc/std::free in <= kChunkBytes chunks so a failed resize
    // never invokes operator new / the Vita new_handler and boosted arenas return cleanly on shrink.
    uint8_t** chunks_ = nullptr;
    size_t chunk_count_ = 0;
    size_t arena_bytes_ = 0;
    Slot* slots_ = nullptr;
    std::unordered_map<Key, int, KeyHash> map_;
    int head_ = -1, tail_ = -1;
    size_t used_ = 0;
    std::vector<int> free_;
    // Reusable multi-block read buffer (at most 1 kept warm, counted in scratch_bytes()).
    std::vector<ScratchBuf> scratch_pool_;
    size_t scratch_in_flight_ = 0;
    size_t boost_depth_ = 0;
    size_t boost_restore_blocks_ = 0;
    std::atomic<bool> post_startup_{false};
    std::atomic<bool> frame_boosted_fast_{false};
    std::atomic<bool> frame_boost_tried_fast_{false};
    std::atomic<size_t> frame_misses_fast_{0};
    bool frame_boosted_ = false;
    bool frame_boost_tried_ = false;
    bool frame_boost_activity_ = false;
    bool frame_boost_cap_warned_ = false;
    size_t frame_misses_ = 0;
    size_t quiet_frames_ = 0;
    Stats stats_;
};

}  // namespace radical::serialize
