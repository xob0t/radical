#include "serialize/block_cache.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <new>
#include <unordered_set>

#include "core/log.h"
#include "serialize/pooled_fs.h"
#include "core/mutex.h"

namespace radical::serialize {

namespace {
std::atomic<size_t> g_initial_blocks{0};
std::atomic<BlockCache*> g_shared_cache{nullptr};
std::atomic<BlockCache::FreeHeapProbe> g_free_heap_probe{nullptr};
std::atomic<BlockCache::AllocFn> g_soft_alloc{nullptr};
std::atomic<BlockCache::AllocFn> g_alloc_for_tests{nullptr};

void* alloc_mem(size_t n) {
    if (BlockCache::AllocFn fn = g_alloc_for_tests.load(std::memory_order_acquire)) return fn(n);
    return std::malloc(n);
}

void* alloc_boost_mem(size_t n) {
    if (BlockCache::AllocFn fn = g_alloc_for_tests.load(std::memory_order_acquire)) return fn(n);
    if (BlockCache::AllocFn fn = g_soft_alloc.load(std::memory_order_acquire)) return fn(n);
    return std::malloc(n);
}

void log_boost_capped(size_t actual_blocks, size_t wanted_blocks, size_t free_bytes) {
    if (free_bytes == SIZE_MAX) {
        RWARN("io", "serialized-file block cache boost capped at %zu/%zu blocks (%.2f/%.2f MiB)", actual_blocks,
              wanted_blocks, double(actual_blocks * BlockCache::kBlock) / 1048576.0,
              double(wanted_blocks * BlockCache::kBlock) / 1048576.0);
    } else {
        RWARN("io",
              "serialized-file block cache boost capped at %zu/%zu blocks (%.2f/%.2f MiB; free headroom %.2f MiB)",
              actual_blocks, wanted_blocks, double(actual_blocks * BlockCache::kBlock) / 1048576.0,
              double(wanted_blocks * BlockCache::kBlock) / 1048576.0, double(free_bytes) / 1048576.0);
    }
}

size_t chunks_for_blocks(size_t cap) noexcept {
    return cap ? (cap + BlockCache::kChunkBlocks - 1) / BlockCache::kChunkBlocks : 0;
}

size_t chunk_blocks_at(size_t cap, size_t chunk_idx) noexcept {
    const size_t base = chunk_idx * BlockCache::kChunkBlocks;
    return std::min(BlockCache::kChunkBlocks, cap - base);
}

void free_chunks(uint8_t** chunks, size_t count) noexcept {
    if (!chunks) return;
    for (size_t c = 0; c < count; c++) std::free(chunks[c]);
    std::free(chunks);
}

uint8_t** alloc_chunks(size_t cap, size_t& out_count, BlockCache::AllocFn alloc = alloc_mem) {
    out_count = chunks_for_blocks(cap);
    if (!out_count) return nullptr;
    auto** chunks = static_cast<uint8_t**>(alloc(out_count * sizeof(uint8_t*)));
    if (!chunks) {
        out_count = 0;
        return nullptr;
    }
    for (size_t c = 0; c < out_count; c++) chunks[c] = nullptr;
    for (size_t c = 0; c < out_count; c++) {
        chunks[c] = static_cast<uint8_t*>(alloc(chunk_blocks_at(cap, c) * BlockCache::kBlock));
        if (!chunks[c]) {
            free_chunks(chunks, out_count);
            out_count = 0;
            return nullptr;
        }
    }
    return chunks;
}
}  // namespace

BlockCache::BlockCache(size_t blocks) : capacity_(blocks ? blocks : 1) {}

BlockCache::~BlockCache() {
    free_chunks(chunks_, chunk_count_);
    std::free(slots_);
    clear_scratch_pool_locked();
}

void BlockCache::set_initial_blocks(size_t blocks) {
    g_initial_blocks.store(blocks, std::memory_order_release);
}

void BlockCache::set_free_heap_probe(FreeHeapProbe fn) {
    g_free_heap_probe.store(fn, std::memory_order_release);
}

void BlockCache::set_soft_alloc(AllocFn fn) {
    g_soft_alloc.store(fn, std::memory_order_release);
}

void BlockCache::set_alloc_for_tests(AllocFn fn) {
    g_alloc_for_tests.store(fn, std::memory_order_release);
}

BlockCache& BlockCache::shared() {
    // Never destroyed: SerializedFiles owned by other globals (the asset database) call forget() from
    // their destructors at exit, which may run after a function-local static here would be gone.
    static BlockCache& cache = []() -> BlockCache& {
        size_t blocks = env_count("RADICAL_IO_CACHE_BLOCKS");
        if (!blocks) blocks = g_initial_blocks.load(std::memory_order_acquire);
        if (!blocks) blocks = kDefaultBlocks;
        auto* c = new BlockCache(blocks);
        g_shared_cache.store(c, std::memory_order_release);
        return *c;
    }();
    return cache;
}

void BlockCache::reset_frame_counters_locked() noexcept {
    frame_misses_ = 0;
    frame_misses_fast_.store(0, std::memory_order_relaxed);
    frame_boost_tried_ = false;
    frame_boost_tried_fast_.store(false, std::memory_order_release);
    frame_boost_activity_ = false;
    quiet_frames_ = 0;
}

void BlockCache::set_post_startup_for_tests(bool on) {
    std::lock_guard<platform::Mutex> lk(m_);
    reset_frame_counters_locked();
    post_startup_.store(on, std::memory_order_release);
}

void BlockCache::shrink_after_startup() {
    const char* post_env = std::getenv("RADICAL_IO_CACHE_POST_STARTUP_BLOCKS");
    const size_t init_env = env_count("RADICAL_IO_CACHE_BLOCKS");
    size_t target = 0;
    if (post_env && *post_env) {
        char* end = nullptr;
        unsigned long long n = std::strtoull(post_env, &end, 10);
        if (!end || *end != '\0') return;
        target = size_t(n);  // 0 explicitly disables shrinking
    } else if (init_env) {
        return;  // caller pinned an explicit block count without a post-startup target
    } else {
        target = kPostStartupBlocks;
    }
    if (!target) return;
    BlockCache& bc = shared();
    size_t before_cap = 0;
    bool shrunk = false;
    {
        std::lock_guard<platform::Mutex> lk(bc.m_);
        // Reset start-up frame counters before marking post-startup so frame-0 misses cannot carry into frame 1.
        bc.reset_frame_counters_locked();
        bc.post_startup_.store(true, std::memory_order_release);
        before_cap = bc.capacity_;
        if (bc.boost_depth_ > 0) {
            if (target < bc.boost_restore_blocks_) bc.boost_restore_blocks_ = target;
            return;
        }
        if (before_cap <= target) return;
        shrunk = bc.resize_locked(target);
    }
    if (!shrunk) return;
    RLOG("io", "serialized-file block cache shrunk after start-up: %zu -> %zu blocks (%.2f -> %.2f MiB)",
         before_cap, target, double(before_cap * kBlock) / 1048576.0, double(target * kBlock) / 1048576.0);
}

size_t BlockCache::grow_peak_bytes_locked(size_t target) const noexcept {
    if (target > SIZE_MAX / (kBlock + sizeof(Slot))) return SIZE_MAX;
    size_t arena_delta = target * kBlock;
    if (chunks_ && target > capacity_) {
        // In-place chunked grow keeps all existing full chunks and only allocates
        // new chunks (plus a replacement if capacity_ ended on a partial chunk).
        const size_t full_old = capacity_ / kChunkBlocks;
        arena_delta = (target - full_old * kChunkBlocks) * kBlock;
    }
    const size_t table_bytes = chunks_for_blocks(target) * sizeof(uint8_t*);
    const size_t slots_bytes = target * sizeof(Slot);
    if (arena_delta > SIZE_MAX - slots_bytes || arena_delta + slots_bytes > SIZE_MAX - table_bytes) return SIZE_MAX;
    return arena_delta + slots_bytes + table_bytes;
}

void BlockCache::begin_boost_locked(size_t min_blocks, size_t free_bytes) {
    if (boost_depth_ == 0) boost_restore_blocks_ = capacity_;
    boost_depth_++;
    if (capacity_ >= min_blocks) return;
    // Try the requested boost; if heap headroom is below kBoostHeadroomBytes or soft_alloc fails, halve down.
    for (size_t target = min_blocks; target > capacity_; target /= 2) {
        const size_t needed = grow_peak_bytes_locked(target);
        if (free_bytes != SIZE_MAX) {
            if (free_bytes <= kBoostHeadroomBytes || free_bytes - kBoostHeadroomBytes < needed) continue;
        }
        if (resize_locked(target, /*soft=*/true)) return;
    }
}

void BlockCache::end_boost_locked() {
    if (boost_depth_ == 0) return;
    boost_depth_--;
    if (boost_depth_ == 0 && capacity_ != boost_restore_blocks_) resize_locked(boost_restore_blocks_);
}

void BlockCache::begin_boost(size_t min_blocks) {
    // Probe free heap before taking m_ so mallinfo()'s malloc lock is never nested inside m_.
    const FreeHeapProbe probe = g_free_heap_probe.load(std::memory_order_acquire);
    const size_t free_bytes = probe ? probe() : SIZE_MAX;
    size_t final_cap = 0;
    bool capped = false;
    {
        std::lock_guard<platform::Mutex> lk(m_);
        begin_boost_locked(min_blocks, free_bytes);
        final_cap = capacity_;
        capped = final_cap < min_blocks;
    }
    if (capped) log_boost_capped(final_cap, min_blocks, free_bytes);
}

void BlockCache::end_boost() {
    std::lock_guard<platform::Mutex> lk(m_);
    end_boost_locked();
}

void BlockCache::boost_for_frame(size_t min_blocks) {
    if (frame_boost_tried_fast_.load(std::memory_order_acquire)) return;
    {
        std::lock_guard<platform::Mutex> lk(m_);
        if (frame_boost_tried_) return;
        frame_boost_tried_ = true;
        frame_boost_tried_fast_.store(true, std::memory_order_release);
        if (frame_boosted_) {
            frame_boost_activity_ = true;
            if (capacity_ >= min_blocks) {
                frame_boost_cap_warned_ = false;
                return;
            }
        } else if (capacity_ >= min_blocks) {
            frame_boost_cap_warned_ = false;
            return;
        }
    }
    // Probe free heap before taking m_ so mallinfo()'s malloc lock is never nested inside m_.
    const FreeHeapProbe probe = g_free_heap_probe.load(std::memory_order_acquire);
    const size_t free_bytes = probe ? probe() : SIZE_MAX;
    size_t capped_cap = 0;
    bool warn_capped = false;
    {
        std::lock_guard<platform::Mutex> lk(m_);
        if (capacity_ >= min_blocks) {
            frame_boost_cap_warned_ = false;
            return;
        }
        if (frame_boosted_) {
            // Already holding a frame boost at a smaller size (e.g. halved earlier); try growing in place.
            for (size_t target = min_blocks; target > capacity_; target /= 2) {
                const size_t needed = grow_peak_bytes_locked(target);
                if (free_bytes != SIZE_MAX) {
                    if (free_bytes <= kBoostHeadroomBytes || free_bytes - kBoostHeadroomBytes < needed) continue;
                }
                if (resize_locked(target, /*soft=*/true)) {
                    frame_boost_activity_ = true;
                    quiet_frames_ = 0;
                    break;
                }
            }
        } else {
            const size_t before_cap = capacity_;
            begin_boost_locked(min_blocks, free_bytes);
            if (capacity_ > before_cap) {
                frame_boosted_ = true;
                frame_boosted_fast_.store(true, std::memory_order_release);
                frame_boost_activity_ = true;
                quiet_frames_ = 0;
                stats_.frame_boosts++;
            } else {
                end_boost_locked();
            }
        }
        if (capacity_ >= min_blocks) {
            frame_boost_cap_warned_ = false;
        } else if (!frame_boost_cap_warned_) {
            frame_boost_cap_warned_ = true;
            warn_capped = true;
            capped_cap = capacity_;
        }
    }
    if (warn_capped) log_boost_capped(capped_cap, min_blocks, free_bytes);
}

void BlockCache::end_frame() {
    if (!frame_boosted_fast_.load(std::memory_order_acquire) &&
        !frame_boost_tried_fast_.load(std::memory_order_acquire) &&
        frame_misses_fast_.load(std::memory_order_relaxed) == 0) {
        return;
    }
    std::lock_guard<platform::Mutex> lk(m_);
    const bool busy = frame_boost_activity_ || frame_misses_ >= kFrameMissBurstThreshold;
    frame_misses_ = 0;
    frame_misses_fast_.store(0, std::memory_order_relaxed);
    frame_boost_tried_ = false;
    frame_boost_tried_fast_.store(false, std::memory_order_release);
    frame_boost_activity_ = false;
    if (frame_boosted_) {
        if (busy) {
            quiet_frames_ = 0;
        } else if (++quiet_frames_ >= kFrameBoostQuietFrames) {
            frame_boosted_ = false;
            frame_boosted_fast_.store(false, std::memory_order_release);
            quiet_frames_ = 0;
            end_boost_locked();
        }
    }
}

size_t BlockCache::try_release_for_oom() noexcept {
    std::unique_lock<platform::Mutex> lk(m_, std::try_to_lock);
    if (!lk.owns_lock()) return 0;
    size_t freed = arena_bytes_ + (chunks_ ? chunk_count_ * sizeof(uint8_t*) : 0) +
                   (slots_ ? capacity_ * sizeof(Slot) : 0);
    for (const ScratchBuf& b : scratch_pool_) freed += b.cap;
    clear_scratch_pool_locked();
    size_t new_cap = capacity_;
    if (frame_boosted_) {
        frame_boosted_ = false;
        frame_boosted_fast_.store(false, std::memory_order_release);
        frame_boost_activity_ = false;
        quiet_frames_ = 0;
        if (boost_depth_ > 0) boost_depth_--;
        if (boost_restore_blocks_ > 0 && boost_restore_blocks_ < new_cap) new_cap = boost_restore_blocks_;
    } else if (boost_depth_ > 0 && boost_restore_blocks_ > 0 && boost_restore_blocks_ < new_cap) {
        new_cap = boost_restore_blocks_;
    }
    // Suppress another frame boost for the rest of this frame after an OOM drop.
    frame_boost_tried_ = true;
    frame_boost_tried_fast_.store(true, std::memory_order_release);
    if (chunks_ || slots_) drop_arena_locked(new_cap);
    else capacity_ = new_cap;
    return freed;
}

size_t BlockCache::try_release_shared_for_oom() noexcept {
    BlockCache* bc = g_shared_cache.load(std::memory_order_acquire);
    return bc ? bc->try_release_for_oom() : 0;
}

void BlockCache::boost_shared_for_frame(size_t min_blocks) {
    BlockCache& bc = shared();
    if (!bc.is_post_startup()) return;
    if (bc.frame_boost_tried_fast_.load(std::memory_order_acquire)) return;
    const char* post_env = std::getenv("RADICAL_IO_CACHE_POST_STARTUP_BLOCKS");
    if (env_count("RADICAL_IO_CACHE_BLOCKS") && !(post_env && *post_env)) return;
    bc.boost_for_frame(min_blocks);
}

void BlockCache::end_shared_frame() { shared().end_frame(); }

BlockCache::ScopedBoost::ScopedBoost(BlockCache& cache, size_t min_blocks) : cache_(&cache) {
    cache_->begin_boost(min_blocks);
}

BlockCache::ScopedBoost::ScopedBoost(ScopedBoost&& o) noexcept : cache_(o.cache_) { o.cache_ = nullptr; }

BlockCache::ScopedBoost& BlockCache::ScopedBoost::operator=(ScopedBoost&& o) noexcept {
    if (this != &o) {
        if (cache_) cache_->end_boost();
        cache_ = o.cache_;
        o.cache_ = nullptr;
    }
    return *this;
}

BlockCache::ScopedBoost::~ScopedBoost() {
    if (cache_) cache_->end_boost();
}

BlockCache::ScopedBoost BlockCache::ScopedBoost::for_scene_load() {
    const char* post_env = std::getenv("RADICAL_IO_CACHE_POST_STARTUP_BLOCKS");
    if (env_count("RADICAL_IO_CACHE_BLOCKS") && !(post_env && *post_env)) return ScopedBoost();
    return ScopedBoost(shared(), kSceneLoadBlocks);
}

uint64_t BlockCache::new_owner() {
    static std::atomic<uint64_t> next{1};
    return next++;
}

void BlockCache::unlink(int i) {
    Slot& s = slots_[size_t(i)];
    if (s.prev >= 0) slots_[size_t(s.prev)].next = s.next;
    else head_ = s.next;
    if (s.next >= 0) slots_[size_t(s.next)].prev = s.prev;
    else tail_ = s.prev;
    s.prev = s.next = -1;
}

void BlockCache::push_front(int i) {
    Slot& s = slots_[size_t(i)];
    s.prev = -1;
    s.next = head_;
    if (head_ >= 0) slots_[size_t(head_)].prev = i;
    head_ = i;
    if (tail_ < 0) tail_ = i;
}

bool BlockCache::ensure_arena_locked() {
    if (chunks_) return true;
    const size_t wanted = capacity_;
    for (size_t cap = wanted; cap >= 1; cap = cap > 1 ? cap / 2 : 0) {
        size_t n_chunks = 0;
        uint8_t** c = alloc_chunks(cap, n_chunks);
        auto* s = c ? static_cast<Slot*>(alloc_mem(cap * sizeof(Slot))) : nullptr;
        if (c && s) {
            for (size_t i = 0; i < cap; i++) s[i] = Slot{};
            chunks_ = c;
            chunk_count_ = n_chunks;
            arena_bytes_ = cap * kBlock;
            slots_ = s;
            capacity_ = cap;
            if (cap < wanted)
                RWARN("io", "serialized-file block cache reduced initial arena from %zu to %zu blocks", wanted, cap);
            return true;
        }
        free_chunks(c, n_chunks);
        std::free(s);
        if (cap == 1) break;
    }
    return false;
}

void BlockCache::insert_locked(const Key& k, const uint8_t* data, uint32_t len) {
    auto it = map_.find(k);
    int i;
    if (it != map_.end()) {
        i = it->second;
        unlink(i);
    } else {
        if (!ensure_arena_locked()) return;
        if (!free_.empty()) {
            i = free_.back();
            free_.pop_back();
        } else if (used_ < capacity_) {
            i = int(used_++);
        } else {
            i = tail_;  // the least recently used block
            unlink(i);
            map_.erase(slots_[size_t(i)].key);
        }
        slots_[size_t(i)].key = k;
        slots_[size_t(i)].used = true;
        map_[k] = i;
    }
    std::memcpy(block_ptr(size_t(i)), data, len);
    slots_[size_t(i)].len = len;
    push_front(i);
}

void BlockCache::plan_read_locked(uint64_t owner, uint64_t k, uint64_t last, uint64_t file_blocks, ReadAhead& ra,
                                  uint64_t& start_block, uint64_t& run) {
    // Cap per-stream read-ahead so concurrent streams do not evict each other when capacity_ is small.
    const uint64_t max_run = std::min<uint64_t>(kMaxRun, std::max<size_t>(1, capacity_ / 4));
    const uint64_t min_run = last - k + 1;

    // 1. Sequential match against any active stream of this file (kept in MRU order).
    size_t match = kReadAheadStreams;
    for (size_t i = 0; i < kReadAheadStreams; i++) {
        if (ra.streams[i].run && ra.streams[i].next == k) {
            match = i;
            break;
        }
    }
    if (match < kReadAheadStreams) {
        const uint64_t planned = std::max(std::min<uint64_t>(uint64_t(ra.streams[match].run) * 2, max_run), min_run);
        start_block = k;
        run = std::min(planned, file_blocks - k);
        // Do not re-read past the requested span into blocks that are already cached.
        for (uint64_t j = min_run; j < run; j++) {
            if (map_.find(Key{owner, start_block + j}) != map_.end()) {
                run = j;
                break;
            }
        }
        uint64_t after = start_block + run;
        while (after < file_blocks && map_.find(Key{owner, after}) != map_.end()) after++;
        for (size_t i = match; i > 0; i--) ra.streams[i] = ra.streams[i - 1];
        ra.streams[0].next = after;
        ra.streams[0].anchor = start_block + run - 1;
        ra.streams[0].run = uint32_t(std::min<uint64_t>(planned, max_run));
        return;
    }

    // 2. Non-sequential miss inside an active dense band (e.g., prefab/scene objects loaded in reference order across
    //    their class regions): fetch an aligned cluster around `k`, trimming already-cached edges.
    constexpr uint64_t kBandRadius = 512;  // +/- 2 MiB
    size_t near = kReadAheadStreams;
    uint64_t near_diff = UINT64_MAX;
    for (size_t i = 0; i < kReadAheadStreams; i++) {
        if (ra.streams[i].anchor != UINT64_MAX) {
            const uint64_t diff = k > ra.streams[i].anchor ? k - ra.streams[i].anchor : ra.streams[i].anchor - k;
            if (diff <= kBandRadius && diff < near_diff) {
                near = i;
                near_diff = diff;
            }
        }
    }
    const uint64_t cluster = std::min<uint64_t>(band_cluster_blocks(capacity_), max_run);
    if (near < kReadAheadStreams && cluster > 1) {
        const uint64_t c_start = (k / cluster) * cluster;
        const uint64_t c_end = std::min(file_blocks, std::max(c_start + cluster, last + 1));
        start_block = c_start;
        uint64_t end_block = c_end;
        // Trim already-cached blocks off both edges outside [k, last].
        while (start_block < k && map_.find(Key{owner, start_block}) != map_.end()) start_block++;
        while (end_block > last + 1 && map_.find(Key{owner, end_block - 1}) != map_.end()) end_block--;
        run = end_block - start_block;
        uint64_t after = end_block;
        while (after < file_blocks && map_.find(Key{owner, after}) != map_.end()) after++;
        // Never overwrite an active sequential stream (run > 1) or a distant stream (> 128 blocks away):
        // evict the LRU slot instead so concurrent sequential streams in nearby regions stay independent.
        const size_t slot = (ra.streams[near].run <= 1 && near_diff <= 128) ? near : (kReadAheadStreams - 1);
        for (size_t i = slot; i > 0; i--) ra.streams[i] = ra.streams[i - 1];
        ra.streams[0].next = after;
        ra.streams[0].anchor = k;
        ra.streams[0].run = 1;
        return;
    }

    // 3. Cold miss: read only the requested block(s) and seed a new stream entry (evicting the LRU stream).
    start_block = k;
    run = std::min(min_run, file_blocks - k);
    uint64_t after = start_block + run;
    while (after < file_blocks && map_.find(Key{owner, after}) != map_.end()) after++;
    for (size_t i = kReadAheadStreams - 1; i > 0; i--) ra.streams[i] = ra.streams[i - 1];
    ra.streams[0].next = after;
    ra.streams[0].anchor = k;
    ra.streams[0].run = uint32_t(std::min<uint64_t>(run, max_run));
}

void BlockCache::clear_scratch_pool_locked() {
    for (ScratchBuf& b : scratch_pool_) std::free(b.data);
    scratch_pool_.clear();
}

BlockCache::ScratchBuf BlockCache::take_scratch_locked(size_t n) {
    ScratchBuf buf;
    if (!scratch_pool_.empty()) {
        buf = scratch_pool_.back();
        scratch_pool_.pop_back();
    }
    if (buf.cap < n) {
        auto* p = static_cast<uint8_t*>(alloc_mem(n));
        if (!p) {
            if (buf.data && scratch_pool_.empty() && capacity_ > 1) scratch_pool_.push_back(buf);
            else std::free(buf.data);
            return {};
        }
        std::free(buf.data);
        buf.data = p;
        buf.cap = n;
    }
    scratch_in_flight_ += buf.cap;
    return buf;
}

void BlockCache::return_scratch_locked(ScratchBuf buf, size_t tracked_cap) {
    scratch_in_flight_ = scratch_in_flight_ >= tracked_cap ? scratch_in_flight_ - tracked_cap : 0;
    // Keep at most one warm buffer (free extra concurrent buffers immediately) and only when the arena is active.
    if (buf.data && scratch_pool_.empty() && capacity_ > 1) {
        scratch_pool_.push_back(buf);
    } else {
        std::free(buf.data);
    }
}

bool BlockCache::read(uint64_t owner, IFile& file, uint64_t total, uint64_t offset, void* dst, size_t len,
                      ReadAhead& ra, platform::Mutex& io) {
    if (len == 0) return true;
    auto* out = static_cast<uint8_t*>(dst);
    const uint64_t end = offset + len;
    const uint64_t last = (end - 1) / kBlock;
    const uint64_t file_blocks = (total + kBlock - 1) / kBlock;
    // Copies the part of [offset, end) that block k (data, blen bytes) holds.
    auto take = [&](uint64_t k, const uint8_t* data, uint64_t blen) {
        const uint64_t b0 = k * kBlock, b1 = b0 + blen;
        const uint64_t lo = std::max(b0, offset), hi = std::min(b1, end);
        if (lo < hi) std::memcpy(out + (lo - offset), data + (lo - b0), size_t(hi - lo));
    };
    std::unique_lock<platform::Mutex> lk(m_);
    uint64_t k = offset / kBlock;
    while (k <= last) {
        auto it = map_.find(Key{owner, k});
        if (it != map_.end()) {
            const int i = it->second;
            unlink(i);
            push_front(i);
            take(k, block_ptr(size_t(i)), slots_[size_t(i)].len);
            stats_.hits++;
            k++;
            continue;
        }
        // Lock order is strictly `io` before `m_`: drop `m_`, take `io`, then re-check the map so a second thread
        // waiting on `io` for the same block hits the cache instead of issuing a duplicate read.
        bool want_burst_boost = false;
        {
            lk.unlock();
            std::lock_guard<platform::Mutex> io_guard(io);
            lk.lock();
            it = map_.find(Key{owner, k});
            if (it != map_.end()) {
                const int i = it->second;
                unlink(i);
                push_front(i);
                take(k, block_ptr(size_t(i)), slots_[size_t(i)].len);
                stats_.hits++;
                k++;
                continue;
            }
            uint64_t start_block = k, run = 1;
            plan_read_locked(owner, k, last, file_blocks, ra, start_block, run);
            stats_.misses++;
            const size_t fm = ++frame_misses_;
            frame_misses_fast_.store(fm, std::memory_order_relaxed);
            if (post_startup_.load(std::memory_order_relaxed) && !frame_boost_tried_ &&
                fm >= kFrameMissBurstThreshold && capacity_ < kSceneLoadBlocks) {
                want_burst_boost = true;
            }
            uint64_t start = start_block * kBlock;
            size_t n = size_t(std::min<uint64_t>(run * kBlock, total - start));
            uint8_t single_buf[kBlock];
            ScratchBuf multi_buf;
            size_t tracked_cap = 0;
            uint8_t* read_dst = single_buf;
            if (n > kBlock) {
                multi_buf = take_scratch_locked(n);
                if (multi_buf.data) {
                    tracked_cap = multi_buf.cap;
                    read_dst = multi_buf.data;
                } else {
                    // Scratch malloc failed under memory pressure: fall back to a single-block stack read.
                    start_block = k;
                    run = 1;
                    start = start_block * kBlock;
                    n = size_t(std::min<uint64_t>(kBlock, total - start));
                }
            }
            lk.unlock();
            const bool ok = file.read(start, read_dst, n);
            lk.lock();
            if (!ok) {
                if (multi_buf.data) return_scratch_locked(multi_buf, tracked_cap);
                return false;
            }
            stats_.bytes += n;
            for (uint64_t j = 0; j < run; j++) {
                const uint64_t bk = start_block + j;
                const size_t at = size_t(j * kBlock);
                const uint32_t blen = uint32_t(std::min<size_t>(kBlock, n - at));
                insert_locked(Key{owner, bk}, read_dst + at, blen);
                if (bk >= k && bk <= last) take(bk, read_dst + at, blen);
            }
            if (multi_buf.data) return_scratch_locked(multi_buf, tracked_cap);
            k = start_block + run;
        }
        // Outside both `io` and `m_`: auto-boost for the rest of this frame when post-startup misses burst.
        if (want_burst_boost) {
            lk.unlock();
            boost_for_frame(kSceneLoadBlocks);
            lk.lock();
        }
    }
    return true;
}

void BlockCache::forget(uint64_t owner) {
    std::lock_guard<platform::Mutex> lk(m_);
    for (size_t i = 0; i < used_; i++) {
        Slot& s = slots_[i];
        if (!s.used || s.key.owner != owner) continue;
        unlink(int(i));
        map_.erase(s.key);
        s.used = false;
        free_.push_back(int(i));
    }
}

void BlockCache::drop_arena_locked(size_t new_cap) noexcept {
    free_chunks(chunks_, chunk_count_);
    std::free(slots_);
    chunks_ = nullptr;
    chunk_count_ = 0;
    arena_bytes_ = 0;
    slots_ = nullptr;
    capacity_ = new_cap;
    std::unordered_map<Key, int, KeyHash>().swap(map_);
    std::vector<int>().swap(free_);
    used_ = 0;
    head_ = -1;
    tail_ = -1;
}

bool BlockCache::resize_locked(size_t blocks, bool soft) {
    const size_t new_cap = blocks ? blocks : 1;
    clear_scratch_pool_locked();
    if (new_cap == capacity_) return true;
    if (new_cap > SIZE_MAX / kBlock || new_cap > SIZE_MAX / sizeof(Slot)) return false;
    const bool shrinking = new_cap < capacity_;
    const AllocFn alloc = (!shrinking && soft) ? alloc_boost_mem : alloc_mem;
    if (!chunks_) {
        if (!soft || shrinking) {
            capacity_ = new_cap;
            return true;
        }
        // Soft boost on a cold/dropped arena allocates eagerly via alloc_boost_mem so soft_reserve
        // limits are honored immediately (halving down if fragmented) rather than deferring to
        // ensure_arena_locked()'s plain alloc_mem.
        size_t new_count = 0;
        uint8_t** new_chunks = alloc_chunks(new_cap, new_count, alloc);
        auto* new_slots = new_chunks ? static_cast<Slot*>(alloc(new_cap * sizeof(Slot))) : nullptr;
        if (!new_chunks || !new_slots) {
            free_chunks(new_chunks, new_count);
            std::free(new_slots);
            return false;
        }
        for (size_t i = 0; i < new_cap; i++) new_slots[i] = Slot{};
        chunks_ = new_chunks;
        chunk_count_ = new_count;
        arena_bytes_ = new_cap * kBlock;
        slots_ = new_slots;
        capacity_ = new_cap;
        return true;
    }
    if (!shrinking) {
        // Growing: preserve all existing full chunks in place and only allocate the additional chunks
        // (plus a replacement if the old tail chunk was partial). Allocates solely via `alloc`
        // (never operator new / Vita new_handler) and rolls back cleanly on partial OOM.
        const size_t full_old = capacity_ / kChunkBlocks;
        const size_t new_count = chunks_for_blocks(new_cap);
        auto** new_chunks = static_cast<uint8_t**>(alloc(new_count * sizeof(uint8_t*)));
        auto* new_slots = new_chunks ? static_cast<Slot*>(alloc(new_cap * sizeof(Slot))) : nullptr;
        if (!new_chunks || !new_slots) {
            std::free(new_chunks);
            std::free(new_slots);
            if (!soft)
                RWARN("io", "serialized-file block cache resize to %zu blocks failed (keeping %zu blocks)", new_cap,
                      capacity_);
            return false;
        }
        for (size_t c = 0; c < full_old; c++) new_chunks[c] = chunks_[c];
        for (size_t c = full_old; c < new_count; c++) new_chunks[c] = nullptr;
        bool alloc_ok = true;
        for (size_t c = full_old; c < new_count; c++) {
            new_chunks[c] = static_cast<uint8_t*>(alloc(chunk_blocks_at(new_cap, c) * kBlock));
            if (!new_chunks[c]) {
                alloc_ok = false;
                break;
            }
        }
        if (!alloc_ok) {
            for (size_t c = full_old; c < new_count; c++) std::free(new_chunks[c]);
            std::free(new_chunks);
            std::free(new_slots);
            if (!soft)
                RWARN("io", "serialized-file block cache resize to %zu blocks failed (keeping %zu blocks)", new_cap,
                      capacity_);
            return false;
        }
        if (const size_t partial_old = capacity_ % kChunkBlocks; partial_old != 0) {
            std::memcpy(new_chunks[full_old], chunks_[full_old], partial_old * kBlock);
            std::free(chunks_[full_old]);
        }
        for (size_t i = 0; i < capacity_; i++) new_slots[i] = slots_[i];
        for (size_t i = capacity_; i < new_cap; i++) new_slots[i] = Slot{};
        std::free(chunks_);
        std::free(slots_);
        chunks_ = new_chunks;
        chunk_count_ = new_count;
        arena_bytes_ = new_cap * kBlock;
        slots_ = new_slots;
        capacity_ = new_cap;
        return true;
    }

    // Shrinking: repack up to new_cap most-recently-used blocks into right-sized chunks so surplus memory
    // returns to the heap. If shrinking cannot allocate the smaller repack arena under memory pressure,
    // free the arena and drop cached blocks instead (which cannot fail) so the cache never stays boosted.
    size_t new_count = 0;
    uint8_t** new_chunks = alloc_chunks(new_cap, new_count);
    auto* new_slots = new_chunks ? static_cast<Slot*>(alloc_mem(new_cap * sizeof(Slot))) : nullptr;
    if (!new_chunks || !new_slots) {
        free_chunks(new_chunks, new_count);
        std::free(new_slots);
        RWARN("io",
              "serialized-file block cache shrink %zu -> %zu blocks could not allocate repack arena; dropping "
              "cached blocks",
              capacity_, new_cap);
        drop_arena_locked(new_cap);
        return true;
    }
    for (size_t i = 0; i < new_cap; i++) new_slots[i] = Slot{};
    try {
        std::unordered_map<Key, int, KeyHash> new_map;
        const size_t keep_est = std::min(map_.size(), new_cap);
        new_map.reserve(keep_est);
        size_t kept = 0;
        for (int cur = head_; cur >= 0 && kept < new_cap; cur = slots_[size_t(cur)].next) {
            const Slot& old = slots_[size_t(cur)];
            if (!old.used) continue;
            std::memcpy(new_chunks[kept / kChunkBlocks] + (kept % kChunkBlocks) * kBlock, block_ptr(size_t(cur)),
                        old.len);
            Slot& dst = new_slots[kept];
            dst.key = old.key;
            dst.len = old.len;
            dst.used = true;
            dst.prev = kept > 0 ? int(kept - 1) : -1;
            dst.next = -1;
            if (kept > 0) new_slots[kept - 1].next = int(kept);
            new_map[dst.key] = int(kept);
            kept++;
        }
        free_chunks(chunks_, chunk_count_);
        std::free(slots_);
        chunks_ = new_chunks;
        chunk_count_ = new_count;
        arena_bytes_ = new_cap * kBlock;
        slots_ = new_slots;
        capacity_ = new_cap;
        map_.swap(new_map);
        std::vector<int>().swap(free_);
        used_ = kept;
        head_ = kept ? 0 : -1;
        tail_ = kept ? int(kept - 1) : -1;
        return true;
    } catch (const std::bad_alloc&) {
        free_chunks(new_chunks, new_count);
        std::free(new_slots);
        RWARN("io",
              "serialized-file block cache shrink %zu -> %zu blocks ran out of memory repacking; dropping cached "
              "blocks",
              capacity_, new_cap);
        drop_arena_locked(new_cap);
        return true;
    }
}

bool BlockCache::set_capacity(size_t blocks) {
    std::lock_guard<platform::Mutex> lk(m_);
    return resize_locked(blocks);
}

void BlockCache::release_scratch() {
    std::lock_guard<platform::Mutex> lk(m_);
    clear_scratch_pool_locked();
}

size_t BlockCache::blocks_of(uint64_t owner) const {
    std::lock_guard<platform::Mutex> lk(m_);
    size_t n = 0;
    for (size_t i = 0; i < used_; i++)
        if (slots_[i].used && slots_[i].key.owner == owner) n++;
    return n;
}

size_t BlockCache::arena_bytes() const {
    std::lock_guard<platform::Mutex> lk(m_);
    return arena_bytes_;
}

size_t BlockCache::scratch_bytes() const {
    std::lock_guard<platform::Mutex> lk(m_);
    size_t total = scratch_in_flight_;
    for (const ScratchBuf& b : scratch_pool_) total += b.cap;
    return total;
}

size_t BlockCache::owners() const {
    std::lock_guard<platform::Mutex> lk(m_);
    std::unordered_set<uint64_t> seen;
    for (size_t i = 0; i < used_; i++)
        if (slots_[i].used) seen.insert(slots_[i].key.owner);
    return seen.size();
}

BlockCache::Stats BlockCache::stats() const {
    std::lock_guard<platform::Mutex> lk(m_);
    Stats s = stats_;
    s.blocks = map_.size();
    s.capacity = capacity_;
    return s;
}

}  // namespace radical::serialize
