#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>

namespace radical::gfx::gxm {

// Vita applications have three CPU cores. Ignore malformed run.txt overrides.
constexpr unsigned kMaxShaderWorkers = 3;

inline unsigned shader_worker_count(const char* setting, unsigned jobs) {
    unsigned count = kMaxShaderWorkers;
    if (setting && setting[0] && !setting[1]) {
        const unsigned requested = unsigned(setting[0] - '0');
        if (requested >= 1 && requested <= kMaxShaderWorkers) count = requested;
    }
    return jobs < count ? jobs : count;
}

// SceShaccCg allocates many short-lived objects. Keep freed blocks on the compiling thread
// so compilers don't contend for newlib's process-wide malloc lock on every allocation.
// Only blocks the compiler has returned belong to a cache. A live allocation can be freed
// by any thread, even after the allocating worker exits.
class CompilerScratch {
    struct alignas(std::max_align_t) Block {
        Block* next;
        unsigned bin;
    };

    static constexpr unsigned bins = 14;  // powers of two from 16 bytes through 128 KiB
    static constexpr unsigned limit = 2u << 20;
    static inline thread_local CompilerScratch* current = nullptr;
    CompilerScratch* previous = current;
    Block* head[bins]{};
    unsigned held = 0;

public:
    CompilerScratch() { current = this; }
    CompilerScratch(const CompilerScratch&) = delete;
    CompilerScratch& operator=(const CompilerScratch&) = delete;
    ~CompilerScratch() {
        current = previous;
        for (Block* b : head) {
            while (b) {
                Block* next = b->next;
                std::free(b);
                b = next;
            }
        }
    }

    // The module uses these callbacks for its whole lifetime. Outside first-launch workers
    // (or above the largest bin), allocate exactly the requested payload and bypass caching.
    static void* allocate(unsigned n) {
        if (n > SIZE_MAX - sizeof(Block)) return nullptr;
        auto* cache = current;
        unsigned bin = bins;
        if (cache && n <= (16u << (bins - 1))) {
            // ceil(log2(n)) - 4, clamped to the smallest bin.
            bin = n <= 16 ? 0 : 32 - __builtin_clz(n - 1) - 4;
            n = 16u << bin;
            if (auto* b = cache->head[bin]) {
                cache->head[bin] = b->next;
                cache->held -= n;
                return b + 1;
            }
        }
        void* mem = std::malloc(sizeof(Block) + n);
        if (!mem) return nullptr;
        auto* b = new (mem) Block{nullptr, bin};
        return b + 1;
    }

    static void release(void* p) {
        if (!p) return;
        auto* b = static_cast<Block*>(p) - 1;
        auto* cache = current;
        if (cache && b->bin < bins && cache->held + (16u << b->bin) <= limit) {
            b->next = cache->head[b->bin];
            cache->head[b->bin] = b;
            cache->held += 16u << b->bin;
        } else {
            std::free(b);
        }
    }
};

}  // namespace radical::gfx::gxm
