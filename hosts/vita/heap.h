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
constexpr size_t user_reserve = 48 * MiB;  // GC growth, GXM LPDDR blocks and thread stacks

template<class Backend>
class Heap {
    static constexpr size_t pool_bytes = 4 * MiB;
    static constexpr size_t page = 4096;
    // One TLSF per block. Its live-byte count lets us release an empty block even when a newer
    // block is still busy. Large buffers get their own block so small allocations can't pin them.
    struct alignas(std::max_align_t) Region {
        Region* next;
        size_t bytes;
        int uid;
        tlsf_t pool;
    };
    // Avoid pinning the holes left by short-lived buffers with small, long-lived objects.
    static constexpr size_t buffer_threshold = 16 * 1024;
    Region* small = nullptr;
    Region* buffers = nullptr;
    Region* large = nullptr;
    std::atomic<size_t> taken{0}, used{0}, peak{0};

    static uintptr_t round_up(uintptr_t n, size_t alignment) {
        return (n + alignment - 1) & ~(alignment - 1);
    }

    Region* acquire(size_t bytes, Region*& list) {
        if (bytes > growth_room()) return nullptr;
        int uid;
        void* base = Backend::acquire(bytes, uid);
        if (!base) return nullptr;
        list = new (base) Region{list, bytes, uid, nullptr};
        const size_t total = committed() + bytes;
        taken.store(total, std::memory_order_relaxed);
        if (total > high_water()) peak.store(total, std::memory_order_relaxed);
        return list;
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
        void* ptr = tlsf_memalign(r->pool, alignment, bytes);
        if (ptr) used.store(live() + tlsf_block_size(ptr) + overhead, std::memory_order_relaxed);
        return ptr;
    }

public:
    // Readers include the OOM handler, which cannot take the allocator lock. Counters are
    // individually accurate, but an allocation can take place between two reads.
    static_assert(std::atomic<size_t>::is_always_lock_free);
    size_t committed() const { return taken.load(std::memory_order_relaxed); }
    size_t live() const { return used.load(std::memory_order_relaxed); }
    size_t high_water() const { return peak.load(std::memory_order_relaxed); }

    static size_t growth_room() {
        const size_t free = Backend::available();
        return free > user_reserve ? free - user_reserve : 0;
    }

    // Optional work spends a budget of live bytes. Charging whole pools here prevents the
    // serialized-file cache from growing even when most of the heap is reusable. The kernel
    // limit still assumes the entire request will need a fresh block.
    size_t headroom(size_t budget) const {
        const size_t current = live();
        if (current >= budget) return 0;
        const size_t room = growth_room();
        return room < budget - current ? room : budget - current;
    }

    // Caller serializes all operations below with newlib's malloc lock.
    void* allocate(size_t bytes, size_t alignment = alignof(std::max_align_t)) {
        if (!alignment || (alignment & (alignment - 1))) return nullptr;
        if (alignment < alignof(std::max_align_t)) alignment = alignof(std::max_align_t);
        if (!bytes) bytes = 1;
        // More than the entire physical RAM. Also bounds all padding and TLSF bin arithmetic on ARM.
        if (bytes > 512 * MiB || alignment > 512 * MiB) return nullptr;
        if (bytes < pool_bytes / 2 && alignment <= page) {
            Region*& pools = bytes < buffer_threshold ? small : buffers;
            for (Region** link = &pools; *link; link = &(*link)->next) {
                Region* r = *link;
                if (void* ptr = try_pool(r, bytes, alignment)) {
                    // Keep the active pool first for the common allocate/free pair.
                    *link = r->next;
                    r->next = pools;
                    pools = r;
                    return ptr;
                }
            }
            // A fragmented or nearly exhausted partition may only have space for a smaller pool.
            const size_t minimum = round_up(bytes + bytes / 16 + 64 * 1024, page);
            Region* r = acquire(pool_bytes, pools);
            if (!r) r = acquire(minimum, pools);
            if (r) {
                r->pool = tlsf_create_with_pool(r + 1, r->bytes - sizeof(Region));
                if (r->pool)
                    if (void* ptr = try_pool(r, bytes, alignment)) return ptr;
                release(pools);
            }
        }
        const size_t padding = alignment <= page ? round_up(sizeof(Region), alignment) : alignment;
        Region* r = acquire(round_up(bytes + padding, page), large);
        if (!r) return nullptr;
        used.store(live() + r->bytes, std::memory_order_relaxed);
        return reinterpret_cast<void*>(round_up(uintptr_t(r + 1), alignment));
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
            if (!tlsf_used_size(r->pool)) release(*link);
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
