// Pure-logic memory management for the sceGxm backend (device_gxm.cpp):
//   - GxmHeap: suballocates first-fit from shared kernel memory blocks for requests below
//     `block_size_ / 2`, gives requests of `block_size_ / 2` or more a right-sized dedicated
//     block (`own`) so mixed-size allocations don't strand small live allocations across multiple
//     shared blocks, and releases empty shared blocks when a kernel allocation fails (retrying
//     once) or when asked during reclaim.
//   - RetiredQueue: allocations waiting on a GPU scene fence, popped in scene order (min-heap) so
//     an entry from the scene in progress never blocks freeing older finished entries behind it.
//
// No Vita SDK dependencies, so unit tests run it on PC with a fake block backend.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "gfx/gxm/gxm.h"

namespace radical::gfx::gxm {

inline size_t align_up_size(size_t v, size_t a) { return (v + a - 1) & ~(a - 1); }

// Computes a safe shared-heap prewarm target in bytes without eating into `keep_free` of the OS
// memory partition. Rounds additional blocks down to whole `block_size` units so prewarming never
// overshoots `keep_free` and returns `reserved` unchanged when `desired <= reserved` or headroom
// is insufficient.
inline size_t prewarm_target(size_t desired, size_t reserved, size_t kernel_free, size_t keep_free,
                             size_t block_size) {
    if (desired <= reserved || kernel_free <= keep_free || block_size == 0) return reserved;
    const size_t headroom = ((kernel_free - keep_free) / block_size) * block_size;
    if (headroom == 0) return reserved;
    const size_t need = align_up_size(desired - reserved, block_size);
    return reserved + std::min(need, headroom);
}

// Periodic end-of-frame trim policy for empty shared GXM LPDDR blocks: when kernel user RAM
// falls below kLpddrTrimUserHeadroom (24 MiB), release empty shared LPDDR blocks that have stayed
// continuously empty for at least kLpddrTrimIdleFrames (60) frames so temporary 4 MiB LPDDR spikes
// do not stay pinned forever.
inline constexpr size_t kLpddrTrimUserHeadroom = size_t(24) << 20;
inline constexpr uint64_t kLpddrTrimIdleFrames = 60;

// Shared CDRAM usable-free floors preserved by optional prewarm (scene/first-use/tilemap).
// On PS Vita, ~90 MiB of CDRAM remains after GXM init + 3 display buffers: 5x16 = 80 MiB of
// whole shared blocks plus a ~10 MiB kernel tail. Optional prewarm conservatively ignores that
// tail so live gameplay bursts and RenderTextures (which step down into 8/4 MiB blocks) always
// keep it free, and two-tier proactive reclaim (16 MiB soft / 6 MiB emergency) reclaims unused
// prewarmed textures before touching live working sets. Keeping 16 MiB usable whole-block free
// for active prewarm (<= 64 MiB used, >= 26 MiB real free including the 10 MiB tail) and 24 MiB
// for inactive/speculative prewarm (<= 56 MiB used, >= 34 MiB real free) avoids stalling reload
// prewarm at ~58/80 MiB while never eating into the 10 MiB kernel tail.
inline constexpr size_t kPrewarmMinUsableCdramActive = size_t(16) << 20;
inline constexpr size_t kPrewarmMinUsableCdramInactive = size_t(24) << 20;

// Decides whether an optional prewarm allocation of `next_bytes` fits in CDRAM while preserving at
// least `min_usable_free` bytes of full-block shared CDRAM (`heap_free + (kernel_free / block_size)
// * block_size`). Although live allocations can step down shared blocks into a `< block_size` kernel
// tail, optional prewarm conservatively ignores that tail so it remains reserved for live gameplay
// textures and render targets. For shared allocations (< block_size / 2) that don't fit inside an
// existing shared block span, also requires a full `block_size` of `kernel_free` so prewarm never
// forces a stepped-down block. For dedicated allocations (>= block_size / 2), deducts
// `align_up(next_bytes, granule)` from `kernel_free` and checks that the remaining full-block
// shared CDRAM still meets `min_usable_free`.
inline bool can_prewarm_cdram(size_t next_bytes, size_t heap_free, size_t kernel_free, bool fits_existing_shared,
                              size_t min_usable_free, size_t block_size, size_t granule) {
    if (block_size == 0 || granule == 0) return false;
    const size_t usable_shared = heap_free + (kernel_free / block_size) * block_size;
    if (usable_shared < min_usable_free) return false;
    if (next_bytes == 0) return true;
    const size_t aligned = align_up_size(std::max<size_t>(next_bytes, 16), 16);
    if (aligned >= block_size / 2) {
        const size_t need = align_up_size(aligned, granule);
        if (kernel_free < need) return false;
        const size_t rem_kernel = kernel_free - need;
        const size_t rem_usable = heap_free + (rem_kernel / block_size) * block_size;
        return rem_usable >= min_usable_free;
    }
    if (usable_shared - min_usable_free < aligned) return false;
    if (!fits_existing_shared && kernel_free < block_size) return false;
    return true;
}

// Whether a whole-texture upload to a texture that draws in flight still read may go to fresh memory
// (GxmDevice::update_texture) instead of waiting for the GPU. Never for render targets; only while this frame's
// renamed bytes stay within `frame_cap`; and only when the CDRAM heap can take it inside a shared block it already
// has (`fits_existing_shared`, GxmHeap::can_fit_shared): no new kernel block, no LPDDR spill, no eviction. Otherwise
// the upload waits for the GPU and writes in place, as it always did.
inline bool may_rename_upload(bool render_target, size_t bytes, size_t renamed_this_frame, size_t frame_cap,
                              bool fits_existing_shared) {
    if (render_target || bytes == 0) return false;
    if (renamed_this_frame > frame_cap || bytes > frame_cap - renamed_this_frame) return false;
    return fits_existing_shared;
}

// Whether renaming a texture upload to `mip` would lose other already-written mip levels.
// When only mip 0 has ever been written (e.g. a mip-allocated texture whose generate_mips() was a
// no-op), renaming mip 0 loses no data and avoids a GPU pipeline stall.
inline bool rename_would_lose_mips(int levels, int mip, uint32_t written) {
    if (levels <= 1) return false;
    if (mip != 0) return true;
    return (written & ~uint32_t(1)) != 0u;
}

struct BlockHandle {
    int32_t uid = -1;
    uint8_t* base = nullptr;
    explicit operator bool() const { return base != nullptr; }
};

class BlockBackend {
public:
    virtual ~BlockBackend() = default;
    // Allocates and maps a block of `size` bytes (`own` is true for a single-allocation block).
    // `quiet` is true when the caller can still release empty shared blocks and retry once.
    virtual BlockHandle alloc_block(size_t size, bool own, bool quiet) = 0;
    virtual void free_block(BlockHandle handle, size_t size, bool own) = 0;
    virtual void log_bad_free(const char* name, void* ptr) = 0;
};

class GxmHeap {
public:
    GxmHeap(BlockBackend& backend, size_t block_size, size_t granule, const char* name)
        : backend_(backend), block_size_(block_size), granule_(granule), name_(name) {}
    ~GxmHeap() {
        while (!blocks_.empty()) release_block(blocks_.size() - 1);
    }
    GxmHeap(const GxmHeap&) = delete;
    GxmHeap& operator=(const GxmHeap&) = delete;

    // Requests of at least half a shared block get their own right-sized kernel block so
    // mixed-size allocations don't strand small live allocations across multiple shared blocks.
    bool needs_own_block(size_t size) const {
        return align_up_size(std::max<size_t>(size, 16), 16) >= block_size_ / 2;
    }

    struct GrowProjection {
        size_t grow_bytes = 0;   // block size grow_and_alloc() will obtain (or smallest feasible block)
        size_t kernel_free = 0;  // kernel free bytes available to that block (including smaller empty shared
                                 // blocks that new_block_with_retry() unconditionally releases on step-down)
    };

    // Projects the actual kernel block size and available kernel free memory for grow_and_alloc(size),
    // mirroring grow_and_alloc()'s exact release order:
    //   - Dedicated (`size >= block_size_ / 2`): unconditionally drops an unused `upload_reserve`
    //     block first; ONLY if `need` still exceeds available memory after that drop will
    //     new_block_with_retry() fail its first try and call release_empty_shared() on the remaining
    //     empty shared blocks.
    //   - Shared (`size < block_size_ / 2`): when `kernel_free < block_size_`, new_block_with_retry()
    //     fails its first try and unconditionally releases all empty shared blocks before retrying
    //     or stepping down by halves.
    // If even the smallest feasible block (`align_up(size, granule_)`) exceeds available memory,
    // returns that smallest feasible block so emergency reclaim still fires.
    GrowProjection project_grow(size_t size, size_t kernel_free) const {
        size = align_up_size(std::max<size_t>(size, 16), 16);
        auto sat_add = [](size_t a, size_t b) { return (SIZE_MAX - a < b) ? SIZE_MAX : a + b; };
        if (size >= block_size_ / 2) {
            const size_t need = align_up_size(size, granule_);
            size_t reserve_bytes = 0;
            size_t other_empty_bytes = 0;
            const Block* reserve_blk =
                (!blocks_.empty() && blocks_.back()->upload_reserve && is_empty_shared(*blocks_.back()))
                    ? blocks_.back()
                    : nullptr;
            if (reserve_blk) reserve_bytes = reserve_blk->size;
            for (const Block* b : blocks_) {
                if (is_empty_shared(*b) && b != reserve_blk) other_empty_bytes = sat_add(other_empty_bytes, b->size);
            }
            size_t avail = sat_add(kernel_free, reserve_bytes);
            if (need > avail) avail = sat_add(avail, other_empty_bytes);
            return {need, avail};
        }
        const size_t min_block = align_up_size(size, granule_);
        if (min_block == 0 || min_block >= block_size_) return {block_size_, kernel_free};
        if (kernel_free >= block_size_) return {block_size_, kernel_free};
        size_t avail = kernel_free;
        for (const Block* b : blocks_) {
            if (is_empty_shared(*b)) avail = sat_add(avail, b->size);
        }
        if (avail >= block_size_) return {block_size_, avail};
        size_t cand = align_up_size(block_size_ / 2, granule_);
        if (cand >= block_size_) cand = min_block;
        if (cand < min_block) cand = min_block;
        for (;;) {
            if (cand <= avail) return {cand, avail};
            if (cand <= min_block) return {min_block, avail};
            size_t next = align_up_size(cand / 2, granule_);
            if (next < min_block || next >= cand) next = min_block;
            cand = next;
        }
    }

    size_t effective_grow_bytes_for(size_t size, size_t kernel_free) const {
        return project_grow(size, kernel_free).grow_bytes;
    }

    // Whether `size` would exceed the explicit test limit (set_limit).
    bool exceeds_limit(size_t size) const {
        if (!limit_) return false;
        size = align_up_size(std::max<size_t>(size, 16), 16);
        const size_t limit_need = size >= block_size_ / 2 ? align_up_size(size, granule_) : size;
        return uint64_t(stats_.used) + uint64_t(limit_need) > uint64_t(limit_);
    }

    // Whether a shared suballocation (< block_size / 2) of `size` bytes aligned to `align` fits
    // into an existing shared block without allocating a new kernel block.
    bool can_fit_shared(size_t size, size_t align, bool include_reserve = true) const {
        size = align_up_size(std::max<size_t>(size, 16), 16);
        if (size >= block_size_ / 2) return false;
        if (limit_ && uint64_t(stats_.used) + uint64_t(size) > uint64_t(limit_)) return false;
        for (const Block* b : blocks_) {
            if (b->own) continue;
            // alloc() uses the first fit. Until the first ordinary use, this block is empty.
            if (!include_reserve && b->upload_reserve) return false;
            if (b->free_bytes < size) continue;
            for (const FreeSpan& s : b->free) {
                const size_t start = align_up_size(s.off, align);
                const size_t pad = start - s.off;
                if (pad + size <= s.len) return true;
            }
        }
        return false;
    }

    // Suballocates from an existing shared block without ever requesting a new kernel block.
    // Dedicated requests (>= block_size / 2) always return nullptr.
    uint8_t* try_alloc_existing(size_t size, size_t align, size_t& got) {
        size = align_up_size(std::max<size_t>(size, 16), 16);
        if (size >= block_size_ / 2) return nullptr;
        if (limit_ && uint64_t(stats_.used) + uint64_t(size) > uint64_t(limit_)) return nullptr;
        for (Block* b : blocks_)
            if (!b->own)
                if (uint8_t* p = fit(*b, size, align)) {
                    got = size;
                    note_alloc(got);
                    return p;
                }
        return nullptr;
    }

    // Allocates a new kernel block (dedicated for >= block_size / 2, shared with step-down for
    // smaller requests) and satisfies the request from it.
    uint8_t* grow_and_alloc(size_t size, size_t align, size_t& got) {
        size = align_up_size(std::max<size_t>(size, 16), 16);
        const bool own_only = size >= block_size_ / 2;
        const size_t limit_need = own_only ? align_up_size(size, granule_) : size;
        if (limit_ && uint64_t(stats_.used) + uint64_t(limit_need) > uint64_t(limit_)) return nullptr;
        if (own_only) {
            // Give back only the unused speculative block before a dedicated allocation.
            // Otherwise a failed first attempt could return unrelated empty blocks too.
            drop_upload_reserve();
            Block* b = new_block_with_retry(align_up_size(size, granule_), true);
            if (!b) return nullptr;
            got = b->size;
            note_alloc(got);
            return b->base;
        }
        if (Block* b = new_shared_block(size)) {
            if (uint8_t* p = fit(*b, size, align)) {
                got = size;
                note_alloc(got);
                return p;
            }
        }
        return nullptr;
    }

    uint8_t* alloc(size_t size, size_t align, size_t& got) {
        if (uint8_t* p = try_alloc_existing(size, align, got)) return p;
        return grow_and_alloc(size, align, got);
    }

    void free(uint8_t* p, size_t size) {
        for (size_t i = 0; i < blocks_.size(); i++) {
            Block* b = blocks_[i];
            if (p < b->base || p >= b->base + b->size) continue;
            stats_.used -= size;
            stats_.allocations--;
            if (b->own) {
                release_block(i);
                return;
            }
            const size_t off = size_t(p - b->base);
            b->free_bytes += size;
            auto it = std::lower_bound(b->free.begin(), b->free.end(), off,
                                       [](const FreeSpan& s, size_t o) { return s.off < o; });
            // Coalesce with the neighbours in place when possible.
            const bool merge_prev = (it != b->free.begin()) && (std::prev(it)->off + std::prev(it)->len == off);
            const bool merge_next = (it != b->free.end()) && (off + size == it->off);
            if (merge_prev && merge_next) {
                std::prev(it)->len += size + it->len;
                b->free.erase(it);
            } else if (merge_prev) {
                std::prev(it)->len += size;
            } else if (merge_next) {
                it->off = off;
                it->len += size;
            } else {
                b->free.insert(it, FreeSpan{off, size});
            }
            return;
        }
        backend_.log_bad_free(name_, static_cast<void*>(p));
    }

    // An empty shared block unlinked from GxmHeap for lock-free/out-of-lock unmapping and free
    // (zero heap allocations during OOM reclaim). Destroy `meta` via destroy_detached() after
    // returning the OS memory block.
    struct DetachedBlock {
        BlockHandle handle;
        size_t size = 0;
        void* meta = nullptr;
    };

    // Unlinks up to `max_out` empty shared blocks without calling `backend_.free_block()` or
    // `delete`, writing them into caller-provided stack storage so an OOM handler can drop its
    // mutex before unmapping/freeing OS memory blocks and deleting Block metadata. Performs zero
    // heap allocations.
    size_t detach_empty_shared(DetachedBlock* out, size_t max_out) noexcept {
        if (!out || max_out == 0) return 0;
        size_t count = 0;
        for (size_t i = blocks_.size(); i-- > 0 && count < max_out;) {
            Block* b = blocks_[i];
            if (!is_empty_shared(*b)) continue;
            out[count++] = DetachedBlock{b->handle, b->size, b};
            stats_.reserved -= b->size;
            stats_.blocks--;
            blocks_.erase(blocks_.begin() + ptrdiff_t(i));
        }
        return count;
    }

    static void destroy_detached(DetachedBlock& blk) noexcept {
        delete static_cast<Block*>(blk.meta);
        blk.meta = nullptr;
    }

    // Releases every shared block that holds no live allocations; returns the bytes returned to the
    // backend. Called automatically when a kernel block allocation fails (before retrying once),
    // and during reclaim for dedicated allocations.
    size_t release_empty_shared() {
        size_t freed = 0;
        for (size_t i = blocks_.size(); i-- > 0;) {
            if (is_empty_shared(*blocks_[i])) {
                freed += blocks_[i]->size;
                release_block(i);
            }
        }
        return freed;
    }

    // Tracks the current render frame so shared-block allocations record their last-use age.
    void set_frame(uint64_t frame) { current_frame_ = frame; }

    // Releases empty shared blocks back to the backend to recover up to `target_release_bytes` of
    // kernel memory without thrashing active blocks:
    // - Skips unused `upload_reserve` blocks unless `include_upload_reserve` is true.
    // - When `idle_frames > 0` (end-of-frame trimming), requires each candidate block to have
    //   stayed continuously empty for at least `idle_frames` frames so per-frame allocations
    //   (including fragmented heaps or multi-RT bursts) never thrash kernel blocks.
    // - When `idle_frames == 0` (immediate demand-driven trimming, e.g. for a dedicated block),
    //   releases eligible empty shared blocks immediately.
    // - Prefers stepped-down blocks (< block_size_) first to heal kernel tail fragmentation, then
    //   newest full-size blocks.
    // Returns total bytes released back to the backend.
    size_t trim_empty_shared(size_t target_release_bytes, uint64_t current_frame, uint64_t idle_frames,
                             bool include_upload_reserve = false) {
        current_frame_ = current_frame;
        if (target_release_bytes == 0) return 0;
        const uint64_t stamp = current_frame + 1;
        for (Block* b : blocks_) {
            if (is_empty_shared(*b)) {
                if (b->empty_since_stamp == 0) b->empty_since_stamp = stamp;
            } else {
                b->empty_since_stamp = 0;
            }
        }
        size_t released = 0;
        for (int pass = 0; pass < 2 && released < target_release_bytes; ++pass) {
            for (size_t i = blocks_.size(); i-- > 0 && released < target_release_bytes;) {
                const Block* b = blocks_[i];
                if (!is_empty_shared(*b)) continue;
                if (b->upload_reserve && !include_upload_reserve) continue;
                const bool is_stepped = b->size < block_size_;
                if ((pass == 0) != is_stepped) continue;
                if (idle_frames > 0) {
                    const bool idle_expired = b->empty_since_stamp != 0 && stamp >= b->empty_since_stamp &&
                                              (stamp - b->empty_since_stamp) >= idle_frames;
                    if (!idle_expired) continue;
                }
                const size_t sz = b->size;
                release_block(i);
                released += sz;
            }
        }
        return released;
    }

    // Releases shared blocks that hold no live allocations AND have not already been observed
    // empty by trim_empty_shared() (i.e. blocks emptied by a reclaim pass in progress), preferring
    // stepped-down blocks (< block_size_) first, up to `target_release_bytes`. Never releases
    // unused `upload_reserve` blocks, recently-freed blocks already stamped for idle hysteresis,
    // or blocks allocated into within `min_alloc_age_frames` frames (protects active per-frame
    // pooled RT blocks even if a reclaim handler evicts a recently allocated resource from them).
    size_t trim_newly_emptied_shared(size_t target_release_bytes, uint64_t current_frame,
                                     uint64_t min_alloc_age_frames) {
        current_frame_ = current_frame;
        if (target_release_bytes == 0) return 0;
        const uint64_t stamp = current_frame + 1;
        size_t released = 0;
        for (int pass = 0; pass < 2 && released < target_release_bytes; ++pass) {
            for (size_t i = blocks_.size(); i-- > 0 && released < target_release_bytes;) {
                const Block* b = blocks_[i];
                if (!is_empty_shared(*b) || b->upload_reserve || b->empty_since_stamp != 0) continue;
                if (min_alloc_age_frames > 0 && b->last_alloc_stamp != 0 &&
                    (stamp < b->last_alloc_stamp || (stamp - b->last_alloc_stamp) < min_alloc_age_frames))
                    continue;
                const bool is_stepped = b->size < block_size_;
                if ((pass == 0) != is_stepped) continue;
                const size_t sz = b->size;
                release_block(i);
                released += sz;
            }
        }
        return released;
    }

    bool has_empty_shared() const {
        for (const Block* b : blocks_)
            if (is_empty_shared(*b)) return true;
        return false;
    }

    // Pre-allocates shared blocks until at least `target_reserved` bytes are reserved so later
    // shared suballocations (< block_size / 2) avoid kernel block allocation and GPU mapping
    // stalls mid-frame. Requests >= block_size / 2 bypass the shared heap into dedicated blocks.
    // Empty prewarmed blocks stay reclaimable via release_empty_shared(). Returns stats_.reserved.
    size_t prewarm(size_t target_reserved) {
        // An ordinary prewarm reaching the reserve would itself have opened that block.
        if (!blocks_.empty() && blocks_.back()->upload_reserve &&
            target_reserved > stats_.reserved - blocks_.back()->size)
            blocks_.back()->upload_reserve = false;
        while (stats_.reserved < target_reserved) {
            if (limit_ && uint64_t(stats_.reserved) + uint64_t(block_size_) > uint64_t(limit_)) break;
            if (!new_block(block_size_, false, true)) break;
        }
        return stats_.reserved;
    }

    // The unused reserve is always last. A new dedicated block releases it, an ordinary
    // prewarm reaching it adopts it, and the first allocation into it clears the mark.
    bool drop_upload_reserve() {
        if (!blocks_.empty() && blocks_.back()->upload_reserve) {
            release_block(blocks_.size() - 1);
            return true;
        }
        return false;
    }

    // Move only the last whole shared block into a load. Keep half a block in the kernel,
    // refuse lists with dedicated allocations or more demand than one extra block could cover,
    // and never evict to make room. Like prewarm(), an unused block can be returned on pressure.
    bool reserve_upload_block(uint64_t bytes, size_t largest, size_t kernel_free) {
        if (!largest || largest > bytes || needs_own_block(largest) || has_empty_shared()) return false;
        const size_t available = stats_.reserved - stats_.used;
        if (kernel_free / block_size_ != 1 || available >= block_size_ ||
            bytes > uint64_t(available) + block_size_) return false;
        // The list omits dynamic allocations and the heap may be fragmented. Allow at most
        // one more upload of the largest listed size, capped at 1/16 of a block.
        const size_t slack = std::min(largest, block_size_ / 16);
        if (bytes <= available && available - bytes >= slack && can_fit_shared(largest, 16)) return false;
        const size_t before = stats_.reserved;
        const size_t target = prewarm_target(before + 1, before, kernel_free, block_size_ / 2, block_size_);
        if (target == before || prewarm(target) == before) return false;
        blocks_.back()->upload_reserve = true;
        return true;
    }

    struct BlockInfo {
        size_t size = 0;
        size_t free_bytes = 0;
        size_t largest_free = 0;
        size_t free_spans = 0;
        bool own = false;
    };

    std::vector<BlockInfo> block_infos() const {
        std::vector<BlockInfo> out;
        out.reserve(blocks_.size());
        for (const Block* b : blocks_) {
            BlockInfo info;
            info.size = b->size;
            info.own = b->own;
            if (!b->own) {
                info.free_spans = b->free.size();
                info.free_bytes = b->free_bytes;
                for (const FreeSpan& s : b->free) {
                    if (s.len > info.largest_free) info.largest_free = s.len;
                }
            }
            out.push_back(info);
        }
        return out;
    }

    const HeapStats& stats() const { return stats_; }
    const char* name() const { return name_; }
    // For the probes: allocations that would take `used` past this fail (0: no limit).
    void set_limit(size_t limit) { limit_ = limit; }

private:
    struct FreeSpan {
        size_t off;
        size_t len;
    };

    struct Block {
        BlockHandle handle;
        uint8_t* base = nullptr;
        size_t size = 0;
        std::vector<FreeSpan> free;     // sorted by offset, coalesced
        size_t free_bytes = 0;          // total free bytes in `free` (0 for `own` blocks)
        bool own = false;               // one allocation's own block
        bool upload_reserve = false;    // ordinary allocations may take it, optional renames may not
        uint64_t empty_since_stamp = 0; // frame+1 when first observed empty by trim_empty_shared (0 = not empty)
        uint64_t last_alloc_stamp = 0;  // frame+1 of most recent suballocation in this shared block
    };

    static bool is_empty_shared(const Block& b) { return !b.own && b.free_bytes == b.size; }

    uint8_t* fit(Block& b, size_t size, size_t align) {
        if (b.free_bytes < size) return nullptr;
        for (auto it = b.free.begin(); it != b.free.end(); ++it) {
            const size_t off = it->off, len = it->len;
            const size_t start = align_up_size(off, align);
            const size_t pad = start - off;
            if (pad + size > len) continue;
            const size_t tail = len - pad - size;
            if (pad && tail) {
                it->len = pad;
                b.free.insert(it + 1, FreeSpan{start + size, tail});
            } else if (pad) {
                it->len = pad;
            } else if (tail) {
                it->off = start + size;
                it->len = tail;
            } else {
                b.free.erase(it);
            }
            b.free_bytes -= size;
            b.upload_reserve = false;
            b.empty_since_stamp = 0;
            b.last_alloc_stamp = current_frame_ + 1;
            return b.base + start;
        }
        return nullptr;
    }

    Block* new_block(size_t size, bool own, bool quiet) {
        BlockHandle h = backend_.alloc_block(size, own, quiet);
        if (!h) return nullptr;
        auto* b = new Block();
        b->handle = h;
        b->base = h.base;
        b->size = size;
        b->own = own;
        if (!own) {
            b->free.push_back(FreeSpan{0, size});
            b->free_bytes = size;
        }
        blocks_.push_back(b);
        stats_.reserved += size;
        stats_.blocks++;
        return b;
    }

    Block* new_block_with_retry(size_t size, bool own, bool quiet_final = false) {
        const bool can_release = has_empty_shared();
        if (Block* b = new_block(size, own, can_release || quiet_final)) return b;
        if (can_release && release_empty_shared() > 0) return new_block(size, own, quiet_final);
        return nullptr;
    }

    // Opens a shared block of `block_size_`, stepping down by halves to `align_up(min_size, granule_)`
    // when the OS partition has less than a full `block_size_` left (e.g. Vita's <16 MiB CDRAM tail).
    Block* new_shared_block(size_t min_size) {
        const size_t min_block = align_up_size(min_size, granule_);
        const bool can_step_down = min_block > 0 && min_block < block_size_;
        if (Block* b = new_block_with_retry(block_size_, false, can_step_down)) return b;
        if (!can_step_down) return nullptr;
        size_t cand = align_up_size(block_size_ / 2, granule_);
        if (cand >= block_size_) cand = min_block;
        if (cand < min_block) cand = min_block;
        for (;;) {
            const bool is_last = (cand <= min_block);
            if (Block* b = new_block(cand, false, !is_last)) return b;
            if (is_last) return nullptr;
            size_t next = align_up_size(cand / 2, granule_);
            if (next < min_block || next >= cand) next = min_block;
            cand = next;
        }
    }

    void release_block(size_t i) {
        Block* b = blocks_[i];
        backend_.free_block(b->handle, b->size, b->own);
        stats_.reserved -= b->size;
        stats_.blocks--;
        blocks_.erase(blocks_.begin() + ptrdiff_t(i));
        delete b;
    }

    void note_alloc(size_t n) {
        stats_.used += n;
        stats_.allocations++;
        stats_.peak = std::max(stats_.peak, stats_.used);
    }

    BlockBackend& backend_;
    size_t block_size_, granule_;
    const char* name_;
    std::vector<Block*> blocks_;
    HeapStats stats_;
    size_t limit_ = 0;
    uint64_t current_frame_ = 0;
};

// Returns true when growing the heap by `grow_bytes` would leave kernel free memory strictly
// below `target_kernel_free` (or kernel free memory is already at or below `target_kernel_free`).
inline bool should_reclaim_before_grow(size_t grow_bytes, size_t kernel_free, size_t target_kernel_free) {
    if (target_kernel_free == 0) return false;
    if (kernel_free <= target_kernel_free) return true;
    return kernel_free - target_kernel_free < grow_bytes;
}

// Minimum kernel bytes needed back before growing by `grow_bytes` so post-grow kernel free memory
// stays at or above `target_kernel_free`. Returns 0 when headroom is already sufficient.
inline size_t headroom_deficit(size_t grow_bytes, size_t kernel_free, size_t target_kernel_free) {
    if (!should_reclaim_before_grow(grow_bytes, kernel_free, target_kernel_free)) return 0;
    if (kernel_free <= target_kernel_free) return (target_kernel_free - kernel_free) + grow_bytes;
    return grow_bytes - (kernel_free - target_kernel_free);
}

// Policy parameters for two-tier proactive kernel-headroom reclamation before growing a GxmHeap:
//   - Tier 1 (SoftProactive, `target_kernel_free`, default 16 MiB): reclaims only zero-reupload-risk
//     resources (never-drawn prewarmed textures + genuinely idle pooled temporary RTs). Allows a
//     legitimate active working set to grow into the 5th 16 MiB Vita CDRAM block (80 MiB reserved,
//     10 MiB kernel free) with zero cold-LRU evictions and zero re-uploads.
//   - Tier 2 (HardProactive, `emergency_kernel_free`, default 6 MiB): when growing would drop kernel
//     free memory below this tight emergency floor (e.g. past 80 MiB where a stepped-down 8 MiB block
//     would leave only 2 MiB free), invokes full reclaim (including cold-LRU textures and texture-pack
//     pages, while still preserving active per-frame pooled RTs) to avoid 0 MiB free / LPDDR spill.
//   - Oom: on genuine grow_and_alloc() failure, always runs full OOM reclaim (including same-frame
//     idle pooled RTs) regardless of proactive cooldowns.
struct HeadroomReclaimConfig {
    // Tier 1 soft-proactive floor: keep at least this many bytes of kernel CDRAM free after growth
    // via zero-reupload-risk reclaim (0 disables all proactive reclaim).
    size_t target_kernel_free = size_t(16) << 20;
    // Tier 2 hard-proactive emergency floor (clamped to <= target_kernel_free; 0 disables Tier 2).
    size_t emergency_kernel_free = size_t(6) << 20;
    // Minimum bytes requested per proactive reclaim pass so small allocations reclaim a cushion in
    // one scan instead of rescanning all textures on every small upload.
    size_t min_reclaim_bytes = size_t(4) << 20;
    // Maximum proactive reclaim passes per allocation (bounds fragmentation retries and retired-only
    // reclaims whose GPU fences are still in flight).
    size_t max_attempts = 4;
    // Frames to suppress repeated proactive reclaim (tracked independently per tier) after a tier
    // exits without avoiding kernel growth (prevents thrashing when a scene's live working set
    // exceeds that tier's floor).
    uint64_t empty_cooldown_frames = 60;
    // Continuous idle frames required before proactively releasing an already-empty shared block
    // for a dedicated request (preserves recently active per-frame RT blocks; 0 disables delay).
    uint64_t empty_shared_idle_frames = 180;
};

struct HeadroomReclaimState {
    bool cooldown_active = false;
    uint64_t cooldown_until_frame = 0;
    bool emergency_cooldown_active = false;
    uint64_t emergency_cooldown_until_frame = 0;
    uint64_t proactive_triggers = 0;
    uint64_t proactive_emergency_triggers = 0;
    uint64_t proactive_satisfied = 0;
    uint64_t proactive_bytes_reclaimed = 0;
    uint64_t proactive_skipped_cooldown = 0;
    uint64_t oom_reclaims = 0;

    void reset_cooldown() {
        cooldown_active = false;
        cooldown_until_frame = 0;
        emergency_cooldown_active = false;
        emergency_cooldown_until_frame = 0;
    }
};

// Allocates from `heap`, using two-tier proactive reclamation before growing kernel memory when
// growth would breach `cfg.target_kernel_free`:
// 1. Fast path: try_alloc_existing() never queries kernel memory or invokes reclaim.
// 2. If growth would drop kernel free memory below `cfg.target_kernel_free`, first tries to recover
//    an unused upload_reserve or idle empty shared block (for dedicated requests). If kernel free
//    memory still breaches the target, selects Tier 2 (`ReclaimMode::HardProactive`, floor
//    `emergency_kernel_free`) when growth would drop below the emergency floor, else Tier 1
//    (`ReclaimMode::SoftProactive`, floor `target_kernel_free`).
// 3. Invokes `reclaim_fn(request_bytes, mode)` + `collect_retired`, stopping as soon as the
//    allocation fits in existing blocks OR post-grow kernel free memory meets that tier's floor.
// 4. If a proactive tier exits without avoiding growth or restoring its floor, arms that tier's
//    independent frame cooldown (so SoftProactive cooldown never blocks escalating to HardProactive
//    if memory later enters the emergency zone), and falls through cleanly to grow_and_alloc().
// 5. If grow_and_alloc() fails (true OOM or explicit heap limit), always runs on-demand
//    `ReclaimMode::Oom` reclaim until the allocation succeeds or no reclaimable memory remains.
template <class QueryKernelFree, class ReclaimFn, class CollectRetiredFn>
uint8_t* alloc_with_reclaim(GxmHeap& heap, size_t size, size_t align, size_t& got, bool allow_reclaim,
                            uint64_t current_frame, const HeadroomReclaimConfig& cfg, HeadroomReclaimState& state,
                            QueryKernelFree&& query_kernel_free, ReclaimFn&& reclaim_fn,
                            CollectRetiredFn&& collect_retired) {
    heap.set_frame(current_frame);
    if (uint8_t* p = heap.try_alloc_existing(size, align, got)) return p;

    const bool own = heap.needs_own_block(size);
    const size_t effective_emergency =
        cfg.target_kernel_free > 0 ? std::min(cfg.emergency_kernel_free, cfg.target_kernel_free) : 0;

    if (allow_reclaim && cfg.target_kernel_free > 0 && !heap.exceeds_limit(size)) {
        size_t kernel_free = query_kernel_free();
        GxmHeap::GrowProjection proj = heap.project_grow(size, kernel_free);
        if (should_reclaim_before_grow(proj.grow_bytes, proj.kernel_free, cfg.target_kernel_free)) {
            if (own) {
                // grow_and_alloc() drops an unused upload_reserve block for dedicated requests
                // anyway; dropping it first can satisfy headroom with zero texture evictions.
                if (heap.drop_upload_reserve()) {
                    kernel_free = query_kernel_free();
                    proj = heap.project_grow(size, kernel_free);
                }
                if (should_reclaim_before_grow(proj.grow_bytes, proj.kernel_free, cfg.target_kernel_free) &&
                    heap.has_empty_shared()) {
                    const size_t deficit = headroom_deficit(proj.grow_bytes, proj.kernel_free, cfg.target_kernel_free);
                    if (heap.trim_empty_shared(deficit, current_frame, cfg.empty_shared_idle_frames, false) > 0) {
                        kernel_free = query_kernel_free();
                        proj = heap.project_grow(size, kernel_free);
                    }
                }
            }
            if (should_reclaim_before_grow(proj.grow_bytes, proj.kernel_free, cfg.target_kernel_free)) {
                const size_t shared_need = align_up_size(std::max<size_t>(size, 16), 16);
                const size_t max_attempts = std::max<size_t>(1, cfg.max_attempts);
                bool soft_ran = false;
                bool hard_ran = false;
                bool soft_exhausted = false;
                bool hard_exhausted = false;
                bool soft_satisfied = false;
                bool hard_satisfied = false;
                size_t attempts = 0;

                // Re-evaluate soft vs emergency tier dynamically on every iteration while enforcing
                // a single allocation-wide `max_attempts` budget across both tiers so freeing memory
                // in SoftProactive that changes the grow projection (e.g. a dedicated request that
                // now fits without releasing an empty shared block) can escalate seamlessly into
                // HardProactive without doubling the per-allocation reclaim cap.
                for (;;) {
                    if (!should_reclaim_before_grow(proj.grow_bytes, proj.kernel_free, cfg.target_kernel_free)) break;
                    const bool emergency =
                        effective_emergency > 0 &&
                        should_reclaim_before_grow(proj.grow_bytes, proj.kernel_free, effective_emergency);
                    bool& cooldown_active = emergency ? state.emergency_cooldown_active : state.cooldown_active;
                    uint64_t& cooldown_until =
                        emergency ? state.emergency_cooldown_until_frame : state.cooldown_until_frame;
                    bool& tier_ran = emergency ? hard_ran : soft_ran;
                    bool& tier_exhausted = emergency ? hard_exhausted : soft_exhausted;
                    bool& tier_satisfied = emergency ? hard_satisfied : soft_satisfied;

                    if (tier_exhausted || attempts >= max_attempts) break;
                    if (!tier_ran) {
                        if (cooldown_active && current_frame < cooldown_until) {
                            state.proactive_skipped_cooldown++;
                            break;
                        }
                        cooldown_active = false;
                        tier_ran = true;
                        state.proactive_triggers++;
                        if (emergency) state.proactive_emergency_triggers++;
                    }
                    attempts++;

                    const ReclaimMode mode = emergency ? ReclaimMode::HardProactive : ReclaimMode::SoftProactive;
                    const size_t floor_target = emergency ? effective_emergency : cfg.target_kernel_free;
                    const size_t need =
                        own ? headroom_deficit(proj.grow_bytes, proj.kernel_free, floor_target) : shared_need;
                    const size_t request_bytes = std::max(need, cfg.min_reclaim_bytes);
                    const size_t reclaimed = reclaim_fn(request_bytes, mode);
                    if (reclaimed == 0) {
                        tier_exhausted = true;
                        break;
                    }
                    state.proactive_bytes_reclaimed += reclaimed;
                    collect_retired();
                    if (!own) {
                        if (uint8_t* p = heap.try_alloc_existing(size, align, got)) {
                            state.proactive_satisfied++;
                            return p;
                        }
                        kernel_free = query_kernel_free();
                        proj = heap.project_grow(size, kernel_free);
                        if (!should_reclaim_before_grow(proj.grow_bytes, proj.kernel_free, floor_target)) {
                            state.proactive_satisfied++;
                            tier_satisfied = true;
                            break;
                        }
                    } else {
                        kernel_free = query_kernel_free();
                        proj = heap.project_grow(size, kernel_free);
                        const size_t cur_deficit =
                            headroom_deficit(proj.grow_bytes, proj.kernel_free, floor_target);
                        if (cur_deficit > 0 && heap.has_empty_shared()) {
                            if (heap.trim_newly_emptied_shared(cur_deficit, current_frame,
                                                               cfg.empty_shared_idle_frames) > 0) {
                                kernel_free = query_kernel_free();
                                proj = heap.project_grow(size, kernel_free);
                            }
                        }
                        if (!should_reclaim_before_grow(proj.grow_bytes, proj.kernel_free, floor_target)) {
                            state.proactive_satisfied++;
                            tier_satisfied = true;
                            break;
                        }
                    }
                    if (reclaimed < request_bytes) tier_exhausted = true;
                }

                if (cfg.empty_cooldown_frames > 0) {
                    if (soft_ran && !soft_satisfied && (soft_exhausted || (!hard_ran && attempts >= max_attempts))) {
                        state.cooldown_active = true;
                        state.cooldown_until_frame = current_frame + cfg.empty_cooldown_frames;
                    }
                    if (hard_ran && !hard_satisfied && (hard_exhausted || attempts >= max_attempts)) {
                        state.emergency_cooldown_active = true;
                        state.emergency_cooldown_until_frame = current_frame + cfg.empty_cooldown_frames;
                    }
                }
            }
        }
    }

    for (;;) {
        if (uint8_t* p = heap.try_alloc_existing(size, align, got)) return p;
        if (uint8_t* p = heap.grow_and_alloc(size, align, got)) return p;
        if (!allow_reclaim) return nullptr;
        const size_t reclaimed = reclaim_fn(size, ReclaimMode::Oom);
        if (reclaimed == 0) return nullptr;
        state.oom_reclaims++;
        collect_retired();
        if (own) heap.release_empty_shared();
    }
}

// Min-heap of retired resources ordered by their scene fence, so an entry from the scene in
// progress never blocks freeing older finished entries behind it.
template <class T>
class RetiredQueue {
public:
    struct Entry {
        T value;
        uint64_t scene = 0;
    };

    void push(T value, uint64_t scene) {
        heap_.push_back(Entry{std::move(value), scene});
        std::push_heap(heap_.begin(), heap_.end(), greater_);
    }

    // Frees every entry whose scene satisfies `ready(scene)` (which must be downward-closed in
    // scene: if scene s is ready, every scene < s is ready too). Returns how many were freed.
    template <class Ready, class Free>
    size_t collect(Ready&& ready, Free&& on_free) {
        size_t freed = 0;
        while (!heap_.empty() && ready(heap_.front().scene)) {
            std::pop_heap(heap_.begin(), heap_.end(), greater_);
            T value = std::move(heap_.back().value);
            heap_.pop_back();
            on_free(value);
            freed++;
        }
        return freed;
    }

    bool empty() const { return heap_.empty(); }
    size_t size() const { return heap_.size(); }
    void clear() { heap_.clear(); }

private:
    static bool greater_(const Entry& a, const Entry& b) { return a.scene > b.scene; }
    std::vector<Entry> heap_;
};

}  // namespace radical::gfx::gxm
