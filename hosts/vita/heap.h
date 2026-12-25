// Native heap for Vita game VPKs. The same allocator runs against fake kernel blocks in the PC test.
// Backend operations and allocator metadata must work before global constructors and without malloc.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <type_traits>

#include "tlsf.h"

namespace radical::vita {

constexpr size_t MiB = 1u << 20;
constexpr size_t user_reserve = 48 * MiB;       // soft reserve: GC growth, GXM LPDDR, stacks, and cache backoff
constexpr size_t emergency_reserve = 12 * MiB;  // hard OOM floor for mandatory allocations

template<class Backend>
class Heap {
public:
    static constexpr size_t index_capacity = 256;

    // Detached kernel block ready to be returned to Backend::release() outside the allocator lock.
    struct ReleasedBlock {
        int uid = -1;
        void* base = nullptr;
        explicit operator bool() const { return base != nullptr; }
    };

private:
    static constexpr size_t pool_bytes = 4 * MiB;
    static constexpr size_t emergency_pool_bytes = 1 * MiB;
    static constexpr size_t page = 4096;

    enum class RegionKind : uint8_t { Small = 0, Buffers = 1, Large = 2 };

    // One TLSF per block. Its live-byte count lets us release an empty block even when a newer
    // block is still busy. Large buffers get their own block so small allocations can't pin them
    // when kernel headroom is plentiful, but still reuse idle space in existing pools first.
    struct alignas(std::max_align_t) Region {
        Region* prev;
        Region* next;
        size_t bytes;
        int uid;
        tlsf_t pool;
        // Smallest default-aligned adjusted request that failed in this pool since the last free();
        // lets oldest-first try_pools() skip full pools without touching TLSF metadata.
        size_t min_failed;
        RegionKind kind;
        bool indexed;
    };

    struct RegionList {
        Region* head = nullptr;
        Region* tail = nullptr;
    };

    // Compact sorted address index for O(log N) owner lookup without touching other 4 MiB blocks
    // (avoids thrashing Cortex-A9's 32-entry micro-TLB during free/usable/resize).
    struct IndexEntry {
        Region* region = nullptr;
        size_t bytes = 0;
    };
    static_assert(std::is_trivially_copyable<IndexEntry>::value);

    // Lazily caches Backend::available() across consecutive reserve checks within allocate_impl();
    // invalidated after a Backend::acquire() failure, rollback, or nonempty secondary-pool scan.
    struct AvailCache {
        bool valid = false;
        size_t free_bytes = 0;

        size_t room_above(size_t reserve) {
            if (!valid) {
                free_bytes = Backend::available();
                valid = true;
            }
            return free_bytes > reserve ? free_bytes - reserve : 0;
        }

        void invalidate() { valid = false; }
    };

    // Avoid pinning the holes left by short-lived buffers with small, long-lived objects.
    static constexpr size_t buffer_threshold = 16 * 1024;
    RegionList small{};
    RegionList buffers{};
    RegionList large{};
    IndexEntry index_[index_capacity]{};
    size_t index_count_ = 0;
    size_t overflow_count_ = 0;
    std::atomic<size_t> taken{0}, used{0}, peak{0};
    std::atomic<size_t> soft_reserve_{user_reserve};
    std::atomic<size_t> hard_reserve_{emergency_reserve};

    static uintptr_t round_up(uintptr_t n, size_t alignment) {
        return (n + alignment - 1) & ~(alignment - 1);
    }

    static size_t room_above(size_t reserve) {
        const size_t free = Backend::available();
        return free > reserve ? free - reserve : 0;
    }

    RegionList& list_for(RegionKind kind) {
        switch (kind) {
            case RegionKind::Small: return small;
            case RegionKind::Buffers: return buffers;
            case RegionKind::Large: return large;
        }
        return large;
    }

    size_t index_lower_bound(uintptr_t addr) const {
        size_t lo = 0, hi = index_count_;
        while (lo < hi) {
            const size_t mid = lo + (hi - lo) / 2;
            if (uintptr_t(index_[mid].region) < addr) lo = mid + 1;
            else hi = mid;
        }
        return lo;
    }

    void index_insert(Region* r) {
        if (index_count_ >= index_capacity) {
            r->indexed = false;
            ++overflow_count_;
            return;
        }
        const size_t pos = index_lower_bound(uintptr_t(r));
        if (pos < index_count_) {
            std::memmove(&index_[pos + 1], &index_[pos], (index_count_ - pos) * sizeof(IndexEntry));
        }
        index_[pos] = IndexEntry{r, r->bytes};
        ++index_count_;
        r->indexed = true;
    }

    void index_remove(Region* r) {
        if (!r->indexed) {
            --overflow_count_;
            return;
        }
        const size_t pos = index_lower_bound(uintptr_t(r));
        if (pos < index_count_ && index_[pos].region == r) {
            if (pos + 1 < index_count_) {
                std::memmove(&index_[pos], &index_[pos + 1], (index_count_ - pos - 1) * sizeof(IndexEntry));
            }
            --index_count_;
        }
        r->indexed = false;
    }

    static Region* find_in_list(Region* head, uintptr_t addr) {
        for (Region* r = head; r; r = r->next) {
            if (addr - uintptr_t(r) < r->bytes) return r;
        }
        return nullptr;
    }

    Region* find_region(const void* ptr) const {
        const uintptr_t addr = uintptr_t(ptr);
        size_t lo = 0, hi = index_count_;
        while (lo < hi) {
            const size_t mid = lo + (hi - lo) / 2;
            if (uintptr_t(index_[mid].region) <= addr) lo = mid + 1;
            else hi = mid;
        }
        if (lo > 0) {
            const IndexEntry& e = index_[lo - 1];
            if (addr - uintptr_t(e.region) < e.bytes) return e.region;
        }
        if (overflow_count_) {
            if (Region* r = find_in_list(small.head, addr)) return r;
            if (Region* r = find_in_list(buffers.head, addr)) return r;
            if (Region* r = find_in_list(large.head, addr)) return r;
        }
        return nullptr;
    }

    Region* acquire(size_t bytes, RegionKind kind, bool append_tail, size_t reserve, AvailCache& avail) {
        if (bytes > avail.room_above(reserve)) return nullptr;
        int uid;
        void* base = Backend::acquire(bytes, uid);
        if (!base) {
            avail.invalidate();
            return nullptr;
        }
        Region* r = new (base) Region{nullptr, nullptr, bytes, uid, nullptr, SIZE_MAX, kind, false};
        RegionList& list = list_for(kind);
        if (append_tail) {
            r->prev = list.tail;
            if (list.tail) list.tail->next = r;
            else list.head = r;
            list.tail = r;
        } else {
            r->next = list.head;
            if (list.head) list.head->prev = r;
            else list.tail = r;
            list.head = r;
        }
        index_insert(r);
        const size_t total = committed() + bytes;
        taken.store(total, std::memory_order_relaxed);
        if (total > high_water()) peak.store(total, std::memory_order_relaxed);
        return r;
    }

    ReleasedBlock detach(Region* r) {
        const int uid = r->uid;
        const size_t bytes = r->bytes;
        index_remove(r);
        RegionList& list = list_for(r->kind);
        if (r->prev) r->prev->next = r->next;
        else list.head = r->next;
        if (r->next) r->next->prev = r->prev;
        else list.tail = r->prev;
        r->prev = nullptr;
        r->next = nullptr;
        taken.store(committed() - bytes, std::memory_order_relaxed);
        return ReleasedBlock{uid, r};
    }

    static size_t capacity(const Region* r, void* ptr) {
        return r->pool ? tlsf_block_size(ptr) : r->bytes - (uintptr_t(ptr) - uintptr_t(r));
    }

    static size_t adjust_pool_bytes(size_t bytes, size_t overhead) {
        // Keep following blocks naturally aligned too, avoiding a leading split on every other malloc.
        return round_up(bytes + overhead, alignof(std::max_align_t)) - overhead;
    }

    void* try_pool_adjusted(Region* r, size_t adj, size_t alignment, size_t overhead) {
        void* ptr = tlsf_memalign(r->pool, alignment, adj);
        if (ptr) used.store(live() + tlsf_block_size(ptr) + overhead, std::memory_order_relaxed);
        return ptr;
    }

    // Scan pools oldest-first without moving the matched pool to the front so long-lived
    // allocations pack into already-pinned older pools and temporary spike pools at the tail can
    // drain to zero and return to the kernel. Full pools are skipped via min_failed without
    // touching TLSF metadata; min_failed is only tightened on default-aligned misses and reset on free().
    void* try_pools(Region* pools, size_t bytes, size_t alignment) {
        if (!pools) return nullptr;
        const size_t overhead = tlsf_alloc_overhead();
        const size_t adj = adjust_pool_bytes(bytes, overhead);
        for (Region* r = pools; r; r = r->next) {
            if (adj >= r->min_failed) continue;
            if (void* ptr = try_pool_adjusted(r, adj, alignment, overhead)) return ptr;
            if (alignment == alignof(std::max_align_t) && adj < r->min_failed) r->min_failed = adj;
        }
        return nullptr;
    }

    void* acquire_pool_and_alloc(
            RegionKind kind, size_t bytes, size_t alignment, size_t reserve, bool prefer_full, AvailCache& avail) {
        // A fragmented or nearly exhausted partition may only have space for a smaller pool.
        const size_t minimum = round_up(bytes + bytes / 16 + 64 * 1024, page);
        size_t target = pool_bytes;
        if (!prefer_full) {
            target = minimum > emergency_pool_bytes ? minimum : emergency_pool_bytes;
            if (target > pool_bytes) target = pool_bytes;
        }
        // Append new pools at the tail (FIFO / oldest-first) so transient spike pools stay behind
        // older pinned pools and release back to the kernel once the spike ends.
        Region* r = acquire(target, kind, /*append_tail=*/true, reserve, avail);
        if (!r && minimum < target) r = acquire(minimum, kind, /*append_tail=*/true, reserve, avail);
        if (!r) return nullptr;
        r->pool = tlsf_create_with_pool(r + 1, r->bytes - sizeof(Region));
        if (r->pool) {
            const size_t overhead = tlsf_alloc_overhead();
            const size_t adj = adjust_pool_bytes(bytes, overhead);
            if (void* ptr = try_pool_adjusted(r, adj, alignment, overhead)) return ptr;
        }
        ReleasedBlock rel = detach(r);
        Backend::release(rel.uid, rel.base);
        avail.invalidate();
        return nullptr;
    }

    void* acquire_large(size_t bytes, size_t alignment, size_t reserve, AvailCache& avail) {
        const size_t padding = alignment <= page ? round_up(sizeof(Region), alignment) : alignment;
        Region* r = acquire(round_up(bytes + padding, page), RegionKind::Large, /*append_tail=*/false, reserve, avail);
        if (!r) return nullptr;
        used.store(live() + r->bytes, std::memory_order_relaxed);
        return reinterpret_cast<void*>(round_up(uintptr_t(r + 1), alignment));
    }

    void* allocate_impl(size_t bytes, size_t alignment, bool allow_emergency) {
        if (!alignment || (alignment & (alignment - 1))) return nullptr;
        if (alignment < alignof(std::max_align_t)) alignment = alignof(std::max_align_t);
        if (!bytes) bytes = 1;
        // More than the entire physical RAM. Also bounds all padding and TLSF bin arithmetic on ARM.
        if (bytes > 512 * MiB || alignment > 512 * MiB) return nullptr;

        const bool pool_eligible = bytes < pool_bytes && alignment <= page;
        const bool pool_growable = bytes < pool_bytes / 2 && alignment <= page;
        const RegionKind primary_kind = bytes < buffer_threshold ? RegionKind::Small : RegionKind::Buffers;
        const RegionKind secondary_kind = bytes < buffer_threshold ? RegionKind::Buffers : RegionKind::Small;
        RegionList& primary = list_for(primary_kind);
        RegionList& secondary = list_for(secondary_kind);

        // 1. Reuse existing pools in the matching size class first — including requests in
        //    [pool_bytes / 2, pool_bytes) so large buffers don't bypass idle TLSF pool space.
        if (pool_eligible) {
            if (void* ptr = try_pools(primary.head, bytes, alignment)) return ptr;
        }

        const size_t soft = soft_reserve();
        const size_t hard = hard_reserve();
        AvailCache avail;

        // 2. Normal kernel growth preserving soft_reserve.
        if (pool_growable) {
            if (void* ptr = acquire_pool_and_alloc(primary_kind, bytes, alignment, soft, true, avail)) return ptr;
        }
        if (void* ptr = acquire_large(bytes, alignment, soft, avail)) return ptr;

        // 3. Before dipping below soft_reserve, reuse idle space in the other pool class.
        if (pool_eligible && secondary.head) {
            if (void* ptr = try_pools(secondary.head, bytes, alignment)) return ptr;
            // Refresh before emergency growth in case concurrent kernel allocations ran during the scan.
            avail.invalidate();
        }

        // 4. Emergency kernel fallback down to hard_reserve so mandatory allocations don't OOM
        //    while tens of MiB of kernel user RAM remain free. Soft-capped callers stop before
        //    here so they can never consume a single byte below soft_reserve.
        if (allow_emergency && hard < soft) {
            if (pool_growable) {
                if (void* ptr = acquire_pool_and_alloc(primary_kind, bytes, alignment, hard, false, avail)) return ptr;
            }
            if (void* ptr = acquire_large(bytes, alignment, hard, avail)) return ptr;
        }
        return nullptr;
    }

    ReleasedBlock free_detached_in(Region* r, void* ptr) {
        if (!r) return {};
        if (r->pool) {
            used.store(live() - tlsf_block_size(ptr) - tlsf_alloc_overhead(), std::memory_order_relaxed);
            tlsf_free(r->pool, ptr);
            if (!tlsf_used_size(r->pool)) return detach(r);
            r->min_failed = SIZE_MAX;
            return {};
        }
        used.store(live() - r->bytes, std::memory_order_relaxed);
        return detach(r);
    }

public:
    constexpr Heap() = default;

    // Readers include the OOM handler, which cannot take the allocator lock. Counters are
    // individually accurate, but an allocation can take place between two reads.
    static_assert(std::atomic<size_t>::is_always_lock_free);
    size_t committed() const { return taken.load(std::memory_order_relaxed); }
    size_t live() const { return used.load(std::memory_order_relaxed); }
    size_t high_water() const { return peak.load(std::memory_order_relaxed); }
    size_t indexed_regions() const { return index_count_; }
    size_t overflow_regions() const { return overflow_count_; }
    size_t soft_reserve() const { return soft_reserve_.load(std::memory_order_relaxed); }
    size_t hard_reserve() const {
        const size_t soft = soft_reserve();
        const size_t hard = hard_reserve_.load(std::memory_order_relaxed);
        return hard < soft ? hard : soft;
    }
    void set_soft_reserve(size_t bytes) { soft_reserve_.store(bytes, std::memory_order_relaxed); }
    void set_hard_reserve(size_t bytes) { hard_reserve_.store(bytes, std::memory_order_relaxed); }

    size_t growth_room() const { return room_above(soft_reserve()); }
    size_t emergency_growth_room() const { return room_above(hard_reserve()); }

    // Conservative estimate of idle space inside already-committed TLSF pools that pool-eligible
    // allocations can reuse without requesting new kernel blocks. Large non-pooled regions add
    // equally to committed() and live(), so committed() - live() comes solely from TLSF pools
    // (idle blocks plus small per-pool metadata); discount by 25% for metadata and fragmentation.
    size_t reusable_pool_bytes() const {
        const size_t c = committed();
        const size_t l = live();
        const size_t idle = c > l ? c - l : 0;
        return (idle / 4) * 3;
    }

    // Optional work spends a budget of live bytes and can reuse idle TLSF pool space in addition
    // to kernel growth above soft_reserve. Once kernel free RAM drops to or below soft_reserve
    // (growth_room() == 0), report 0 so optional caches back off and evict rather than risking
    // non-poolable or fragmented allocations falling through into the emergency reserve.
    size_t headroom(size_t budget) const {
        const size_t current = live();
        if (current >= budget) return 0;
        const size_t growth = growth_room();
        if (growth == 0) return 0;
        const size_t budget_room = budget - current;
        const size_t reusable = reusable_pool_bytes();
        const size_t room = growth > SIZE_MAX - reusable ? SIZE_MAX : growth + reusable;
        return room < budget_room ? room : budget_room;
    }

    // Headroom for optional callers whose allocations go through allocate_soft(): because
    // allocate_soft() never dips below soft_reserve, these callers can still safely reuse idle
    // TLSF pool space when kernel free RAM is at or below soft_reserve, backing off only once
    // live() reaches budget or kernel free RAM hits hard_reserve.
    size_t soft_headroom(size_t budget) const {
        const size_t current = live();
        if (current >= budget) return 0;
        const size_t free = Backend::available();
        const size_t soft = soft_reserve();
        const size_t raw_hard = hard_reserve_.load(std::memory_order_relaxed);
        const size_t hard = raw_hard < soft ? raw_hard : soft;
        if (free <= hard) return 0;
        const size_t budget_room = budget - current;
        const size_t growth = free > soft ? free - soft : 0;
        const size_t reusable = reusable_pool_bytes();
        const size_t room = growth > SIZE_MAX - reusable ? SIZE_MAX : growth + reusable;
        return room < budget_room ? room : budget_room;
    }

    // Caller serializes all operations below with newlib's malloc lock.
    void* allocate(size_t bytes, size_t alignment = alignof(std::max_align_t)) {
        return allocate_impl(bytes, alignment, /*allow_emergency=*/true);
    }

    // Soft-reserve-capped allocation: reuses already-committed TLSF pools and grows only above
    // soft_reserve, never touching the emergency reserve below soft_reserve. Freed with free().
    void* allocate_soft(size_t bytes, size_t alignment = alignof(std::max_align_t)) {
        return allocate_impl(bytes, alignment, /*allow_emergency=*/false);
    }

    void* calloc(size_t n, size_t bytes) {
        if (n && bytes > SIZE_MAX / n) return nullptr;
        void* ptr = allocate(n * bytes);
        if (ptr) std::memset(ptr, 0, n * bytes);
        return ptr;
    }

    size_t usable(void* ptr) {
        if (!ptr) return 0;
        Region* r = find_region(ptr);
        return r ? capacity(r, ptr) : 0;
    }

    // Unlinks and accounts for any newly-empty region without calling Backend::release(), allowing
    // callers to issue the kernel free syscall after dropping the allocator lock.
    ReleasedBlock free_detached(void* ptr) {
        if (!ptr) return {};
        return free_detached_in(find_region(ptr), ptr);
    }

    void free(void* ptr) {
        if (ReleasedBlock rel = free_detached(ptr)) Backend::release(rel.uid, rel.base);
    }

    void* resize_detached(void* ptr, size_t bytes, ReleasedBlock& released) {
        released = {};
        if (!ptr) return allocate(bytes);
        if (!bytes) {
            released = free_detached(ptr);
            return nullptr;
        }
        Region* r = find_region(ptr);
        if (!r) return nullptr;
        const size_t old = capacity(r, ptr);
        if (bytes <= old && bytes > old / 2) return ptr;
        // tlsf_realloc can move to a block with only 4-byte alignment on ARM.
        void* next = allocate(bytes);
        if (!next) return bytes <= old ? ptr : nullptr;
        std::memcpy(next, ptr, bytes < old ? bytes : old);
        released = free_detached_in(r, ptr);
        return next;
    }

    void* resize(void* ptr, size_t bytes) {
        ReleasedBlock rel;
        void* next = resize_detached(ptr, bytes, rel);
        if (rel) Backend::release(rel.uid, rel.base);
        return next;
    }

    void shutdown() {
        auto drain = [this](RegionList& list) {
            while (list.head) {
                ReleasedBlock rel = detach(list.head);
                Backend::release(rel.uid, rel.base);
            }
        };
        drain(small);
        drain(buffers);
        drain(large);
        used.store(0, std::memory_order_relaxed);
    }
};
}  // namespace radical::vita
