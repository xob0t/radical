#include "serialize/block_cache.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <new>
#include <unordered_set>

#include "core/log.h"
#include "serialize/pooled_fs.h"

namespace radical::serialize {

namespace {
std::atomic<size_t> g_initial_blocks{0};

size_t band_cluster_blocks(size_t capacity) {
    // Only fetch aligned multi-block clusters on random-in-band misses when the cache is large enough (>= 8 MiB) to
    // hold a scene's working bands without thrashing and amplifying read bytes.
    if (capacity >= 3072) return 16;  // 64 KiB clusters for >= 12 MiB cache
    if (capacity >= 2048) return 8;   // 32 KiB clusters for >= 8 MiB cache
    return 1;
}
}  // namespace

BlockCache::BlockCache(size_t blocks) : capacity_(blocks ? blocks : 1) {}

void BlockCache::set_initial_blocks(size_t blocks) {
    g_initial_blocks.store(blocks, std::memory_order_release);
}

BlockCache& BlockCache::shared() {
    // Never destroyed: SerializedFiles owned by other globals (the asset database) call forget() from
    // their destructors at exit, which may run after a function-local static here would be gone.
    static BlockCache& cache = *new BlockCache([] {
        size_t blocks = env_count("RADICAL_IO_CACHE_BLOCKS");
        if (!blocks) blocks = g_initial_blocks.load(std::memory_order_acquire);
        if (!blocks) blocks = kDefaultBlocks;
        return blocks;
    }());
    return cache;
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
    const Stats before = bc.stats();
    if (before.capacity <= target) return;
    if (!bc.set_capacity(target)) return;
    RLOG("io", "serialized-file block cache shrunk after start-up: %zu -> %zu blocks (%.2f -> %.2f MiB)",
         before.capacity, target, double(before.capacity * kBlock) / 1048576.0, double(target * kBlock) / 1048576.0);
}

BlockCache::ScopedBoost::ScopedBoost(BlockCache& cache, size_t min_blocks) {
    const size_t cur = cache.stats().capacity;
    if (cur >= min_blocks) return;
    // Try the requested boost; if memory is tight, halve down to a still-helpful boost above `cur`.
    for (size_t target = min_blocks; target > cur; target /= 2) {
        if (cache.set_capacity(target)) {
            cache_ = &cache;
            restore_blocks_ = cur;
            return;
        }
    }
}

BlockCache::ScopedBoost::~ScopedBoost() {
    if (cache_) cache_->set_capacity(restore_blocks_);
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

void BlockCache::insert_locked(const Key& k, const uint8_t* data, uint32_t len) {
    auto it = map_.find(k);
    int i;
    if (it != map_.end()) {
        i = it->second;
        unlink(i);
    } else {
        if (arena_.empty()) {
            arena_.resize(capacity_ * kBlock);
            slots_.resize(capacity_);
        }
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
    std::memcpy(arena_.data() + size_t(i) * kBlock, data, len);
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

std::vector<uint8_t> BlockCache::take_scratch_locked(size_t n) {
    std::vector<uint8_t> buf;
    if (!scratch_pool_.empty()) {
        buf = std::move(scratch_pool_.back());
        scratch_pool_.pop_back();
    }
    if (buf.size() < n) buf.resize(n);
    scratch_in_flight_ += buf.capacity();
    return buf;
}

void BlockCache::return_scratch_locked(std::vector<uint8_t>&& buf, size_t tracked_cap) {
    scratch_in_flight_ = scratch_in_flight_ >= tracked_cap ? scratch_in_flight_ - tracked_cap : 0;
    // Keep at most one warm buffer (free extra concurrent buffers immediately) and only when the arena is active.
    if (scratch_pool_.empty() && capacity_ > 1) {
        scratch_pool_.push_back(std::move(buf));
    }
}

bool BlockCache::read(uint64_t owner, IFile& file, uint64_t total, uint64_t offset, void* dst, size_t len,
                      ReadAhead& ra, std::mutex& io) {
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
    std::unique_lock<std::mutex> lk(m_);
    uint64_t k = offset / kBlock;
    while (k <= last) {
        auto it = map_.find(Key{owner, k});
        if (it != map_.end()) {
            const int i = it->second;
            unlink(i);
            push_front(i);
            take(k, arena_.data() + size_t(i) * kBlock, slots_[size_t(i)].len);
            stats_.hits++;
            k++;
            continue;
        }
        // Lock order is strictly `io` before `m_`: drop `m_`, take `io`, then re-check the map so a second thread
        // waiting on `io` for the same block hits the cache instead of issuing a duplicate read.
        lk.unlock();
        std::lock_guard<std::mutex> io_guard(io);
        lk.lock();
        it = map_.find(Key{owner, k});
        if (it != map_.end()) {
            const int i = it->second;
            unlink(i);
            push_front(i);
            take(k, arena_.data() + size_t(i) * kBlock, slots_[size_t(i)].len);
            stats_.hits++;
            k++;
            continue;
        }
        uint64_t start_block = k, run = 1;
        plan_read_locked(owner, k, last, file_blocks, ra, start_block, run);
        stats_.misses++;
        const uint64_t start = start_block * kBlock;
        const size_t n = size_t(std::min<uint64_t>(run * kBlock, total - start));
        uint8_t single_buf[kBlock];
        std::vector<uint8_t> multi_buf;
        size_t tracked_cap = 0;
        uint8_t* read_dst = single_buf;
        if (n > kBlock) {
            multi_buf = take_scratch_locked(n);
            tracked_cap = multi_buf.capacity();
            read_dst = multi_buf.data();
        }
        lk.unlock();
        const bool ok = file.read(start, read_dst, n);
        lk.lock();
        if (!ok) {
            if (n > kBlock) return_scratch_locked(std::move(multi_buf), tracked_cap);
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
        if (n > kBlock) return_scratch_locked(std::move(multi_buf), tracked_cap);
        k = start_block + run;
    }
    return true;
}

void BlockCache::forget(uint64_t owner) {
    std::lock_guard<std::mutex> lk(m_);
    for (size_t i = 0; i < used_; i++) {
        Slot& s = slots_[i];
        if (!s.used || s.key.owner != owner) continue;
        unlink(int(i));
        map_.erase(s.key);
        s.used = false;
        free_.push_back(int(i));
    }
}

bool BlockCache::set_capacity(size_t blocks) {
    std::lock_guard<std::mutex> lk(m_);
    const size_t new_cap = blocks ? blocks : 1;
    std::vector<std::vector<uint8_t>>().swap(scratch_pool_);
    if (new_cap == capacity_) return true;
    if (arena_.empty()) {
        capacity_ = new_cap;
        return true;
    }
    // Repack up to new_cap most-recently-used blocks into a right-sized arena so shrunk memory returns to the heap.
    try {
        std::vector<uint8_t> new_arena(new_cap * kBlock);
        std::vector<Slot> new_slots(new_cap);
        std::unordered_map<Key, int, KeyHash> new_map;
        size_t kept = 0;
        for (int cur = head_; cur >= 0 && kept < new_cap; cur = slots_[size_t(cur)].next) {
            const Slot& old = slots_[size_t(cur)];
            if (!old.used) continue;
            std::memcpy(new_arena.data() + kept * kBlock, arena_.data() + size_t(cur) * kBlock, old.len);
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
        capacity_ = new_cap;
        arena_.swap(new_arena);
        slots_.swap(new_slots);
        map_.swap(new_map);
        std::vector<int>().swap(free_);
        used_ = kept;
        head_ = kept ? 0 : -1;
        tail_ = kept ? int(kept - 1) : -1;
        return true;
    } catch (const std::bad_alloc&) {
        RWARN("io", "serialized-file block cache resize to %zu blocks failed (keeping %zu blocks)", new_cap, capacity_);
        return false;
    }
}

void BlockCache::release_scratch() {
    std::lock_guard<std::mutex> lk(m_);
    std::vector<std::vector<uint8_t>>().swap(scratch_pool_);
}

size_t BlockCache::blocks_of(uint64_t owner) const {
    std::lock_guard<std::mutex> lk(m_);
    size_t n = 0;
    for (size_t i = 0; i < used_; i++)
        if (slots_[i].used && slots_[i].key.owner == owner) n++;
    return n;
}

size_t BlockCache::arena_bytes() const {
    std::lock_guard<std::mutex> lk(m_);
    return arena_.capacity();
}

size_t BlockCache::scratch_bytes() const {
    std::lock_guard<std::mutex> lk(m_);
    size_t total = scratch_in_flight_;
    for (const auto& b : scratch_pool_) total += b.capacity();
    return total;
}

size_t BlockCache::owners() const {
    std::lock_guard<std::mutex> lk(m_);
    std::unordered_set<uint64_t> seen;
    for (size_t i = 0; i < used_; i++)
        if (slots_[i].used) seen.insert(slots_[i].key.owner);
    return seen.size();
}

BlockCache::Stats BlockCache::stats() const {
    std::lock_guard<std::mutex> lk(m_);
    Stats s = stats_;
    s.blocks = map_.size();
    s.capacity = capacity_;
    return s;
}

}  // namespace radical::serialize
