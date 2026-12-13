// Texture packs (texture_pack.h): stand-ins, mapping, page residency.
#include "render/texture_pack.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <new>
#include <thread>
#include <unordered_map>

#include "assets/asset_objects.h"
#include "assets/assets.h"
#include "core/foreground_io.h"
#include "core/log.h"
#include "core/profile.h"
#include "core/sha256.h"
#include "core/xxh3.h"
#include "render/image.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/texture_pack_file.h"
#include "render/texture_pack_preload.h"
#include "scripting/icalls.h"
#include "serialize/serialized_file.h"
#include "core/mutex.h"

namespace radical::render::texture_pack {

namespace {

constexpr int kUV = 4;  // VertexAttribute.TexCoord0
constexpr size_t kMaxManifestBytes = size_t(64) << 20;
// Prepared pages that no draw took in this many frames (a minute at 60 fps) are dropped, so a scene
// the game left doesn't keep their CPU memory. Newer groups' pages replace them before that.
constexpr uint64_t kPreloadStaleFrames = 3600;
// Resident and prepared pages unused for at least this many frames (2 s at 60 fps) don't consume
// headroom for a newer scene's preloading: they stay cached until displaced or stale, while letting
// new scenes preload cleanly even after the LRU cache warms up across multiple levels.
constexpr uint64_t kActiveHeadroomFrames = 120;
// Buffers the preloader keeps for reuse are freed after this many frames unused (5 s at 60 fps): long
// enough for a scene's burst of loads, short enough not to hold the C heap after it.
constexpr uint64_t kPreloadPoolFrames = 300;

// Pages in slower memory (OpenOptions::slow_memory_bytes) not drawn from for this many frames go at the frame's end
// (5 s at 60 fps): that memory is the CPU heaps' too, so a scene's pages there don't outlive it for long.
constexpr uint64_t kSlowIdleFrames = 300;
// A page or fallback with no memory is tried again at the next frame, then after 2, 4, ... frames while it keeps
// failing, at most this many apart (2 s at 60 fps): each try may evict every page that may go, and a fallback decodes
// its whole source, so trying at every frame took seconds a frame.
constexpr uint64_t kMaxRetryFrames = 128;

// When something with no memory is tried again (kMaxRetryFrames).
struct Retry {
    uint64_t until = 0;   // the first frame (epoch) it is tried again in
    uint32_t streak = 0;  // the failures in a row
    bool waiting(uint64_t epoch) const { return epoch < until; }
    void failed(uint64_t epoch) {
        if (streak < 31) streak++;
        until = epoch + std::min<uint64_t>(uint64_t(1) << (streak - 1), kMaxRetryFrames);
    }
    void succeeded() { *this = Retry(); }
};

struct Source {
    const ManifestSource* m = nullptr;
    int cols = 0, rows = 0;
    // The frame index: for each kIndexCell square, the frames whose rect and border overlap it
    // (cell c's are cell_frames[cell_start[c] .. cell_start[c + 1])).
    std::vector<uint32_t> cell_start, cell_frames;
    Reread reread;
    bool decoded = false;  // materialized at least once
    uint64_t outcomes[int(Outcome::Count)] = {};
    // The source decoded for draws whose page had no memory (fallback), kept while each frame draws from it.
    std::unique_ptr<gfx::Texture> fallback;
    uint64_t fallback_used = 0;  // the frame (epoch) it was last drawn from
    Retry fallback_retry;        // making it had no memory
};

struct Page {
    const ManifestPage* m = nullptr;
    std::unique_ptr<gfx::Texture> tex;
    size_t device_bytes = 0;  // the backend's allocation, while resident
    bool bad = false;         // missing, damaged or too big for the device: never used
    int pins = 0;
    int64_t lru = 0;
    uint32_t loads = 0;
    Retry no_memory;           // it had no memory: when it is tried again
    uint64_t drawn_epoch = 0;  // the frame (epoch) in which it was last drawn from
    bool slow = false;         // resident in slower memory (OpenOptions::slow_memory_bytes): not the budget's
};

// A page group of the manifest (texture_pack_manifest.h). Its pages are queued for the worker at
// the first draw from any of them, and again at a draw after one of them was evicted.
struct Group {
    const ManifestGroup* m = nullptr;
    uint64_t generation = 1;  // raised when one of its pages is evicted
    uint64_t scheduled = 0;   // the generation it was last queued in
    // Pages it couldn't queue for the budget's headroom: it is tried again at a later frame's draw
    // from one of its pages, once the headroom holds the smallest of them.
    bool incomplete = false;
    size_t smallest_skipped = 0;
    uint64_t tried_epoch = 0;
};

struct Stats {
    uint64_t loads = 0, evictions = 0, over_budget = 0, copies = 0, failed_allocations = 0;
    uint64_t fallbacks = 0, fallback_failures = 0;
    uint64_t reclaims = 0, reclaim_evictions = 0;
    size_t reclaimed = 0;
    uint64_t slow_loads = 0, slow_evictions = 0, slow_refused = 0;
    size_t slow_peak = 0;
    uint64_t outcomes[int(Outcome::Count)] = {};
    double load_seconds = 0, worst_load = 0, verify_seconds = 0, wait_seconds = 0;
    // The main thread's reads (read_page): reading a page's stored bytes, their
    // SHA-256 (verify_seconds) and making the texels (LZ4 decode, RGBA 4444 expansion); the most its
    // buffers for one page held.
    double read_seconds = 0, decode_seconds = 0;
    size_t main_buffers_peak = 0;
    uint64_t waits = 0;
    // Loading ahead: loads that read and checked the page on the main thread, and loads that
    // uploaded what the worker prepared (preload hits; of those, ones that waited for the worker).
    uint64_t main_loads = 0, preload_hits = 0, preload_waits = 0;
    double main_load_seconds = 0;
    uint64_t groups_scheduled = 0, preload_skipped = 0;  // pages not queued: past the budget's headroom
    uint64_t group_retries = 0, preload_retried = 0;     // groups tried again for those, and pages that then went
    // Groups the game's code named (preload_group): calls, names no group has, the pages they queued or moved up,
    // the pages already resident or pending, and the pages past the budget's headroom.
    uint64_t hints = 0, hints_unknown = 0, hint_queued = 0, hint_present = 0, hint_skipped = 0;
    uint64_t hint_past_lead = 0;  // pages past the loader's memory a trigger may take (preload_group)
    uint64_t hints_dropped = 0;   // requests dropped from a full request queue (request_preload)
    uint64_t draw_promoted = 0;   // pages pending for a group named for later that a draw's group took over
    uint64_t pressure = 0;  // budget pressure that cancelled the queue and dropped what was prepared
    size_t peak = 0;        // resident + in flight
    size_t worst_over = 0;  // the most that was over the budget
    // LoadImage's bytes of a source's size, hashed to see whether they are that source (adopt).
    uint64_t source_hashes = 0;
    double source_hash_ms = 0;
    // Stand-ins' TextAssets found by TextAsset.bytes' hint, and by comparing every same-size one; hints
    // whose TextAsset didn't hold the source (then compared); LoadImages of a source whose TextAsset
    // was already known (no search).
    uint64_t text_hints = 0, text_scans = 0, text_hints_wrong = 0, text_known = 0;
    // Rereads that didn't give the source's bytes (dropped, and looked for again by digest).
    uint64_t reread_rejected = 0;
};

struct State {
    bool active = false;
    std::string dir, path;
    std::unique_ptr<PackFolder> folder;  // the manifest's folder (and its containers), open while the pack is
    std::vector<PreloadPage> reads;      // each page as read_page reads it (made at open)
    // Reads pages ahead through `folder` (declared after it, so it stops first).
    std::unique_ptr<Preloader> preloader;
    size_t preload_cap = 0;
    bool preload_yield = true;  // the worker gives way to the main thread's reads (Preloader::set_yield)
    std::vector<Group> groups;
    std::vector<std::vector<uint32_t>> groups_of_page;  // the draw groups each page is in (not named groups)
    std::unordered_map<std::string, uint32_t> group_index;  // a group's name -> its index (the first of a name)
    Preloader::Counters preload_base;  // the preloader's counters at the last take_frame()
    uint64_t trigger_serial = 0;       // groups queued so far: a newer group's pages go first
    std::vector<int> pending_scratch;  // pending_pages()'s list, reserved for every page at open
    uint64_t epoch = 1;                  // frames, counted by trim()
    size_t budget = kNoBudget;
    bool fast_only = false;              // pages only in the device's fast memory (OpenOptions)
    size_t slow_cap = 0;                 // OpenOptions::slow_memory_bytes
    std::function<bool(size_t)> slow_allows;  // OpenOptions::slow_memory_allows
    bool allocating = false;             // in the pack's own create_texture: not a reclaim handler then
    std::string manifest_sha256;
    std::string cache_dir;
    struct SourceCacheEntry {
        int source_index = -1;
        uint64_t file_size = 0;
        uint64_t lazy_offset = 0;
        uint32_t lazy_size = 0;
        uint8_t sample_xxh3[16] = {};
        std::string file_name;
    };
    std::vector<SourceCacheEntry> source_cache;
    Manifest manifest;
    std::vector<Source> sources;
    std::vector<Page> pages;
    std::unordered_map<std::string, size_t> passes;  // the two programs' SHA-256 -> declaration
    std::unordered_multimap<uint64_t, int> by_size;   // encoded size -> source
    std::vector<Texture2D*> stand_ins;
    size_t resident = 0;
    std::deque<std::pair<uint64_t, size_t>> in_flight;  // (fence, bytes) of evicted pages the GPU may still read
    // The same for pages in slower memory, which the budget doesn't count.
    size_t slow_resident = 0;
    std::deque<std::pair<uint64_t, size_t>> slow_in_flight;
    int64_t touches = 0;
    Stats stats;
    uint64_t window_loads = 0, window_evictions = 0;
    size_t window_peak = 0;
    std::vector<char> drawn_in_window;
    Stats frame_base;          // the counters at the last take_frame()
    uint32_t frame_drawn = 0;  // pages drawn from since then
    std::vector<std::function<void()>> on_close;
    bool trace = false;  // RADICAL_TEXTURE_PACK_TRACE: a log line for every load
    int loading = -1;    // the page acquire() is loading
};
State g;
uint64_t g_generation = 0;

// Groups the game's code names (request_preload), from any thread: kept here, under their own lock, until
// the main thread applies them (apply_requests) at its next draw from the pack or frame's end. Nothing
// else of the pack is touched off the main thread: the lookup of a name reads g.group_index, which only
// open() and close() change, and they do it while `open` is false.
struct Requests {
    struct Request {
        uint32_t group = 0;
        PreloadPriority priority = PreloadPriority::kLater;
    };
    static constexpr size_t kMax = 64;  // a frame's names; more are dropped, and counted
    platform::Mutex mu;
    bool open = false;  // a pack is open, with g.group_index and g.preloader as open() made them
    Request queue[kMax];
    size_t count = 0;
    uint64_t unknown = 0, dropped = 0;  // since the main thread last took them into g.stats
    uint64_t warned = 0;                // names no group has, said in the log (the first 8 of the pack's)
    std::atomic<bool> waiting{false};   // count > 0: checked at every draw without the lock
};
Requests g_requests;

double now_seconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

double mib(double b) { return b / (1024.0 * 1024.0); }

std::string size_str(double b) {
    char s[32];
    if (b < 1024 * 1024) std::snprintf(s, sizeof s, "%.1f KiB", b / 1024);
    else std::snprintf(s, sizeof s, "%.1f MiB", mib(double(b)));
    return s;
}

// What a page is uploaded as on this device.
gfx::TextureDesc page_desc(const ManifestPage& m) {
    gfx::TextureDesc d;
    d.width = m.width;
    d.height = m.height;
    d.mips = 1;
    d.fast_memory_only = g.fast_only;
#ifdef __vita__
    d.format = m.format == kRGBA8 ? gfx::Format::RGBA8 : gfx::Format::RGBA4;  // GXM U4U4U4U4_ABGR, as it is
#else
    d.format = gfx::Format::RGBA8;  // D3D11 has no matching 4444 format: RGBA 4444 is expanded
#endif
    return d;
}

// What a page takes on the device, resident or not (for the window's figures).
size_t page_bytes(const Page& p) {
    if (p.tex) return p.device_bytes;
    gfx::Device* dev = gfx::existing_device();
    const gfx::TextureDesc d = page_desc(*p.m);
    return dev ? dev->texture_memory_for(d) : gfx::image_size(d.format, d.width, d.height);
}

size_t in_flight_of(std::deque<std::pair<uint64_t, size_t>>& q) {
    gfx::Device* dev = gfx::existing_device();
    // Fences may pass out of order (each page waits for the last scene that used it).
    q.erase(std::remove_if(q.begin(), q.end(),
                           [&](const std::pair<uint64_t, size_t>& f) { return !dev || dev->fence_done(f.first); }),
            q.end());
    size_t n = 0;
    for (auto& f : q) n += f.second;
    return n;
}

size_t in_flight_bytes() { return in_flight_of(g.in_flight); }
size_t slow_in_flight_bytes() { return in_flight_of(g.slow_in_flight); }

void note_peak() {
    const size_t held = g.resident + in_flight_bytes();
    g.stats.peak = std::max(g.stats.peak, held);
    g.window_peak = std::max(g.window_peak, held);
    if (g.budget != kNoBudget && held > g.budget) g.stats.worst_over = std::max(g.stats.worst_over, held - g.budget);
}

// A page may go only if no pending draw needs it, and the work that last used it is work the
// device can finish when asked. On GXM that excludes the scene in progress: freeing the page then
// frees nothing until the scene ends, and its next draw in the scene would load another copy.
bool evictable(const Page& p, gfx::Device* dev) {
    if (!p.tex || p.pins > 0) return false;
    if (!dev) return true;
    const uint64_t f = dev->texture_fence(p.tex.get());
    return !f || dev->fence_done(f) || dev->fence_waitable(f);
}

// What makes room in the budget's memory (the fast memory): a page there that may go.
bool budget_evictable(const Page& p, gfx::Device* dev) { return !p.slow && evictable(p, dev); }

void evict(int i) {
    Page& p = g.pages[size_t(i)];
    if (!p.tex) return;
    // The device frees it once the GPU is done with what used it: until then it still takes memory.
    // release_fence also unbinds it wherever it is still bound.
    if (gfx::Device* dev = gfx::existing_device())
        (p.slow ? g.slow_in_flight : g.in_flight).push_back({dev->release_fence(p.tex.get()), p.device_bytes});
    p.tex.reset();
    if (p.slow) {
        g.slow_resident -= p.device_bytes;
        g.stats.slow_evictions++;
    } else {
        g.resident -= p.device_bytes;
    }
    p.slow = false;
    p.device_bytes = 0;
    g.stats.evictions++;
    g.window_evictions++;
    // The page's groups are queued again at their next draw.
    if (size_t(i) < g.groups_of_page.size())
        for (uint32_t k : g.groups_of_page[size_t(i)]) g.groups[k].generation++;
}

// Budget pressure: a load or another allocation has to evict, wait or go without. Reading ahead
// would only take what the scene in progress needs, so what is queued is cancelled and what is
// prepared is dropped.
void preload_pressure() {
    if (!g.preloader) return;
    if (!g.preloader->has_work()) return;
    // The page being loaded keeps what was prepared for it: it is the one draw this load is for.
    g.preloader->cancel_all(g.loading);
    g.stats.pressure++;
}

// Waits for fence f; false if the device couldn't.
bool wait_for(uint64_t f) {
    gfx::Device* dev = gfx::existing_device();
    if (!dev) return false;
    const double t0 = now_seconds();
    const bool done = dev->wait_fence(f);
    g.stats.wait_seconds += now_seconds() - t0;
    g.stats.waits++;
    in_flight_bytes();  // drops what has passed
    return done;
}

// The smallest fence the device can finish now after which evicted pages give back at least
// `need` bytes (fences finish in order); 0 if those that can finish now give back less.
uint64_t fence_covering(size_t need, const std::deque<std::pair<uint64_t, size_t>>& q = g.in_flight) {
    gfx::Device* dev = gfx::existing_device();
    if (!dev) return 0;
    std::vector<std::pair<uint64_t, size_t>> waitable;
    for (const auto& f : q)
        if (!dev->fence_done(f.first) && dev->fence_waitable(f.first)) waitable.push_back(f);
    std::sort(waitable.begin(), waitable.end());
    uint64_t freed = 0;
    for (const auto& f : waitable) {
        freed += f.second;
        if (freed >= need) return f.first;
    }
    return 0;
}

// Makes `need` more bytes fit the budget (all = everything that can go goes, and the device is
// waited for). Evicted pages count until their fence passes, so evicting only moves bytes from
// resident to in flight: before another page is evicted, frees already in flight that cover what
// is missing are waited for instead. So no more is evicted than the load needs. Least recently
// drawn first. False if they still don't fit: what is left is pinned, or in use by work the device
// can't finish yet.
bool make_room(size_t need, bool all = false) {
    if (g.budget == kNoBudget && !all) return true;
    gfx::Device* dev = gfx::existing_device();
    if (all) {
        preload_pressure();
        for (size_t i = 0; i < g.pages.size(); i++)
            if (budget_evictable(g.pages[i], dev)) evict(int(i));
        while (!g.in_flight.empty()) {
            const uint64_t f = fence_covering(1);
            if (!f || !wait_for(f)) break;
        }
        return true;
    }
    for (bool first = true;; first = false) {
        const uint64_t held = uint64_t(g.resident) + uint64_t(in_flight_bytes());
        if (fits_budget(g.budget, held, need)) return true;
        if (first) preload_pressure();
        const uint64_t missing64 = held > g.budget ? (held - g.budget) + uint64_t(need) : uint64_t(need) - (g.budget - held);
        const size_t missing = missing64 > SIZE_MAX ? SIZE_MAX : size_t(missing64);
        // Enough is already on its way back: wait for it rather than evict more.
        if (const uint64_t f = fence_covering(missing)) {
            if (!wait_for(f)) return false;
            continue;
        }
        int victim = -1;
        for (size_t i = 0; i < g.pages.size(); i++) {
            const Page& p = g.pages[i];
            if (!budget_evictable(p, dev)) continue;
            if (victim < 0 || p.lru < g.pages[size_t(victim)].lru) victim = int(i);
        }
        if (victim >= 0) {
            evict(victim);
            continue;
        }
        // Nothing more may go: what is in flight and can finish is all there is.
        const uint64_t f = fence_covering(1);
        if (!f || !wait_for(f)) return false;
    }
}

// Memory came back, or a scene is starting: what had none is tried again at its next draw rather than after its
// backoff (up to kMaxRetryFrames).
void reset_retries() {
    for (Page& p : g.pages) p.no_memory.succeeded();
    for (Source& s : g.sources) s.fallback_retry.succeeded();
}

// The pack as gfx's reclaim handler (gfx/device.h): another texture or render target needs `bytes`
// of device memory. Pages that may go go, least recently drawn first, until what they and the frees
// already in flight give back covers it; then the device is waited for where it can finish without
// breaking the work in progress, so the memory is free when this returns. Pinned pages and pages
// the scene in progress uses stay. Returns the device bytes that came back.
size_t reclaim(size_t bytes) {
    if (!g.active || g.allocating) return 0;
    gfx::Device* dev = gfx::existing_device();
    preload_pressure();
    const size_t before = g.resident + in_flight_bytes();
    auto waitable = [&] {
        uint64_t n = 0;
        for (const auto& f : g.in_flight)
            if (!dev || dev->fence_done(f.first) || dev->fence_waitable(f.first)) n += f.second;
        return n;
    };
    uint64_t evicted = 0;
    while (waitable() < bytes) {
        int victim = -1;
        for (size_t i = 0; i < g.pages.size(); i++) {
            const Page& p = g.pages[i];
            // Pages in slower memory give back none of the memory the allocation looks for.
            if (!budget_evictable(p, dev)) continue;
            if (victim < 0 || p.lru < g.pages[size_t(victim)].lru) victim = int(i);
        }
        if (victim < 0) break;
        evict(victim);
        evicted++;
    }
    // What can finish now, so its memory is back before the caller tries again.
    while (const uint64_t f = fence_covering(1))
        if (!wait_for(f)) break;
    const size_t after = g.resident + in_flight_bytes();
    const size_t got = before > after ? before - after : 0;
    g.stats.reclaims++;
    g.stats.reclaim_evictions += evicted;
    g.stats.reclaimed += got;
    if (got > 0) reset_retries();
    if (g.stats.reclaims <= 8)
        RLOG("texture-pack", "another allocation needs %s: %llu pages evicted, %s came back (%s resident, %s in flight)%s",
             size_str(double(bytes)).c_str(), (unsigned long long)evicted, size_str(double(got)).c_str(),
             size_str(double(g.resident)).c_str(), size_str(double(in_flight_bytes())).c_str(),
             g.stats.reclaims == 8 ? " (said for the first 8)" : "");
    return got;
}

// The pack's own device textures: no reclaim from inside them (the pack makes its own room).
std::unique_ptr<gfx::Texture> create_own(gfx::Device* dev, const gfx::TextureDesc& d) {
    g.allocating = true;
    std::unique_ptr<gfx::Texture> t = dev->create_texture(d, nullptr);
    g.allocating = false;
    return t;
}

// Makes `need` more bytes fit OpenOptions::slow_memory_bytes: pages in slower memory that may go go, least recently
// drawn first, and what can finish of their frees is waited for. A page drawn in this frame or the one before stays:
// a scene whose pages there don't fit the cap together would otherwise load one in place of another at every frame
// (a second each), so the page asked for fails into its retry schedule instead. False if they still don't fit.
bool make_slow_room(size_t need) {
    if (need > g.slow_cap) return false;
    gfx::Device* dev = gfx::existing_device();
    for (;;) {
        if (uint64_t(g.slow_resident) + slow_in_flight_bytes() + need <= g.slow_cap) return true;
        int victim = -1;
        for (size_t i = 0; i < g.pages.size(); i++) {
            const Page& p = g.pages[i];
            if (!p.slow || !evictable(p, dev) || p.drawn_epoch + 1 >= g.epoch) continue;
            if (victim < 0 || p.lru < g.pages[size_t(victim)].lru) victim = int(i);
        }
        if (victim >= 0) {
            evict(victim);
            continue;
        }
        const uint64_t f = fence_covering(1, g.slow_in_flight);
        if (!f || !wait_for(f)) return false;
    }
}

// A page that found no fast memory (OpenOptions::slow_memory_bytes): made in the device's slower memory, where it
// stays while it is drawn. Null if there is no room there either, or the host says the CPU's heaps need the memory.
std::unique_ptr<gfx::Texture> create_slow(gfx::Device* dev, const gfx::TextureDesc& fast, int page, size_t need) {
    if (!g.fast_only || g.slow_cap == 0) return nullptr;
    const auto refused = [&](const char* why) -> std::unique_ptr<gfx::Texture> {
        if (g.stats.slow_refused++ < 4)
            RWARN("texture-pack", "page %d (%s): no room in slower memory either (%s; %s there, %s in flight, cap %s)%s",
                  page, size_str(double(need)).c_str(), why, size_str(double(g.slow_resident)).c_str(),
                  size_str(double(slow_in_flight_bytes())).c_str(), size_str(double(g.slow_cap)).c_str(),
                  g.stats.slow_refused == 4 ? " (said for the first 4)" : "");
        return nullptr;
    };
    // The CPU heaps first, so a refusal evicts nothing there for nothing.
    if (g.slow_allows && !g.slow_allows(need)) return refused("the CPU's heaps need it");
    if (!make_slow_room(need)) return refused("the pages there were drawn in this frame or the one before");
    gfx::TextureDesc d = fast;
    d.fast_memory_only = false;
    d.no_reclaim = true;  // the pack made its own room: nothing else is evicted for it
    return create_own(dev, d);
}

void free_fallback(Source& s) {
    if (!s.fallback) return;
    if (gfx::Device* dev = gfx::existing_device()) dev->release_fence(s.fallback.get());  // unbinds it
    s.fallback.reset();
}

Source* source_of(const Texture* t) {
    if (!g.active || !t || t->class_id != ClassID::Texture2D) return nullptr;
    const int k = static_cast<const Texture2D*>(t)->pack_source;
    return k >= 0 && size_t(k) < g.sources.size() ? &g.sources[size_t(k)] : nullptr;
}

bool source_matches(const ManifestSource& m, const uint8_t digest[16]) {
    return std::memcmp(digest, m.xxh3, 16) == 0;
}

// The arrays TextAsset.bytes handed out last (note_text_asset_bytes): where their bytes start, how
// many, and the TextAsset they were copied from. A game usually passes `textAsset.bytes` straight to
// LoadImage. A hint only says where to look: the game may have changed the array since, or it may have
// been collected and its memory reused for other bytes of the same size.
struct BytesHint {
    const void* data = nullptr;
    size_t size = 0;
    const TextAsset* text = nullptr;
};
BytesHint g_hints[8];
size_t g_next_hint = 0;

// Where adopt looks for TextAssets: the assets loaded, unless a test set its own
// (set_text_assets_for_tests).
struct TestTextAssets {
    bool active = false;
    std::vector<const TextAsset*> loaded;
    std::function<Reread(const TextAsset*)> reread_of;
};
TestTextAssets g_test_texts;

template <class F> void each_text_asset(F&& f) {
    if (g_test_texts.active) {
        for (const TextAsset* t : g_test_texts.loaded)
            if (t && f(t)) return;
        return;
    }
    for (Object* o : assets::loaded())
        if (o && o->class_id == ClassID::TextAsset && f(static_cast<const TextAsset*>(o))) return;
}

bool text_asset_loaded(const TextAsset* text) {
    bool found = false;
    each_text_asset([&](const TextAsset* t) { return found = t == text; });
    return found;
}

// The reread of a persistent TextAsset: the fallback reads its bytes from it, through its handle (it
// is loaded again if the game unloaded it). Null if the TextAsset isn't persistent.
Reread reread_of(const TextAsset* text) {
    if (g_test_texts.active) return g_test_texts.reread_of ? g_test_texts.reread_of(text) : nullptr;
    serialize::ObjectHandle h = assets::handle_of(text);
    if (!h) return nullptr;
    return [h](std::vector<uint8_t>& storage, const uint8_t*& d, size_t& n) {
        auto* t = fast_object_cast<TextAsset>(assets::load(h));
        if (!t) return false;
        if (t->is_lazy()) {
            const size_t sz = t->byte_size();
            storage.resize(sz);
            if (!t->read_bytes(storage.data(), sz)) return false;
            d = storage.data();
            n = sz;
            return true;
        }
        d = reinterpret_cast<const uint8_t*>(t->bytes.data());
        n = t->bytes.size();
        return true;
    };
}

const uint8_t* text_bytes(const TextAsset* t) { return reinterpret_cast<const uint8_t*>(t->bytes.data()); }

// Hashes a TextAsset (lazy or in-memory) with XXH3-128.
bool stream_text_asset_digest(const TextAsset* t, uint8_t out[16]) {
    const size_t sz = t->byte_size();
    if (!t->is_lazy()) {
        xxh3_128(text_bytes(t), sz, out);
        return true;
    }
    uint8_t buf[65536];
    Xxh3_128 h;
    if (!h.ok()) return false;
    for (size_t off = 0; off < sz; off += sizeof buf) {
        const size_t n = std::min(sizeof buf, sz - off);
        if (!t->read_slice(off, buf, n)) return false;
        h.update(buf, n);
    }
    h.finish(out);
    return true;
}

bool text_asset_equals(const TextAsset* t, const uint8_t* data, size_t size) {
    if (t->byte_size() != size) return false;
    if (!t->is_lazy()) return std::memcmp(text_bytes(t), data, size) == 0;
    uint8_t buf[65536];
    for (size_t off = 0; off < size; off += sizeof buf) {
        const size_t n = std::min(sizeof buf, size - off);
        if (!t->read_slice(off, buf, n) || std::memcmp(buf, data + off, n) != 0) return false;
    }
    return true;
}

// Fast 8 KiB sample fingerprint (size + first <=4 KiB + last <=4 KiB) used to validate source-cache.bin hits.
bool text_asset_sample_xxh3(const TextAsset* t, uint8_t out[16]) {
    const size_t sz = t->byte_size();
    Xxh3_128 h;
    if (!h.ok()) return false;
    const uint64_t sz64 = uint64_t(sz);
    h.update(&sz64, sizeof sz64);
    uint8_t buf[4096];
    const size_t head = std::min<size_t>(sz, sizeof buf);
    if (head) {
        if (!t->read_slice(0, buf, head)) return false;
        h.update(buf, head);
    }
    if (sz > sizeof buf) {
        const size_t tail = std::min<size_t>(sz - sizeof buf, sizeof buf);
        if (!t->read_slice(sz - tail, buf, tail)) return false;
        h.update(buf, tail);
    }
    h.finish(out);
    return true;
}

bool parse_hex16(const char* s, uint8_t out[16]) {
    if (!s || std::strlen(s) != 32) return false;
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (int i = 0; i < 16; i++) {
        int hi = nib(s[i * 2]), lo = nib(s[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = uint8_t((hi << 4) | lo);
    }
    return true;
}

std::string source_cache_path() {
    if (g.cache_dir.empty()) return std::string();
    return g.cache_dir + "/source-cache.bin";
}

void load_source_cache() {
    g.source_cache.clear();
    const std::string p = source_cache_path();
    if (p.empty()) return;
    std::FILE* f = std::fopen(p.c_str(), "r");
    if (!f) return;
    char line[512];
    if (!std::fgets(line, sizeof line, f)) {
        std::fclose(f);
        return;
    }
    char magic[16] = {}, sha[128] = {};
    if (std::sscanf(line, "%15s %127s", magic, sha) != 2 || std::strcmp(magic, "RDSC1") != 0 ||
        g.manifest_sha256 != sha) {
        std::fclose(f);
        return;
    }
    while (std::fgets(line, sizeof line, f)) {
        int idx = -1;
        unsigned long long fsz = 0, loff = 0;
        unsigned lsz = 0;
        char shex[64] = {}, fname[256] = {};
        if (std::sscanf(line, "%d %llu %llu %u %63s %255[^\r\n]", &idx, &fsz, &loff, &lsz, shex, fname) != 6)
            continue;
        State::SourceCacheEntry e;
        if (idx < 0 || size_t(idx) >= g.sources.size() || !parse_hex16(shex, e.sample_xxh3)) continue;
        e.source_index = idx;
        e.file_size = uint64_t(fsz);
        e.lazy_offset = uint64_t(loff);
        e.lazy_size = uint32_t(lsz);
        e.file_name = fname;
        g.source_cache.push_back(std::move(e));
    }
    std::fclose(f);
}

void save_source_cache() {
    const std::string p = source_cache_path();
    if (p.empty()) return;
    const std::string tmp = p + ".tmp";
    std::FILE* f = std::fopen(tmp.c_str(), "w");
    if (!f) return;
    bool ok = std::fprintf(f, "RDSC1 %s\n", g.manifest_sha256.c_str()) > 0;
    for (const State::SourceCacheEntry& e : g.source_cache) {
        if (!ok) break;
        ok = std::fprintf(f, "%d %llu %llu %u %s %s\n", e.source_index, (unsigned long long)e.file_size,
                          (unsigned long long)e.lazy_offset, unsigned(e.lazy_size), hex(e.sample_xxh3, 16).c_str(),
                          e.file_name.c_str()) > 0;
    }
    if (std::fclose(f) != 0) ok = false;
    if (!ok) {
        std::remove(tmp.c_str());
        return;
    }
    std::remove(p.c_str());
    std::rename(tmp.c_str(), p.c_str());
}

int lookup_source_cache(const TextAsset* t, const uint8_t sample[16]) {
    if (!t || !t->is_lazy()) return -1;
    const std::string& fname = t->lazy_file->name();
    const uint64_t fsz = t->lazy_file->file_size();
    for (const State::SourceCacheEntry& e : g.source_cache) {
        if (e.lazy_offset == t->lazy_offset && e.lazy_size == t->lazy_size && e.file_size == fsz &&
            e.file_name == fname && std::memcmp(e.sample_xxh3, sample, 16) == 0 && e.source_index >= 0 &&
            size_t(e.source_index) < g.sources.size() && g.sources[size_t(e.source_index)].m->size == t->lazy_size)
            return e.source_index;
    }
    return -1;
}

void record_source_cache(const TextAsset* t, const uint8_t sample[16], int source_index) {
    if (!t || !t->is_lazy() || g.cache_dir.empty()) return;
    const std::string& fname = t->lazy_file->name();
    const uint64_t fsz = t->lazy_file->file_size();
    for (State::SourceCacheEntry& e : g.source_cache) {
        if (e.lazy_offset == t->lazy_offset && e.lazy_size == t->lazy_size && e.file_size == fsz &&
            e.file_name == fname) {
            e.source_index = source_index;
            std::memcpy(e.sample_xxh3, sample, 16);
            save_source_cache();
            return;
        }
    }
    State::SourceCacheEntry e;
    e.source_index = source_index;
    e.file_size = fsz;
    e.lazy_offset = t->lazy_offset;
    e.lazy_size = t->lazy_size;
    std::memcpy(e.sample_xxh3, sample, 16);
    e.file_name = fname;
    g.source_cache.push_back(std::move(e));
    save_source_cache();
}

// Whether a TextAsset has the source's encoded size and XXH3-128.
bool text_asset_is_source(const TextAsset* t, const Source& s) {
    if (t->byte_size() != s.m->size) return false;
    uint8_t sample[16] = {};
    const bool have_sample = t->is_lazy() && text_asset_sample_xxh3(t, sample);
    if (have_sample) {
        const int cached = lookup_source_cache(t, sample);
        if (cached >= 0 && &g.sources[size_t(cached)] == &s) return true;
    }
    uint8_t digest[16];
    if (!stream_text_asset_digest(t, digest)) return false;
    const bool match = source_matches(*s.m, digest);
    if (match && have_sample) record_source_cache(t, sample, int(&s - g.sources.data()));
    return match;
}

// A persistent TextAsset whose bytes are source s's (`data`, LoadImage's bytes): the fallback reads them
// from it. The TextAsset whose TextAsset.bytes gave this array first (a hint), once its bytes are known
// to be s's; otherwise, or if the hint is wrong, every loaded TextAsset of their size, compared whole.
// On a PS Vita that comparison ran at about 60 MB/s: 0.76 s for T2D's twelve atlases; checking a hint by
// XXH3-128 took 0.27 s for the same bytes.
Reread find_text_asset(const Source& s, int k, const uint8_t* data, size_t size) {
    // The newest hint for this array: an older one at its address was for an array collected since.
    const size_t n = sizeof g_hints / sizeof g_hints[0];
    for (size_t i = 0; i < n; i++) {
        const BytesHint& hint = g_hints[(g_next_hint + n - 1 - i) % n];
        if (hint.data != data || hint.size != size || !hint.text) continue;
        if (!text_asset_loaded(hint.text)) break;
        if (!text_asset_is_source(hint.text, s)) {
            // The array was changed after TextAsset.bytes made it, or it is another array at the same
            // address: these bytes are another TextAsset's, or none's.
            g.stats.text_hints_wrong++;
            RLOG("texture-pack", "LoadImage: source %d's bytes came from an array TextAsset.bytes made of '%s', which "
                 "holds other bytes: looking for its TextAsset by comparing bytes", k, hint.text->name.c_str());
            break;
        }
        if (Reread r = reread_of(hint.text)) {
            g.stats.text_hints++;
            return r;
        }
        break;
    }
    g.stats.text_scans++;
    Reread found;
    each_text_asset([&](const TextAsset* t) {
        if (!text_asset_equals(t, data, size)) return false;
        found = reread_of(t);
        return bool(found);
    });
    return found;
}

// A persistent TextAsset loaded now whose bytes have source s's digest: what the fallback reads once
// the reread it had failed. Each TextAsset of the source's size is hashed.
Reread find_text_asset_by_digest(const Source& s) {
    Reread found;
    each_text_asset([&](const TextAsset* t) {
        if (t->byte_size() != s.m->size) return false;
        uint8_t digest[16];
        if (!stream_text_asset_digest(t, digest)) return false;
        if (!source_matches(*s.m, digest)) return false;
        found = reread_of(t);
        return bool(found);
    });
    return found;
}

std::string pass_key(const uint8_t vs[32], const uint8_t ps[32]) {
    std::string k(reinterpret_cast<const char*>(vs), 32);
    k.append(reinterpret_cast<const char*>(ps), 32);
    return k;
}

// Index cells [first, last] that [lo, hi) covers, clipped to a source side (as the parser counts).
void cell_span(int lo, int hi, int side, int& first, int& last) {
    lo = std::max(lo, 0);
    hi = std::min(hi, side);
    first = lo / kIndexCell;
    last = (std::max(hi, lo + 1) - 1) / kIndexCell;
}

void build_index(Source& s) {
    s.cols = (s.m->width + kIndexCell - 1) / kIndexCell;
    s.rows = (s.m->height + kIndexCell - 1) / kIndexCell;
    const size_t cells = size_t(s.cols) * size_t(s.rows);
    s.cell_start.assign(cells + 1, 0);
    auto each = [&](auto&& f) {
        for (uint32_t i = 0; i < s.m->frames.size(); i++) {
            const ManifestFrame& fr = s.m->frames[i];
            int cx0, cx1, cy0, cy1;
            cell_span(fr.x - fr.border, fr.x + fr.w + fr.border, s.m->width, cx0, cx1);
            cell_span(fr.y - fr.border, fr.y + fr.h + fr.border, s.m->height, cy0, cy1);
            for (int cy = cy0; cy <= cy1; cy++)
                for (int cx = cx0; cx <= cx1; cx++) f(size_t(cy) * size_t(s.cols) + size_t(cx), i);
        }
    };
    each([&](size_t c, uint32_t) { s.cell_start[c + 1]++; });
    for (size_t c = 0; c < cells; c++) s.cell_start[c + 1] += s.cell_start[c];
    s.cell_frames.assign(s.cell_start[cells], 0);
    std::vector<uint32_t> at(s.cell_start.begin(), s.cell_start.end() - 1);
    each([&](size_t c, uint32_t i) { s.cell_frames[at[c]++] = i; });
}

}  // namespace

bool open(const std::string& manifest_path, size_t budget_bytes, const OpenOptions& options) {
    close();
    std::vector<uint8_t> data;
    std::string why;
    // The manifest's folder is opened once, and the manifest and every page are read through it
    // (texture_pack_file.h): the path isn't looked up again while the pack is open.
    const size_t slash = manifest_path.find_last_of("/\\");
    const std::string dir = slash == std::string::npos ? "." : slash == 0 ? manifest_path.substr(0, 1) : manifest_path.substr(0, slash);
    const std::string name = slash == std::string::npos ? manifest_path : manifest_path.substr(slash + 1);
    auto folder = std::make_unique<PackFolder>();
    if (!folder->open(dir, why) || folder->read_manifest(name, kMaxManifestBytes, data, why) != ReadResult::Ok) {
        RERROR("texture-pack", "cannot read %s: %s", manifest_path.c_str(), why.c_str());
        return false;
    }
    uint8_t digest[32];
    sha256(data.data(), data.size(), digest);
    const std::string manifest_digest = hex(digest, 32);
    if (!options.manifest_sha256.empty() && options.manifest_sha256 != manifest_digest) {
        RERROR("texture-pack", "%s: manifest SHA-256 %s, not the %s asked for (another version of the pack)",
               manifest_path.c_str(), manifest_digest.c_str(), options.manifest_sha256.c_str());
        return false;
    }
    Manifest m;
    if (!parse_manifest(data.data(), data.size(), m, why)) {
        RERROR("texture-pack", "%s: %s", manifest_path.c_str(), why.c_str());
        return false;
    }
    // Each container is opened once, here, and must be a regular file right in the folder
    // of the size the manifest gives. Every page is read at its offset on that handle from then on,
    // so a draw opens no file. A container that is missing or of another size is a pack that doesn't
    // open: every one of its pages would be unusable.
    const double tc = now_seconds();
    for (size_t c = 0; c < m.containers.size(); c++) {
        if (folder->open_container(m.containers[c].file, m.containers[c].size, why) != int(c)) {
            RERROR("texture-pack", "%s: its container %s (%llu bytes): %s", manifest_path.c_str(), m.containers[c].file.c_str(),
                   (unsigned long long)m.containers[c].size, why.c_str());
            return false;
        }
    }
    const double containers_ms = (now_seconds() - tc) * 1000;
    g.manifest = std::move(m);
    g.path = manifest_path;
    g.dir = dir;
    g.folder = std::move(folder);
    g.budget = budget_bytes;
    g.fast_only = options.pages_fast_memory_only;
    g.slow_cap = options.pages_fast_memory_only ? options.slow_memory_bytes : 0;
    g.slow_allows = options.slow_memory_allows;
    g.trace = std::getenv("RADICAL_TEXTURE_PACK_TRACE") != nullptr;
    g.manifest_sha256 = manifest_digest;
    g.pages.resize(g.manifest.pages.size());
    for (size_t i = 0; i < g.pages.size(); i++) g.pages[i].m = &g.manifest.pages[i];
    // Pages the device can't make are never drawn from (the format's cap is every backend's, so
    // this only catches a device with a smaller limit).
    if (gfx::Device* dev = gfx::existing_device()) {
        int too_big = 0;
        for (Page& p : g.pages)
            if (p.m->width > dev->max_texture_side() || p.m->height > dev->max_texture_side()) {
                p.bad = true;
                too_big++;
            }
        if (too_big)
            RWARN("texture-pack", "%d pages are bigger than the device's %d: their draws decode their source", too_big,
                  dev->max_texture_side());
    }
    g.groups.resize(g.manifest.groups.size());
    g.groups_of_page.assign(g.pages.size(), {});
    g.group_index.reserve(g.groups.size());
    for (size_t k = 0; k < g.groups.size(); k++) {
        g.groups[k].m = &g.manifest.groups[k];
        g.group_index.emplace(g.manifest.groups[k].name, uint32_t(k));
        // A named group is read ahead only when the game's code names it (preload_group), never at a draw.
        if (g.manifest.groups[k].named()) continue;
        for (uint16_t p : g.manifest.groups[k].pages) g.groups_of_page[p].push_back(uint32_t(k));
    }
    g.reads.resize(g.pages.size());
    for (size_t i = 0; i < g.reads.size(); i++) {
        const ManifestPage& m = *g.pages[i].m;
        PreloadPage& r = g.reads[i];
        r.container = m.container;
        r.offset = m.offset;
        r.bytes = m.bytes;
        r.stored = m.stored;
        r.lz4 = m.codec == kCodecLz4;
        std::memcpy(r.sha256, m.sha256, 32);
#ifndef __vita__
        r.expand_rgba4444 = m.format == kRGBA4444;  // D3D11 has no matching 4444 format
#endif
    }
    if (!g.groups.empty() && options.preload_bytes > 0) {
        // Everything the preloader keeps per page is allocated here, once: its slots and queue, and
        // the list of its pending pages.
        try {
            g.pending_scratch.reserve(g.pages.size() + 1);
            g.preloader = std::make_unique<Preloader>(*g.folder, g.reads, options.preload_bytes);
        } catch (const std::bad_alloc&) {
            g.preloader.reset();
            RWARN("texture-pack", "no memory for loading pages ahead: every page is read at its first draw");
        }
        if (g.preloader && g.preloader->start()) {
            g.preload_cap = options.preload_bytes;
            // The worker gives way to the main thread's reads, unless RADICAL_TEXTURE_PACK_YIELD=0
            // (for comparisons).
            const char* y = std::getenv("RADICAL_TEXTURE_PACK_YIELD");
            g.preload_yield = !(y && std::strcmp(y, "0") == 0);
            g.preloader->set_yield(g.preload_yield);
        } else if (g.preloader) {
            RWARN("texture-pack", "no thread for loading pages ahead: every page is read at its first draw");
            g.preloader.reset();
        }
    }
    for (size_t i = 0; i < g.manifest.passes.size(); i++)
        g.passes.emplace(pass_key(g.manifest.passes[i].vs_sha256, g.manifest.passes[i].ps_sha256), i);
    g.sources.resize(g.manifest.sources.size());
    size_t frames = 0;
    for (size_t k = 0; k < g.sources.size(); k++) {
        Source& s = g.sources[k];
        s.m = &g.manifest.sources[k];
        build_index(s);
        frames += s.m->frames.size();
        g.by_size.emplace(s.m->size, int(k));
    }
    g.drawn_in_window.assign(g.pages.size(), 0);
    g.cache_dir = options.cache_dir;
    load_source_cache();
    g.active = true;
    g_generation++;
    {
        // From here the game's code may name groups from any thread (request_preload).
        std::lock_guard<platform::Mutex> lk(g_requests.mu);
        g_requests.open = true;
        g_requests.count = 0;
        g_requests.unknown = g_requests.dropped = g_requests.warned = 0;
        g_requests.waiting.store(false);
    }
    gfx::set_reclaim_handler(reclaim);
    size_t total = 0, stored = 0, lz4 = 0;
    for (const Page& p : g.pages) {
        total += p.m->bytes;
        stored += p.m->stored;
        lz4 += p.m->codec == kCodecLz4;
    }
    const std::string budget_text = g.budget == kNoBudget ? std::string("none")
                                    : g.budget == 0      ? std::string("0 (no page stays once nothing pending needs it)")
                                                         : size_str(double(g.budget)) + " of device memory";
    const std::string fast_text = !g.fast_only ? std::string()
                                  : g.slow_cap ? ", pages in fast device memory, or up to " + size_str(double(g.slow_cap)) +
                                                     " of them in slower memory when it is full"
                                               : std::string(", pages in fast device memory only");
    RLOG("texture-pack", "%s: %zu sources, %zu frames, %zu pages (%.1f MiB as %s; %.1f MiB of files, %zu of them LZ4), "
         "%zu declared passes; budget %s%s; manifest SHA-256 %s",
         manifest_path.c_str(), g.sources.size(), frames, g.pages.size(), mib(double(total)),
         pages_rgba4444() ? "RGBA 4444" : "RGBA8", mib(double(stored)), lz4, g.manifest.passes.size(), budget_text.c_str(),
         fast_text.c_str(), g.manifest_sha256.c_str());
    if (g.manifest.passes.empty()) RWARN("texture-pack", "the manifest declares no passes: every draw from a stand-in decodes its source");
    RLOG("texture-pack", "format %u: pages in %zu container%s (%.1f MiB), opened once in %.1f ms and read at offsets",
         kManifestVersion, g.manifest.containers.size(), g.manifest.containers.size() == 1 ? "" : "s", mib(double(stored)),
         containers_ms);
    if (g.preloader)
        RLOG("texture-pack", "format %u, %zu page groups: a group's pages are read ahead on a worker at the first draw from "
             "one of them, its buffers at most %s at once; it %s", kManifestVersion, g.groups.size(),
             size_str(double(g.preload_cap)).c_str(),
             g.preload_yield ? "reads nothing while the main thread reads" : "reads while the main thread reads (RADICAL_TEXTURE_PACK_YIELD=0)");
    else
        RLOG("texture-pack", "format %u, %zu page groups: no loading ahead (%s)", kManifestVersion, g.groups.size(),
             g.groups.empty() ? "the manifest names no groups" : "turned off");
    RLOG("texture-pack", "sources are identified at LoadImage by their size and XXH3-128 (built for %s)", xxh3_vector());
    return true;
}

void close() {
    {
        // No request looks at the pack from here, and none waiting is applied.
        std::lock_guard<platform::Mutex> lk(g_requests.mu);
        g_requests.open = false;
        g_requests.count = 0;
        g_requests.waiting.store(false);
    }
    if (g.active) gfx::set_reclaim_handler(nullptr);
    for (BytesHint& h : g_hints) h = BytesHint();
    // The worker reads through the pack's folder: it stops before anything else goes.
    if (g.preloader) g.preloader->stop();
    // Resources made for this pack go first, while the pack is still as they knew it.
    std::vector<std::function<void()>> callbacks = std::move(g.on_close);
    g.on_close.clear();
    for (auto& f : callbacks) f();
    for (Texture2D* t : g.stand_ins) {
        t->pack_source = -1;  // an empty texture from here on
        t->dirty = true;
    }
    g.stand_ins.clear();
    for (Source& s : g.sources) free_fallback(s);
    for (size_t i = 0; i < g.pages.size(); i++) evict(int(i));
    forget_mesh(nullptr);
    g = State();
    g_generation++;
}

bool active() { return g.active; }
uint64_t generation() { return g_generation; }

void on_close(std::function<void()> f) {
    if (g.active && f) g.on_close.push_back(std::move(f));
}

const ManifestPass* declared_pass(const uint8_t vs_sha256[32], const uint8_t ps_sha256[32]) {
    if (!g.active) return nullptr;
    auto it = g.passes.find(pass_key(vs_sha256, ps_sha256));
    return it == g.passes.end() ? nullptr : &g.manifest.passes[it->second];
}

void set_text_assets_for_tests(std::vector<const TextAsset*> loaded, std::function<Reread(const TextAsset*)> reread) {
    g_test_texts.active = bool(reread);
    g_test_texts.loaded = std::move(loaded);
    g_test_texts.reread_of = std::move(reread);
}

void note_text_asset_bytes(const void* data, size_t size, const TextAsset* text) {
    if (!g.active || !data || !text) return;
    // Only arrays of a source's size can matter.
    if (g.by_size.find(uint64_t(size)) == g.by_size.end()) return;
    g_hints[g_next_hint] = {data, size, text};
    g_next_hint = (g_next_hint + 1) % (sizeof g_hints / sizeof g_hints[0]);
}

bool adopt(Texture2D* t, const uint8_t* data, size_t size, bool mark_non_readable, Reread reread) {
    if (!g.active || !t || !data) return false;
    auto range = g.by_size.equal_range(uint64_t(size));
    if (range.first == range.second) return false;
    const double t0 = now_seconds();
    uint8_t digest[16];
    {
        static profile::Counter* const timed = profile::counter("texture pack: LoadImage source digest");
        profile::Scope scope(timed);
        xxh3_128(data, size, digest);
    }
    const double hash_ms = (now_seconds() - t0) * 1000;
    g.stats.source_hashes++;
    g.stats.source_hash_ms += hash_ms;
    int k = -1;
    for (auto it = range.first; it != range.second; ++it)
        if (source_matches(*g.sources[size_t(it->second)].m, digest)) k = it->second;
    if (k < 0) {
        RLOG("texture-pack", "LoadImage: %zu bytes, the size of a source, but not its XXH3-128 (%.1f ms): decoded as usual", size, hash_ms);
        return false;
    }
    Source& s = g.sources[size_t(k)];
    // The source's reread is the first one found, and only one known to give its bytes: a TextAsset's
    // is checked against them (find_text_asset), and one that fails later is dropped (source_bytes).
    if (!reread && s.reread) {
        g.stats.text_known++;
    } else if (!reread) {
        static profile::Counter* const timed = profile::counter("texture pack: LoadImage source's TextAsset");
        profile::Scope scope(timed);
        reread = find_text_asset(s, k, data, size);
    }
    if (!reread && !s.reread) {
        RWARN("texture-pack", "LoadImage: source %d's bytes are in no persistent TextAsset, so a fallback couldn't read them "
              "again: decoded as usual", k);
        return false;
    }
    // Only now is the texture changed: as LoadImage leaves it, with no pixels.
    t->set_loaded_image(s.m->width, s.m->height, std::vector<uint8_t>());
    t->dirty = false;
    t->readable = !mark_non_readable;
    t->pack_source = int32_t(k);
    if (!s.reread) s.reread = std::move(reread);
    if (std::find(g.stand_ins.begin(), g.stand_ins.end(), t) == g.stand_ins.end()) g.stand_ins.push_back(t);
    RLOG("texture-pack", "LoadImage: source %d (%zu bytes, %dx%d, %d mips) is a stand-in served from pages (XXH3-128 in %.1f ms)", k,
         size, s.m->width, s.m->height, t->mip_count, hash_ms);
    return true;
}

bool adopt_text_asset(Texture2D* t, const TextAsset* text, bool mark_non_readable) {
    if (!g.active || !t || !text) return false;
    const size_t size = text->byte_size();
    auto range = g.by_size.equal_range(uint64_t(size));
    if (range.first == range.second) return false;
    const double t0 = now_seconds();
    uint8_t sample[16] = {};
    const bool have_sample = text->is_lazy() && text_asset_sample_xxh3(text, sample);
    int k = have_sample ? lookup_source_cache(text, sample) : -1;
    bool from_cache = k >= 0;
    if (k < 0) {
        uint8_t digest[16];
        {
            static profile::Counter* const timed = profile::counter("texture pack: LoadImage(TextAsset) source digest");
            profile::Scope scope(timed);
            if (!stream_text_asset_digest(text, digest)) return false;
        }
        for (auto it = range.first; it != range.second; ++it)
            if (source_matches(*g.sources[size_t(it->second)].m, digest)) k = it->second;
        if (k < 0) return false;
        if (have_sample) record_source_cache(text, sample, k);
    }
    Source& s = g.sources[size_t(k)];
    Reread reread = s.reread ? nullptr : reread_of(text);
    if (!reread && !s.reread) {
        RWARN("texture-pack", "LoadImage(TextAsset): source %d ('%s') is not persistent; falling back", k,
              text->name.c_str());
        return false;
    }
    t->set_loaded_image(s.m->width, s.m->height, std::vector<uint8_t>());
    t->dirty = false;
    t->readable = !mark_non_readable;
    t->pack_source = int32_t(k);
    if (!s.reread) s.reread = std::move(reread);
    if (std::find(g.stand_ins.begin(), g.stand_ins.end(), t) == g.stand_ins.end()) g.stand_ins.push_back(t);
    const double ms = (now_seconds() - t0) * 1000;
    RLOG("texture-pack", "LoadImage(TextAsset): source %d (%zu bytes, %dx%d, %d mips) is a stand-in (%s in %.1f ms)", k,
         size, s.m->width, s.m->height, t->mip_count, from_cache ? "source cache" : "XXH3-128", ms);
    return true;
}

bool is_stand_in(const Texture* t) { return source_of(t) != nullptr; }

// The source's encoded bytes, checked against the manifest; false if they can't be read again. A reread
// that fails, or gives other bytes, is dropped, so a later LoadImage of the source can give it one; and
// a loaded TextAsset with the source's digest, if there is one, takes its place now.
bool source_bytes(Source& s, std::vector<uint8_t>& storage, const uint8_t*& data, size_t& size) {
    auto read = [&](const Reread& r) {
        uint8_t digest[16];
        if (!r || !r(storage, data, size) || size != s.m->size) return false;
        xxh3_128(data, size, digest);
        return source_matches(*s.m, digest);
    };
    if (read(s.reread)) return true;
    const int k = int(&s - g.sources.data());
    if (s.reread) {
        g.stats.reread_rejected++;
        RWARN("texture-pack", "source %d: what its reread gave isn't its bytes (or nothing): dropped; looking for a loaded "
              "TextAsset with its XXH3-128", k);
        s.reread = nullptr;
    }
    Reread found = find_text_asset_by_digest(s);
    if (!read(found)) return false;
    s.reread = std::move(found);
    return true;
}

void materialize(Texture2D* t) {
    Source* s = source_of(t);
    if (!s) return;
    const int k = t->pack_source;
    if (!s->decoded)
        RWARN("texture-pack", "source %d reached other than by an equivalent page draw [%s]: decoding it", k,
              icalls::current_phase().c_str());
    std::vector<uint8_t> storage;
    const uint8_t* data = nullptr;
    size_t size = 0;
    if (!source_bytes(*s, storage, data, size)) {
        RERROR("texture-pack", "source %d: its bytes can't be read again; the texture stays empty", k);
        t->pack_source = -1;
        stand_in_gone(t);
        t->dirty = true;
        return;
    }
    // Decoding needs the source's size in CPU memory. With none, it stays a stand-in, and the next
    // use tries again; this one gets the default texture.
    try {
        if (!t->load_image(data, size, !t->readable)) {
            RERROR("texture-pack", "source %d: its bytes don't decode; the texture stays empty", k);
            t->pack_source = -1;
            stand_in_gone(t);
            t->dirty = true;
            return;
        }
    } catch (const std::bad_alloc&) {
        RERROR("texture-pack", "source %d: no memory to decode it now; it stays a stand-in", k);
        return;
    }
    s->decoded = true;  // load_image made it an ordinary texture (stand_in_gone)
}

void stand_in_gone(Texture2D* t) {
    if (!g.active) return;
    g.stand_ins.erase(std::remove(g.stand_ins.begin(), g.stand_ins.end(), t), g.stand_ins.end());
}

// --- mapping ---------------------------------------------------------------------------------

namespace {

struct CopyKey {
    uint64_t revision;
    int source, submesh;
    gfx::Sampler sampler;  // the frame a draw maps into depends on what its filter and wraps reach
};
struct CopyEntry {
    CopyKey key;
    int frame;  // -1: in no frame; -2: not mappable (no readable UVs, nothing drawn, a ruled-out sampler)
    std::shared_ptr<Mesh> copy;
};
std::unordered_map<const Mesh*, std::vector<CopyEntry>> g_copies;

// The texels a sampler can read for sample positions p0..p1 (in texels of one axis, already moved
// by whole units), inclusive. Point reads floor(p), bilinear floor(p - 0.5) and the next one. The
// GPU rounds positions to a sub-texel grid (1/256 on Direct3D 11) before it takes the floor, and
// interpolation is a little off: a margin of 1/64 texel covers both.
void footprint(double p0, double p1, bool point, int64_t& lo, int64_t& hi) {
    constexpr double d = 1.0 / 64;
    if (point) {
        lo = int64_t(std::floor(p0 - d));
        hi = int64_t(std::floor(p1 + d));
    } else {
        lo = int64_t(std::floor(p0 - 0.5 - d));
        hi = int64_t(std::floor(p1 - 0.5 + d)) + 1;
    }
}

// The texels of one axis a frame's page holds as the source's own: its rect and its border, but
// past the source's edge only if the border there holds what this wrap mode reads.
void frame_span(int x, int w, int border, int side, gfx::Wrap wrap, Edge edge, int64_t& lo, int64_t& hi) {
    lo = int64_t(x) - border;
    hi = int64_t(x) + w + border - 1;
    const bool past = (edge == kEdgeClamp && wrap == gfx::Wrap::Clamp) || (edge == kEdgeRepeat && wrap == gfx::Wrap::Repeat);
    if (!past) {
        lo = std::max<int64_t>(lo, 0);
        hi = std::min<int64_t>(hi, int64_t(side) - 1);
    }
}

// The smallest frame of `s` whose page holds every texel in [x0, x1] x [y0, y1] as the source's.
int find_frame(const Source& s, const gfx::Sampler& smp, int64_t x0, int64_t x1, int64_t y0, int64_t y1) {
    const int cx = int(std::clamp<int64_t>((x0 + x1) / 2, 0, s.m->width - 1)) / kIndexCell;
    const int cy = int(std::clamp<int64_t>((y0 + y1) / 2, 0, s.m->height - 1)) / kIndexCell;
    const size_t c = size_t(cy) * size_t(s.cols) + size_t(cx);
    int best = -1;
    for (uint32_t k = s.cell_start[c]; k < s.cell_start[c + 1]; k++) {
        const uint32_t i = s.cell_frames[k];
        const ManifestFrame& f = s.m->frames[i];
        int64_t lx, hx, ly, hy;
        frame_span(f.x, f.w, f.border, s.m->width, smp.wrap_u, s.m->edge, lx, hx);
        frame_span(f.y, f.h, f.border, s.m->height, smp.wrap_v, s.m->edge, ly, hy);
        if (x0 < lx || x1 > hx || y0 < ly || y1 > hy) continue;
        if (best < 0 || uint32_t(f.w) * f.h < uint32_t(s.m->frames[size_t(best)].w) * s.m->frames[size_t(best)].h) best = int(i);
    }
    return best;
}

// uv0 as a page copy can scale it: float or half components, at least u and v. Half components are
// copied as floats, which holds the same values.
bool copyable_uv(const Mesh* m) {
    const MeshBlob* b = m->channel(kUV);
    return b && b->dim >= 2 && b->dim <= 4 && (b->format == gfx::AttribFormat::Float32 || b->format == gfx::AttribFormat::Float16);
}

// The mesh again with its UVs scaled into the page: u' = u * (source width / page width), and the
// same for v. Both are powers of two, so the product is exact in float, and the GPU's interpolation
// and texel addressing of u' in the page give the very positions u gives in the source. uv0 keeps
// every other component it has, as it is; every other channel is copied as it is.
Mesh* page_copy(const Mesh* src, const ManifestSource& s, const ManifestPage& page) {
    if (!copyable_uv(src)) return nullptr;
    const int dim = src->channel(kUV)->dim;
    std::vector<uint8_t> uvb;
    if (!src->read_channel(kUV, gfx::AttribFormat::Float32, dim, uvb)) return nullptr;
    const float ku = float(s.width / page.width), kv = float(s.height / page.height);
    auto* m = new Mesh();
    m->hide_flags = 61;  // HideAndDontSave
    m->name = "texture pack copy";
    for (int ch = 0; ch < Mesh::kChannels; ch++) {
        const MeshBlob* b = src->channel(ch);
        if (!b) continue;
        if (ch == kUV) {
            auto* uv = reinterpret_cast<float*>(uvb.data());
            const size_t n = uvb.size() / (4 * size_t(dim));
            for (size_t i = 0; i < n; i++) {
                uv[size_t(dim) * i] *= ku;
                uv[size_t(dim) * i + 1] *= kv;
            }
            m->set_channel(ch, gfx::AttribFormat::Float32, dim, uvb.data(), int(n), false);
            continue;
        }
        std::vector<uint8_t> data;
        if (!src->read_channel(ch, b->format, b->dim, data)) {
            delete m;
            return nullptr;
        }
        m->set_channel(ch, b->format, b->dim, data.data(), int(b->count()), false);
    }
    m->set_submesh_count(src->submesh_count());
    for (int sm = 0; sm < src->submesh_count(); sm++) {
        std::vector<uint32_t> idx;
        if (!src->read_indices(sm, false, idx)) {
            delete m;
            return nullptr;
        }
        m->set_indices(sm, src->topology(sm), idx.data(), int(idx.size()), false, src->base_vertex(sm));
    }
    m->center = src->center;
    m->extents = src->extents;
    return m;
}

CopyEntry make_entry(Mesh* mesh, int k, int submesh, const gfx::Sampler& smp) {
    CopyEntry e{{mesh->revision(), k, submesh, smp}, -2, nullptr};
    std::vector<uint8_t> uvb;
    if (!copyable_uv(mesh) || !mesh->read_channel(kUV, gfx::AttribFormat::Float32, 2, uvb) || uvb.size() < 8) return e;
    const auto* uv = reinterpret_cast<const float*>(uvb.data());
    const size_t nv = uvb.size() / 8;
    // The UVs of the vertices the drawn submeshes use. Every sample of a triangle interpolates its
    // vertices' UVs with weights in 0..1, so the samples lie within these bounds.
    double u0 = INFINITY, u1 = -INFINITY, v0 = INFINITY, v1 = -INFINITY;
    bool any = false;
    for (int sm = submesh < 0 ? 0 : submesh, last = submesh < 0 ? mesh->submesh_count() - 1 : submesh; sm <= last; sm++) {
        std::vector<uint32_t> idx;
        if (!mesh->read_indices(sm, true, idx)) return e;
        for (uint32_t i : idx) {
            if (i >= nv) return e;
            const double u = uv[2 * i], v = uv[2 * i + 1];
            if (!std::isfinite(u) || !std::isfinite(v)) return e;
            u0 = std::min(u0, u);
            u1 = std::max(u1, u);
            v0 = std::min(v0, v);
            v1 = std::max(v1, v);
            any = true;
        }
    }
    if (!any) return e;
    const Source& s = g.sources[size_t(k)];
    const int W = s.m->width, H = s.m->height;
    // Repeat reads the same texels a whole unit away: the bounds' centre is moved into 0..1. The
    // other wrap modes read UVs as they are.
    const double ku = smp.wrap_u == gfx::Wrap::Repeat ? std::floor((u0 + u1) / 2) : 0;
    const double kv = smp.wrap_v == gfx::Wrap::Repeat ? std::floor((v0 + v1) / 2) : 0;
    if (std::fabs(u0) > 1e6 || std::fabs(u1) > 1e6 || std::fabs(v0) > 1e6 || std::fabs(v1) > 1e6) return e;
    const bool point = smp.filter == gfx::Filter::Point;
    int64_t x0, x1, y0, y1;
    footprint((u0 - ku) * W, (u1 - ku) * W, point, x0, x1);
    footprint((v0 - kv) * H, (v1 - kv) * H, point, y0, y1);
    e.frame = find_frame(s, smp, x0, x1, y0, y1);
    if (e.frame >= 0) {
        const ManifestFrame& f = s.m->frames[size_t(e.frame)];
        e.copy.reset(page_copy(mesh, *s.m, *g.pages[f.page].m));
        if (!e.copy) e.frame = -2;
        else g.stats.copies++;
    }
    return e;
}

}  // namespace

MapResult map(Texture2D* stand_in, Mesh* mesh, int submesh, const gfx::Sampler& sampler, Mapping& out) {
    Source* s = source_of(stand_in);
    if (!s || !mesh) return MapResult::Unsupported;
    // Mips the pages don't have, or anisotropy that reads past a texel's footprint, would sample
    // differently.
    if (stand_in->mip_count > 1 || (sampler.aniso > 1 && sampler.filter != gfx::Filter::Point)) return MapResult::Unsupported;
    const int k = stand_in->pack_source;
    std::vector<CopyEntry>& list = g_copies[mesh];
    const uint64_t rev = mesh->revision();
    // Entries of older revisions are stale: their source data is gone.
    list.erase(std::remove_if(list.begin(), list.end(), [&](const CopyEntry& e) { return e.key.revision != rev; }), list.end());
    CopyEntry* e = nullptr;
    for (CopyEntry& c : list)
        if (c.key.source == k && c.key.submesh == submesh && c.key.sampler == sampler) e = &c;
    if (!e) {
        if (list.size() >= 8) list.erase(list.begin());
        list.push_back(make_entry(mesh, k, submesh, sampler));
        e = &list.back();
    }
    if (e->frame == -2) return MapResult::Unsupported;
    if (e->frame < 0) return MapResult::NoFrame;
    const ManifestFrame& f = s->m->frames[size_t(e->frame)];
    out.mesh = e->copy;
    out.page = f.page;
    out.sampler = gfx::Sampler();
    out.sampler.filter = sampler.filter;
    out.sampler.wrap_u = out.sampler.wrap_v = gfx::Wrap::Repeat;
    out.sampler.aniso = 1;
    return MapResult::Mapped;
}

MapResult map_uv_rect(Texture2D* stand_in, double u0, double v0, double u1, double v1, const gfx::Sampler& sampler,
                      QuadMap& out) {
    Source* s = source_of(stand_in);
    if (!s) return MapResult::Unsupported;
    if (stand_in->mip_count > 1 || (sampler.aniso > 1 && sampler.filter != gfx::Filter::Point)) return MapResult::Unsupported;
    if (!std::isfinite(u0) || !std::isfinite(v0) || !std::isfinite(u1) || !std::isfinite(v1)) return MapResult::Unsupported;
    const double lo_u = std::min(u0, u1), hi_u = std::max(u0, u1);
    const double lo_v = std::min(v0, v1), hi_v = std::max(v0, v1);
    if (std::fabs(lo_u) > 1e6 || std::fabs(hi_u) > 1e6 || std::fabs(lo_v) > 1e6 || std::fabs(hi_v) > 1e6)
        return MapResult::Unsupported;
    const int W = s->m->width, H = s->m->height;
    const double ku = sampler.wrap_u == gfx::Wrap::Repeat ? std::floor((lo_u + hi_u) / 2) : 0;
    const double kv = sampler.wrap_v == gfx::Wrap::Repeat ? std::floor((lo_v + hi_v) / 2) : 0;
    const bool point = sampler.filter == gfx::Filter::Point;
    int64_t x0, x1, y0, y1;
    footprint((lo_u - ku) * W, (hi_u - ku) * W, point, x0, x1);
    footprint((lo_v - kv) * H, (hi_v - kv) * H, point, y0, y1);
    const int frame = find_frame(*s, sampler, x0, x1, y0, y1);
    if (frame < 0) return MapResult::NoFrame;
    const ManifestFrame& f = s->m->frames[size_t(frame)];
    const ManifestPage& pg = *g.pages[f.page].m;
    out.page = f.page;
    out.ku = float(W / pg.width);
    out.kv = float(H / pg.height);
    out.sampler = gfx::Sampler();
    out.sampler.filter = sampler.filter;
    out.sampler.wrap_u = out.sampler.wrap_v = gfx::Wrap::Repeat;
    out.sampler.aniso = 1;
    return MapResult::Mapped;
}

const char* map_result_name(MapResult r) {
    switch (r) {
        case MapResult::Mapped: return "mapped";
        case MapResult::NoFrame: return "in no single frame";
        default: return "unsupported";
    }
}

void forget_mesh(const Mesh* m) {
    if (g_copies.empty()) return;
    std::vector<CopyEntry> gone;
    if (!m) {
        for (auto& kv : g_copies)
            for (CopyEntry& e : kv.second) gone.push_back(std::move(e));
        g_copies.clear();
        return;  // `gone` drops the copies after the map is cleared
    }
    auto it = g_copies.find(m);
    if (it == g_copies.end()) return;
    gone = std::move(it->second);
    g_copies.erase(it);
}

// --- residency -------------------------------------------------------------------------------

namespace {

// Triggers' serials (Preloader::enqueue: a higher serial is read first, and its pages drop a lower
// one's prepared pages when room is short). A draw's group and a group named for now are in the upper
// band, newest first; a group named for later (PreloadPriority::kLater) is in the lower band, behind
// every one of them, newest first among themselves.
constexpr uint64_t kSerialNow = Preloader::kUpperBand;

// The budget's headroom for reading ahead while page i is drawn: the budget, less what is resident
// and in flight (`base_held`, computed before locking the preloader), less page i (about to load, if
// it isn't resident), less the pages already queued, being read or prepared. Each page counts once:
// page i is left out of the pending ones, and so is a pending page that is resident. i < 0: no page
// is being drawn (preload_group). Pages pending for a group named for later (the lower band of
// serials) aren't counted for a trigger of the upper band (min_serial): they are guesses the loader
// drops first, and counting them kept a scene named for now from being read (T2D's briefing named
// its level for later, and the tutorial after it found no headroom).
uint64_t active_resident_bytes() {
    uint64_t active = in_flight_bytes();
    for (const Page& p : g.pages) {
        if (!p.tex || p.slow) continue;  // pages in slower memory aren't the budget's
        if (p.pins > 0 || g.epoch < p.drawn_epoch + kActiveHeadroomFrames) active += p.device_bytes;
    }
    return active;
}

uint64_t active_ready_min_frame() {
    return g.epoch >= kActiveHeadroomFrames ? g.epoch - kActiveHeadroomFrames + 1 : 0;
}

size_t preload_headroom_locked(const Preloader::Batch& batch, int i, uint64_t min_serial, uint64_t base_held) {
    if (g.budget == kNoBudget) return SIZE_MAX;
    uint64_t held = base_held;
    if (i >= 0 && !g.pages[size_t(i)].tex) held += page_bytes(g.pages[size_t(i)]);
    batch.pending_pages(g.pending_scratch, min_serial, active_ready_min_frame());
    for (int q : g.pending_scratch)
        if (q != i && !g.pages[size_t(q)].tex) held += page_bytes(g.pages[size_t(q)]);
    return held >= uint64_t(g.budget) ? 0 : size_t(uint64_t(g.budget) - held);
}

// Queues the other pages of page i's groups for the worker, if the group hasn't been queued since
// its pages were last evicted. Only pages that fit the budget's headroom are queued, counting the
// pages already queued or prepared: the worker never reads more than the budget could take without
// evicting a page. A group that had to leave pages out is tried again at a draw from one of its
// pages in a later frame, once the headroom holds the smallest of them. The pages take no device
// memory until a draw needs them; then they load as any page does, by the budget's rules.
void schedule_groups(int i) {
    if (!g.preloader || size_t(i) >= g.groups_of_page.size()) return;
    for (uint32_t k : g.groups_of_page[size_t(i)]) {
        Group& gr = g.groups[k];
        const bool fresh = gr.scheduled != gr.generation;
        if (!fresh && !(gr.incomplete && gr.tried_epoch != g.epoch)) continue;
        gr.tried_epoch = g.epoch;
        const uint64_t base_held = g.budget == kNoBudget ? 0 : active_resident_bytes();
        const uint64_t min_ready = active_ready_min_frame();
        // Claim the whole group under one lock and notify once at the end, so the worker can't wake
        // between two pages of the group and evict a shared page whose serial hasn't been raised yet.
        Preloader::Batch batch(*g.preloader);
        size_t headroom = preload_headroom_locked(batch, i, kSerialNow, base_held);
        if (!fresh && headroom < gr.smallest_skipped) continue;  // nothing more fits yet
        if (fresh) {
            gr.scheduled = gr.generation;
            g.stats.groups_scheduled++;
        } else {
            g.stats.group_retries++;
        }
        const uint64_t serial = kSerialNow + ++g.trigger_serial;
        bool skipped = false;
        size_t smallest = SIZE_MAX;
        for (uint16_t q : gr.m->pages) {
            const Page& p = g.pages[q];
            if (int(q) == i || p.tex || p.bad || p.no_memory.waiting(g.epoch)) continue;
            uint64_t was = 0, rframe = 0;
            const bool pending = batch.pending(q, &was, &rframe);
            if (pending && was >= kSerialNow && rframe >= min_ready) continue;  // active in upper band: counted already
            // Not pending, or pending for a group named for later, which this headroom doesn't count: this draw's group
            // takes it over (moved up from the lower band, read before those guesses and dropped after them), charged
            // to the headroom as a new page is.
            const size_t need = page_bytes(p);
            if (need > headroom) {
                skipped = true;
                smallest = std::min(smallest, need);
                if (fresh) g.stats.preload_skipped++;
                continue;
            }
            const Preloader::Enqueued e = batch.claim(q, serial, true);
            if (e == Preloader::Enqueued::No) continue;
            if (headroom != SIZE_MAX) headroom -= need;
            if (pending) g.stats.draw_promoted++;
            if (!fresh) g.stats.preload_retried++;
        }
        gr.incomplete = skipped;
        gr.smallest_skipped = skipped ? smallest : 0;
    }
}

}  // namespace

namespace {

// preload_group for the group at `index` (its name for the trace).
int apply_group(uint32_t index, PreloadPriority priority, const std::string& name) {
    g.stats.hints++;
    // A scene is starting now: pages and fallbacks that had no memory in the last one are tried again at their next
    // draw. Not for a group named for later: a guess, which may come at every frame.
    if (priority == PreloadPriority::kNow) reset_retries();
    if (!g.preloader) return 0;
    const Group& gr = g.groups[index];
    const bool now = priority == PreloadPriority::kNow;
    const uint64_t serial = (now ? kSerialNow : 0) + ++g.trigger_serial;
    const uint64_t base_held = g.budget == kNoBudget ? 0 : active_resident_bytes();
    const uint64_t min_ready = active_ready_min_frame();
    // The lead: what this trigger may hold of the loader's memory, its pages counted as the loader charges them
    // (texels and compressed bytes), whether they are queued now or were pending already and are now this trigger's.
    // Within it, the loader can always make room for the group's next page by dropping older triggers' pages: its
    // own pages never push each other out, so a group bigger than the cap would stop the queue at its first page
    // that doesn't fit, behind pages prepared for it that the scene may draw much later. A group named for later
    // takes half, so a scene named for now still finds room beside it.
    const uint64_t lead = now ? uint64_t(g.preload_cap) : uint64_t(g.preload_cap / 2);
    uint64_t led = 0;
    int queued = 0, present = 0, skipped = 0, past_lead = 0;
    uint64_t bytes = 0;
    {
        // Claim the whole group under one lock and notify once at the end, so the worker can't wake
        // between two pages of the group and evict a shared page whose serial hasn't been raised yet.
        Preloader::Batch batch(*g.preloader);
        size_t headroom = preload_headroom_locked(batch, -1, now ? kSerialNow : 0, base_held);
        // In the group's order: a port lists first the pages the scene draws first.
        for (uint16_t q : gr.m->pages) {
            const Page& p = g.pages[q];
            if (p.tex || p.bad || p.no_memory.waiting(g.epoch)) {
                present += p.tex != nullptr;
                continue;
            }
            const uint64_t charge = uint64_t(g.reads[q].texel_bytes()) + uint64_t(g.reads[q].packed_bytes());
            if (!fits_budget(lead, led, charge)) {
                past_lead++;  // a later, smaller page may still fit
                continue;
            }
            uint64_t was = 0, rframe = 0;
            const bool pending = batch.pending(q, &was, &rframe);
            if (pending && was >= serial && rframe >= min_ready) {
                // Pending for a newer trigger (in the lower band: a newer name for later; in the upper: a newer draw or name
                // for now) or for this one: counted already, and not this trigger's to move.
                led += charge;
                present++;
                continue;
            }
            // The headroom counts the active pending pages of this trigger's band and above. A page pending for a lower
            // band (a name for later, taken over by a name for now) or a stale Ready page isn't in it: charged now, as a
            // new page is. Without the charge, a page named for later and then for now with another page of the headroom's
            // size reserved both.
            const bool counted = pending && (!now || was >= kSerialNow) && rframe >= min_ready;
            const size_t need = page_bytes(p);
            if (!counted && need > headroom) {
                skipped++;
                continue;
            }
            const Preloader::Enqueued e = batch.claim(q, serial, true);
            if (e == Preloader::Enqueued::No) {
                present += pending;
                continue;
            }
            led += charge;
            // Queued or moved up in the queue; one being read or prepared is this trigger's now, but not queued.
            if (e == Preloader::Enqueued::Adopted) present++;
            else queued++;
            if (!counted) {
                if (!pending) bytes += need;
                if (headroom != SIZE_MAX) headroom -= need;
            }
        }
    }
    g.stats.hint_queued += uint64_t(queued);
    g.stats.hint_present += uint64_t(present);
    g.stats.hint_skipped += uint64_t(skipped);
    g.stats.hint_past_lead += uint64_t(past_lead);
    if (g.trace)
        RLOG("texture-pack", "trace: frame %llu preload %s (%s): %d pages queued (%s new), %d resident or pending, %d past "
             "the budget's headroom, %d past the lead (%s of %s)", (unsigned long long)g.epoch, name.c_str(),
             now ? "now" : "later", queued, size_str(double(bytes)).c_str(), present, skipped, past_lead,
             size_str(double(led)).c_str(), size_str(double(lead)).c_str());
    return queued;
}

}  // namespace

int preload_group(const std::string& name, PreloadPriority priority) {
    if (!g.active) return -1;
    auto it = g.group_index.find(name);
    if (it == g.group_index.end()) {
        if (++g.stats.hints_unknown <= 8)
            RWARN("texture-pack", "preload: the pack has no group \"%s\"%s", name.c_str(),
                  g.stats.hints_unknown == 8 ? " (said for the first 8)" : "");
        return -1;
    }
    return apply_group(it->second, priority, name);
}

namespace {

// request_preload for the group at `index`; g_requests.mu is held.
int keep_request(uint32_t index, PreloadPriority priority) {
    Requests& r = g_requests;
    if (!g.preloader) return 0;
    // The same group already waiting: once, at the sooner of the two priorities. When the new
    // request upgrades or matches the queued priority, move it to the back so its applied serial
    // reflects the latest call (e.g. Preload(A, later), Preload(B, now), Preload(A, now) gives A
    // a newer serial than B). A later-priority call after an existing now-priority entry keeps the
    // entry where it is.
    for (size_t k = 0; k < r.count; k++)
        if (r.queue[k].group == index) {
            const PreloadPriority merged =
                (priority == PreloadPriority::kNow || r.queue[k].priority == PreloadPriority::kNow) ? PreloadPriority::kNow
                                                                                                    : PreloadPriority::kLater;
            if (priority == PreloadPriority::kNow || r.queue[k].priority == PreloadPriority::kLater) {
                for (size_t j = k + 1; j < r.count; j++) r.queue[j - 1] = r.queue[j];
                r.queue[r.count - 1].group = index;
                r.queue[r.count - 1].priority = merged;
            }
            return 1;
        }
    if (r.count == Requests::kMax) {
        r.dropped++;
        r.waiting.store(true, std::memory_order_release);
        return 0;
    }
    r.queue[r.count].group = index;
    r.queue[r.count].priority = priority;
    r.count++;
    r.waiting.store(true, std::memory_order_release);
    return 1;
}

}  // namespace

int request_preload(const std::string& name, PreloadPriority priority) {
    uint64_t warn = 0;  // the name no group has is said after the lock is let go
    {
        std::lock_guard<platform::Mutex> lk(g_requests.mu);
        Requests& r = g_requests;
        if (!r.open) return -1;
        // g.group_index and g.preloader stay as open() made them while `open` is true (close() clears it first).
        auto it = g.group_index.find(name);
        if (it != g.group_index.end()) return keep_request(it->second, priority);
        r.unknown++;
        r.waiting.store(true, std::memory_order_release);  // counted into g.stats when the main thread applies requests
        warn = ++r.warned;
    }
    if (warn <= 8)
        RWARN("texture-pack", "preload: the pack has no group \"%s\"%s", name.c_str(), warn == 8 ? " (said for the first 8)" : "");
    return -1;
}

namespace {

// The requests waiting (request_preload), applied on the main thread in the order they came.
void apply_requests() {
    if (!g_requests.waiting.load(std::memory_order_acquire)) return;
    Requests::Request taken[Requests::kMax];
    size_t n = 0;
    {
        std::lock_guard<platform::Mutex> lk(g_requests.mu);
        n = g_requests.count;
        std::copy(g_requests.queue, g_requests.queue + n, taken);
        g_requests.count = 0;
        g_requests.waiting.store(false, std::memory_order_relaxed);
        g.stats.hints_unknown += g_requests.unknown;
        g.stats.hints_dropped += g_requests.dropped;
        g_requests.unknown = g_requests.dropped = 0;
    }
    // In the order they came: a later request's serial is newer.
    for (size_t k = 0; k < n && g.active; k++) apply_group(taken[k].group, taken[k].priority, g.manifest.groups[taken[k].group].name);
}

}  // namespace

gfx::Texture* acquire(int i, Acquire* result) {
    Acquire dummy;
    Acquire& res = result ? *result : dummy;
    res = Acquire::Unusable;
    if (!g.active || i < 0 || size_t(i) >= g.pages.size()) return nullptr;
    Page& p = g.pages[size_t(i)];
    if (p.bad) return nullptr;
    p.lru = ++g.touches;
    g.drawn_in_window[size_t(i)] = 1;
    if (p.drawn_epoch != g.epoch) {
        p.drawn_epoch = g.epoch;
        g.frame_drawn++;
    }
    // Names the game's code gave since the last draw, then this page's groups: before this page's own load, so
    // the worker starts on the others while it loads.
    apply_requests();
    schedule_groups(i);
    if (p.tex) {
        p.pins++;
        res = Acquire::Ok;
        return p.tex.get();
    }
    res = Acquire::NoMemory;
    gfx::Device* dev = device();
    if (!dev || p.no_memory.waiting(g.epoch)) return nullptr;  // no memory earlier: not before its retry
    const auto no_memory = [&](const char* what, const std::string& why) -> gfx::Texture* {
        p.tex.reset();
        p.slow = false;
        p.no_memory.failed(g.epoch);
        g.stats.failed_allocations++;
        if (g.stats.failed_allocations <= 8)
            RERROR("texture-pack", "page %d (%dx%d): no %s memory for it (%s); its draws are drawn from their source, "
                   "decoded for them, and it is tried again in %llu frame%s%s", i, p.m->width, p.m->height, what,
                   why.c_str(), (unsigned long long)(p.no_memory.until - g.epoch), p.no_memory.until - g.epoch == 1 ? "" : "s",
                   g.stats.failed_allocations == 8 ? " (said for the first 8)" : "");
        return nullptr;
    };
    const auto unusable = [&](const std::string& why) -> gfx::Texture* {
        RERROR("texture-pack", "%s/%s (page %d): %s; its draws fall back to their source", g.dir.c_str(),
               page_location(g.manifest, size_t(i)).c_str(), i, why.c_str());
        p.tex.reset();
        p.slow = false;
        p.bad = true;
        res = Acquire::Unusable;
        return nullptr;
    };
    if (p.m->width > dev->max_texture_side() || p.m->height > dev->max_texture_side() || p.m->bytes > kMaxPageBytes ||
        p.m->stored > lz4_bound(kMaxPageBytes))
        return unusable("bigger than the device can make");
    const double t0 = now_seconds();
    const gfx::TextureDesc d = page_desc(*p.m);
    const size_t need = dev->texture_memory_for(d);
    struct Loading {
        Loading(int i) { g.loading = i; }
        ~Loading() { g.loading = -1; }
    } loading(i);
    if (!make_room(need)) {
        g.stats.over_budget++;
        if (g.stats.over_budget <= 4)
            RWARN("texture-pack", "page %d (%s) loads over the %s budget: %s resident are pinned or in use by the work in "
                  "progress, %s freed but still in use by the GPU%s", i, size_str(double(need)).c_str(),
                  size_str(double(g.budget)).c_str(), size_str(double(g.resident)).c_str(),
                  size_str(double(in_flight_bytes())).c_str(), g.stats.over_budget == 4 ? " (said for the first 4)" : "");
    }
    // The device texture first: if there is no memory for it, nothing is read.
    p.tex = create_own(dev, d);
    if (!p.tex && p.no_memory.streak == 0) {
        // Everything that may go goes, and it is tried once more. Only at the first failure of a run of them: its
        // retries don't evict every page again (a hitch at each).
        make_room(0, true);
        p.tex = create_own(dev, d);
    }
    // Still none: slower memory, where it stays (OpenOptions::slow_memory_bytes), rather than no memory at every
    // frame, each one evicting what may go and decoding the source for the draws.
    bool made_slow = false;
    if (!p.tex) made_slow = (p.tex = create_slow(dev, d, i, need)) != nullptr;
    if (!p.tex) {
        preload_pressure();
        return no_memory("device", "the device couldn't make the texture");
    }
    // Only a page made there by create_slow is the slower memory's. A page the device put in slower memory itself (a
    // numeric budget, whose pages aren't fast_memory_only: GXM spills them to LPDDR) stays the budget's, counted and
    // evicted by its rules.
    p.slow = made_slow && !dev->texture_in_fast_memory(p.tex.get());
    // A read on this thread, charged to the loader's cap while its buffers live (declared
    // before them, so it ends after they are freed on every path).
    struct MainRead {
        Preloader* pl = nullptr;
        void begin(Preloader* p, size_t bytes) {
            pl = p;
            if (pl) pl->begin_main_read(bytes);
        }
        void end() {
            if (pl) pl->end_main_read();
            pl = nullptr;
        }
        ~MainRead() { end(); }
    } main_read;
    std::vector<uint8_t> data;
    const uint8_t* texels = nullptr;
    // What the worker prepared: read from the pack's folder and checked against the manifest's
    // SHA-256 there, and (PC) expanded. A page it is reading now is waited for; a queued one is
    // taken off its queue and read here. The lease keeps its bytes counted until the upload is done.
    Prepared prepared;
    PageTimes prepared_times;
    Preloader::Take taken = Preloader::Take::Absent;
    if (g.preloader) {
        double waited = 0;
        taken = g.preloader->take(i, prepared, &waited);
        if (taken != Preloader::Take::Absent) {
            texels = prepared.data();
            prepared_times = prepared.times();
            g.stats.preload_hits++;
            if (taken == Preloader::Take::Waited) g.stats.preload_waits++;
        }
    }
    PageTimes times;
    if (!texels) {
        // A regular file right in the pack's folder, of the manifest's size, checked on the handle it
        // is read from, before anything is read or hashed; its SHA-256 checked before anything
        // decodes it; an LZ4 block decoded to exactly the page's bytes; on PC, RGBA 4444 expanded
        // in the buffer it was read or decoded into (read_page, as the worker does).
        std::string why;
        std::vector<uint8_t> packed;  // an LZ4 page's compressed bytes, freed before the upload
        // The frame waits for this read, and for what it waits on first (the preloader's read in progress, drained
        // for room or for the device): readers ahead of need (audio primes) give way to all of it, and to the quiet
        // spell after it (core/foreground_io.h).
        const io::ForegroundRead frame_waits;
        // One budget for the CPU buffers of both threads' reads: this read is charged to the
        // loader's cap from before its buffers are allocated until the upload is done, and comes
        // first (read-ahead gives way: Preloader::begin_main_read).
        main_read.begin(g.preloader.get(), g.reads[size_t(i)].texel_bytes() + g.reads[size_t(i)].packed_bytes());
        ReadResult rr = ReadResult::Invalid;
        if (!g.folder) {
            why = "the pack's folder isn't open";
        } else {
            // The device is this read's: the worker starts no piece of a read until it ends.
            struct MainIo {
                Preloader* pl;
                explicit MainIo(Preloader* p) : pl(p) {
                    if (pl) pl->begin_main_io();
                }
                ~MainIo() {
                    if (pl) pl->end_main_io();
                }
            } io(g.preloader.get());
            try {
                rr = read_page(*g.folder, g.reads[size_t(i)], data, packed, why, times);
            } catch (const std::bad_alloc&) {
                rr = ReadResult::NoMemory;
                why = "no memory for its buffers";
            }
        }
        g.stats.read_seconds += times.read;
        g.stats.verify_seconds += times.hash;
        g.stats.decode_seconds += times.decode;
        g.stats.main_buffers_peak = std::max(g.stats.main_buffers_peak, data.capacity() + packed.capacity());
        if (rr == ReadResult::NoMemory) {
            preload_pressure();
            return no_memory("CPU", why);
        }
        if (rr != ReadResult::Ok) return unusable(why);
        texels = data.data();
        g.stats.main_loads++;
    }
    dev->update_texture(p.tex.get(), 0, texels);
    prepared.reset();  // the copy is done: its buffer goes back to the preloader
    std::vector<uint8_t>().swap(data);  // and a read here frees its buffer, and its charge goes
    main_read.end();
    p.device_bytes = dev->texture_memory(p.tex.get());
    if (p.slow) {
        g.slow_resident += p.device_bytes;
        g.stats.slow_loads++;
        g.stats.slow_peak = std::max(g.stats.slow_peak, g.slow_resident + slow_in_flight_bytes());
        if (g.stats.slow_loads <= 8)
            RLOG("texture-pack", "page %d (%s) is in slower memory: no fast memory for it; it stays there while it is "
                 "drawn (%s of pages there, cap %s)%s", i, size_str(double(p.device_bytes)).c_str(),
                 size_str(double(g.slow_resident)).c_str(), size_str(double(g.slow_cap)).c_str(),
                 g.stats.slow_loads == 8 ? " (said for the first 8)" : "");
    } else {
        g.resident += p.device_bytes;
    }
    p.loads++;
    p.pins++;
    p.no_memory.succeeded();
    g.stats.loads++;
    g.window_loads++;
    note_peak();
    const double dt = now_seconds() - t0;
    g.stats.load_seconds += dt;
    if (taken == Preloader::Take::Absent) g.stats.main_load_seconds += dt;
    g.stats.worst_load = std::max(g.stats.worst_load, dt);
    if (g.trace) {
        // Where the read's time went, on whichever thread read it.
        const PageTimes& t = taken == Preloader::Take::Absent ? times : prepared_times;
        RLOG("texture-pack", "trace: frame %llu loads page %d (%u bytes, %u stored %s at %s) in %.2f ms, %s; open %.2f, "
             "read %.2f, SHA-256 %.2f, decode %.2f ms%s", (unsigned long long)g.epoch, i, p.m->bytes, p.m->stored,
             p.m->codec == kCodecLz4 ? "LZ4" : "uncompressed", page_location(g.manifest, size_t(i)).c_str(), dt * 1000,
             taken == Preloader::Take::Prepared ? "prepared ahead"
             : taken == Preloader::Take::Waited ? "prepared ahead, waited for"
                                                : "read here",
             0.0, t.read * 1000, t.hash * 1000, t.decode * 1000, taken == Preloader::Take::Absent ? "" : " on the worker");
    }
    res = Acquire::Ok;
    return p.tex.get();
}

gfx::Texture* fallback(Texture2D* stand_in) {
    Source* s = source_of(stand_in);
    gfx::Device* dev = device();
    if (!s || !dev) return nullptr;
    s->fallback_used = g.epoch;
    if (s->fallback) return s->fallback.get();
    if (s->fallback_retry.waiting(g.epoch)) return nullptr;
    const int k = stand_in->pack_source;
    std::vector<uint8_t> storage, rgba;
    const uint8_t* data = nullptr;
    size_t size = 0;
    int w = 0, h = 0;
    bool decoded = false;
    if (source_bytes(*s, storage, data, size)) {
        try {
            decoded = image::decode(data, size, rgba, w, h, true) && w == s->m->width && h == s->m->height;
        } catch (const std::bad_alloc&) {
            decoded = false;
        }
    }
    gfx::TextureDesc d;
    d.width = s->m->width;
    d.height = s->m->height;
    d.mips = 1;  // a stand-in that maps to pages has none
    d.format = gfx::Format::RGBA8;
    if (decoded) s->fallback = create_own(dev, d);
    if (!s->fallback) {
        s->fallback_retry.failed(g.epoch);
        g.stats.fallback_failures++;
        if (g.stats.fallback_failures <= 4)
            RERROR("texture-pack", "source %d: no memory to decode it for its draws either; they get the default "
                   "texture, and it is tried again in %llu frame%s%s", k,
                   (unsigned long long)(s->fallback_retry.until - g.epoch), s->fallback_retry.until - g.epoch == 1 ? "" : "s",
                   g.stats.fallback_failures == 4 ? " (said for the first 4)" : "");
        return nullptr;
    }
    s->fallback_retry.succeeded();
    dev->update_texture(s->fallback.get(), 0, rgba.data());
    g.stats.fallbacks++;
    return s->fallback.get();
}

void release(int i) {
    if (!g.active || i < 0 || size_t(i) >= g.pages.size()) return;
    Page& p = g.pages[size_t(i)];
    if (p.pins > 0) p.pins--;
    // Back within the budget as soon as nothing pending needs the pages.
    if (g.budget != kNoBudget && !fits_budget(g.budget, g.resident, in_flight_bytes())) make_room(0);
    note_peak();
}

void trim() {
    if (!g.active) return;
    apply_requests();  // names given after the frame's last draw
    // A fallback stays while each frame draws from it (its page still has no memory): decoding a big source again at
    // every frame took a second a frame. One not drawn from in the frame that ends goes, and so does one whose memory
    // the host's headroom for slower memory no longer holds (OpenOptions::slow_memory_allows: room for as much again),
    // so a kept fallback can't be what keeps its page out of that memory.
    gfx::Device* dev = gfx::existing_device();
    for (Source& s : g.sources) {
        if (!s.fallback) continue;
        const bool drawn = s.fallback_used == g.epoch;
        const bool room = !g.slow_allows || !dev || g.slow_allows(dev->texture_memory(s.fallback.get()));
        if (!drawn || !room) free_fallback(s);
    }
    // Pages in slower memory that no frame drew from for a while go: that memory is the CPU heaps' too.
    if (g.slow_cap) {
        bool freed = false;
        for (size_t i = 0; i < g.pages.size(); i++) {
            const Page& p = g.pages[i];
            if (p.slow && g.epoch >= p.drawn_epoch + kSlowIdleFrames && evictable(p, dev)) {
                evict(int(i));
                freed = true;
            }
        }
        if (freed) reset_retries();
    }
    g.epoch++;
    if (g.preloader) g.preloader->tick(g.epoch, kPreloadStaleFrames, kPreloadPoolFrames);
    if (g.budget == kNoBudget) return;
    if (!fits_budget(g.budget, g.resident, in_flight_bytes())) make_room(0);
    note_peak();
}

void count(Outcome o, Texture2D* stand_in) {
    g.stats.outcomes[int(o)]++;
    if (Source* s = source_of(stand_in)) s->outcomes[int(o)]++;
}

bool preloading() { return g.preloader != nullptr; }

void preload_test_pause(bool paused) {
    if (g.preloader) g.preloader->set_test_paused(paused);
}

void preload_test_delay_ms(int ms) {
    if (g.preloader) g.preloader->set_test_delay_ms(ms);
}

bool preload_settle(double seconds) {
    if (!g.preloader) return true;
    const double end = now_seconds() + seconds;
    while (!g.preloader->idle()) {
        if (now_seconds() > end) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

size_t resident_bytes() { return g.resident + g.slow_resident; }  // pages in slower memory too
size_t budget() { return g.budget; }
const std::string& manifest_sha256() { return g.manifest_sha256; }

FrameFigures take_frame() {
    FrameFigures f;
    if (!g.active) return f;
    const Stats& s = g.stats;
    const Stats& b = g.frame_base;
    f.resident = g.resident;
    f.in_flight = in_flight_bytes();
    f.drawn = g.frame_drawn;
    f.loads = uint32_t(s.loads - b.loads);
    f.evictions = uint32_t(s.evictions - b.evictions);
    f.waits = uint32_t(s.waits - b.waits);
    f.load_seconds = s.load_seconds - b.load_seconds;
    f.wait_seconds = s.wait_seconds - b.wait_seconds;
    f.redirected = uint32_t(s.outcomes[int(Outcome::Redirected)] - b.outcomes[int(Outcome::Redirected)]);
    for (Outcome o : {Outcome::DecodedNoFrame, Outcome::DecodedPass, Outcome::DecodedUnsupported, Outcome::DecodedPage,
                      Outcome::FallbackNoMemory})
        f.from_source += uint32_t(s.outcomes[int(o)] - b.outcomes[int(o)]);
    f.main_loads = uint32_t(s.main_loads - b.main_loads);
    f.preload_hits = uint32_t(s.preload_hits - b.preload_hits);
    f.preload_waits = uint32_t(s.preload_waits - b.preload_waits);
    f.main_load_seconds = s.main_load_seconds - b.main_load_seconds;
    f.main_read_seconds = s.read_seconds - b.read_seconds;
    f.main_hash_seconds = s.verify_seconds - b.verify_seconds;
    f.main_decode_seconds = s.decode_seconds - b.decode_seconds;
    if (g.preloader) {
        const Preloader::Counters c = g.preloader->counters();
        const Preloader::Counters& pb = g.preload_base;
        f.preload_queued = uint32_t(c.queued - pb.queued);
        f.preload_promoted = uint32_t(c.promoted - pb.promoted);
        f.preloaded = uint32_t(c.prepared - pb.prepared);
        f.preload_wasted = uint32_t(c.wasted - pb.wasted);
        f.preload_cancelled = uint32_t(c.cancelled - pb.cancelled + c.taken_over - pb.taken_over);
        f.preload_wait_seconds = c.wait_seconds - pb.wait_seconds;
        f.worker_seconds = c.worker_seconds - pb.worker_seconds;
        f.worker_read_seconds = c.worker_read_seconds - pb.worker_read_seconds;
        f.worker_gated_seconds = c.worker_gated_seconds - pb.worker_gated_seconds;
        f.worker_hash_seconds = c.worker_hash_seconds - pb.worker_hash_seconds;
        f.worker_decode_seconds = c.worker_decode_seconds - pb.worker_decode_seconds;
        f.prepared_bytes = c.held;
        g.preload_base = c;
    }
    f.hints = uint32_t(s.hints + s.hints_unknown - b.hints - b.hints_unknown);
    g.frame_base = g.stats;
    g.frame_drawn = 0;
    return f;
}

Snapshot snapshot() {
    Snapshot s;
    s.resident = g.resident;
    s.in_flight = in_flight_bytes();
    s.peak = g.stats.peak;
    s.budget = g.budget;
    s.worst_over = g.stats.worst_over;
    s.loads = g.stats.loads;
    s.evictions = g.stats.evictions;
    s.over_budget = g.stats.over_budget;
    s.copies = g.stats.copies;
    s.failed_allocations = g.stats.failed_allocations;
    s.fallbacks = g.stats.fallbacks;
    s.fallback_failures = g.stats.fallback_failures;
    s.reclaims = g.stats.reclaims;
    s.reclaim_evictions = g.stats.reclaim_evictions;
    s.reclaimed = g.stats.reclaimed;
    s.slow_resident = g.slow_resident;
    s.slow_in_flight = slow_in_flight_bytes();
    s.slow_peak = g.stats.slow_peak;
    s.slow_loads = g.stats.slow_loads;
    s.slow_evictions = g.stats.slow_evictions;
    s.slow_refused = g.stats.slow_refused;
    s.main_loads = g.stats.main_loads;
    s.preload_hits = g.stats.preload_hits;
    s.preload_waits = g.stats.preload_waits;
    s.preload_skipped = g.stats.preload_skipped;
    s.preload_pressure = g.stats.pressure;
    s.group_retries = g.stats.group_retries;
    s.preload_retried = g.stats.preload_retried;
    s.hints = g.stats.hints;
    s.hints_unknown = g.stats.hints_unknown;
    s.hint_queued = g.stats.hint_queued;
    s.hint_present = g.stats.hint_present;
    s.hint_skipped = g.stats.hint_skipped;
    s.hint_past_lead = g.stats.hint_past_lead;
    s.hints_dropped = g.stats.hints_dropped;
    s.draw_promoted = g.stats.draw_promoted;
    s.main_buffers_peak = g.stats.main_buffers_peak;
    s.main_decode_seconds = g.stats.decode_seconds;
    s.source_hashes = g.stats.source_hashes;
    s.text_hints = g.stats.text_hints;
    s.text_scans = g.stats.text_scans;
    s.text_hints_wrong = g.stats.text_hints_wrong;
    s.text_known = g.stats.text_known;
    s.reread_rejected = g.stats.reread_rejected;
    if (g.preloader) {
        const Preloader::Counters c = g.preloader->counters();
        s.preload_queued = c.queued;
        s.preload_promoted = c.promoted;
        s.preloaded = c.prepared;
        s.preload_failed = c.failed;
        s.preload_wasted = c.wasted;
        s.preload_cancelled = c.cancelled + c.taken_over;
        s.prepared_bytes = c.held;
        s.prepared_peak = c.peak_held;
        s.preload_leased = c.leased;
        s.preload_pooled = c.pooled;
        s.preload_reclaimed = c.reclaimed;
        s.pool_reuses = c.pool_reuses;
        s.worker_decode_seconds = c.worker_decode_seconds;
        s.worker_gated = c.worker_gated;
        s.main_io = c.main_io;
        s.main_io_waited = c.main_io_waited;
        s.buffers_peak = c.peak_with_main;
        s.main_yields = c.main_yields;
        s.main_dropped = c.main_dropped;
        s.main_drains = c.main_drains;
        s.preload_adopted = c.adopted;
    }
    for (const Page& p : g.pages) {
        s.pinned += p.pins > 0;
        s.bad += p.bad;
    }
    std::memcpy(s.outcomes, g.stats.outcomes, sizeof s.outcomes);
    return s;
}

PageState page_state(int i) {
    PageState st;
    if (!g.active || i < 0 || size_t(i) >= g.pages.size()) return st;
    const Page& p = g.pages[size_t(i)];
    st.resident = p.tex != nullptr;
    st.bad = p.bad;
    st.pins = p.pins;
    st.loads = p.loads;
    st.device_bytes = p.tex ? p.device_bytes : 0;
    st.slow = p.tex && p.slow;
    st.texture = p.tex.get();
    return st;
}

const Manifest& manifest() { return g.manifest; }
bool pages_rgba4444() { return !g.manifest.pages.empty() && g.manifest.pages[0].format == kRGBA4444; }

void log_window(int first, int last) {
    if (!g.active) return;
    size_t drawn = 0, drawn_pages = 0, resident_pages = 0;
    for (size_t i = 0; i < g.pages.size(); i++) {
        if (g.drawn_in_window[i]) {
            drawn += page_bytes(g.pages[i]);
            drawn_pages++;
        }
        resident_pages += g.pages[i].tex != nullptr;
    }
    char slow[96] = "";
    if (g.slow_cap)
        std::snprintf(slow, sizeof slow, "; in slower memory %.1f MiB, %.1f MiB in flight (run peak %.1f)",
                      mib(double(g.slow_resident)), mib(double(slow_in_flight_bytes())), mib(double(g.stats.slow_peak)));
    RLOG("texture-pack", "frames %d-%d: drawn %zu pages %.1f MiB; resident %zu pages %.1f MiB, %.1f MiB in flight (window "
         "peak %.1f, run peak %.1f)%s; loads %llu, evictions %llu",
         first, last, drawn_pages, mib(double(drawn)), resident_pages, mib(double(g.resident)), mib(double(in_flight_bytes())),
         mib(double(g.window_peak)), mib(double(g.stats.peak)), slow, (unsigned long long)g.window_loads,
         (unsigned long long)g.window_evictions);
    std::fill(g.drawn_in_window.begin(), g.drawn_in_window.end(), 0);
    g.window_loads = g.window_evictions = 0;
    g.window_peak = g.resident + in_flight_bytes();
}

void log_run_end() {
    if (!g.active) return;
    int decoded = 0, bad = 0;
    for (const Source& s : g.sources) decoded += s.decoded;
    for (const Page& p : g.pages) bad += p.bad;
    const uint64_t* o = g.stats.outcomes;
    RLOG("texture-pack",
         "run: %llu page loads (%.0f ms in all; on the main thread %.0f ms opening files, %.0f ms reading, %.0f ms SHA-256, "
         "%.0f ms decoding, its buffers at most %s for a page; worst %.1f ms), %llu evictions, %llu waits for the GPU (%.0f ms), peak %s "
         "(resident and in flight, as the device allocates; budget %s, at most %s over), %llu loads "
         "over budget, %llu failed allocations, %d pages unusable; %llu reclaims by other allocations (%llu pages, %s); "
         "draws: %llu to pages, %llu texture-independent, decoded "
         "for %llu in no frame, %llu by pass, %llu unsupported, %llu by a page that failed, %llu from a fallback (%llu made, "
         "%llu without memory); %llu mesh copies; %d sources decoded; %llu LoadImages of a source's size identified by XXH3-128 "
         "in %.0f ms, their TextAssets found %llu times by TextAsset.bytes' hint and %llu by comparing bytes (%llu hints "
         "wrong), already known %llu times; %llu rereads gave other bytes",
         (unsigned long long)g.stats.loads, g.stats.load_seconds * 1000, 0.0, g.stats.read_seconds * 1000,
         g.stats.verify_seconds * 1000, g.stats.decode_seconds * 1000, size_str(double(g.stats.main_buffers_peak)).c_str(),
         g.stats.worst_load * 1000, (unsigned long long)g.stats.evictions, (unsigned long long)g.stats.waits,
         g.stats.wait_seconds * 1000, size_str(double(g.stats.peak)).c_str(),
         g.budget == kNoBudget ? "none" : size_str(double(g.budget)).c_str(), size_str(double(g.stats.worst_over)).c_str(),
         (unsigned long long)g.stats.over_budget, (unsigned long long)g.stats.failed_allocations, bad,
         (unsigned long long)g.stats.reclaims, (unsigned long long)g.stats.reclaim_evictions,
         size_str(double(g.stats.reclaimed)).c_str(),
         (unsigned long long)o[int(Outcome::Redirected)], (unsigned long long)o[int(Outcome::Independent)],
         (unsigned long long)o[int(Outcome::DecodedNoFrame)], (unsigned long long)o[int(Outcome::DecodedPass)],
         (unsigned long long)o[int(Outcome::DecodedUnsupported)], (unsigned long long)o[int(Outcome::DecodedPage)],
         (unsigned long long)o[int(Outcome::FallbackNoMemory)], (unsigned long long)g.stats.fallbacks,
         (unsigned long long)g.stats.fallback_failures, (unsigned long long)g.stats.copies, decoded,
         (unsigned long long)g.stats.source_hashes, g.stats.source_hash_ms,
         (unsigned long long)g.stats.text_hints, (unsigned long long)g.stats.text_scans,
         (unsigned long long)g.stats.text_hints_wrong, (unsigned long long)g.stats.text_known,
         (unsigned long long)g.stats.reread_rejected);
    if (g.slow_cap)
        RLOG("texture-pack", "slower memory: %llu page loads there, %llu evictions from there, %llu pages found no room "
             "there; peak %s (cap %s)", (unsigned long long)g.stats.slow_loads, (unsigned long long)g.stats.slow_evictions,
             (unsigned long long)g.stats.slow_refused, size_str(double(g.stats.slow_peak)).c_str(),
             size_str(double(g.slow_cap)).c_str());
    if (g.preloader) {
        const Preloader::Counters c = g.preloader->counters();
        RLOG("texture-pack",
             "loading ahead: %llu loads read on the main thread (%.0f ms), %llu from pages prepared ahead (%llu of them "
             "waited for, %.0f ms); %llu groups queued, %llu pages queued, %llu prepared (%.0f ms on the worker: %.0f ms "
             "opening files, %.0f ms reading, %.0f ms SHA-256, %.0f ms decoding; %llu pieces of its reads held back %.0f ms "
             "while the main thread read), %llu "
             "failed there, %llu wasted (%s, prepared and not drawn), %llu cancelled or taken over, %llu claimed back by a "
             "draw after a cancel; %llu not queued for the budget's headroom, %llu queued by %llu retries; %llu cancels by "
             "budget pressure; %llu reads into pooled buffers; at "
             "most %s held (cap %s); main-thread reads in the same cap: %llu, %llu of them made room (%llu prepared "
             "pages dropped, %llu reads waited for, %.0f ms), at most %s held with the loader's; %llu main reads waited "
             "%.1f ms for a call the worker had in flight",
             (unsigned long long)g.stats.main_loads, g.stats.main_load_seconds * 1000, (unsigned long long)g.stats.preload_hits,
             (unsigned long long)g.stats.preload_waits, c.wait_seconds * 1000, (unsigned long long)g.stats.groups_scheduled,
             (unsigned long long)c.queued, (unsigned long long)c.prepared, c.worker_seconds * 1000,
             0.0, c.worker_read_seconds * 1000, c.worker_hash_seconds * 1000,
             c.worker_decode_seconds * 1000, (unsigned long long)c.worker_gated, c.worker_gated_seconds * 1000,
             (unsigned long long)c.failed, (unsigned long long)c.wasted, size_str(double(c.wasted_bytes)).c_str(),
             (unsigned long long)(c.cancelled + c.taken_over), (unsigned long long)c.reclaimed,
             (unsigned long long)g.stats.preload_skipped, (unsigned long long)g.stats.preload_retried,
             (unsigned long long)g.stats.group_retries, (unsigned long long)g.stats.pressure,
             (unsigned long long)c.pool_reuses, size_str(double(c.peak_held)).c_str(),
             size_str(double(g.preload_cap)).c_str(), (unsigned long long)c.main_reads, (unsigned long long)c.main_yields,
             (unsigned long long)c.main_dropped, (unsigned long long)c.main_drains, c.main_drain_seconds * 1000,
             size_str(double(c.peak_with_main)).c_str(), (unsigned long long)c.main_io_waited, c.main_io_wait_seconds * 1000);
        size_t named = 0;
        for (const ManifestGroup& mg : g.manifest.groups) named += mg.named();
        RLOG("texture-pack",
             "groups named by the game's code: %llu calls (%llu for no group of the pack, %llu dropped from a full request "
             "queue; %d named groups), %llu pages queued, %llu resident or pending already, %llu past the budget's headroom, "
             "%llu past the lead; pending pages taken over by a newer trigger: %llu moved up in the queue (%llu by a draw's "
             "group), %llu being read or prepared", (unsigned long long)(g.stats.hints + g.stats.hints_unknown),
             (unsigned long long)g.stats.hints_unknown, (unsigned long long)g.stats.hints_dropped, int(named),
             (unsigned long long)g.stats.hint_queued, (unsigned long long)g.stats.hint_present,
             (unsigned long long)g.stats.hint_skipped, (unsigned long long)g.stats.hint_past_lead, (unsigned long long)c.promoted,
             (unsigned long long)g.stats.draw_promoted, (unsigned long long)c.adopted);
    }
}

}  // namespace radical::render::texture_pack
