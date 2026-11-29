#include "render/geometry_pool.h"

#include <map>
#include <memory>
#include <vector>

#include "core/log.h"
#include "render/renderer.h"

namespace radical::render::geometry {

namespace {

constexpr size_t kPageSize = size_t(1) << 20;     // 1 MiB per shared buffer
constexpr size_t kDedicated = kPageSize / 4;      // spans this big get a buffer of their own

size_t round16(size_t n) { return (n + 15) & ~size_t(15); }

struct Page {
    std::unique_ptr<gfx::Buffer> buf;
    size_t size = 0;
    std::map<uint32_t, uint32_t> free;  // offset -> bytes, coalesced
};

struct Pending {
    int frame;
    Span span;
    uint32_t size;
};

struct Pool {
    std::vector<Page> pages;
    std::vector<Pending> pending;
    size_t used = 0, spans = 0;
};

// Never destroyed: the device outlives every frame, and exit needs no cleanup.
Pool* const g_pools = new Pool[2];

void give_back(Page& p, uint32_t off, uint32_t size) {
    auto next = p.free.lower_bound(off);
    if (next != p.free.end() && off + size == next->first) {
        size += next->second;
        next = p.free.erase(next);
    }
    if (next != p.free.begin()) {
        auto prev = std::prev(next);
        if (prev->first + prev->second == off) {
            prev->second += size;
            return;
        }
    }
    p.free.emplace(off, size);
}

}  // namespace

bool alloc(gfx::BufferKind kind, const void* data, size_t size, Span& out) {
    gfx::Device* dev = device();
    if (!dev || !size) return false;
    Pool& pool = g_pools[int(kind)];
    size_t want = round16(size);
    int page = -1;
    uint32_t off = 0;
    if (want <= kDedicated) {
        for (size_t i = 0; i < pool.pages.size() && page < 0; i++) {
            Page& p = pool.pages[i];
            for (auto it = p.free.begin(); it != p.free.end(); ++it) {
                if (it->second < want) continue;
                off = it->first;
                uint32_t rest = it->second - uint32_t(want);
                p.free.erase(it);
                if (rest) p.free.emplace(off + uint32_t(want), rest);
                page = int(i);
                break;
            }
        }
    }
    if (page < 0) {
        if (pool.pages.size() >= 0xffff) return false;
        Page p;
        p.size = want <= kDedicated ? kPageSize : want;
        p.buf = dev->create_buffer(kind, p.size, nullptr, gfx::BufferUsage::Static);
        if (!p.buf) {
            RERROR("render", "geometry pool: no %zu-byte %s buffer", p.size, kind == gfx::BufferKind::Vertex ? "vertex" : "index");
            return false;
        }
        if (p.size > want) p.free.emplace(uint32_t(want), uint32_t(p.size - want));
        pool.pages.push_back(std::move(p));
        page = int(pool.pages.size()) - 1;
        off = 0;
    }
    dev->write_buffer(pool.pages[size_t(page)].buf.get(), off, data, size);
    out.page = uint16_t(page);
    out.offset = off;
    pool.used += want;
    pool.spans++;
    return true;
}

void release(gfx::BufferKind kind, Span s, size_t size) {
    if (!s.valid()) return;
    Pool& pool = g_pools[int(kind)];
    pool.pending.push_back({frame_number(), s, uint32_t(round16(size))});
    pool.used -= round16(size);
    pool.spans--;
}

gfx::Buffer* buffer(gfx::BufferKind kind, uint16_t page) {
    Pool& pool = g_pools[int(kind)];
    return page < pool.pages.size() ? pool.pages[page].buf.get() : nullptr;
}

void end_frame(int frame) {
    for (int k = 0; k < 2; k++) {
        Pool& pool = g_pools[k];
        size_t keep = 0;
        for (size_t i = 0; i < pool.pending.size(); i++) {
            Pending& p = pool.pending[i];
            if (frame - p.frame >= gfx::kFramesInFlight) give_back(pool.pages[p.span.page], p.span.offset, p.size);
            else pool.pending[keep++] = p;
        }
        pool.pending.resize(keep);
    }
}

Stats stats(gfx::BufferKind kind) {
    const Pool& pool = g_pools[int(kind)];
    Stats s;
    s.pages = pool.pages.size();
    for (const Page& p : pool.pages) s.capacity += p.size;
    s.used = pool.used;
    s.spans = pool.spans;
    return s;
}

}  // namespace radical::render::geometry
