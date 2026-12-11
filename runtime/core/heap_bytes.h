// Native heap accounting for the stats log: what a set of allocations costs on the heap.
#pragma once

#include <cstddef>
#include <string>

namespace radical {

// Heap bytes of a std::string's characters (none while they fit in the string's inline SSO buffer).
inline size_t string_heap_bytes(const std::string& s) { return s.capacity() > 15 ? s.capacity() + 1 : 0; }

struct HeapBytes {
    size_t requested = 0;  // bytes asked for
    size_t blocks = 0;     // heap blocks
    size_t cost = 0;       // estimated bytes the heap spends on them, headers and rounding included

    // One heap block of n bytes (nothing for n == 0). The cost model is the process heap's on
    // Windows 11 x64 (LFH): an 8-byte header and 16-byte granules, round_up(n + 8, 16). Measured
    // with 200,000 blocks per size from 16 to 1024 bytes, the private bytes per block were that
    // plus 2 to 7 percent of LFH bookkeeping.
    void add(size_t n) {
        if (!n) return;
        requested += n;
        blocks++;
        cost += (n + 8 + 15) & ~size_t(15);
    }
    void add_repeated(size_t count, size_t n) {
        if (!count || !n) return;
        requested += count * n;
        blocks += count;
        cost += count * ((n + 8 + 15) & ~size_t(15));
    }
    void add(const HeapBytes& o) {
        requested += o.requested;
        blocks += o.blocks;
        cost += o.cost;
    }
};

// A std::vector's buffer (its capacity, not its size).
template <class V>
HeapBytes vector_heap_bytes(const V& v) {
    HeapBytes h;
    h.add(v.capacity() * sizeof(typename V::value_type));
    return h;
}

// A node-based hash container (std::unordered_map / unordered_set): a block per element (the next pointer, the
// element and, where the library caches it, its hash) and the bucket array.
template <class C>
HeapBytes unordered_heap_bytes(const C& c) {
    HeapBytes h;
    h.add_repeated(c.size(), sizeof(void*) + sizeof(size_t) + sizeof(typename C::value_type));
    if (c.bucket_count() > 1) h.add(c.bucket_count() * sizeof(void*));
    return h;
}

}  // namespace radical
