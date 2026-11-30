// Repacked atlases (atlas.h). The manifest's format is tools/vita-pack/pack.py's.
#include "render/atlas.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

#include "core/log.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "scripting/icalls.h"

namespace radical::render::atlas {

namespace {

constexpr uint32_t kFormat = 1;
constexpr int kCell = 64;  // texels per side of a cell of a pack's rect index
enum TexelFormat : uint8_t { kRGBA4444 = 1, kRGBA8 = 2 };

struct Rect {
    uint16_t x, y, w, h;  // in the pack, y from the bottom
    uint16_t page, px, py;  // in the page, y from the bottom
};

struct Pack {
    uint32_t size = 0, crc = 0;
    int w = 0, h = 0;
    std::vector<Rect> rects;
    int cols = 0, rows = 0;
    std::vector<std::vector<uint32_t>> cells;  // rect indices overlapping each kCell square
    // A copy of the PNG, kept so that a draw the pages can't serve decodes the pack (materialize).
    std::vector<uint8_t> png;
    bool materialized = false;
    uint64_t unmapped = 0;  // draws redirect couldn't map
};

class PageTexture;

struct Page {
    int w = 0, h = 0;
    uint8_t format = 0;
    uint32_t bytes = 0, crc = 0;
    PageTexture* tex = nullptr;  // the engine object; its device texture only while resident
    bool resident = false;
    bool missing = false;  // its file couldn't be read: drawn with the default texture, said once
    int last_drawn = -1;  // render frame
    int64_t lru = 0;       // touch order
    uint64_t pinned = 0;   // the camera queue that bound it (queue_begin)
    uint32_t loads = 0;
};

struct Stats {
    uint64_t loads = 0, evictions = 0, redirects = 0, copies = 0, unmapped = 0, over_budget = 0;
    double load_seconds = 0, worst_load = 0;
    size_t resident = 0, peak = 0;
};

struct State {
    bool active = false;
    bool strict = false;  // RADICAL_ATLAS_STRICT=1: unmapped draws decode the pack instead
    std::string dir;
    size_t budget = 0;
    std::vector<Pack> packs;
    std::vector<Page> pages;
    int64_t touches = 0;
    int queue_depth = 0;     // inside a camera's queue (queue_begin .. queue_end)
    uint64_t queue_serial = 0;
    Stats stats;
    // The window's figures (log_window).
    uint64_t window_loads = 0, window_evictions = 0;
    size_t window_peak = 0;
    std::vector<char> drawn_in_window;
};
State g;

// A page as an engine texture. Its device copy is made at the first draw and dropped on eviction;
// the next draw loads it again.
class PageTexture : public Texture2D {
public:
    explicit PageTexture(int index) : index_(index) {
        Page& p = g.pages[size_t(index)];
        width = p.w;
        height = p.h;
        mip_count = 1;
        readable = false;
        filter = 0;  // point, Repeat: the pack's own (BitmapData.loadTexturePacks); redirect copies the stand-in's
        wrap_u = wrap_v = 0;
        char n[32];
        std::snprintf(n, sizeof n, "atlas page %d", index);
        name = n;
        hide_flags = 61;  // HideAndDontSave
    }
    gfx::Texture* gpu() override;

private:
    int index_;
};

uint32_t crc32(const uint8_t* p, size_t n) {
    static uint32_t table[256];
    static bool made = false;
    if (!made) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        made = true;
    }
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

bool read_file(const std::string& path, std::vector<uint8_t>& out) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    out.resize(n > 0 ? size_t(n) : 0);
    bool ok = n >= 0 && std::fread(out.data(), 1, out.size(), f) == out.size();
    std::fclose(f);
    return ok;
}

double now_seconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

std::string page_path(int i) {
    char name[16];
    std::snprintf(name, sizeof name, "p%03d.bin", i);
    return g.dir + "/" + name;
}

double mib(double b) { return b / (1024.0 * 1024.0); }

void evict(int i) {
    Page& p = g.pages[size_t(i)];
    if (!p.resident) return;
    p.tex->tex.reset();
    p.resident = false;
    g.stats.resident -= p.bytes;
    g.stats.evictions++;
    g.window_evictions++;
}

// Makes room for `bytes` more under the budget, least recently drawn first. Pages bound in the camera
// queue being drawn stay: a batch holds their device textures until it is flushed.
void make_room(size_t bytes) {
    if (!g.budget) return;
    while (g.stats.resident + bytes > g.budget) {
        int victim = -1;
        for (size_t i = 0; i < g.pages.size(); i++) {
            const Page& p = g.pages[i];
            if (!p.resident || (g.queue_depth > 0 && p.pinned == g.queue_serial)) continue;
            if (victim < 0 || p.lru < g.pages[size_t(victim)].lru) victim = int(i);
        }
        if (victim < 0) {
            g.stats.over_budget++;
            return;  // everything resident is bound in this queue: over budget until it is drawn
        }
        evict(victim);
    }
}


}  // namespace

gfx::Texture* PageTexture::gpu() {
    Page& p = g.pages[size_t(index_)];
    const int frame = frame_number();
    if (p.last_drawn != frame) {
        if (size_t(index_) < g.drawn_in_window.size()) g.drawn_in_window[size_t(index_)] = 1;
        p.last_drawn = frame;
    }
    p.lru = ++g.touches;
    if (g.queue_depth > 0) p.pinned = g.queue_serial;
    if (p.resident) return tex.get();
    gfx::Device* dev = device();
    if (!dev || p.missing) return nullptr;
    double t0 = now_seconds();
    std::vector<uint8_t> data;
    if (!read_file(page_path(index_), data) || data.size() != p.bytes) {
        RERROR("atlas", "%s: missing or not %u bytes; the page draws as the default texture", page_path(index_).c_str(),
               p.bytes);
        p.missing = true;
        return nullptr;
    }
    make_room(p.bytes);
    gfx::TextureDesc d;
    d.width = p.w;
    d.height = p.h;
    d.mips = 1;
    std::vector<uint8_t> expanded;
    const uint8_t* texels = data.data();
    if (p.format == kRGBA8) {
        d.format = gfx::Format::RGBA8;
    } else {
#ifdef __vita__
        d.format = gfx::Format::RGBA4;  // GXM U4U4U4U4_ABGR, uploaded as it is
#else
        // D3D11 has no matching 4444 format: each nibble n becomes n * 17, the value the GPU reads.
        d.format = gfx::Format::RGBA8;
        expanded.resize(size_t(p.w) * p.h * 4);
        for (size_t i = 0, n = size_t(p.w) * p.h; i < n; i++) {
            uint16_t v = uint16_t(data[2 * i] | (data[2 * i + 1] << 8));
            for (int c = 0; c < 4; c++) expanded[4 * i + size_t(c)] = uint8_t(((v >> (4 * c)) & 15) * 17);
        }
        texels = expanded.data();
#endif
    }
    tex = dev->create_texture(d, nullptr);
    if (!tex) {
        RERROR("atlas", "page %d (%dx%d): no device texture", index_, p.w, p.h);
        return nullptr;
    }
    dev->update_texture(tex.get(), 0, texels);
    p.resident = true;
    p.loads++;
    g.stats.resident += p.bytes;
    g.stats.peak = std::max(g.stats.peak, g.stats.resident);
    g.window_peak = std::max(g.window_peak, g.stats.resident);
    g.stats.loads++;
    g.window_loads++;
    double dt = now_seconds() - t0;
    g.stats.load_seconds += dt;
    g.stats.worst_load = std::max(g.stats.worst_load, dt);
    return tex.get();
}

bool open(const std::string& dir, size_t budget_bytes) {
    std::vector<uint8_t> m;
    const std::string path = dir + "/atlas.bin";
    if (!read_file(path, m)) {
        RERROR("atlas", "cannot read %s", path.c_str());
        return false;
    }
    size_t pos = 0;
    bool bad = false;
    auto u8 = [&]() -> uint32_t {
        if (pos + 1 > m.size()) return bad = true, 0u;
        return m[pos++];
    };
    auto u16 = [&]() -> uint32_t {
        if (pos + 2 > m.size()) return bad = true, 0u;
        uint32_t v = uint32_t(m[pos] | (m[pos + 1] << 8));
        pos += 2;
        return v;
    };
    auto u32 = [&]() -> uint32_t {
        if (pos + 4 > m.size()) return bad = true, 0u;
        uint32_t v;
        std::memcpy(&v, &m[pos], 4);
        pos += 4;
        return v;
    };
    if (m.size() < 16 || std::memcmp(m.data(), "RATL", 4) != 0) {
        RERROR("atlas", "%s is not an atlas manifest", path.c_str());
        return false;
    }
    pos = 4;
    if (u32() != kFormat) {
        RERROR("atlas", "%s: format not %u", path.c_str(), kFormat);
        return false;
    }
    uint32_t npacks = u32(), npages = u32();
    std::vector<Page> pages(npages);
    for (Page& p : pages) {
        p.w = int(u16());
        p.h = int(u16());
        p.format = uint8_t(u8());
        pos += 3;
        p.bytes = u32();
        p.crc = u32();
        const uint32_t texel = p.format == kRGBA8 ? 4 : 2;
        if ((p.format != kRGBA4444 && p.format != kRGBA8) || uint64_t(p.w) * p.h * texel != p.bytes) bad = true;
    }
    std::vector<Pack> packs(npacks);
    for (Pack& k : packs) {
        k.size = u32();
        k.crc = u32();
        k.w = int(u16());
        k.h = int(u16());
        uint32_t n = u32();
        if (bad || pos + size_t(n) * 14 > m.size()) {
            bad = true;
            break;
        }
        k.rects.resize(n);
        for (Rect& r : k.rects) {
            r.x = uint16_t(u16());
            r.y = uint16_t(u16());
            r.w = uint16_t(u16());
            r.h = uint16_t(u16());
            r.page = uint16_t(u16());
            r.px = uint16_t(u16());
            r.py = uint16_t(u16());
            if (r.page >= npages || r.x + r.w > k.w || r.y + r.h > k.h) bad = true;
            else {
                const Page& p = pages[r.page];
                // A page side must divide the pack's, so that uv - 1 wraps onto the same texel.
                if (r.px + r.w > p.w || r.py + r.h > p.h || k.w % p.w || k.h % p.h) bad = true;
            }
        }
        k.cols = (k.w + kCell - 1) / kCell;
        k.rows = (k.h + kCell - 1) / kCell;
        k.cells.assign(size_t(k.cols) * k.rows, {});
        for (uint32_t i = 0; i < n && !bad; i++) {
            const Rect& r = k.rects[i];
            for (int cy = r.y / kCell; cy <= (r.y + r.h - 1) / kCell; cy++)
                for (int cx = r.x / kCell; cx <= (r.x + r.w - 1) / kCell; cx++) k.cells[size_t(cy) * k.cols + cx].push_back(i);
        }
    }
    if (bad || pos != m.size()) {
        RERROR("atlas", "%s is damaged", path.c_str());
        return false;
    }
    g.dir = dir;
    g.budget = budget_bytes;
    if (const char* e = std::getenv("RADICAL_ATLAS_STRICT")) g.strict = std::atoi(e) != 0;
    g.packs = std::move(packs);
    g.pages = std::move(pages);
    g.drawn_in_window.assign(g.pages.size(), 0);
    for (size_t i = 0; i < g.pages.size(); i++) g.pages[i].tex = new PageTexture(int(i));
    g.active = true;
    size_t total = 0, rects = 0;
    for (const Page& p : g.pages) total += p.bytes;
    for (const Pack& k : g.packs) rects += k.rects.size();
    RLOG("atlas", "%s: %zu packs, %zu rects, %zu pages (%.1f MiB as %s); budget %s", dir.c_str(), g.packs.size(), rects,
         g.pages.size(), mib(double(total)), g.pages.empty() || g.pages[0].format == kRGBA4444 ? "RGBA 4444" : "RGBA8",
         g.budget ? (std::to_string(g.budget >> 20) + " MiB").c_str() : "none");
    if (g.strict) RLOG("atlas", "strict: a draw that maps into no rect decodes its whole pack");
    return true;
}

bool active() { return g.active; }

bool adopt(Texture2D* t, const uint8_t* data, size_t size, bool mark_non_readable) {
    if (!g.active || !t) return false;
    for (size_t k = 0; k < g.packs.size(); k++) {
        Pack& p = g.packs[k];
        if (p.size != size || crc32(data, size) != p.crc) continue;
        t->width = p.w;
        t->height = p.h;
        t->mip_count = 1;
        t->pixels.clear();
        t->pixels.shrink_to_fit();
        t->pixel_format = gfx::Format::RGBA8;
        t->pixels_have_mips = false;
        t->texture_format = 4;  // RGBA32, as LoadImage makes it
        t->tex.reset();
        t->dirty = false;
        t->readable = !mark_non_readable;
        t->atlas_pack = int16_t(k);
        if (p.png.empty()) p.png.assign(data, data + size);
        RLOG("atlas", "LoadImage: pack %zu (%zu bytes) is served from pages", k, size);
        return true;
    }
    return false;
}

void materialize(Texture2D* t) {
    if (!t || t->atlas_pack < 0 || size_t(t->atlas_pack) >= g.packs.size()) return;
    Pack& p = g.packs[size_t(t->atlas_pack)];
    const int k = t->atlas_pack;
    t->atlas_pack = -1;  // from here on an ordinary texture
    RWARN("atlas", "pack %d reached other than by a mapped mesh draw [%s] (%llu unmapped draws): decoding the whole pack",
          k, icalls::current_phase().c_str(), (unsigned long long)p.unmapped);
    p.materialized = true;
    bool readable = t->readable;
    if (!t->load_image(p.png.data(), p.png.size(), false)) RERROR("atlas", "pack %d: its PNG does not decode", k);
    t->readable = readable;
}

namespace {

struct Copy {
    const MeshBlob* blobs[Mesh::kChannels];
    std::vector<const MeshBlob*> indices;
    int pack;
    Mesh* mesh;  // null: the mesh maps into no rect
    uint16_t page;
};
std::unordered_map<const Mesh*, Copy> g_copies;

bool same_source(const Copy& c, const Mesh* m, int pack) {
    if (c.pack != pack || int(c.indices.size()) != m->submesh_count()) return false;
    for (int ch = 0; ch < Mesh::kChannels; ch++)
        if (c.blobs[ch] != m->channel(ch)) return false;
    for (int s = 0; s < m->submesh_count(); s++)
        if (c.indices[size_t(s)] != m->indices(s)) return false;
    return true;
}

constexpr int kUV = 4;  // VertexAttribute.TexCoord0

// The rect of `pack` holding every UV of `uv` (after moving the bounds' centre into 0..1 by whole
// units, which Repeat makes the same texels), the smallest if several do. -1 if none.
int find_rect(const Pack& pack, const float* uv, size_t n, double& ku, double& kv) {
    if (!n) return -1;
    double u0 = uv[0], u1 = uv[0], v0 = uv[1], v1 = uv[1];
    for (size_t i = 1; i < n; i++) {
        u0 = std::min(u0, double(uv[2 * i]));
        u1 = std::max(u1, double(uv[2 * i]));
        v0 = std::min(v0, double(uv[2 * i + 1]));
        v1 = std::max(v1, double(uv[2 * i + 1]));
    }
    ku = std::floor((u0 + u1) / 2);
    kv = std::floor((v0 + v1) / 2);
    const double x0 = (u0 - ku) * pack.w, x1 = (u1 - ku) * pack.w, y0 = (v0 - kv) * pack.h, y1 = (v1 - kv) * pack.h;
    const double eps = 1.0 / 256;
    int cx = std::clamp(int((x0 + x1) / 2) / kCell, 0, pack.cols - 1);
    int cy = std::clamp(int((y0 + y1) / 2) / kCell, 0, pack.rows - 1);
    int best = -1;
    for (uint32_t i : pack.cells[size_t(cy) * pack.cols + cx]) {
        const Rect& r = pack.rects[i];
        if (x0 < r.x - eps || x1 > r.x + r.w + eps || y0 < r.y - eps || y1 > r.y + r.h + eps) continue;
        if (best < 0 || uint32_t(r.w) * r.h < uint32_t(pack.rects[size_t(best)].w) * pack.rects[size_t(best)].h)
            best = int(i);
    }
    return best;
}

// The mesh again, with its UVs moved from the pack into the page: u' = (u * W + px - x) / page width
// (and the same for v), in double and rounded once, so UVs on whole texels stay exact.
Mesh* page_copy(const Mesh* src, const Pack& pack, const Rect& r, const Page& page) {
    std::vector<uint8_t> uvb;
    if (!src->get_channel(kUV, gfx::AttribFormat::Float32, 2, uvb)) return nullptr;
    auto* m = new Mesh();
    m->hide_flags = 61;
    m->name = "atlas copy";
    for (int ch = 0; ch < Mesh::kChannels; ch++) {
        const MeshBlob* b = src->channel(ch);
        if (!b) continue;
        std::vector<uint8_t> data;
        if (ch == kUV) {
            auto* uv = reinterpret_cast<float*>(uvb.data());
            const size_t n = uvb.size() / 8;
            for (size_t i = 0; i < n; i++) {
                uv[2 * i] = float((double(uv[2 * i]) * pack.w + (double(r.px) - r.x)) / page.w);
                uv[2 * i + 1] = float((double(uv[2 * i + 1]) * pack.h + (double(r.py) - r.y)) / page.h);
            }
            m->set_channel(ch, gfx::AttribFormat::Float32, 2, uvb.data(), int(n), false);
            continue;
        }
        if (!src->get_channel(ch, b->format, b->dim, data)) {
            delete m;
            return nullptr;
        }
        m->set_channel(ch, b->format, b->dim, data.data(), int(b->count()), false);
    }
    m->set_submesh_count(src->submesh_count());
    for (int s = 0; s < src->submesh_count(); s++) {
        std::vector<uint32_t> idx;
        if (!src->get_indices(s, false, idx)) {
            delete m;
            return nullptr;
        }
        m->set_indices(s, src->topology(s), idx.data(), int(idx.size()), false, src->base_vertex(s));
    }
    m->center = src->center;
    m->extents = src->extents;
    return m;
}

}  // namespace

bool redirect(Texture* tex, Mesh* mesh, Mesh*& out_mesh, Texture*& out_page) {
    if (!g.active || !tex || !mesh || tex->class_id != ClassID::Texture2D) return false;
    auto* t = static_cast<Texture2D*>(tex);
    if (t->atlas_pack < 0) return false;
    const int k = t->atlas_pack;
    Pack& pack = g.packs[size_t(k)];
    auto it = g_copies.find(mesh);
    if (it == g_copies.end() || !same_source(it->second, mesh, k)) {
        Copy c{};
        for (int ch = 0; ch < Mesh::kChannels; ch++) c.blobs[ch] = mesh->channel(ch);
        for (int s = 0; s < mesh->submesh_count(); s++) c.indices.push_back(mesh->indices(s));
        c.pack = k;
        c.mesh = nullptr;
        std::vector<uint8_t> uvb;
        double ku = 0, kv = 0;
        int ri = mesh->get_channel(kUV, gfx::AttribFormat::Float32, 2, uvb)
                     ? find_rect(pack, reinterpret_cast<const float*>(uvb.data()), uvb.size() / 8, ku, kv)
                     : -1;
        if (ri >= 0) {
            const Rect& r = pack.rects[size_t(ri)];
            c.page = r.page;
            c.mesh = page_copy(mesh, pack, r, g.pages[r.page]);
            if (c.mesh) g.stats.copies++;
        }
        if (it != g_copies.end()) {
            delete it->second.mesh;
            it->second = std::move(c);
        } else {
            it = g_copies.emplace(mesh, std::move(c)).first;
        }
    }
    if (!it->second.mesh) {
        if (pack.unmapped++ == 0) {
            std::vector<uint8_t> uvb;
            float b[4] = {0, 0, 0, 0};
            if (mesh->get_channel(kUV, gfx::AttribFormat::Float32, 2, uvb) && uvb.size() >= 8) {
                const auto* uv = reinterpret_cast<const float*>(uvb.data());
                b[0] = b[2] = uv[0];
                b[1] = b[3] = uv[1];
                for (size_t i = 1; i < uvb.size() / 8; i++) {
                    b[0] = std::min(b[0], uv[2 * i]);
                    b[2] = std::max(b[2], uv[2 * i]);
                    b[1] = std::min(b[1], uv[2 * i + 1]);
                    b[3] = std::max(b[3], uv[2 * i + 1]);
                }
            }
            RWARN("atlas", "a draw of mesh '%s' (%d vertices, UVs %.6f,%.6f to %.6f,%.6f%s) from pack %d maps into none of its rects",
                  mesh->name.c_str(), mesh->vertex_count(), b[0], b[1], b[2], b[3], uvb.empty() ? ", none readable" : "", k);
        }
        g.stats.unmapped++;
        if (g.strict) return false;  // the stand-in is bound, and decodes its pack (materialize)
        out_mesh = mesh;
        out_page = nullptr;  // the shader's default texture
        return true;
    }
    Page& page = g.pages[it->second.page];
    page.tex->filter = t->filter;
    page.tex->wrap_u = t->wrap_u;
    page.tex->wrap_v = t->wrap_v;
    page.tex->aniso = t->aniso;
    out_mesh = it->second.mesh;
    out_page = page.tex;
    g.stats.redirects++;
    return true;
}

void queue_begin() {
    if (g.queue_depth++ == 0) g.queue_serial++;
}

void queue_end() {
    if (g.queue_depth > 0) g.queue_depth--;
}

void forget_mesh(const Mesh* m) {
    if (g_copies.empty()) return;
    auto it = g_copies.find(m);
    if (it == g_copies.end()) return;
    delete it->second.mesh;
    g_copies.erase(it);
}

void log_window(int first, int last) {
    if (!g.active) return;
    size_t drawn = 0, drawn_pages = 0;
    for (size_t i = 0; i < g.pages.size(); i++)
        if (g.drawn_in_window[i]) {
            drawn += g.pages[i].bytes;
            drawn_pages++;
        }
    size_t resident_pages = 0;
    for (const Page& p : g.pages) resident_pages += p.resident;
    RLOG("atlas", "frames %d-%d: drawn %zu pages %.1f MiB; resident %zu pages %.1f MiB (window peak %.1f, run peak %.1f); "
         "loads %llu, evictions %llu",
         first, last, drawn_pages, mib(double(drawn)), resident_pages, mib(double(g.stats.resident)), mib(double(g.window_peak)),
         mib(double(g.stats.peak)), (unsigned long long)g.window_loads, (unsigned long long)g.window_evictions);
    std::fill(g.drawn_in_window.begin(), g.drawn_in_window.end(), 0);
    g.window_loads = g.window_evictions = 0;
    g.window_peak = g.stats.resident;
}

int pack_count() { return int(g.packs.size()); }
bool pages_rgba4444() { return !g.pages.empty() && g.pages[0].format == kRGBA4444; }
int pack_size(int pack) { return g.packs[size_t(pack)].w; }
int rect_count(int pack) { return int(g.packs[size_t(pack)].rects.size()); }
AtlasRect rect(int pack, int i) {
    const Rect& r = g.packs[size_t(pack)].rects[size_t(i)];
    return {r.x, r.y, r.w, r.h, r.page};
}

void log_run_end() {
    if (!g.active) return;
    int materialized = 0;
    for (const Pack& p : g.packs) materialized += p.materialized;
    RLOG("atlas",
         "run: %llu page loads (%.0f ms in all, worst %.1f ms), %llu evictions, peak %.1f MiB resident, %llu redirected "
         "draws, %llu mesh copies, %llu unmapped draws, %d packs decoded whole, %llu loads over budget",
         (unsigned long long)g.stats.loads, g.stats.load_seconds * 1000, g.stats.worst_load * 1000,
         (unsigned long long)g.stats.evictions, mib(double(g.stats.peak)), (unsigned long long)g.stats.redirects,
         (unsigned long long)g.stats.copies, (unsigned long long)g.stats.unmapped, materialized,
         (unsigned long long)g.stats.over_budget);
}

}  // namespace radical::render::atlas
