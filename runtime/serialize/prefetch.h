// Read-ahead of a known set of objects into memory, in few long reads (runtime/assets/first_use.h drives it).
//
// On the PS Vita's memory card a read costs about as much for 4 KiB as for 64 KiB: the time goes to each request,
// not to the bytes. An object graph loaded on first use (a ScriptableObject and the sprites it names, a prefab, an
// animation's sprites) is many small objects spread over a file, so the loader reads it as one block-cache miss after
// another, a few milliseconds each. When the objects are known beforehand, their ranges can be read sorted, with the
// gaps between close ones read too, as a handful of long reads on another thread, and held until the loader asks.
//
// A Store holds such reads (chunks) for one file and serves a read that one chunk covers. Each chunk keeps count of
// the objects it was read for that haven't been read from it yet; a read that reaches an object's last byte counts it
// as read (a whole-object read does, and so does the last window of a streamed one). A chunk whose objects have all
// been read stays a while, since the loader often reads an object twice in one load (its fields, then its name or
// script), and nothing else holds those bytes: evict_used() frees such chunks once kUsedKeepNs have passed, when the
// reader needs room. Every Store's bytes count in held_bytes(), the budget the reader keeps to.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_set>
#include <vector>
#include "core/mutex.h"

namespace radical::serialize::prefetch {

struct Range {
    uint64_t offset = 0;
    uint32_t size = 0;
    uint64_t end() const { return offset + size; }
};

// One read: [offset, offset + size), covering `ranges` (sorted by offset, inside it).
struct Run {
    uint64_t offset = 0;
    uint64_t size = 0;
    std::vector<Range> ranges;
};

// Groups `ranges` (any order; duplicates and overlaps allowed) into reads: sorted by offset, a range joins the
// current read when the gap to it is at most `gap` bytes and the read stays within `max_run` bytes (a range longer
// than max_run gets a read of its own). Empty ranges are dropped; a range listed twice is listed once.
inline std::vector<Run> plan_runs(std::vector<Range> ranges, uint64_t gap, uint64_t max_run) {
    std::vector<Run> runs;
    ranges.erase(std::remove_if(ranges.begin(), ranges.end(), [](const Range& r) { return r.size == 0; }), ranges.end());
    std::sort(ranges.begin(), ranges.end(), [](const Range& a, const Range& b) {
        return a.offset != b.offset ? a.offset < b.offset : a.size > b.size;
    });
    for (const Range& r : ranges) {
        if (!runs.empty()) {
            Run& cur = runs.back();
            const uint64_t cur_end = cur.offset + cur.size;
            if (!cur.ranges.empty() && cur.ranges.back().offset == r.offset) continue;  // the same object again
            if (r.offset <= cur_end + gap && std::max(cur_end, r.end()) - cur.offset <= max_run) {
                cur.size = std::max(cur_end, r.end()) - cur.offset;
                cur.ranges.push_back(r);
                continue;
            }
        }
        Run run;
        run.offset = r.offset;
        run.size = r.size;
        run.ranges.push_back(r);
        runs.push_back(std::move(run));
    }
    return runs;
}

// The read-ahead's generation: the thread that starts new reads moves it on before it frees what older ones read,
// and a read is published only if the generation is still the one it was made for (checked under the cache's lock),
// so a reader that was cancelled mid-read never leaves anything behind.
inline std::atomic<uint64_t>& generation() {
    static std::atomic<uint64_t> gen{0};
    return gen;
}

// Bytes every Store holds now.
inline std::atomic<size_t>& held_bytes() {
    static std::atomic<size_t> held{0};
    return held;
}

inline uint64_t now_ns() {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count());
}

class Store;
// Every Store that holds something, for evict_used_everywhere().
struct Registry {
    platform::Mutex m;
    std::unordered_set<Store*> stores;
};
inline Registry& registry() {
    static Registry r;
    return r;
}

class Store {
public:
    static constexpr uint64_t kUsedKeepNs = 200'000'000;  // a used chunk stays this long (200 ms)

    ~Store() {
        clear();
        std::lock_guard<platform::Mutex> lk(registry().m);
        registry().stores.erase(this);
    }

    // Adds a chunk read for `run` (data: run.size bytes, taken over) for generation `gen`. Any thread. A chunk whose
    // generation has passed, or that overlaps one already held, is dropped (its objects are served from the other,
    // or read again). False if dropped.
    bool add(const Run& run, std::unique_ptr<uint8_t[]> data, uint64_t gen) {
        Chunk c;
        c.offset = run.offset;
        c.size = run.size;
        c.data = std::move(data);
        c.ranges = run.ranges;
        c.read.assign(c.ranges.size(), false);
        c.left = c.ranges.size();
        {
            std::lock_guard<platform::Mutex> rk(registry().m);
            registry().stores.insert(this);
        }
        std::lock_guard<platform::Mutex> lk(m_);
        if (generation().load() != gen) return false;
        auto at = std::lower_bound(chunks_.begin(), chunks_.end(), c.offset,
                                   [](const Chunk& x, uint64_t off) { return x.offset < off; });
        if (at != chunks_.end() && at->offset < c.offset + c.size) return false;
        if (at != chunks_.begin() && std::prev(at)->offset + std::prev(at)->size > c.offset) return false;
        bytes_ += c.size;
        held_bytes() += size_t(c.size);
        chunks_.insert(at, std::move(c));
        any_.store(true, std::memory_order_release);
        return true;
    }

    // Copies [offset, offset + len) when one chunk holds all of it, counting the objects whose last byte it reaches as
    // read. Any thread.
    bool serve(uint64_t offset, void* dst, size_t len) {
        if (!any_.load(std::memory_order_acquire) || len == 0) return false;
        std::lock_guard<platform::Mutex> lk(m_);
        auto it = std::upper_bound(chunks_.begin(), chunks_.end(), offset,
                                   [](uint64_t off, const Chunk& x) { return off < x.offset; });
        if (it == chunks_.begin()) return false;
        --it;
        const uint64_t end = offset + len;
        if (offset < it->offset || end > it->offset + it->size) return false;
        std::memcpy(dst, it->data.get() + (offset - it->offset), len);
        served_ += len;
        // The ranges are disjoint objects in offset order: the first that may end inside this read is the last one
        // starting at or before `offset`.
        auto r = std::upper_bound(it->ranges.begin(), it->ranges.end(), offset,
                                  [](uint64_t off, const Range& x) { return off < x.offset; });
        if (r != it->ranges.begin()) --r;
        for (; r != it->ranges.end() && r->offset < end; ++r) {
            const size_t i = size_t(r - it->ranges.begin());
            if (r->end() > offset && r->end() <= end && !it->read[i]) {
                it->read[i] = true;
                it->left--;
            }
        }
        if (it->left == 0 && !it->used_at) it->used_at = now_ns();
        return true;
    }

    // Whether a chunk holds all of [offset, offset + len).
    bool holds(uint64_t offset, uint64_t len) const {
        if (!any_.load(std::memory_order_acquire)) return false;
        std::lock_guard<platform::Mutex> lk(m_);
        auto it = std::upper_bound(chunks_.begin(), chunks_.end(), offset,
                                   [](uint64_t off, const Chunk& x) { return off < x.offset; });
        if (it == chunks_.begin()) return false;
        --it;
        return offset >= it->offset && offset + len <= it->offset + it->size;
    }

    // Frees the chunks whose objects have all been read, at least kUsedKeepNs ago (`now`). Returns the bytes.
    size_t evict_used(uint64_t now) {
        std::lock_guard<platform::Mutex> lk(m_);
        size_t freed = 0;
        for (auto it = chunks_.begin(); it != chunks_.end();) {
            if (it->used_at && now - it->used_at >= kUsedKeepNs) {
                freed += size_t(it->size);
                it = chunks_.erase(it);
            } else {
                ++it;
            }
        }
        bytes_ -= freed;
        held_bytes() -= freed;
        if (chunks_.empty()) any_.store(false, std::memory_order_release);
        return freed;
    }

    // Frees every chunk; returns the bytes they held.
    size_t clear() {
        std::lock_guard<platform::Mutex> lk(m_);
        const size_t b = bytes_;
        chunks_.clear();
        held_bytes() -= b;
        bytes_ = 0;
        any_.store(false, std::memory_order_release);
        return b;
    }
    // Non-blocking, zero-allocation clear for operator new's OOM handler.
    size_t try_clear_for_oom() noexcept {
        if (!any_.load(std::memory_order_acquire)) return 0;
        std::unique_lock<platform::Mutex> lk(m_, std::try_to_lock);
        if (!lk.owns_lock()) return 0;
        const size_t b = bytes_;
        chunks_.clear();
        held_bytes() -= b;
        bytes_ = 0;
        any_.store(false, std::memory_order_release);
        return b;
    }
    size_t bytes() const {
        std::lock_guard<platform::Mutex> lk(m_);
        return bytes_;
    }
    size_t chunks() const {
        std::lock_guard<platform::Mutex> lk(m_);
        return chunks_.size();
    }
    uint64_t served() const {
        std::lock_guard<platform::Mutex> lk(m_);
        return served_;
    }

private:
    struct Chunk {
        uint64_t offset = 0, size = 0;
        std::unique_ptr<uint8_t[]> data;
        std::vector<Range> ranges;  // sorted by offset
        std::vector<bool> read;
        size_t left = 0;
        uint64_t used_at = 0;  // when the last of its objects was read (now_ns), 0 before
    };
    mutable platform::Mutex m_;
    std::vector<Chunk> chunks_;  // sorted by offset, disjoint
    size_t bytes_ = 0;
    uint64_t served_ = 0;
    std::atomic<bool> any_{false};
};

// evict_used() on every Store; returns the bytes freed. Any thread.
inline size_t evict_used_everywhere() {
    const uint64_t now = now_ns();
    std::lock_guard<platform::Mutex> lk(registry().m);
    size_t freed = 0;
    for (Store* s : registry().stores) freed += s->evict_used(now);
    return freed;
}

// Non-blocking, zero-allocation emergency clear of every prefetch Store for operator new's OOM handler.
inline size_t try_clear_everywhere_for_oom() noexcept {
    if (held_bytes().load(std::memory_order_relaxed) == 0) return 0;
    std::unique_lock<platform::Mutex> lk(registry().m, std::try_to_lock);
    if (!lk.owns_lock()) return 0;
    size_t freed = 0;
    for (Store* s : registry().stores) freed += s->try_clear_for_oom();
    return freed;
}

}  // namespace radical::serialize::prefetch
