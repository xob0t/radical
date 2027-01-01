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
    std::unique_ptr<gfx::Buffer> buf;  // null: a released dedicated page, the slot reusable
    size_t size = 0;
    bool dedicated = false;             // one span's own buffer
    std::map<uint32_t, uint32_t> free;  // offset -> bytes, coalesced
};

struct Pending {
    uint64_t fence;  // 0 until the frame's fence is inserted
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
gfx::Device* g_pool_dev = nullptr;
uint64_t g_pool_gen = 1;

void bump_pool_generation() {
    ++g_pool_gen;
    if ((g_pool_gen & 0xffffu) == 0) ++g_pool_gen;  // keep low 16 bits non-zero for Span::gen
}

void reset_pools(gfx::Device* dev) {
    for (int k = 0; k < 2; ++k) {
        g_pools[k].pages.clear();
        g_pools[k].pending.clear();
        g_pools[k].used = 0;
        g_pools[k].spans = 0;
    }
    g_pool_dev = dev;
    bump_pool_generation();
}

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

static int g_fail_next = 0;  // TEST-ONLY, see fail_next_allocs

void fail_next_allocs(int n) { g_fail_next = n; }

uint64_t pool_generation() { return g_pool_gen; }

void reset_for_device_change() { reset_pools(nullptr); }

bool StaticSpan::get(gfx::BufferKind kind, const void* data, size_t size, gfx::Buffer*& out_buf, uint32_t& out_offset) {
    out_buf = nullptr;
    out_offset = 0;
    gfx::Device* cur = device();
    if (!cur) return false;
    if (dev == cur && gen == g_pool_gen && span.valid()) {
        if (gfx::Buffer* b = buffer(kind, span)) {
            out_buf = b;
            out_offset = span.offset;
            return true;
        }
    }
    Span fresh;
    if (!alloc(kind, data, size, fresh)) {
        reset();
        return false;
    }
    gfx::Buffer* b = buffer(kind, fresh);
    if (!b) {
        release(kind, fresh, size);
        reset();
        return false;
    }
    dev = cur;
    gen = g_pool_gen;
    span = fresh;
    out_buf = b;
    out_offset = fresh.offset;
    return true;
}

bool alloc(gfx::BufferKind kind, const void* data, size_t size, Span& out) {
    gfx::Device* dev = device();
    if (!dev || !size) return false;
    if (g_pool_dev != dev) {
        if (g_pool_dev != nullptr || !g_pools[0].pages.empty() || !g_pools[1].pages.empty()) {
            reset_pools(dev);
        } else {
            g_pool_dev = dev;
        }
    }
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
        Page p;
        p.dedicated = want > kDedicated;
        p.size = p.dedicated ? want : kPageSize;
        p.buf = dev->create_buffer(kind, p.size, nullptr, gfx::BufferUsage::Static);
        if (!p.buf) {
            RERROR("render", "geometry pool: no %zu-byte %s buffer", p.size, kind == gfx::BufferKind::Vertex ? "vertex" : "index");
            return false;
        }
        if (p.size > want) p.free.emplace(uint32_t(want), uint32_t(p.size - want));
        // A released dedicated page's slot first, so page numbers stay few.
        for (size_t i = 0; i < pool.pages.size() && page < 0; i++)
            if (!pool.pages[i].buf) page = int(i);
        if (page < 0) {
            if (pool.pages.size() >= 0xffff) return false;
            pool.pages.emplace_back();
            page = int(pool.pages.size()) - 1;
        }
        pool.pages[size_t(page)] = std::move(p);
        off = 0;
    }
    Page& pg = pool.pages[size_t(page)];
    bool failed = g_fail_next > 0;
    if (failed) g_fail_next--;
    if (failed || !dev->write_buffer(pg.buf.get(), off, data, size)) {
        // Never seen by the GPU: back at once (a dedicated page goes away).
        if (pg.dedicated) pg = Page();
        else give_back(pg, off, uint32_t(want));
        return false;
    }
    out.page = uint16_t(page);
    out.offset = off;
    out.gen = uint16_t(g_pool_gen);
    pool.used += want;
    pool.spans++;
    return true;
}

void release(gfx::BufferKind kind, Span s, size_t size) {
    if (!s.valid()) return;
    if (s.gen != 0 && s.gen != uint16_t(g_pool_gen)) return;
    Pool& pool = g_pools[int(kind)];
    if (s.page >= pool.pages.size() || !pool.pages[s.page].buf) return;
    const uint32_t want = uint32_t(round16(size));
    pool.pending.push_back({0, s, want});
    pool.used = pool.used >= want ? pool.used - want : 0;
    if (pool.spans > 0) pool.spans--;
}

gfx::Buffer* buffer(gfx::BufferKind kind, uint16_t page) {
    Pool& pool = g_pools[int(kind)];
    return page < pool.pages.size() ? pool.pages[page].buf.get() : nullptr;
}

gfx::Buffer* buffer(gfx::BufferKind kind, Span s) {
    if (!s.valid()) return nullptr;
    if (s.gen != 0 && s.gen != uint16_t(g_pool_gen)) return nullptr;
    return buffer(kind, s.page);
}

void end_frame(int frame) {
    (void)frame;
    gfx::Device* dev = g_pool_dev ? g_pool_dev : gfx::existing_device();
    if (!dev) return;
    bool any = !g_pools[0].pending.empty() || !g_pools[1].pending.empty();
    if (!any) return;
    // Spans released this frame wait for a fence after every draw submitted so far.
    uint64_t fence = 0;
    for (int k = 0; k < 2; k++)
        for (Pending& p : g_pools[k].pending)
            if (!p.fence) {
                if (!fence) fence = dev->insert_fence();
                p.fence = fence;
            }
    for (int k = 0; k < 2; k++) {
        Pool& pool = g_pools[k];
        size_t keep = 0;
        for (size_t i = 0; i < pool.pending.size(); i++) {
            Pending& p = pool.pending[i];
            if (!dev->fence_done(p.fence)) {
                pool.pending[keep++] = p;
                continue;
            }
            if (p.span.page >= pool.pages.size()) continue;
            Page& pg = pool.pages[p.span.page];
            if (pg.dedicated) pg = Page();  // the buffer goes; the slot can be reused
            else give_back(pg, p.span.offset, p.size);
        }
        pool.pending.resize(keep);
    }
}

Stats stats(gfx::BufferKind kind) {
    const Pool& pool = g_pools[int(kind)];
    Stats s;
    for (const Page& p : pool.pages)
        if (p.buf) {
            s.pages++;
            s.capacity += p.size;
        }
    s.used = pool.used;
    s.spans = pool.spans;
    return s;
}

}  // namespace radical::render::geometry
