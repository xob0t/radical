// Native heap accounting for the stats log: what a set of allocations costs on the heap.
#pragma once

#include <cstddef>

namespace radical {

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
    void add(const HeapBytes& o) {
        requested += o.requested;
        blocks += o.blocks;
        cost += o.cost;
    }
};

}  // namespace radical
