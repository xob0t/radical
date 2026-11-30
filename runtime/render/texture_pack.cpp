// Texture packs (texture_pack.h): stand-ins, mapping, page residency.
#include "render/texture_pack.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <unordered_map>

#include "assets/asset_objects.h"
#include "assets/assets.h"
#include "core/log.h"
#include "core/sha256.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "scripting/icalls.h"

namespace radical::render::texture_pack {

namespace {

constexpr int kCell = 64;  // texels per side of a cell of a source's frame index
constexpr int kUV = 4;     // VertexAttribute.TexCoord0

struct Source {
    const ManifestSource* m = nullptr;
    int cols = 0, rows = 0;
    std::vector<std::vector<uint32_t>> cells;  // frame indices overlapping each kCell square
    Reread reread;
    bool decoded = false;  // materialized at least once
    uint64_t outcomes[int(Outcome::Count)] = {};
};

struct Page {
    const ManifestPage* m = nullptr;
    std::unique_ptr<gfx::Texture> tex;
    size_t device_bytes = 0;
    bool bad = false;  // missing or damaged: never used
    int pins = 0;
    int64_t lru = 0;
    uint32_t loads = 0;
};

struct Stats {
    uint64_t loads = 0, evictions = 0, over_budget = 0, copies = 0, independence_checks = 0, pass_checks = 0;
    uint64_t outcomes[int(Outcome::Count)] = {};
    double load_seconds = 0, worst_load = 0, verify_seconds = 0, wait_seconds = 0;
    uint64_t waits = 0;
    size_t peak = 0;  // resident + in flight
};

struct State {
    bool active = false;
    bool strict = false;
    std::string dir, path;
    size_t budget = 0;
    Manifest manifest;
    std::vector<Source> sources;
    std::vector<Page> pages;
    std::unordered_multimap<uint64_t, int> by_size;  // encoded size -> source
    std::vector<Texture2D*> stand_ins;
    size_t resident = 0;
    std::deque<std::pair<uint64_t, size_t>> in_flight;  // (fence, bytes) of evicted pages the GPU may still read
    int64_t touches = 0;
    Stats stats;
    uint64_t window_loads = 0, window_evictions = 0;
    size_t window_peak = 0;
    std::vector<char> drawn_in_window;
};
State g;

double now_seconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

double mib(double b) { return b / (1024.0 * 1024.0); }

std::string size_str(double b) {
    char s[32];
    if (b < 1024 * 1024) std::snprintf(s, sizeof s, "%.1f KiB", b / 1024);
    else std::snprintf(s, sizeof s, "%.1f MiB", mib(b));
    return s;
}

bool read_file(const std::string& path, std::vector<uint8_t>& out, size_t limit) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (n < 0 || size_t(n) > limit) {
        std::fclose(f);
        return false;
    }
    out.resize(size_t(n));
    bool ok = std::fread(out.data(), 1, out.size(), f) == out.size();
    std::fclose(f);
    return ok;
}

size_t in_flight_bytes() {
    gfx::Device* dev = gfx::existing_device();
    // Fences may pass out of order (each page waits for the last scene that used it).
    g.in_flight.erase(std::remove_if(g.in_flight.begin(), g.in_flight.end(),
                                     [&](const std::pair<uint64_t, size_t>& f) { return !dev || dev->fence_done(f.first); }),
                      g.in_flight.end());
    size_t n = 0;
    for (auto& f : g.in_flight) n += f.second;
    return n;
}

void note_peak() {
    const size_t held = g.resident + in_flight_bytes();
    g.stats.peak = std::max(g.stats.peak, held);
    g.window_peak = std::max(g.window_peak, held);
}

void evict(int i) {
    Page& p = g.pages[size_t(i)];
    if (!p.tex) return;
    // The device frees it once the GPU is done with what used it: until then it still takes memory.
    if (gfx::Device* dev = gfx::existing_device()) g.in_flight.push_back({dev->release_fence(p.tex.get()), p.device_bytes});
    p.tex.reset();
    g.resident -= p.device_bytes;
    g.stats.evictions++;
    g.window_evictions++;
}

// Makes `need` more bytes fit the budget: evicts unpinned pages, least recently drawn first, then
// waits for the GPU to finish with evicted ones. False if they still don't fit: everything left is
// pinned, or in use by work the device can't finish yet (GXM's scene in progress).
bool make_room(size_t need) {
    if (!g.budget) return true;
    auto fits = [&] { return g.resident + in_flight_bytes() + need <= g.budget; };
    while (!fits()) {
        int victim = -1;
        for (size_t i = 0; i < g.pages.size(); i++) {
            const Page& p = g.pages[i];
            if (!p.tex || p.pins > 0) continue;
            if (victim < 0 || p.lru < g.pages[size_t(victim)].lru) victim = int(i);
        }
        if (victim < 0) break;
        evict(victim);
    }
    gfx::Device* dev = gfx::existing_device();
    while (!fits() && dev && !g.in_flight.empty()) {
        const double t0 = now_seconds();
        const bool done = dev->wait_fence(g.in_flight.front().first);
        g.stats.wait_seconds += now_seconds() - t0;
        g.stats.waits++;
        if (!done) break;
    }
    return fits();
}

size_t device_bytes_of(const ManifestPage& m) {
#ifdef __vita__
    return m.bytes;  // uploaded as it is
#else
    return size_t(m.width) * m.height * 4;  // D3D11: RGBA 4444 is expanded to RGBA8
#endif
}

Source* source_of(const Texture* t) {
    if (!g.active || !t || t->class_id != ClassID::Texture2D) return nullptr;
    const int k = static_cast<const Texture2D*>(t)->pack_source;
    return k >= 0 && size_t(k) < g.sources.size() ? &g.sources[size_t(k)] : nullptr;
}

// A persistent TextAsset whose bytes are these: the fallback reads them from it.
Reread find_text_asset(const uint8_t* data, size_t size) {
    for (Object* o : assets::loaded()) {
        if (!o || o->class_id != ClassID::TextAsset) continue;
        auto* ta = static_cast<TextAsset*>(o);
        if (ta->bytes.size() != size || std::memcmp(ta->bytes.data(), data, size) != 0) continue;
        serialize::ObjectHandle h = assets::handle_of(o);
        if (!h) continue;
        return [h](std::vector<uint8_t>&, const uint8_t*& d, size_t& n) {
            auto* t = dynamic_cast<TextAsset*>(assets::load(h));
            if (!t) return false;
            d = reinterpret_cast<const uint8_t*>(t->bytes.data());
            n = t->bytes.size();
            return true;
        };
    }
    return nullptr;
}

}  // namespace

bool open(const std::string& manifest_path, size_t budget_bytes) {
    close();
    std::vector<uint8_t> data;
    if (!read_file(manifest_path, data, size_t(1) << 30)) {
        RERROR("texture-pack", "cannot read %s", manifest_path.c_str());
        return false;
    }
    Manifest m;
    std::string why;
    if (!parse_manifest(data.data(), data.size(), m, why)) {
        RERROR("texture-pack", "%s: %s", manifest_path.c_str(), why.c_str());
        return false;
    }
    g.manifest = std::move(m);
    g.path = manifest_path;
    size_t slash = manifest_path.find_last_of("/\\");
    g.dir = slash == std::string::npos ? "." : manifest_path.substr(0, slash);
    g.budget = budget_bytes;
    if (const char* e = std::getenv("RADICAL_TEXTURE_PACK_STRICT")) g.strict = std::atoi(e) != 0;
    g.pages.resize(g.manifest.pages.size());
    for (size_t i = 0; i < g.pages.size(); i++) {
        g.pages[i].m = &g.manifest.pages[i];
        g.pages[i].device_bytes = device_bytes_of(g.manifest.pages[i]);
    }
    g.sources.resize(g.manifest.sources.size());
    size_t frames = 0;
    for (size_t k = 0; k < g.sources.size(); k++) {
        Source& s = g.sources[k];
        s.m = &g.manifest.sources[k];
        s.cols = (s.m->width + kCell - 1) / kCell;
        s.rows = (s.m->height + kCell - 1) / kCell;
        s.cells.assign(size_t(s.cols) * s.rows, {});
        for (uint32_t i = 0; i < s.m->frames.size(); i++) {
            const ManifestFrame& f = s.m->frames[i];
            for (int cy = f.y / kCell; cy <= (f.y + f.h - 1) / kCell; cy++)
                for (int cx = f.x / kCell; cx <= (f.x + f.w - 1) / kCell; cx++) s.cells[size_t(cy) * s.cols + cx].push_back(i);
        }
        frames += s.m->frames.size();
        g.by_size.emplace(s.m->size, int(k));
    }
    g.drawn_in_window.assign(g.pages.size(), 0);
    g.active = true;
    size_t total = 0;
    for (const Page& p : g.pages) total += p.m->bytes;
    RLOG("texture-pack", "%s: %zu sources, %zu frames, %zu pages (%.1f MiB as %s); budget %s", manifest_path.c_str(),
         g.sources.size(), frames, g.pages.size(), mib(double(total)), pages_rgba4444() ? "RGBA 4444" : "RGBA8",
         g.budget ? (size_str(double(g.budget)) + " of device memory").c_str() : "none");
    if (g.strict) RLOG("texture-pack", "strict: a draw that maps into no frame decodes its source");
    return true;
}

void close() {
    for (Texture2D* t : g.stand_ins) {
        t->pack_source = -1;  // an empty texture from here on
        t->dirty = true;
    }
    g.stand_ins.clear();
    for (size_t i = 0; i < g.pages.size(); i++) g.pages[i].tex.reset();
    forget_mesh(nullptr);
    g = State();
}

bool active() { return g.active; }
bool strict() { return g.strict; }

bool adopt(Texture2D* t, const uint8_t* data, size_t size, bool mark_non_readable, Reread reread) {
    if (!g.active || !t || !data) return false;
    auto range = g.by_size.equal_range(uint64_t(size));
    if (range.first == range.second) return false;
    uint8_t digest[32];
    sha256(data, size, digest);
    int k = -1;
    for (auto it = range.first; it != range.second; ++it)
        if (std::memcmp(g.sources[size_t(it->second)].m->sha256, digest, 32) == 0) k = it->second;
    if (k < 0) return false;
    Source& s = g.sources[size_t(k)];
    if (!reread) reread = find_text_asset(data, size);
    if (!reread) {
        RWARN("texture-pack", "LoadImage: source %d's bytes are in no persistent TextAsset, so a fallback couldn't read them "
              "again: decoded as usual", k);
        return false;
    }
    // Only now is the texture changed: as LoadImage leaves it, with no pixels.
    t->set_loaded_image(s.m->width, s.m->height, std::vector<uint8_t>());
    t->dirty = false;
    t->readable = !mark_non_readable;
    t->pack_source = int16_t(k);
    if (!s.reread) s.reread = std::move(reread);
    if (std::find(g.stand_ins.begin(), g.stand_ins.end(), t) == g.stand_ins.end()) g.stand_ins.push_back(t);
    RLOG("texture-pack", "LoadImage: source %d (%zu bytes, %dx%d, %d mips) is a stand-in served from pages", k, size,
         s.m->width, s.m->height, t->mip_count);
    return true;
}

bool is_stand_in(const Texture* t) { return source_of(t) != nullptr; }

void materialize(Texture2D* t) {
    Source* s = source_of(t);
    if (!s) return;
    const int k = t->pack_source;
    t->pack_source = -1;  // from here on an ordinary texture
    g.stand_ins.erase(std::remove(g.stand_ins.begin(), g.stand_ins.end(), t), g.stand_ins.end());
    if (!s->decoded)
        RWARN("texture-pack", "source %d reached other than by an equivalent page draw [%s]: decoding it", k,
              icalls::current_phase().c_str());
    s->decoded = true;
    std::vector<uint8_t> storage;
    const uint8_t* data = nullptr;
    size_t size = 0;
    uint8_t digest[32];
    if (!s->reread || !s->reread(storage, data, size) || size != s->m->size || (sha256(data, size, digest), std::memcmp(digest, s->m->sha256, 32) != 0)) {
        RERROR("texture-pack", "source %d: its bytes can't be read again; the texture stays empty", k);
        t->dirty = true;
        return;
    }
    if (!t->load_image(data, size, !t->readable)) RERROR("texture-pack", "source %d: its bytes don't decode", k);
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
};
struct CopyEntry {
    CopyKey key;
    int frame;  // -1: in no frame; -2: not mappable (no readable UVs, nothing drawn)
    double ku, kv;
    bool inside;  // every UV in 0..1
    std::shared_ptr<Mesh> copy;
};
std::unordered_map<const Mesh*, std::vector<CopyEntry>> g_copies;

// The frame of `s` holding every UV of `uv` (after moving the bounds' centre into 0..1 by whole
// units), the smallest if several do. -1 if none.
int find_frame(const Source& s, double u0, double u1, double v0, double v1, double& ku, double& kv) {
    ku = std::floor((u0 + u1) / 2);
    kv = std::floor((v0 + v1) / 2);
    const int W = s.m->width, H = s.m->height;
    const double x0 = (u0 - ku) * W, x1 = (u1 - ku) * W, y0 = (v0 - kv) * H, y1 = (v1 - kv) * H;
    const double eps = 1.0 / 256;
    int cx = std::clamp(int((x0 + x1) / 2) / kCell, 0, s.cols - 1);
    int cy = std::clamp(int((y0 + y1) / 2) / kCell, 0, s.rows - 1);
    int best = -1;
    for (uint32_t i : s.cells[size_t(cy) * s.cols + cx]) {
        const ManifestFrame& f = s.m->frames[i];
        if (x0 < f.x - eps || x1 > f.x + f.w + eps || y0 < f.y - eps || y1 > f.y + f.h + eps) continue;
        if (best < 0 || uint32_t(f.w) * f.h < uint32_t(s.m->frames[size_t(best)].w) * s.m->frames[size_t(best)].h) best = int(i);
    }
    return best;
}

// The mesh again with its UVs moved from the source into the page: u' = (u * W + px - x) / page
// width, and the same for v, in double and rounded once, so UVs on whole texels stay exact. Every
// other channel shares the source's interned data.
Mesh* page_copy(const Mesh* src, const ManifestSource& s, const ManifestFrame& f, const ManifestPage& page) {
    std::vector<uint8_t> uvb;
    if (!src->get_channel(kUV, gfx::AttribFormat::Float32, 2, uvb)) return nullptr;
    auto* m = new Mesh();
    m->hide_flags = 61;  // HideAndDontSave
    m->name = "texture pack copy";
    for (int ch = 0; ch < Mesh::kChannels; ch++) {
        const MeshBlob* b = src->channel(ch);
        if (!b) continue;
        if (ch == kUV) {
            auto* uv = reinterpret_cast<float*>(uvb.data());
            const size_t n = uvb.size() / 8;
            for (size_t i = 0; i < n; i++) {
                uv[2 * i] = float((double(uv[2 * i]) * s.width + (double(f.px) - f.x)) / page.width);
                uv[2 * i + 1] = float((double(uv[2 * i + 1]) * s.height + (double(f.py) - f.y)) / page.height);
            }
            m->set_channel(ch, gfx::AttribFormat::Float32, 2, uvb.data(), int(n), false);
            continue;
        }
        std::vector<uint8_t> data;
        if (!src->get_channel(ch, b->format, b->dim, data)) {
            delete m;
            return nullptr;
        }
        m->set_channel(ch, b->format, b->dim, data.data(), int(b->count()), false);
    }
    m->set_submesh_count(src->submesh_count());
    for (int sm = 0; sm < src->submesh_count(); sm++) {
        std::vector<uint32_t> idx;
        if (!src->get_indices(sm, false, idx)) {
            delete m;
            return nullptr;
        }
        m->set_indices(sm, src->topology(sm), idx.data(), int(idx.size()), false, src->base_vertex(sm));
    }
    m->center = src->center;
    m->extents = src->extents;
    return m;
}

CopyEntry make_entry(Mesh* mesh, int k, int submesh) {
    CopyEntry e{{mesh->revision(), k, submesh}, -2, 0, 0, false, nullptr};
    std::vector<uint8_t> uvb;
    if (!mesh->get_channel(kUV, gfx::AttribFormat::Float32, 2, uvb) || uvb.size() < 8) return e;
    const auto* uv = reinterpret_cast<const float*>(uvb.data());
    const size_t nv = uvb.size() / 8;
    // The UVs of the vertices the drawn submeshes use.
    double u0 = INFINITY, u1 = -INFINITY, v0 = INFINITY, v1 = -INFINITY;
    bool any = false;
    for (int sm = submesh < 0 ? 0 : submesh, last = submesh < 0 ? mesh->submesh_count() - 1 : submesh; sm <= last; sm++) {
        std::vector<uint32_t> idx;
        if (!mesh->get_indices(sm, true, idx)) return e;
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
    e.inside = u0 >= 0 && u1 <= 1 && v0 >= 0 && v1 <= 1;
    e.frame = find_frame(s, u0, u1, v0, v1, e.ku, e.kv);
    if (e.frame >= 0) {
        const ManifestFrame& f = s.m->frames[size_t(e.frame)];
        e.copy.reset(page_copy(mesh, *s.m, f, *g.pages[f.page].m));
        if (!e.copy) e.frame = -2;
        else g.stats.copies++;
    }
    return e;
}

// Whether wrap mode w on an axis reads the same texels from the page as from the source, for UVs
// moved by k whole units: Repeat does when the page side divides the source's (or k is 0);
// the others only for UVs already in 0..1.
bool wrap_ok(gfx::Wrap w, double k, bool inside, int source_side, int page_side) {
    if (w == gfx::Wrap::Repeat) return k == 0 || source_side % page_side == 0;
    return k == 0 && inside;
}

}  // namespace

MapResult map(Texture2D* stand_in, Mesh* mesh, int submesh, const gfx::Sampler& sampler, Mapping& out) {
    Source* s = source_of(stand_in);
    if (!s || !mesh) return MapResult::Unsupported;
    // Mips the pages don't have, or anisotropy that reads past a texel's footprint, would sample
    // differently.
    if (stand_in->mip_count > 1 || sampler.aniso > 1) return MapResult::Unsupported;
    const int k = stand_in->pack_source;
    std::vector<CopyEntry>& list = g_copies[mesh];
    const uint64_t rev = mesh->revision();
    // Entries of older revisions are stale: their source data is gone.
    list.erase(std::remove_if(list.begin(), list.end(), [&](const CopyEntry& e) { return e.key.revision != rev; }), list.end());
    CopyEntry* e = nullptr;
    for (CopyEntry& c : list)
        if (c.key.source == k && c.key.submesh == submesh) e = &c;
    if (!e) {
        if (list.size() >= 8) list.erase(list.begin());
        list.push_back(make_entry(mesh, k, submesh));
        e = &list.back();
    }
    if (e->frame == -2) return MapResult::Unsupported;
    if (e->frame < 0) return MapResult::NoFrame;
    const ManifestFrame& f = s->m->frames[size_t(e->frame)];
    const ManifestPage& pg = *g.pages[f.page].m;
    if (!wrap_ok(sampler.wrap_u, e->ku, e->inside, s->m->width, pg.width) ||
        !wrap_ok(sampler.wrap_v, e->kv, e->inside, s->m->height, pg.height))
        return MapResult::Unsupported;
    out.mesh = e->copy;
    out.page = f.page;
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

gfx::Texture* acquire(int i) {
    if (!g.active || i < 0 || size_t(i) >= g.pages.size()) return nullptr;
    Page& p = g.pages[size_t(i)];
    if (p.bad) return nullptr;
    p.lru = ++g.touches;
    g.drawn_in_window[size_t(i)] = 1;
    if (p.tex) {
        p.pins++;
        return p.tex.get();
    }
    gfx::Device* dev = device();
    if (!dev) return nullptr;
    const double t0 = now_seconds();
    const std::string path = g.dir + "/" + p.m->file;
    std::vector<uint8_t> data;
    uint8_t digest[32];
    if (!read_file(path, data, p.m->bytes)) {
        RERROR("texture-pack", "%s: missing or not %u bytes; its draws fall back to their source", path.c_str(), p.m->bytes);
        p.bad = true;
        return nullptr;
    }
    const double tv = now_seconds();
    sha256(data.data(), data.size(), digest);
    g.stats.verify_seconds += now_seconds() - tv;
    if (data.size() != p.m->bytes || std::memcmp(digest, p.m->sha256, 32) != 0) {
        RERROR("texture-pack", "%s: not the page the manifest describes (SHA-256 %s); its draws fall back to their source",
               path.c_str(), hex(digest, 32).c_str());
        p.bad = true;
        return nullptr;
    }
    if (!make_room(p.device_bytes)) {
        g.stats.over_budget++;
        if (g.stats.over_budget <= 4)
            RWARN("texture-pack", "page %d (%s) loads over the %s budget: %s resident are pinned, %s freed but still in use "
                  "by the GPU%s", i, size_str(double(p.device_bytes)).c_str(), size_str(double(g.budget)).c_str(),
                  size_str(double(g.resident)).c_str(), size_str(double(in_flight_bytes())).c_str(),
                  g.stats.over_budget == 4 ? " (said for the first 4)" : "");
    }
    gfx::TextureDesc d;
    d.width = p.m->width;
    d.height = p.m->height;
    d.mips = 1;
    std::vector<uint8_t> expanded;
    const uint8_t* texels = data.data();
    if (p.m->format == kRGBA8) {
        d.format = gfx::Format::RGBA8;
    } else {
#ifdef __vita__
        d.format = gfx::Format::RGBA4;  // GXM U4U4U4U4_ABGR, uploaded as it is
#else
        // D3D11 has no matching 4444 format: each nibble n becomes n * 17, the value the GPU reads.
        d.format = gfx::Format::RGBA8;
        expanded.resize(size_t(p.m->width) * p.m->height * 4);
        for (size_t t = 0, n = size_t(p.m->width) * p.m->height; t < n; t++) {
            uint16_t v = uint16_t(data[2 * t] | (data[2 * t + 1] << 8));
            for (int c = 0; c < 4; c++) expanded[4 * t + size_t(c)] = uint8_t(((v >> (4 * c)) & 15) * 17);
        }
        texels = expanded.data();
#endif
    }
    p.tex = dev->create_texture(d, nullptr);
    if (!p.tex) {
        RERROR("texture-pack", "page %d (%dx%d): no device texture; its draws fall back to their source", i, p.m->width,
               p.m->height);
        p.bad = true;
        return nullptr;
    }
    dev->update_texture(p.tex.get(), 0, texels);
    g.resident += p.device_bytes;
    p.loads++;
    p.pins++;
    g.stats.loads++;
    g.window_loads++;
    note_peak();
    const double dt = now_seconds() - t0;
    g.stats.load_seconds += dt;
    g.stats.worst_load = std::max(g.stats.worst_load, dt);
    return p.tex.get();
}

void release(int i) {
    if (!g.active || i < 0 || size_t(i) >= g.pages.size()) return;
    Page& p = g.pages[size_t(i)];
    if (p.pins > 0) p.pins--;
    // Back within the budget as soon as nothing pending needs the pages.
    if (g.budget && g.resident + in_flight_bytes() > g.budget) make_room(0);
    note_peak();
}

void count(Outcome o, Texture2D* stand_in) {
    g.stats.outcomes[int(o)]++;
    if (Source* s = source_of(stand_in)) s->outcomes[int(o)]++;
}

void count_check(bool independent) { (independent ? g.stats.independence_checks : g.stats.pass_checks)++; }

size_t resident_bytes() { return g.resident; }

Snapshot snapshot() {
    Snapshot s;
    s.resident = g.resident;
    s.in_flight = in_flight_bytes();
    s.peak = g.stats.peak;
    s.loads = g.stats.loads;
    s.evictions = g.stats.evictions;
    s.over_budget = g.stats.over_budget;
    s.copies = g.stats.copies;
    for (const Page& p : g.pages) s.pinned += p.pins > 0;
    std::memcpy(s.outcomes, g.stats.outcomes, sizeof s.outcomes);
    return s;
}

const Manifest& manifest() { return g.manifest; }
bool pages_rgba4444() { return !g.manifest.pages.empty() && g.manifest.pages[0].format == kRGBA4444; }

void log_window(int first, int last) {
    if (!g.active) return;
    size_t drawn = 0, drawn_pages = 0, resident_pages = 0;
    for (size_t i = 0; i < g.pages.size(); i++) {
        if (g.drawn_in_window[i]) {
            drawn += g.pages[i].device_bytes;
            drawn_pages++;
        }
        resident_pages += g.pages[i].tex != nullptr;
    }
    RLOG("texture-pack", "frames %d-%d: drawn %zu pages %.1f MiB; resident %zu pages %.1f MiB, %.1f MiB in flight (window "
         "peak %.1f, run peak %.1f); loads %llu, evictions %llu",
         first, last, drawn_pages, mib(double(drawn)), resident_pages, mib(double(g.resident)), mib(double(in_flight_bytes())),
         mib(double(g.window_peak)), mib(double(g.stats.peak)), (unsigned long long)g.window_loads,
         (unsigned long long)g.window_evictions);
    std::fill(g.drawn_in_window.begin(), g.drawn_in_window.end(), 0);
    g.window_loads = g.window_evictions = 0;
    g.window_peak = g.resident + in_flight_bytes();
}

void log_run_end() {
    if (!g.active) return;
    int decoded = 0;
    for (const Source& s : g.sources) decoded += s.decoded;
    const uint64_t* o = g.stats.outcomes;
    RLOG("texture-pack",
         "run: %llu page loads (%.0f ms in all, %.0f ms of it SHA-256, worst %.1f ms), %llu evictions, %llu waits for the "
         "GPU (%.0f ms), peak %s (resident and in flight; budget %s), %llu loads over budget; draws: %llu to pages, %llu texture-independent, "
         "decoded for %llu in no frame, %llu by pass, %llu unsupported, %llu by a page that failed; %llu mesh copies, "
         "%llu pass checks, %llu independence checks; %d sources decoded",
         (unsigned long long)g.stats.loads, g.stats.load_seconds * 1000, g.stats.verify_seconds * 1000,
         g.stats.worst_load * 1000, (unsigned long long)g.stats.evictions, (unsigned long long)g.stats.waits,
         g.stats.wait_seconds * 1000, size_str(double(g.stats.peak)).c_str(),
         g.budget ? size_str(double(g.budget)).c_str() : "none", (unsigned long long)g.stats.over_budget,
         (unsigned long long)o[int(Outcome::Redirected)], (unsigned long long)o[int(Outcome::Independent)],
         (unsigned long long)o[int(Outcome::DecodedNoFrame)], (unsigned long long)o[int(Outcome::DecodedPass)],
         (unsigned long long)o[int(Outcome::DecodedUnsupported)], (unsigned long long)o[int(Outcome::DecodedPage)],
         (unsigned long long)g.stats.copies, (unsigned long long)g.stats.pass_checks,
         (unsigned long long)g.stats.independence_checks, decoded);
}

}  // namespace radical::render::texture_pack
