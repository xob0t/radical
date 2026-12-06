#include "serialize/block_cache.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <unordered_set>

namespace radical::serialize {

BlockCache::BlockCache(size_t blocks) : capacity_(blocks ? blocks : 1) {}

BlockCache& BlockCache::shared() {
    // Never destroyed: SerializedFiles owned by other globals (the asset database) call forget() from
    // their destructors at exit, which may run after a function-local static here would be gone.
    static BlockCache& cache = *new BlockCache(1024);
    return cache;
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
    thread_local std::vector<uint8_t> buf;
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
        // A miss right where the file's last run ended reads ahead, twice as far each time.
        uint64_t run = (ra.next == k && ra.run) ? std::min<uint64_t>(uint64_t(ra.run) * 2, kMaxRun) : 1;
        run = std::max(run, last - k + 1);
        run = std::min(run, file_blocks - k);
        ra.next = k + run;
        ra.run = uint32_t(std::min<uint64_t>(run, kMaxRun));
        stats_.misses++;
        lk.unlock();
        const uint64_t start = k * kBlock;
        const size_t n = size_t(std::min<uint64_t>(run * kBlock, total - start));
        buf.resize(n);
        bool ok;
        {
            std::lock_guard<std::mutex> g(io);
            ok = file.read(start, buf.data(), n);
        }
        lk.lock();
        if (!ok) return false;
        stats_.bytes += n;
        for (uint64_t j = 0; j < run; j++) {
            const size_t at = size_t(j * kBlock);
            const uint32_t blen = uint32_t(std::min<size_t>(kBlock, n - at));
            insert_locked(Key{owner, k + j}, buf.data() + at, blen);
            if (k + j <= last) take(k + j, buf.data() + at, blen);
        }
        k += run;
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

size_t BlockCache::blocks_of(uint64_t owner) const {
    std::lock_guard<std::mutex> lk(m_);
    size_t n = 0;
    for (size_t i = 0; i < used_; i++)
        if (slots_[i].used && slots_[i].key.owner == owner) n++;
    return n;
}

size_t BlockCache::arena_bytes() const {
    std::lock_guard<std::mutex> lk(m_);
    return arena_.size();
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
