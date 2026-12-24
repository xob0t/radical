// Native heap for Vita game VPKs. The same allocator runs against fake kernel blocks in the PC test.
// Backend operations and allocator metadata must work before global constructors and without malloc.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>

#include "tlsf.h"

namespace radical::vita {

constexpr size_t MiB = 1u << 20;
constexpr size_t user_reserve = 48 * MiB;       // soft reserve: GC growth, GXM LPDDR, stacks, and cache backoff
constexpr size_t emergency_reserve = 12 * MiB;  // hard OOM floor for mandatory allocations

template<class Backend>
class Heap {
    static constexpr size_t pool_bytes = 4 * MiB;
    static constexpr size_t emergency_pool_bytes = 1 * MiB;
    static constexpr size_t page = 4096;
    // One TLSF per block. Its live-byte count lets us release an empty block even when a newer
    // block is still busy. Large buffers get their own block so small allocations can't pin them
    // when kernel headroom is plentiful, but still reuse idle space in existing pools first.
    struct alignas(std::max_align_t) Region {
        Region* next;
        size_t bytes;
        int uid;
        tlsf_t pool;
        size_t fail_floor;
    };
    // Avoid pinning the holes left by short-lived buffers with small, long-lived objects.
    static constexpr size_t buffer_threshold = 16 * 1024;
    Region* small = nullptr;
    Region* buffers = nullptr;
    Region* large = nullptr;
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

    Region* acquire(size_t bytes, Region*& link, size_t reserve) {
        if (bytes > room_above(reserve)) return nullptr;
        int uid;
        void* base = Backend::acquire(bytes, uid);
        if (!base) return nullptr;
        link = new (base) Region{link, bytes, uid, nullptr, SIZE_MAX};
        const size_t total = committed() + bytes;
        taken.store(total, std::memory_order_relaxed);
        if (total > high_water()) peak.store(total, std::memory_order_relaxed);
        return link;
    }

    void release(Region*& link) {
        Region* r = link;
        link = r->next;
        taken.store(committed() - r->bytes, std::memory_order_relaxed);
        Backend::release(r->uid, r);
    }

    static Region** find(Region** link, const void* ptr) {
        while (*link && uintptr_t(ptr) - uintptr_t(*link) >= (*link)->bytes) link = &(*link)->next;
        return link;
    }

    Region** owner(void* ptr) {
        Region** link = find(&small, ptr);
        if (!*link) link = find(&buffers, ptr);
        if (!*link) link = find(&large, ptr);
        return link;
    }

    static size_t capacity(const Region* r, void* ptr) {
        return r->pool ? tlsf_block_size(ptr) : r->bytes - (uintptr_t(ptr) - uintptr_t(r));
    }

    void* try_pool(Region* r, size_t bytes, size_t alignment) {
        // Keep following blocks naturally aligned too, avoiding a leading split on every other malloc.
        const size_t overhead = tlsf_alloc_overhead();
        bytes = round_up(bytes + overhead, alignof(std::max_align_t)) - overhead;
        if (bytes >= r->fail_floor) return nullptr;
        void* ptr = tlsf_memalign(r->pool, alignment, bytes);
        if (ptr) {
            used.store(live() + tlsf_block_size(ptr) + overhead, std::memory_order_relaxed);
            return ptr;
        }
        // Any request >= bytes (with alignment >= max_align_t) will also fail until a free() in r.
        if (alignment == alignof(std::max_align_t) && bytes < r->fail_floor) r->fail_floor = bytes;
        return nullptr;
    }

    // Scan oldest-first without moving pools to the front: long-lived allocations pack densely
    // into lower/older pools, while transient spikes spill into newer tail pools that can empty
    // to tlsf_used_size == 0 and release back to the kernel once the spike ends.
    void* try_pools(Region* pools, size_t bytes, size_t alignment) {
        for (Region* r = pools; r; r = r->next) {
            if (void* ptr = try_pool(r, bytes, alignment)) return ptr;
        }
        return nullptr;
    }

    void* acquire_pool_and_alloc(Region*& pools, size_t bytes, size_t alignment, size_t reserve, bool prefer_full) {
        // A fragmented or nearly exhausted partition may only have space for a smaller pool.
        const size_t minimum = round_up(bytes + bytes / 16 + 64 * 1024, page);
        size_t target = pool_bytes;
        if (!prefer_full) {
            target = minimum > emergency_pool_bytes ? minimum : emergency_pool_bytes;
            if (target > pool_bytes) target = pool_bytes;
        }
        Region** tail = &pools;
        while (*tail) tail = &(*tail)->next;
        Region* r = acquire(target, *tail, reserve);
        if (!r && minimum < target) r = acquire(minimum, *tail, reserve);
        if (!r) return nullptr;
        r->pool = tlsf_create_with_pool(r + 1, r->bytes - sizeof(Region));
        if (r->pool)
            if (void* ptr = try_pool(r, bytes, alignment)) return ptr;
        release(*tail);
        return nullptr;
    }

    void* acquire_large(size_t bytes, size_t alignment, size_t reserve) {
        const size_t padding = alignment <= page ? round_up(sizeof(Region), alignment) : alignment;
        Region* r = acquire(round_up(bytes + padding, page), large, reserve);
        if (!r) return nullptr;
        used.store(live() + r->bytes, std::memory_order_relaxed);
        return reinterpret_cast<void*>(round_up(uintptr_t(r + 1), alignment));
    }

public:
    // Readers include the OOM handler, which cannot take the allocator lock. Counters are
    // individually accurate, but an allocation can take place between two reads.
    static_assert(std::atomic<size_t>::is_always_lock_free);
    size_t committed() const { return taken.load(std::memory_order_relaxed); }
    size_t live() const { return used.load(std::memory_order_relaxed); }
    size_t high_water() const { return peak.load(std::memory_order_relaxed); }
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
    // to kernel growth above soft_reserve. When kernel free RAM drops to or below soft_reserve
    // (growth == 0) while still above hard_reserve, expose already-committed reusable TLSF pool
    // space capped by emergency kernel headroom (free - hard_reserve): this avoids a cliff to 0
    // after transient spikes while tapering smoothly to 0 at hard_reserve so fragmented or
    // non-poolable spills can never exhaust the hard OOM floor, and returns 0 when no reusable
    // pool space exists or kernel free is at or below hard_reserve.
    size_t headroom(size_t budget) const {
        const size_t current = live();
        if (current >= budget) return 0;
        const size_t soft = soft_reserve();
        const size_t raw_hard = hard_reserve_.load(std::memory_order_relaxed);
        const size_t hard = raw_hard < soft ? raw_hard : soft;
        const size_t free = Backend::available();
        const size_t emerg = free > hard ? free - hard : 0;
        if (emerg == 0) return 0;
        const size_t growth = free > soft ? free - soft : 0;
        const size_t reusable = reusable_pool_bytes();
        size_t room;
        if (growth > 0) {
            room = growth > SIZE_MAX - reusable ? SIZE_MAX : growth + reusable;
        } else {
            room = reusable < emerg ? reusable : emerg;
        }
        const size_t budget_room = budget - current;
        return room < budget_room ? room : budget_room;
    }

    // Caller serializes all operations below with newlib's malloc lock.
    void* allocate(size_t bytes, size_t alignment = alignof(std::max_align_t)) {
        if (!alignment || (alignment & (alignment - 1))) return nullptr;
        if (alignment < alignof(std::max_align_t)) alignment = alignof(std::max_align_t);
        if (!bytes) bytes = 1;
        // More than the entire physical RAM. Also bounds all padding and TLSF bin arithmetic on ARM.
        if (bytes > 512 * MiB || alignment > 512 * MiB) return nullptr;

        const bool pool_eligible = bytes < pool_bytes && alignment <= page;
        const bool pool_growable = bytes < pool_bytes / 2 && alignment <= page;
        Region*& primary = bytes < buffer_threshold ? small : buffers;
        Region*& secondary = bytes < buffer_threshold ? buffers : small;

        // 1. Reuse existing pools in the matching size class first — including requests in
        //    [pool_bytes / 2, pool_bytes) so large buffers don't bypass idle TLSF pool space.
        if (pool_eligible) {
            if (void* ptr = try_pools(primary, bytes, alignment)) return ptr;
        }

        const size_t soft = soft_reserve();
        const size_t hard = hard_reserve();

        // 2. Normal kernel growth preserving soft_reserve.
        if (pool_growable) {
            if (void* ptr = acquire_pool_and_alloc(primary, bytes, alignment, soft, true)) return ptr;
        }
        if (void* ptr = acquire_large(bytes, alignment, soft)) return ptr;

        // 3. Before dipping below soft_reserve, reuse idle space in the other pool class.
        if (pool_eligible) {
            if (void* ptr = try_pools(secondary, bytes, alignment)) return ptr;
        }

        // 4. Emergency kernel fallback down to hard_reserve so mandatory allocations don't OOM
        //    while tens of MiB of kernel user RAM remain free.
        if (hard < soft) {
            if (pool_growable) {
                if (void* ptr = acquire_pool_and_alloc(primary, bytes, alignment, hard, false)) return ptr;
            }
            if (void* ptr = acquire_large(bytes, alignment, hard)) return ptr;
        }
        return nullptr;
    }

    void* calloc(size_t n, size_t bytes) {
        if (n && bytes > SIZE_MAX / n) return nullptr;
        void* ptr = allocate(n * bytes);
        if (ptr) std::memset(ptr, 0, n * bytes);
        return ptr;
    }

    size_t usable(void* ptr) {
        if (!ptr) return 0;
        return capacity(*owner(ptr), ptr);
    }

    void free(void* ptr) {
        if (!ptr) return;
        Region** link = owner(ptr);
        Region* r = *link;
        if (r->pool) {
            used.store(live() - tlsf_block_size(ptr) - tlsf_alloc_overhead(), std::memory_order_relaxed);
            tlsf_free(r->pool, ptr);
            if (!tlsf_used_size(r->pool)) {
                release(*link);
            } else {
                r->fail_floor = SIZE_MAX;
            }
        } else {
            used.store(live() - r->bytes, std::memory_order_relaxed);
            release(*link);
        }
    }

    void* resize(void* ptr, size_t bytes) {
        if (!ptr) return allocate(bytes);
        if (!bytes) {
            free(ptr);
            return nullptr;
        }
        const size_t old = usable(ptr);
        if (bytes <= old && bytes > old / 2) return ptr;
        // tlsf_realloc can move to a block with only 4-byte alignment on ARM.
        void* next = allocate(bytes);
        if (!next) return bytes <= old ? ptr : nullptr;
        std::memcpy(next, ptr, bytes < old ? bytes : old);
        free(ptr);
        return next;
    }

    void shutdown() {
        while (small) release(small);
        while (buffers) release(buffers);
        while (large) release(large);
        used.store(0, std::memory_order_relaxed);
    }
};
}  // namespace radical::vita
