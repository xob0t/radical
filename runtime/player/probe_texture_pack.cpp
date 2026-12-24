// `radical --probe texture-pack-synthetic`, and the Vita engine probe's step: texture packs
// (render/texture_pack.h) on packs this probe writes itself: four 64x64 sources with five frames
// each, in twelve RGBA8 pages laid out as the format says (each frame at its place in the source
// modulo the page's size, with a border of the source's own neighbours). Every check draws the same
// thing twice, once with stand-ins and once with the sources decoded as LoadImage decodes them, and
// compares the read-backs byte for byte. Each case is one a review of the texture pack found:
//   queue        two draws of one mesh from two sources in one camera, and the queue drawn by two
//                cameras: each draw owns its page copy, and the queue is left as it was queued;
//   unmapped     a quad over two frames and one over the Repeat seam decode their source;
//   independent  only a pass declared kZeroIndependent draws without the texture, and only at the
//                declared value; a pass that isn't declared (or not so) decodes, at any value;
//   edits        a base vertex change with the same indices, a bounds change that reorders two
//                transparent draws, and a new mesh in place of a deleted one;
//   samplers     two stand-ins of one source in one page, Repeat and Clamp, in one camera; a pass
//                reading a non-identity _MainTex_ST decodes;
//   filters      point and bilinear, scaled, rotated and flipped quads whose UVs reach the frames'
//                edges draw exactly as the source; a frame with no border, and the source's edge
//                with a wrap mode the border doesn't hold, decode instead;
//   loads        a LoadImage that fails leaves the stand-in; a stand-in of a mipped texture keeps
//                its mips and draws from its source;
//   pages        two damaged page ranges: their draws fall back to the source;
//   budget       pages over a one-page budget: only the pending draw's page is pinned, and the
//                budget holds once the GPU is done;
//   abab         two pages drawn A, B, A, B in one scene under a one-page budget: each page is
//                loaded once per scene where the device can't finish the scene early (GXM), none
//                is marked unusable, and the draws are exact;
//   unbind       an evicted page is no longer bound to any slot, and the budget counts what the
//                backend allocated;
//   check        the draw check gives a failed result for every source the game's data doesn't
//                hold, and needs a declared pass;
//   close        closing the pack runs what was registered for it, and stand-ins become empty.
// And the third round's (each failed before its fix):
//   st           an explicit _MainTex_ST (a MaterialPropertyBlock's, the material's, a global) is
//                what the GPU gets: not the identity, so the draw decodes;
//   passes       a second pass reading uv0 for another texture draws the mesh as it is; a page copy
//                keeps uv0's other components and format;
//   shared-sampler  a binding that shares _MainTex's sampler register: the draw decodes;
//   nomemory     a page with no device memory: that frame's draws come from a fallback decode, the
//                stand-in and the page stay usable, and the next frame goes to the page; a texture
//                whose device texture failed once is made at its next use;
//   evict        a load under the budget evicts one page, not every page, while frees are in flight;
//   caps         pages over 4096 and sources over 16384 are refused; no CPU memory for a page's
//                bytes falls back as no device memory does;
//   binding      on GXM, a declaration whose Cg digests aren't the programs GXM runs decodes;
//   pinned       pages come from the folder the manifest was opened in (not on the Vita).
// And the Vita host's review (radical#26):
//   reclaim      the cache full (eight pages resident, no budget), then a large render texture: it
//                evicts pages and is made, rather than failing (and on GXM, with CDRAM held full by
//                gfx::gxm::limit_cdram_for_tests, it is made in CDRAM, not LPDDR); then pages that
//                may only go in fast memory find none and are drawn from the fallback, not placed
//                in LPDDR;
//   zero         a budget of 0 is a cache of no capacity, not no budget: draws still go to pages,
//                and no page stays once nothing pending needs it;
//   digest       a pack opened with the manifest's SHA-256 opens; with another, it doesn't.
//   lz4          LZ4 and uncompressed pages draw identically. A digest mismatch, a block that
//                decodes short and a malformed block all trigger fallback on both read paths.
//   container    every frame of every source drawn from an LZ4 pack in one container, on both
//                threads, identical, with no file opened for a page; a flipped byte in source 0
//                page 0's range of the container fails that page alone, on the worker and on the
//                main thread, and its draws decode; a container that is missing, a byte short or a
//                byte long is a pack that doesn't open; an open container can't be deleted (PC).
//   identity     sources match by their encoded size and XXH3-128. A changed size or digest prevents
//                a stand-in. SHA-256 is available for the full draw check.
// And which TextAsset a stand-in's source is read again from (radical#37's review):
//   hint         two sources A and B of one size whose bytes agree in their first and last 4 KiB and at
//                256 points between. TextAsset.bytes gives A's array, and the game changes it to B's
//                before LoadImage: the stand-in is B's, and its bytes are read again from B's TextAsset,
//                after checking the hinted TextAsset by XXH3-128. With B's
//                TextAsset not loaded, the bytes are decoded as usual, and a later LoadImage of B's own
//                array makes a stand-in read from B's. A reread that gives other bytes is dropped: B's
//                TextAsset, if loaded, takes its place, and if none is, a later LoadImage gives one.
#include "player/probe_texture_pack.h"
#include "player/player.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <lz4.h>

#include "assets/asset_objects.h"
#include "core/log.h"
#include "core/native_thread.h"
#include "core/platform.h"
#include "core/sha256.h"
#include "core/xxh3.h"
#include "gfx/device.h"
#ifdef __vita__
#include "gfx/gxm/gxm.h"
#endif
#include "render/camera.h"
#include "render/formats.h"
#include "render/image.h"
#include "render/material.h"
#include "render/matrix.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/shader.h"
#include "render/texture_pack.h"
#include "render/texture_pack_file.h"

#ifdef _WIN32
#include <direct.h>
#define RADICAL_MKDIR(p) _mkdir(p)
#else
#include <sys/stat.h>
#define RADICAL_MKDIR(p) mkdir(p, 0777)
#endif

namespace radical::player {

void probe_check(bool ok, const std::string& line);
void probe_info(const std::string& line);

namespace {

using namespace radical::render;
namespace tp = radical::render::texture_pack;

ProbeCheck g_check;
ProbeInfo g_info;
void check(bool ok, const std::string& line) { g_check(ok, "texture-pack-synthetic: " + line); }
void info(const std::string& line) { g_info("texture-pack-synthetic: " + line); }

constexpr int kS = 64;  // source side
constexpr int kSources = 4;
constexpr int kPagesPerSource = 3;
const int kPageSide[kPagesPerSource] = {32, 16, 16};
struct FrameAt {
    int x, y, w, h;  // in the source, y from the bottom
    int page;        // of the source's three
    int border;
};
// In page 0 (32x32), frame 0 covers cells 1..12 x 2..10 and frame 3 (with its border, which wraps
// to the source's other side) 31, 0..6 x 31, 0..6: they share cells 1..6 x 2..6, which hold the same
// source texels. Frame 4 has no border.
const FrameAt kFrames[] = {
    {2, 3, 10, 7, 0, 1}, {20, 5, 10, 9, 0, 1}, {40, 40, 8, 8, 1, 1}, {0, 0, 6, 6, 0, 1}, {16, 40, 8, 8, 2, 0},
};
constexpr int kFrameCount = int(sizeof kFrames / sizeof kFrames[0]);

// A pair of programs as a declaration names them: the game's programs' SHA-256, and the Cg digests
// of what GXM runs for them (zero with no Cg port).
struct ProgramPair {
    std::vector<uint8_t> vs, ps, cg_vs, cg_ps;
};

struct Synth {
    std::vector<uint8_t> png[kSources];
    std::vector<uint8_t> rgba[kSources];  // rows bottom first
    std::vector<ProgramPair> blit, sprite;
};
Synth g_synth;
// Encoded bytes write_pack gives a source in place of the PNG it encodes (none: its own).
std::vector<uint8_t> g_png_override[kSources];

uint32_t texel(int s, int x, int y) {
    uint32_t h = uint32_t(x * 2654435761u) ^ uint32_t(y * 40503u) ^ uint32_t((s + 1) * 2246822519u);
    h ^= h >> 15;
    h *= 0x2c1b3c6du;
    h ^= h >> 12;
    return h | 0xff000000u;  // opaque: the blit copies alpha too, but keep the read-backs simple
}

void put(std::vector<uint8_t>& o, uint64_t v, int n) {
    for (int i = 0; i < n; i++) o.push_back(uint8_t(v >> (8 * i)));
}

// Removed first: Vita3K's open doesn't truncate an existing file, so "wb" over a longer file keeps
// its tail (the cut-short container stayed its full size and opened, as hosts/vita/main.cpp's
// write_bytes found for the GXP cache).
bool write_file(const std::string& path, const std::vector<uint8_t>& data) {
    std::remove(path.c_str());
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    bool ok = std::fwrite(data.data(), 1, data.size(), f) == data.size();
    return std::fclose(f) == 0 && ok;
}

// Every (vertex, fragment) pair of a shader's pass-0 variants with the same keywords.
std::vector<ProgramPair> program_pairs(const char* shader) {
    std::vector<ProgramPair> out;
    Shader* sh = find_shader(shader);
    if (!sh || !sh->data || !sh->data->active() || sh->data->active()->passes.empty()) return out;
    const ShaderPass& pass = sh->data->active()->passes[0];
    expand_lazy_variants(*sh->data, pass.vs);
    expand_lazy_variants(*sh->data, pass.ps);
    const std::vector<uint8_t> none(32, 0);
    for (const ProgramVariant& vs : pass.vs.variants)
        for (const ProgramVariant& ps : pass.ps.variants)
            if (vs.keywords == ps.keywords) {
                ensure_variant_ready(vs, true);
                ensure_variant_ready(ps, true);
                const PairPrograms pair = pair_programs(vs, ps);
                out.push_back({std::vector<uint8_t>(vs.sha256, vs.sha256 + 32), std::vector<uint8_t>(ps.sha256, ps.sha256 + 32),
                               pair.vs_cg ? std::vector<uint8_t>(pair.vs_cg, pair.vs_cg + 32) : none,
                               pair.ps_cg ? std::vector<uint8_t>(pair.ps_cg, pair.ps_cg + 32) : none});
            }
    return out;
}

// Whether a shader's pass 0 has device programs here (Sprites/Default has no Cg port on the Vita).
bool drawable_here(const char* shader) {
    Shader* sh = find_shader(shader);
    if (!sh || !sh->data || !sh->data->active() || sh->data->active()->passes.empty()) return false;
    const ShaderPass& pass = sh->data->active()->passes[0];
    const ProgramVariant* vs = select_variant(*sh->data, pass.vs, {});
    const ProgramVariant* ps = select_variant(*sh->data, pass.ps, {});
    if (!vs || !ps) return false;
    const PairPrograms pair = pair_programs(*vs, *ps);
    return pair.vs && pair.ps;
}

enum class PackKind { Good, Damaged, Undeclared, OtherCg };
// What an LZ4 pack's source 0 page 0 is (the manifest's size and digest match the file unless said).
enum class Lz4Damage {
    None,
    Flipped,    // a byte of the file flipped: its digest doesn't match
    Short,      // the block of the texels less their last 4 bytes: it decodes to too few
    Malformed,  // the block cut by 7 bytes: it doesn't decode
};

// Writes the synthetic sources' pages in a single container, last page first. Damaged flips
// a byte in each of source 0's first two pages. Undeclared omits pass declarations. OtherCg
// changes the declared GXM program digest. Draw groups cover each source's pages or, with
// overlapping enabled, cover 0 to 1 and 1 to 2. Named groups use reverse page order.
enum class IdDamage { None, Sha256, Xxh3 };
bool write_pack(const std::string& dir, PackKind kind, bool groups = false,
                bool overlapping = false, tp::Codec codec = tp::kCodecNone, Lz4Damage lz4_damage = Lz4Damage::None,
                IdDamage id_damage = IdDamage::None, bool named = false) {
    RADICAL_MKDIR(dir.c_str());
    for (int s = 0; s < kSources; s++) {
        std::vector<uint8_t>& rgba = g_synth.rgba[s];
        rgba.assign(size_t(kS) * kS * 4, 0);
        for (int y = 0; y < kS; y++)
            for (int x = 0; x < kS; x++) {
                uint32_t v = texel(s, x, y);
                std::memcpy(&rgba[(size_t(y) * kS + x) * 4], &v, 4);
            }
        std::vector<uint8_t> top(rgba.size());  // PNG rows run top first
        for (int y = 0; y < kS; y++) std::memcpy(&top[size_t(y) * kS * 4], &rgba[size_t(kS - 1 - y) * kS * 4], size_t(kS) * 4);
        if (!image::encode_png(top.data(), kS, kS, g_synth.png[s])) return false;
        if (!g_png_override[s].empty()) g_synth.png[s] = g_png_override[s];
    }
    std::vector<uint8_t> pages, passes, sources;
    int npasses = 0;
    // The container lays out the stored ranges in reverse order.
    std::vector<std::vector<uint8_t>> stored_of(size_t(kSources * kPagesPerSource));
    std::vector<std::vector<uint8_t>> record_of(size_t(kSources * kPagesPerSource));
    if (kind != PackKind::Undeclared) {
        auto declare = [&](const std::vector<ProgramPair>& pairs, int k, int mask, const std::string& prop) {
            for (const ProgramPair& pr : pairs) {
                passes.insert(passes.end(), pr.vs.begin(), pr.vs.end());
                passes.insert(passes.end(), pr.ps.begin(), pr.ps.end());
                std::vector<uint8_t> cg_vs = pr.cg_vs, cg_ps = pr.cg_ps;
                if (kind == PackKind::OtherCg) cg_ps[0] ^= 1;  // one bit of the fragment program's digest
                passes.insert(passes.end(), cg_vs.begin(), cg_vs.end());
                passes.insert(passes.end(), cg_ps.begin(), cg_ps.end());
                put(passes, k, 1);
                put(passes, mask, 1);
                put(passes, prop.size(), 2);
                passes.insert(passes.end(), prop.begin(), prop.end());
                npasses++;
            }
        };
        declare(g_synth.blit, tp::kSamplesUV0, 0, "");
        declare(g_synth.sprite, tp::kSamplesUV0 | tp::kZeroIndependent, 15, "_Color");
    }
    for (int s = 0; s < kSources; s++)
        for (int p = 0; p < kPagesPerSource; p++) {
            const int side = kPageSide[p];
            // Cells no frame claims hold a colour no source texel has, so a wrong read shows.
            std::vector<uint32_t> cell(size_t(side) * side, 0x80ff00ffu);
            std::vector<char> claimed(cell.size(), 0);
            for (const FrameAt& f : kFrames) {
                if (f.page != p) continue;
                for (int y = f.y - f.border; y < f.y + f.h + f.border; y++)
                    for (int x = f.x - f.border; x < f.x + f.w + f.border; x++) {
                        const int sx = (x % kS + kS) % kS, sy = (y % kS + kS) % kS;  // the edge: Repeat
                        const size_t c = size_t((y % side + side) % side) * side + size_t((x % side + side) % side);
                        const uint32_t v = texel(s, sx, sy);
                        if (claimed[c] && cell[c] != v) return false;  // two frames want one cell
                        claimed[c] = 1;
                        cell[c] = v;
                    }
            }
            std::vector<uint8_t> page(cell.size() * 4);
            std::memcpy(page.data(), cell.data(), page.size());
            // What is stored: the texels, or one LZ4 block of them.
            std::vector<uint8_t> stored = page;
            const bool first = s == 0 && p == 0;
            if (codec == tp::kCodecLz4) {
                const size_t n = first && lz4_damage == Lz4Damage::Short ? page.size() - 4 : page.size();
                stored.assign(size_t(LZ4_compressBound(int(n))), 0);
                const int got = LZ4_compress_default(reinterpret_cast<const char*>(page.data()), reinterpret_cast<char*>(stored.data()),
                                                     int(n), int(stored.size()));
                if (got <= 0) return false;
                stored.resize(size_t(got));
                if (first && lz4_damage == Lz4Damage::Malformed) stored.resize(stored.size() - 7);
            }
            uint8_t digest[32];
            sha256(stored.data(), stored.size(), digest);
            const size_t stored_size = stored.size();
            if (kind == PackKind::Damaged && s == 0 && p < 2) stored[100] ^= 0x40;
            if (first && lz4_damage == Lz4Damage::Flipped) stored[stored_size / 2] ^= 0x40;
            // The record: everything but the offset, which comes once the layout is known.
            std::vector<uint8_t>& rec = record_of[size_t(s * kPagesPerSource + p)];
            put(rec, side, 2);
            put(rec, side, 2);
            put(rec, tp::kRGBA8, 1);
            put(rec, codec, 1);
            put(rec, 0, 2);  // container 0
            put(rec, page.size(), 4);
            put(rec, stored_size, 4);
            rec.insert(rec.end(), digest, digest + 32);
            stored_of[size_t(s * kPagesPerSource + p)] = std::move(stored);
        }
    for (int s = 0; s < kSources; s++) {
        put(sources, g_synth.png[s].size(), 8);
        uint8_t digest[32], x[16];
        sha256(g_synth.png[s].data(), g_synth.png[s].size(), digest);
        if (s == 0 && id_damage == IdDamage::Sha256) digest[31] ^= 1;
        sources.insert(sources.end(), digest, digest + 32);
        xxh3_128(g_synth.png[s].data(), g_synth.png[s].size(), x);
        if (s == 0 && id_damage == IdDamage::Xxh3) x[15] ^= 1;
        sources.insert(sources.end(), x, x + 16);
        put(sources, kS, 2);
        put(sources, kS, 2);
        put(sources, tp::kEdgeRepeat, 4);
        put(sources, kFrameCount, 4);
        for (const FrameAt& f : kFrames) {
            for (int v : {f.x, f.y, f.w, f.h, s * kPagesPerSource + f.page}) put(sources, uint32_t(v), 2);
            put(sources, f.border, 1);
            put(sources, 0, 1);
        }
    }
    std::vector<uint8_t> man = {'R', 'D', 'T', 'X', 'P', 'A', 'C', 'K'};
    put(man, tp::kManifestVersion, 4);
    put(man, kSources, 4);
    put(man, kSources * kPagesPerSource, 4);
    put(man, npasses, 4);
    put(man, 0, 4);
    put(man, (groups ? kSources * (overlapping ? 2 : 1) : 0) + (named ? kSources : 0), 4);
    std::vector<uint8_t> box;
    std::vector<uint64_t> offset(stored_of.size());
    for (size_t i = stored_of.size(); i-- > 0;) {
        offset[i] = box.size();
        box.insert(box.end(), stored_of[i].begin(), stored_of[i].end());
    }
    if (!write_file(dir + "/pages.bin", box)) return false;
    put(man, 1, 4);  // one container
    const std::string name = "pages.bin";
    put(man, name.size(), 2);
    man.insert(man.end(), name.begin(), name.end());
    put(man, box.size(), 8);
    for (size_t i = 0; i < record_of.size(); i++) {
        const std::vector<uint8_t>& rec = record_of[i];
        pages.insert(pages.end(), rec.begin(), rec.end() - 32);
        put(pages, offset[i], 8);
        pages.insert(pages.end(), rec.end() - 32, rec.end());
    }
    man.insert(man.end(), pages.begin(), pages.end());
    man.insert(man.end(), passes.begin(), passes.end());
    man.insert(man.end(), sources.begin(), sources.end());
    if (named)
        for (int s = 0; s < kSources; s++) {
            const std::string name = "scene:" + std::to_string(s);
            put(man, name.size(), 2);
            man.insert(man.end(), name.begin(), name.end());
            put(man, tp::kGroupNamed, 4);
            put(man, kPagesPerSource, 4);
            for (int p = kPagesPerSource; p-- > 0;) put(man, s * kPagesPerSource + p, 2);
        }
    if (groups)
        for (int s = 0; s < kSources; s++) {
            auto group = [&](const std::string& name, int first, int count) {
                put(man, name.size(), 2);
                man.insert(man.end(), name.begin(), name.end());
                put(man, 0, 4);  // flags: a draw group
                put(man, count, 4);
                for (int p = first; p < first + count; p++) put(man, s * kPagesPerSource + p, 2);
            };
            if (overlapping) {
                group("src" + std::to_string(s) + "a", 0, 2);
                group("src" + std::to_string(s) + "b", 1, 2);
            } else {
                group("src" + std::to_string(s), 0, kPagesPerSource);
            }
        }
    return write_file(dir + "/manifest.bin", man);
}

// Everything a case makes, freed when the case ends (and before the pack it was drawn with closes).
struct Owned {
    std::vector<std::unique_ptr<Object>> objects;
    template <class T> T* keep(T* o) {
        objects.emplace_back(o);
        return o;
    }
};

Texture2D* decoded(Owned& own, int s, int wrap, int filter = 0, int mips = 1) {
    auto* t = own.keep(new Texture2D());
    t->mip_count = mips;
    t->load_image(g_synth.png[s].data(), g_synth.png[s].size(), false);
    t->filter = filter;
    t->wrap_u = t->wrap_v = wrap;
    return t;
}

Texture2D* stand_in(Owned& own, int s, int wrap, int filter = 0, int mips = 1) {
    auto* t = own.keep(new Texture2D());
    t->mip_count = mips;
    const std::vector<uint8_t>* png = &g_synth.png[s];
    bool ok = tp::adopt(t, png->data(), png->size(), false, [png](std::vector<uint8_t>&, const uint8_t*& d, size_t& n) {
        d = png->data();
        n = png->size();
        return true;
    });
    if (!ok) check(false, "source " + std::to_string(s) + " makes a stand-in");
    t->filter = filter;
    t->wrap_u = t->wrap_v = wrap;
    return t;
}

Material* material(Owned& own, Texture* t, const char* shader = "Hidden/BlitCopy") {
    auto* m = own.keep(new Material());
    m->shader = find_shader(shader);
    m->apply_shader_defaults();
    m->props.set_texture(property_id("_MainTex"), t);
    return m;
}

// A quad from (x, y) to (x + w, y + h) at depth z (0..1: in front of the probe's cameras and inside
// the pixel matrix's depth range), with UVs [u0, u1] x [v0, v1] in source texels, and vertex
// colour white.
void set_quad(Mesh* m, float x, float y, float w, float h, float z, double u0, double u1, double v0, double v1,
              int base_vertex = 0) {
    const float pos[12] = {x, y, z, x, y + h, z, x + w, y, z, x + w, y + h, z};
    const float col[16] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
    const float uv[8] = {float(u0 / kS), float(v0 / kS), float(u0 / kS), float(v1 / kS),
                         float(u1 / kS), float(v0 / kS), float(u1 / kS), float(v1 / kS)};
    const uint32_t idx[6] = {0, 1, 2, 2, 1, 3};
    m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 4, true);
    m->set_channel(3, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(col), 4, false);
    m->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(uv), 4, false);
    m->set_indices(0, 0, idx, 6, true, base_vertex);
}

Mesh* quad(Owned& own, float x, float y, float w, float h, double u0, double u1, double v0, double v1, float z = 0.5f) {
    auto* m = own.keep(new Mesh());
    set_quad(m, x, y, w, h, z, u0, u1, v0, v1);
    return m;
}

// A frame's texels, its UVs on its edges, at 1:1, moved by `shift` whole units; flipped if asked.
Mesh* frame_quad(Owned& own, int f, float x, float y, double shift = 0, float z = 0.5f, bool hflip = false, bool vflip = false) {
    const FrameAt& fr = kFrames[f];
    double u0 = fr.x - shift * kS, u1 = fr.x + fr.w - shift * kS, v0 = fr.y - shift * kS, v1 = fr.y + fr.h - shift * kS;
    if (hflip) std::swap(u0, u1);
    if (vflip) std::swap(v0, v1);
    return quad(own, x, y, float(fr.w), float(fr.h), u0, u1, v0, v1, z);
}

RenderTexture* g_rt = nullptr;

struct Draw {
    Mesh* mesh;
    Material* mat;
    Matrix4 model = Matrix4::identity();
    const MaterialPropertyBlock* mpb = nullptr;  // queued draws only
};

// DrawMeshNow, pixel matrix over the 64x64 target, all in one scene.
std::vector<uint8_t> draw_now(const std::vector<Draw>& draws) {
    set_active_target(g_rt);
    gl_clear(true, true, Color{0, 0, 0, 0}, 0.0f);
    gl_push_matrix();
    gl_load_pixel_matrix(0, float(kS), 0, float(kS));
    for (const Draw& d : draws) {
        if (!set_pass(d.mat, 0)) check(false, "SetPass");
        draw_mesh_now(d.mesh, -1, d.model);
    }
    gl_pop_matrix();
    set_active_target(nullptr);
    std::vector<uint8_t> out;
    read_back(g_rt, 0, 0, kS, kS, out);
    return out;
}

// The cameras' targets, made once for the whole probe. On Vita3K, memory that was a render target
// keeps being read as that target's surface after it is freed: a texture made later at the same
// address would draw the old target's pixels. Targets that live as long as the probe can't do that.
std::vector<std::unique_ptr<RenderTexture>> g_cam_rts;

RenderTexture* camera_target(size_t i) {
    while (g_cam_rts.size() <= i) {
        std::unique_ptr<RenderTexture> rt(new RenderTexture());
        rt->width = rt->height = kS;
        rt->color_format = fmt::R8G8B8A8_UNorm;
        rt->depth_format = fmt::D24_UNorm_S8_UInt;
        rt->create();
        g_cam_rts.push_back(std::move(rt));
    }
    return g_cam_rts[i].get();
}

// Graphics.DrawMesh for the camera(s), each camera rendered into its own target. Positions are
// world units = pixels, the origin at the target's bottom-left corner.
std::vector<std::vector<uint8_t>> draw_queued(const std::vector<Draw>& draws, int cameras) {
    Owned own;
    std::vector<Camera*> cams;
    for (int c = 0; c < cameras; c++) {
        auto* cam = own.keep(new Camera());
        cam->orthographic = true;
        cam->orthographic_size = kS / 2.0f;
        cam->target_texture = camera_target(size_t(c));
        cam->clear_flags = 2;
        cam->background = {0, 0, 0, 0};
        cams.push_back(cam);
    }
    // For no camera in particular, so every camera draws the same queue entries.
    const Matrix4 to_centre = Matrix4::trs({-kS / 2.0f, -kS / 2.0f, 0}, Quaternion{0, 0, 0, 1}, {1, 1, 1});
    for (const Draw& d : draws) queue_mesh(d.mesh, 0, to_centre, d.mat, 0, nullptr, d.mpb);
    std::vector<std::vector<uint8_t>> out;
    for (size_t c = 0; c < cams.size(); c++) {
        render_camera_scene(cams[c]);
        out.emplace_back();
        read_back(camera_target(c), 0, 0, kS, kS, out.back());
    }
    discard_frame_queue();
    return out;
}

std::string diff(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    if (a.size() != b.size() || a.empty()) return "no read-back";
    size_t n = 0, drawn = 0;
    for (size_t i = 0; i < a.size(); i += 4) {
        n += std::memcmp(&a[i], &b[i], 4) != 0;
        drawn += (a[i] | a[i + 1] | a[i + 2] | a[i + 3]) != 0;
    }
    return std::to_string(n) + " of " + std::to_string(a.size() / 4) + " pixels differ, " + std::to_string(drawn) + " drawn";
}

bool same(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    if (a.size() != b.size() || a.empty()) return false;
    bool drawn = false;
    for (uint8_t v : a) drawn |= v != 0;
    return drawn && a == b;
}

std::string g_png_dir;  // where a failed comparison's two read-backs go
int g_failed_pngs = 0;

void expect_same(const std::string& what, const std::vector<uint8_t>& with_pack, const std::vector<uint8_t>& reference) {
    const bool ok = same(with_pack, reference);
    std::string where;
    if (!ok && !g_png_dir.empty() && with_pack.size() == size_t(kS) * kS * 4 && reference.size() == with_pack.size()) {
        const std::string base = g_png_dir + "/failed-" + std::to_string(++g_failed_pngs);
        image::write_png(base + "-pack.png", with_pack.data(), kS, kS);
        image::write_png(base + "-source.png", reference.data(), kS, kS);
        where = "; " + base + "-{pack,source}.png";
    }
    check(ok, what + ": the same as the decoded sources (" + diff(with_pack, reference) + ")" + where);
}

uint64_t outcome(tp::Outcome o) { return tp::snapshot().outcomes[int(o)]; }

void case_queue() {
    Owned own;
    // One mesh, its UVs on frame 0, drawn from sources 0 and 1 (different pages) in one camera, and
    // the same queue drawn by a second camera.
    Mesh* m = frame_quad(own, 0, 0, 0);
    Texture2D *s0 = stand_in(own, 0, 0), *s1 = stand_in(own, 1, 0), *r0 = decoded(own, 0, 0), *r1 = decoded(own, 1, 0);
    Material *a = material(own, s0), *b = material(own, s1), *ra = material(own, r0), *rb = material(own, r1);
    Mesh* m2 = frame_quad(own, 0, 20, 20);
    Mesh* m3 = frame_quad(own, 0, 40, 40);
    // m drawn three times, alternating sources, at three places: a copy per source, held per draw.
    const uint64_t rev = m->revision();
    auto got = draw_queued({{m, a}, {m2, b}, {m, b}, {m3, a}}, 2), want = draw_queued({{m, ra}, {m2, rb}, {m, rb}, {m3, ra}}, 2);
    expect_same("queue: camera 1, one mesh from two sources", got[0], want[0]);
    expect_same("queue: camera 2 draws the same queue", got[1], want[1]);
    check(m->revision() == rev && tp::is_stand_in(s0) && tp::is_stand_in(s1),
          "queue: the queued mesh is untouched and both stand-ins stay stand-ins");
}

void case_unmapped() {
    Owned own;
    // Over frames 0 and 1 (x 2..30): no single frame. Over the Repeat seam at the corner frame.
    Mesh* across = quad(own, 1, 1, 28, 10, 2, 30, 3, 12);
    Mesh* seam = quad(own, 30, 30, 10, 10, -3, 3, -3, 3);
    Texture2D *s2 = stand_in(own, 2, 0), *r2 = decoded(own, 2, 0);
    const uint64_t before = outcome(tp::Outcome::DecodedNoFrame);
    expect_same("unmapped: a quad over two frames", draw_now({{across, material(own, s2)}}), draw_now({{across, material(own, r2)}}));
    check(!tp::is_stand_in(s2) && outcome(tp::Outcome::DecodedNoFrame) > before, "unmapped: ... it decoded its source");
    Texture2D *s3 = stand_in(own, 3, 0), *r3 = decoded(own, 3, 0);
    expect_same("unmapped: a quad over the Repeat seam", draw_now({{seam, material(own, s3)}}), draw_now({{seam, material(own, r3)}}));
    check(!tp::is_stand_in(s3), "unmapped: ... the seam quad decoded its source");
}

void case_independent(const std::string& undeclared_dir, const std::string& dir) {
    Owned own;
    Mesh* across = quad(own, 1, 1, 28, 10, 2, 30, 3, 12);
    const float zero[4] = {0, 0, 0, 0}, one[4] = {1, 1, 1, 1}, alpha_only[4] = {0, 0, 0, 1};
    Texture2D* r3 = decoded(own, 3, 0);
    if (drawable_here("Sprites/Default")) {
        // Declared kZeroIndependent on _Color: at 0 it draws without the texture.
        Texture2D* s = stand_in(own, 3, 0);
        Material *mp = material(own, s, "Sprites/Default"), *mr = material(own, r3, "Sprites/Default");
        mp->props.set_vector(property_id("_Color"), zero);
        mr->props.set_vector(property_id("_Color"), zero);
        const uint64_t ind = outcome(tp::Outcome::Independent);
        auto got = draw_now({{across, mp}}), want = draw_now({{across, mr}});
        const bool kept = tp::is_stand_in(s), counted = outcome(tp::Outcome::Independent) > ind;
        check(got == want && !got.empty() && kept && counted,
              "independent: Sprites/Default, declared independent at _Color 0, draws the same without the texture (" +
                  diff(got, want) + "), and the stand-in stays (" + (kept ? "yes" : "no") + ", counted " + (counted ? "yes" : "no") + ")");
        // At (0, 0, 0, 1) the declaration (all four components) doesn't hold.
        mp->props.set_vector(property_id("_Color"), alpha_only);
        mr->props.set_vector(property_id("_Color"), alpha_only);
        expect_same("independent: ... at _Color (0, 0, 0, 1) it reads the texture", draw_now({{across, mp}}), draw_now({{across, mr}}));
        check(!tp::is_stand_in(s), "independent: ... so it decoded its source");
        Texture2D* s1 = stand_in(own, 3, 0);
        Material *m1 = material(own, s1, "Sprites/Default"), *r1 = material(own, r3, "Sprites/Default");
        m1->props.set_vector(property_id("_Color"), one);
        r1->props.set_vector(property_id("_Color"), one);
        expect_same("independent: Sprites/Default at _Color 1", draw_now({{across, m1}}), draw_now({{across, r1}}));
        check(!tp::is_stand_in(s1), "independent: ... decoded its source");
    } else {
        info("Sprites/Default has no device programs here: its declared independence isn't drawn");
    }
    // Hidden/BlitCopy multiplies by _Color too, but its declaration doesn't say it is independent
    // at 0: no draw goes without the texture on the strength of how it looks at one value.
    Texture2D* sb = stand_in(own, 3, 0);
    Material *mb = material(own, sb), *rb = material(own, r3);
    mb->props.set_vector(property_id("_Color"), zero);
    rb->props.set_vector(property_id("_Color"), zero);
    const uint64_t ind = outcome(tp::Outcome::Independent);
    auto got = draw_now({{across, mb}}), want = draw_now({{across, rb}});  // all 0: _Color multiplies
    check(!got.empty() && got == want && !tp::is_stand_in(sb) && outcome(tp::Outcome::Independent) == ind,
          "independent: Hidden/BlitCopy at _Color 0, over two frames, isn't declared independent: it decoded its source and "
          "drew the same (" + diff(got, want) + ")");
    // A pack that declares no pass: even a draw inside one frame decodes.
    tp::close();
    own.objects.clear();
    if (!tp::open(undeclared_dir + "/manifest.bin", tp::kNoBudget)) {
        check(false, "independent: the undeclared pack opens");
        return;
    }
    {
        Owned o2;
        Texture2D *s = stand_in(o2, 0, 0), *r = decoded(o2, 0, 0);
        Mesh* q = frame_quad(o2, 0, 3, 3);
        const uint64_t pass = outcome(tp::Outcome::DecodedPass);
        expect_same("independent: a pass the pack doesn't declare", draw_now({{q, material(o2, s)}}), draw_now({{q, material(o2, r)}}));
        check(!tp::is_stand_in(s) && outcome(tp::Outcome::DecodedPass) > pass, "independent: ... decoded its source");
    }
    tp::close();
    if (!tp::open(dir + "/manifest.bin", tp::kNoBudget)) check(false, "independent: the pack opens again");
}

void case_edits() {
    Owned own;
    Texture2D *s0 = stand_in(own, 0, 0), *r0 = decoded(own, 0, 0);
    Material *mp = material(own, s0), *mr = material(own, r0);
    // Eight vertices: 0-3 on frame 0, 4-7 on frame 1, one submesh of indices 0..3.
    auto* m = new Mesh();
    const FrameAt &f0 = kFrames[0], &f1 = kFrames[1];
    auto uvs = [](const FrameAt& f, float* o) {
        const float u0 = float(f.x) / kS, u1 = float(f.x + f.w) / kS, v0 = float(f.y) / kS, v1 = float(f.y + f.h) / kS;
        const float q[8] = {u0, v0, u0, v1, u1, v0, u1, v1};
        std::memcpy(o, q, sizeof q);
    };
    float pos[24], uv[16], col[32];
    for (int k = 0; k < 2; k++) {
        const FrameAt& f = k ? f1 : f0;
        const float x = 4, y = 4, w = float(f.w), h = float(f.h);
        const float p[12] = {x, y, 0.5f, x, y + h, 0.5f, x + w, y, 0.5f, x + w, y + h, 0.5f};
        std::memcpy(pos + 12 * k, p, sizeof p);
        uvs(f, uv + 8 * k);
    }
    for (float& c : col) c = 1;
    const uint32_t idx[6] = {0, 1, 2, 2, 1, 3};
    m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 8, true);
    m->set_channel(3, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(col), 8, false);
    m->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(uv), 8, false);
    m->set_indices(0, 0, idx, 6, true, 0);
    expect_same("edits: base vertex 0", draw_now({{m, mp}}), draw_now({{m, mr}}));
    m->set_indices(0, 0, idx, 6, true, 4);  // the same indices, now on frame 1's vertices
    expect_same("edits: base vertex 4 with the same indices", draw_now({{m, mp}}), draw_now({{m, mr}}));
    // Two transparent quads over each other; then the front one's bounds move behind the other.
    Material *tp_ = material(own, s0), *tr = material(own, r0);
    tp_->render_queue = tr->render_queue = 3000;
    Mesh* back = frame_quad(own, 1, 8, 8, 0, 0.8f);
    Mesh* front = frame_quad(own, 0, 10, 10, 0, 0.4f);
    auto got = draw_queued({{back, tp_}, {front, tp_}}, 1)[0];
    auto want = draw_queued({{back, tr}, {front, tr}}, 1)[0];
    expect_same("edits: two transparent quads sorted by their bounds", got, want);
    set_quad(front, 10, 10, float(f0.w), float(f0.h), 0.9f, f0.x, f0.x + f0.w, f0.y, f0.y + f0.h);  // now behind
    got = draw_queued({{back, tp_}, {front, tp_}}, 1)[0];
    auto want2 = draw_queued({{back, tr}, {front, tr}}, 1)[0];
    expect_same("edits: ... sorted again after the bounds changed", got, want2);
    check(want2 != want, "edits: the bounds change changed the order");
    // A new mesh where a deleted one was (often the same address): its own UVs.
    delete m;
    Mesh* n = frame_quad(own, 2, 4, 4);
    expect_same("edits: a new mesh after a deleted one", draw_now({{n, mp}}), draw_now({{n, mr}}));
    check(tp::is_stand_in(s0), "edits: every draw went to a page");
}

void case_samplers() {
    Owned own;
    // Frames 0 and 1 share source 1's first page. One stand-in wraps (its quad sits at uv - 1), the
    // other clamps; both in one camera.
    Texture2D *rep = stand_in(own, 1, 0), *clamp = stand_in(own, 1, 1), *rrep = decoded(own, 1, 0), *rclamp = decoded(own, 1, 1);
    Material *mr = material(own, rep), *mc = material(own, clamp), *rr = material(own, rrep), *rc = material(own, rclamp);
    Mesh* shifted = frame_quad(own, 0, 2, 2, 1.0);
    Mesh* inside = frame_quad(own, 1, 30, 30);
    auto got = draw_queued({{shifted, mr}, {inside, mc}}, 1)[0];
    auto want = draw_queued({{shifted, rr}, {inside, rc}}, 1)[0];
    expect_same("samplers: Repeat and Clamp stand-ins on one page", got, want);
    check(tp::is_stand_in(rep) && tp::is_stand_in(clamp), "samplers: both went to the page");
    // _MainTex_ST at half scale: Hidden/BlitCopy reads it, so the draw can't move to a page.
    Texture2D* st = stand_in(own, 1, 0);
    Material *ms = material(own, st), *rs = material(own, rrep);
    const float half[4] = {0.5f, 0.5f, 0, 0};
    ms->props.set_texture_st(property_id("_MainTex"), half);
    rs->props.set_texture_st(property_id("_MainTex"), half);
    expect_same("samplers: _MainTex_ST (0.5, 0.5, 0, 0)", draw_now({{inside, ms}}), draw_now({{inside, rs}}));
    check(!tp::is_stand_in(st), "samplers: ... drew from its decoded source");
}

// Quads of frames 0 to 3 with their UVs on the frames' edges, scaled, rotated and flipped, so samples
// land anywhere in a texel and right next to the edges.
void case_filters() {
    struct Pose {
        const char* name;
        float scale, degrees;
        bool hflip, vflip;
        double shift;
    };
    const Pose poses[] = {
        {"1:1", 1, 0, false, false, 0},           {"x1.37", 1.37f, 0, false, false, 0},
        {"x0.61 30deg", 0.61f, 30, true, false, 0}, {"x1.5 -17deg v -1", 1.5f, -17, false, true, 1},
        {"x2.3 77deg hv", 2.3f, 77, true, true, 0}, {"x0.83 -61deg h -1", 0.83f, -61, true, false, 1},
    };
    for (int filter = 0; filter < 2; filter++)
        for (const Pose& p : poses) {
            Owned own;
            Texture2D *s = stand_in(own, 0, 0, filter), *r = decoded(own, 0, 0, filter);
            Material *ms = material(own, s), *mr = material(own, r);
            std::vector<Draw> a, b;
            const float a_rad = p.degrees * 3.14159265f / 180;
            const Quaternion q{0, 0, std::sin(a_rad / 2), std::cos(a_rad / 2)};
            const float at[4][2] = {{8, 6}, {40, 8}, {12, 40}, {44, 44}};
            for (int f = 0; f < 4; f++) {
                Mesh* m = frame_quad(own, f, 0, 0, p.shift, 0.5f, p.hflip, p.vflip);
                const Matrix4 model = Matrix4::trs({at[f][0], at[f][1], 0}, q, {p.scale, p.scale, 1});
                a.push_back({m, ms, model});
                b.push_back({m, mr, model});
            }
            const uint64_t red = outcome(tp::Outcome::Redirected);
            auto got = draw_now(a), want = draw_now(b);
            const uint64_t to_pages = outcome(tp::Outcome::Redirected) - red;
            expect_same(std::string("filters: ") + (filter ? "bilinear " : "point ") + p.name + ", four frames to their edges", got, want);
            check(to_pages == 4 && tp::is_stand_in(s), std::string("filters: ... ") + std::to_string(to_pages) + " of 4 draws went to pages");
        }
    // Frame 4 has no border: a quad whose UVs reach its edges could read past them, so it decodes;
    // inset by half a texel, point sampling stays inside and goes to the page.
    {
        Owned own;
        const FrameAt& f = kFrames[4];
        Texture2D *s = stand_in(own, 0, 0, 1), *r = decoded(own, 0, 0, 1);
        Mesh* edge = frame_quad(own, 4, 5, 5);
        const uint64_t nf = outcome(tp::Outcome::DecodedNoFrame);
        expect_same("filters: bilinear on a frame with no border", draw_now({{edge, material(own, s)}}), draw_now({{edge, material(own, r)}}));
        check(!tp::is_stand_in(s) && outcome(tp::Outcome::DecodedNoFrame) > nf, "filters: ... decoded its source");
        Texture2D *sp = stand_in(own, 0, 0, 0), *rp = decoded(own, 0, 0, 0);
        Mesh* inset = quad(own, 5, 5, float(f.w - 1), float(f.h - 1), f.x + 0.5, f.x + f.w - 0.5, f.y + 0.5, f.y + f.h - 0.5);
        expect_same("filters: point, inset by half a texel, on a frame with no border", draw_now({{inset, material(own, sp)}}),
                    draw_now({{inset, material(own, rp)}}));
        check(tp::is_stand_in(sp), "filters: ... went to its page");
    }
    // Frame 3 is at the source's corner. Its border holds the texels Repeat reads past the edge, so
    // a Repeat draw reaching the edge goes to the page; a Clamp one decodes.
    {
        Owned own;
        Texture2D *s = stand_in(own, 0, 0, 1), *r = decoded(own, 0, 0, 1);
        Mesh* corner = frame_quad(own, 3, 9, 9);
        const Matrix4 big = Matrix4::trs({9, 9, 0}, Quaternion{0, 0, 0, 1}, {3.3f, 3.3f, 1});
        expect_same("filters: bilinear Repeat at the source's corner", draw_now({{corner, material(own, s), big}}),
                    draw_now({{corner, material(own, r), big}}));
        check(tp::is_stand_in(s), "filters: ... went to its page");
        Texture2D *sc = stand_in(own, 0, 1, 1), *rc = decoded(own, 0, 1, 1);
        expect_same("filters: bilinear Clamp at the source's corner", draw_now({{corner, material(own, sc), big}}),
                    draw_now({{corner, material(own, rc), big}}));
        check(!tp::is_stand_in(sc), "filters: ... the border doesn't hold what Clamp reads there, so it decoded");
    }
}

void case_loads() {
    Owned own;
    Texture2D* s = stand_in(own, 2, 0);
    const uint8_t junk[64] = {0x89, 'P', 'N', 'G', 1, 2, 3};
    const bool loaded = s->load_image(junk, sizeof junk, false);
    check(!loaded && tp::is_stand_in(s) && s->width == kS, "loads: a LoadImage that fails leaves the stand-in as it was");
    Texture2D* r = decoded(own, 2, 0);
    Mesh* q = frame_quad(own, 0, 3, 3);
    expect_same("loads: ... and it still draws from its page", draw_now({{q, material(own, s)}}), draw_now({{q, material(own, r)}}));
    check(tp::is_stand_in(s), "loads: ... the page");
    // A texture made with mips (new Texture2D(w, h) in Unity): LoadImage keeps them, and so does
    // its stand-in, which then draws from its source: the pages have no mips.
    Texture2D* mipped = stand_in(own, 2, 0, 0, 3);
    Texture2D* rm = decoded(own, 2, 0, 0, 3);
    check(mipped->mip_count == rm->mip_count && rm->mip_count == 7,
          "loads: a mipped stand-in has LoadImage's mip count (" + std::to_string(mipped->mip_count) + ", decoded " +
              std::to_string(rm->mip_count) + ")");
    expect_same("loads: a mipped stand-in draws as its source", draw_now({{q, material(own, mipped)}}), draw_now({{q, material(own, rm)}}));
    check(!tp::is_stand_in(mipped), "loads: ... decoded");
}

void case_pages(const std::string& bad_dir) {
    if (!tp::open(bad_dir + "/manifest.bin", tp::kNoBudget)) {
        check(false, "pages: the damaged pack's manifest opens");
        return;
    }
    Owned own;
    Texture2D *s = stand_in(own, 0, 0), *r = decoded(own, 0, 0);
    Mesh* q0 = frame_quad(own, 0, 3, 3);   // in the damaged page
    Mesh* q2 = frame_quad(own, 2, 30, 30);  // in the second damaged page
    const uint64_t before = outcome(tp::Outcome::DecodedPage);
    expect_same("pages: a damaged page", draw_now({{q0, material(own, s)}}), draw_now({{q0, material(own, r)}}));
    check(outcome(tp::Outcome::DecodedPage) == before + 1 && !tp::is_stand_in(s) && tp::page_state(0).bad,
          "pages: ... was refused for good, and its draw fell back to the source mesh and texture");
    Texture2D* s2 = stand_in(own, 0, 0);
    expect_same("pages: another damaged page", draw_now({{q2, material(own, s2)}}), draw_now({{q2, material(own, r)}}));
    check(!tp::is_stand_in(s2) && tp::page_state(1).bad, "pages: ... fell back too");
    info("pages: a page the device has no memory for is retried, not marked unusable; a PC device can't be made to fail "
         "an allocation on purpose, so that path isn't drawn here");
}

size_t page_bytes_here(int side) {
    gfx::TextureDesc d;  // RGBA8, as the synthetic pages are
    d.width = d.height = side;
    return device()->texture_memory_for(d);
}

void case_budget(const std::string& dir) {
    // Room for one 32x32 RGBA8 page as the device allocates it, and nothing else.
    const size_t budget = page_bytes_here(32);
    if (!tp::open(dir + "/manifest.bin", budget)) return;
    Owned own;
    Texture2D* s[kSources];
    Texture2D* r[kSources];
    std::vector<Draw> pack, ref;
    for (int k = 0; k < kSources; k++) {
        s[k] = stand_in(own, k, 0);
        r[k] = decoded(own, k, 0);
    }
    for (int i = 0; i < 8; i++) {
        Mesh* m = frame_quad(own, i % 2, float(4 + 7 * i), float(3 + 6 * i));
        pack.push_back({m, material(own, s[i % kSources])});
        ref.push_back({m, material(own, r[i % kSources])});
    }
    auto got = draw_queued(pack, 1)[0];
    tp::Snapshot after_camera = tp::snapshot();
    auto want = draw_queued(ref, 1)[0];
    expect_same("budget: eight draws from four pages under a one-page budget", got, want);
    // The read-backs ended the scenes and waited for the GPU: a trim (as at each frame's end) now
    // brings the pages back within the budget. On GXM the camera's scene kept all four until then.
    tp::trim();
    tp::Snapshot snap = tp::snapshot();
    // std::to_string, not %zu: vitasdk's printf has no z modifier.
    auto z = [](uint64_t v) { return std::to_string(v); };
    const std::string line = "budget: nothing pinned after the camera (" + std::to_string(after_camera.pinned) + "), " +
                             z(snap.resident) + " bytes resident of " + z(budget) + ", " + z(snap.loads) + " loads, " +
                             z(snap.evictions) + " evictions, peak " + z(snap.peak) + " with frees in flight (at most " +
                             z(snap.worst_over) + " over), " + z(snap.over_budget) + " loads over budget, " +
                             std::to_string(snap.bad) + " unusable";
    bool ok = after_camera.pinned == 0 && snap.resident <= budget && snap.loads >= 4 && snap.bad == 0;
#ifdef __vita__
    ok = ok && snap.loads == 4;  // each of the four pages once: the scene kept them all
#endif
    check(ok, line);
}

void case_abab(const std::string& dir) {
    // Pages A (source 0's page 0) and B (source 1's page 0), one page's room.
    const size_t budget = page_bytes_here(32);
    if (!tp::open(dir + "/manifest.bin", budget)) return;
    Owned own;
    Texture2D *a = stand_in(own, 0, 0), *b = stand_in(own, 1, 0), *ra = decoded(own, 0, 0), *rb = decoded(own, 1, 0);
    Material *ma = material(own, a), *mb = material(own, b), *mra = material(own, ra), *mrb = material(own, rb);
    std::vector<Draw> pack, ref;
    for (int i = 0; i < 4; i++) {
        Mesh* m = frame_quad(own, 0, float(2 + 14 * i), float(2 + 12 * i));
        pack.push_back({m, i % 2 ? mb : ma});
        ref.push_back({m, i % 2 ? mrb : mra});
    }
    const uint64_t red = outcome(tp::Outcome::Redirected);
    auto got = draw_now(pack);
    const uint64_t to_pages = outcome(tp::Outcome::Redirected) - red;
    const tp::Snapshot snap = tp::snapshot();
    const tp::PageState pa = tp::page_state(0), pb = tp::page_state(kPagesPerSource);
    auto want = draw_now(ref);
    expect_same("abab: A, B, A, B in one scene under a one-page budget", got, want);
    auto z = [](uint64_t v) { return std::to_string(v); };
    const std::string line = "abab: " + z(to_pages) + " of 4 draws to pages; A loaded " + z(pa.loads) + " times, B " +
                             z(pb.loads) + "; " + z(snap.evictions) + " evictions; peak " + z(snap.peak) + " of a " + z(budget) +
                             " budget (at most " + z(snap.worst_over) + " over); " + std::to_string(snap.bad) + " unusable, " +
                             z(snap.failed_allocations) + " failed allocations";
    bool ok = to_pages == 4 && snap.bad == 0 && snap.failed_allocations == 0 && pa.loads + pb.loads <= 4 && snap.worst_over <= budget;
#ifdef __vita__
    // GXM can't finish the scene in progress early: A and B both stay for the scene, loaded once each.
    ok = ok && pa.loads == 1 && pb.loads == 1 && snap.evictions == 0;
#endif
    check(ok, line);
}

void case_unbind(const std::string& dir) {
    const size_t budget = page_bytes_here(32);
    if (!tp::open(dir + "/manifest.bin", budget)) return;
    Owned own;
    gfx::Device* dev = device();
    Texture2D* a = stand_in(own, 0, 0);
    Material* ma = material(own, a);
    Mesh* q = frame_quad(own, 0, 3, 3);
    // Page A stays bound after its draw, until something else is bound or the target changes.
    set_active_target(g_rt);
    gl_clear(true, true, Color{0, 0, 0, 0}, 0.0f);
    gl_push_matrix();
    gl_load_pixel_matrix(0, float(kS), 0, float(kS));
    set_pass(ma, 0);
    draw_mesh_now(q, -1, Matrix4::identity());
    gl_pop_matrix();
    const tp::PageState pa = tp::page_state(0);
    const gfx::Texture* tex_a = pa.texture;
    const bool bound_before = tex_a && dev->texture_bound(tex_a);
    gfx::TextureDesc d;
    d.width = d.height = 32;
    const bool sized = pa.device_bytes == dev->texture_memory_for(d) && tp::resident_bytes() == pa.device_bytes;
    // Page B needs the room: A goes (where the device can finish what used it).
    gfx::Texture* tex_b = tp::acquire(kPagesPerSource);
    const tp::PageState after = tp::page_state(0);
    const bool still_bound = tex_a && dev->texture_bound(tex_a);
    if (tex_b) tp::release(kPagesPerSource);
    set_active_target(nullptr);
    check(sized, "unbind: a resident page counts what the backend allocated (" + std::to_string(pa.device_bytes) + " bytes)");
    if (!after.resident)
        check(!still_bound, std::string("unbind: page A was bound (") + (bound_before ? "yes" : "not tracked") +
                                ") and, once evicted, is bound to no slot");
    else
        info("unbind: page A stayed: the device can't finish the scene that drew it before it ends (GXM)");
}

void case_check(const std::string& dir) {
    if (!tp::open(dir + "/manifest.bin", tp::kNoBudget)) return;
    std::vector<tp::CheckResult> results = tp::check_draws(0, 64, "");
    int failed = 0;
    for (const tp::CheckResult& r : results) failed += r.failed;
    check(int(results.size()) == kSources && failed == kSources,
          "check: " + std::to_string(failed) + " failed results of " + std::to_string(results.size()) + " for " +
              std::to_string(kSources) + " sources the game's data doesn't hold" + (results.empty() ? "" : " (" + results[0].why + ")"));
}

void case_close(const std::string& dir) {
    if (!tp::open(dir + "/manifest.bin", tp::kNoBudget)) return;
    Owned own;
    bool ran = false;
    tp::on_close([&ran] { ran = true; });
    Texture2D* s = stand_in(own, 0, 0);
    Mesh* q = frame_quad(own, 0, 3, 3);
    draw_now({{q, material(own, s)}});
    const bool resident = tp::page_state(0).resident;
    tp::close();
    check(ran && resident && !tp::is_stand_in(s) && !tp::active() && tp::resident_bytes() == 0,
          "close: what was registered for the pack ran, its pages went, and its stand-ins are empty textures");
}


// --- round 3 of the review ---------------------------------------------------------------------

uint64_t redirected() { return outcome(tp::Outcome::Redirected); }

Material* material_with(Owned& own, Texture* t, Shader* sh) {
    auto* m = own.keep(new Material());
    m->shader = sh;
    m->apply_shader_defaults();
    m->props.set_texture(property_id("_MainTex"), t);
    return m;
}

// Hidden/BlitCopy with a second pass: the same programs (so the same digests, which the pack
// declares), but its fragment program's texture is `_OtherTex`, not _MainTex. BlitCopy writes
// without blending, so what the draw leaves is the second pass: _OtherTex sampled at the mesh's uv0.
// `shared_sampler` instead adds to the first pass's fragment program a binding of `_OtherTex` at
// texture slot 1 that shares _MainTex's sampler register (the program doesn't read slot 1): the
// sampler set last for that register is _OtherTex's.
Shader* blit_variant(Owned& own, bool two_passes, bool shared_sampler) {
    Shader* blit = find_shader("Hidden/BlitCopy");
    if (!blit || !blit->data || !blit->data->active()) return nullptr;
    auto data = std::make_shared<ShaderData>(*blit->data);
    data->name = two_passes ? "Probe/BlitCopyTwoPasses" : "Probe/BlitCopySharedSampler";
    const size_t active = size_t(blit->data->active() - &blit->data->subshaders[0]);
    if (active >= data->subshaders.size() || data->subshaders[active].passes.empty()) return nullptr;
    SubShader* sub = &data->subshaders[active];
    sub->passes.resize(1);
    const int32_t main = property_id("_MainTex"), other = property_id("_OtherTex");
    if (two_passes) {
        expand_lazy_variants(*data, sub->passes[0].ps);
        ShaderPass second = sub->passes[0];
        for (ProgramVariant& v : second.ps.variants) {
            ensure_variant_ready(v, true);
            for (TexBinding& tb : v.textures)
                if (tb.prop == main) {
                    tb.prop = other;
                    tb.name = "_OtherTex";
                }
        }
        sub->passes.push_back(second);
    }
    if (shared_sampler) {
        expand_lazy_variants(*data, sub->passes[0].ps);
        for (ProgramVariant& v : sub->passes[0].ps.variants) {
            ensure_variant_ready(v, true);
            TexBinding extra;
            for (const TexBinding& tb : v.textures)
                if (tb.prop == main) extra = tb;
            if (extra.prop != main || extra.sampler_slot < 0) continue;
            extra.prop = other;
            extra.name = "_OtherTex";
            extra.slot = extra.slot + 1;
            v.textures.push_back(extra);
        }
    }
    auto* sh = own.keep(new Shader());
    sh->name = data->name;
    sh->data = data;
    return sh;
}

// Finding 1: an explicit _MainTex_ST (a MaterialPropertyBlock's, the material's or a global) is
// what the GPU gets, whatever _MainTex's own scale and offset say.
void case_st() {
    const int32_t st = property_id("_MainTex_ST");
    const float off[4] = {1, 1, 0.5f, 0.5f};
    for (int where = 0; where < 3; where++) {
        Owned own;
        Mesh* inside = frame_quad(own, 1, 30, 30);
        Texture2D *s = stand_in(own, 1, 0), *r = decoded(own, 1, 0);
        Material *ms = material(own, s), *mr = material(own, r);
        MaterialPropertyBlock bs, br;
        const char* name = where == 0 ? "a MaterialPropertyBlock's" : where == 1 ? "the material's" : "a global";
        if (where == 0) {
            bs.props.set_vector(st, off);
            br.props.set_vector(st, off);
        } else if (where == 1) {
            ms->props.set_vector(st, off);
            mr->props.set_vector(st, off);
        } else {
            global_properties().set_vector(st, off);
        }
        const uint64_t red = redirected();
        auto got = draw_queued({{inside, ms, Matrix4::identity(), &bs}}, 1)[0];
        auto want = draw_queued({{inside, mr, Matrix4::identity(), &br}}, 1)[0];
        if (where == 2) global_properties().erase(st);
        expect_same(std::string("st: ") + name + " _MainTex_ST (1, 1, 0.5, 0.5), _MainTex's own (1, 1, 0, 0)", got, want);
        check(redirected() == red && !tp::is_stand_in(s), std::string("st: ... ") + name + " didn't go to a page");
    }
    // The identity written explicitly is the identity: it goes to the page.
    Owned own;
    Mesh* inside = frame_quad(own, 1, 30, 30);
    Texture2D *s = stand_in(own, 1, 0), *r = decoded(own, 1, 0);
    Material *ms = material(own, s), *mr = material(own, r);
    const float id[4] = {1, 1, 0, 0};
    MaterialPropertyBlock bs, br;
    bs.props.set_vector(st, id);
    br.props.set_vector(st, id);
    const uint64_t red = redirected();
    auto got = draw_queued({{inside, ms, Matrix4::identity(), &bs}}, 1)[0];
    auto want = draw_queued({{inside, mr, Matrix4::identity(), &br}}, 1)[0];
    expect_same("st: a MaterialPropertyBlock's _MainTex_ST (1, 1, 0, 0)", got, want);
    check(redirected() == red + 1 && tp::is_stand_in(s), "st: ... went to its page");
}

// Finding 2: the page copy of the mesh is for the passes that sample the stand-in. Another pass
// reading uv0 for another texture gets the mesh as it is; the copy keeps every other component.
void case_passes() {
    Owned own;
    Shader* two = blit_variant(own, true, false);
    if (!two) {
        check(false, "passes: a two-pass BlitCopy can be made");
        return;
    }
    const int32_t other = property_id("_OtherTex");
    Texture2D *s = stand_in(own, 0, 0), *r = decoded(own, 0, 0), *o = decoded(own, 1, 0);
    Material *ms = material_with(own, s, two), *mr = material_with(own, r, two);
    ms->props.set_texture(other, o);
    mr->props.set_texture(other, o);
    Mesh* q = frame_quad(own, 0, 3, 3);
    auto got = draw_queued({{q, ms}}, 1)[0];
    auto want = draw_queued({{q, mr}}, 1)[0];
    expect_same("passes: a second pass sampling _OtherTex at uv0, after a pass that goes to the page", got, want);
    check(tp::is_stand_in(s), "passes: ... the first pass went to the page");
    // uv0 with four components, the last two not texture coordinates: the copy keeps them and the
    // format, and scales only u and v.
    auto* m = own.keep(new Mesh());
    set_quad(m, 3, 3, 10, 7, 0.5f, 2, 12, 3, 10);
    std::vector<uint8_t> uv2;
    m->get_channel(4, gfx::AttribFormat::Float32, 2, uv2);
    std::vector<float> uv4;
    for (size_t i = 0; i < uv2.size() / 8; i++) {
        float u, v;
        std::memcpy(&u, &uv2[8 * i], 4);
        std::memcpy(&v, &uv2[8 * i + 4], 4);
        for (float c : {u, v, 0.25f + float(i), -3.0f}) uv4.push_back(c);
    }
    m->set_channel(4, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(uv4.data()), int(uv4.size() / 4), false);
    Texture2D* s2 = stand_in(own, 0, 0);
    tp::Mapping mp;
    const tp::MapResult mr4 = tp::map(s2, m, -1, s2->sampler(), mp);
    bool kept = false;
    std::string why = tp::map_result_name(mr4);
    if (mr4 == tp::MapResult::Mapped && mp.mesh) {
        const MeshBlob* b = mp.mesh->channel(4);
        why = b ? "format " + std::to_string(int(b->format)) + ", " + std::to_string(b->dim) + " components" : "no uv0";
        if (b && b->format == gfx::AttribFormat::Float32 && b->dim == 4 && b->count() == uv4.size() / 4) {
            const float* f = reinterpret_cast<const float*>(b->data());
            kept = true;
            for (size_t i = 0; i < uv4.size(); i++) {
                const float want_c = (i % 4) < 2 ? uv4[i] * 2 : uv4[i];  // 64 / 32: source 0's page 0
                kept = kept && f[i] == want_c;
            }
        }
    }
    check(kept, "passes: a four-component uv0 keeps its format and its z and w in the page copy (" + why + ")");
}

// Finding 4 (PC side): a binding that shares _MainTex's sampler register decides the sampler the
// GPU uses, so such a pass doesn't go to a page.
void case_shared_sampler() {
    Owned own;
    Shader* sh = blit_variant(own, false, true);
    if (!sh) {
        check(false, "shared sampler: the variant can be made");
        return;
    }
    const int32_t other = property_id("_OtherTex");
    // _MainTex repeats (its quad sits at uv + 1); _OtherTex mirrors, and its sampler is set last. On
    // the page the mirror would fold at the page's side, not the source's.
    Texture2D *s = stand_in(own, 0, 0), *r = decoded(own, 0, 0), *o = decoded(own, 1, 2);
    Material *ms = material_with(own, s, sh), *mr = material_with(own, r, sh);
    ms->props.set_texture(other, o);
    mr->props.set_texture(other, o);
    Mesh* q = frame_quad(own, 1, 3, 3, -1.0);
    const uint64_t red = redirected();
    auto got = draw_now({{q, ms}}), want = draw_now({{q, mr}});
    expect_same("shared sampler: another binding on _MainTex's sampler register", got, want);
    check(redirected() == red, "shared sampler: ... didn't go to a page");
}

// Finding 3: a page the device has no memory for falls back for that draw only. The stand-in
// stays one, the page isn't marked unusable, and the next draw goes to it. A texture whose device
// texture couldn't be made tries again at its next use.
void case_nomemory(const std::string& dir) {
    if (!tp::open(dir + "/manifest.bin", tp::kNoBudget)) return;
    Owned own;
    Texture2D *s = stand_in(own, 0, 0), *r = decoded(own, 0, 0);
    Material *ms = material(own, s), *mr = material(own, r);
    Mesh* q = frame_quad(own, 0, 3, 3);
    auto want = draw_now({{q, mr}});
    // The page's allocation and its retry fail; nothing of the pack is resident.
    gfx::inject_texture_failures(2);
    uint64_t red = redirected();
    auto got = draw_now({{q, ms}});
    gfx::inject_texture_failures(0);
    expect_same("nomemory: a page with no device memory, nothing else resident", got, want);
    check(redirected() == red && tp::is_stand_in(s) && !tp::page_state(0).bad,
          std::string("nomemory: ... fell back for this draw only: stand-in ") + (tp::is_stand_in(s) ? "kept" : "decoded") +
              ", page " + (tp::page_state(0).bad ? "marked unusable" : "usable"));
    // In the same frame the page isn't tried again: the draw uses the same fallback.
    const tp::Snapshot before = tp::snapshot();
    got = draw_now({{q, ms}});
    const tp::Snapshot after = tp::snapshot();
    expect_same("nomemory: ... another draw in the same frame", got, want);
    check(after.failed_allocations == before.failed_allocations && after.fallbacks == before.fallbacks &&
              redirected() == red && tp::is_stand_in(s),
          "nomemory: ... didn't try the page again, and drew from the same fallback (" + std::to_string(after.fallbacks) +
              " made)");
    tp::trim();  // the frame ends
    red = redirected();
    got = draw_now({{q, ms}});
    expect_same("nomemory: ... the next draw", got, want);
    check(redirected() == red + 1, "nomemory: ... went to the page");
    tp::close();
    own.objects.clear();
    if (!tp::open(dir + "/manifest.bin", tp::kNoBudget)) return;
    {
        // A page with no memory in two frames in a row isn't tried at every frame: the third frame draws from the
        // fallback kept since the first (not decoded again), and the fourth tries the page again and gets it.
        Owned ob;
        Texture2D *sb = stand_in(ob, 0, 0), *rb = decoded(ob, 0, 0);
        Material* msb = material(ob, sb);
        Mesh* qb = frame_quad(ob, 0, 3, 3);
        const auto wantb = draw_now({{qb, material(ob, rb)}});
        const tp::Snapshot b0 = tp::snapshot();
        for (int frame = 0; frame < 2; frame++) {
            gfx::inject_texture_failures(2);  // the page's allocation and its retry
            draw_now({{qb, msb}});
            gfx::inject_texture_failures(0);
            tp::trim();
        }
        const tp::Snapshot b1 = tp::snapshot();
        const uint64_t redb = redirected();
        const auto third = draw_now({{qb, msb}});
        const tp::Snapshot b2 = tp::snapshot();
        tp::trim();
        const auto fourth = draw_now({{qb, msb}});
        expect_same("nomemory: after two frames in a row with no memory, the third frame's draw", third, wantb);
        expect_same("nomemory: ... the fourth frame's draw", fourth, wantb);
        auto z = [](uint64_t v) { return std::to_string(v); };
        check(b1.failed_allocations == b0.failed_allocations + 2 && b2.failed_allocations == b1.failed_allocations &&
                  b1.fallbacks == b0.fallbacks + 1 && b2.fallbacks == b1.fallbacks && redirected() == redb + 1,
              "nomemory: ... the third frame didn't try the page (" + z(b2.failed_allocations - b0.failed_allocations) +
                  " failures in all) and drew from the fallback kept since the first (" + z(b2.fallbacks - b0.fallbacks) +
                  " made); the fourth went to the page");
        tp::trim();
    }
    tp::close();
    if (!tp::open(dir + "/manifest.bin", tp::kNoBudget)) return;
    {
        // The page and then the fallback's texture fail: this draw can't show the source, but nothing
        // is given up for later draws.
        Owned o2;
        Texture2D *s2 = stand_in(o2, 0, 0), *r2 = decoded(o2, 0, 0);
        Material *ms2 = material(o2, s2), *mr2 = material(o2, r2);
        Mesh* q2 = frame_quad(o2, 0, 3, 3);
        auto want2 = draw_now({{q2, mr2}});
        gfx::inject_texture_failures(3);
        draw_now({{q2, ms2}});
        gfx::inject_texture_failures(0);
        const bool kept = tp::is_stand_in(s2) && !tp::page_state(0).bad;
        tp::trim();  // the frame ends
        const uint64_t red2 = redirected();
        auto got2 = draw_now({{q2, ms2}});
        expect_same("nomemory: after the page and the fallback both had no memory, the next draw", got2, want2);
        check(kept && redirected() == red2 + 1, "nomemory: ... the stand-in and the page stayed usable, and it went to the page");
    }
    // Nothing the reclaim hook could give back (texture_pack.h: the pack is gfx's reclaim handler
    // while it is open), so the failure stands.
    tp::close();
    {
        // An ordinary texture: its device texture fails once; the next use makes it.
        Owned o3;
        Texture2D* t = decoded(o3, 2, 0);
        gfx::inject_texture_failures(1);
        gfx::Texture* first = t->gpu();
        gfx::inject_texture_failures(0);
        gfx::Texture* same_frame = t->gpu();  // not tried again in the frame it failed in
        player::state.frame_count++;           // the next frame
        gfx::Texture* second = t->gpu();
        player::state.frame_count--;
        Texture2D* ref = decoded(o3, 2, 0);
        Mesh* q3 = frame_quad(o3, 0, 3, 3);
        expect_same("nomemory: a texture whose first upload had no device memory", draw_now({{q3, material(o3, t)}}),
                    draw_now({{q3, material(o3, ref)}}));
        check(!first && !same_frame && second, "nomemory: ... got its device texture at its first use in a later frame");
    }
}

// Finding 5: making room evicts no more than it needs while evicted pages are still in flight.
void case_evict(const std::string& dir) {
    const size_t budget = 3 * page_bytes_here(32);
    if (!tp::open(dir + "/manifest.bin", budget)) return;
    Owned own;
    Texture2D* s[kSources];
    for (int k = 0; k < kSources; k++) s[k] = stand_in(own, k, 0);
    // A, B and C (sources 0, 1 and 2's page 0) drawn and left in the GPU's queue, then D loads.
    set_active_target(g_rt);
    gl_clear(true, true, Color{0, 0, 0, 0}, 0.0f);
    gl_push_matrix();
    gl_load_pixel_matrix(0, float(kS), 0, float(kS));
    for (int k = 0; k < 3; k++) {
        Mesh* q = frame_quad(own, 0, float(3 + 18 * k), 3);
        set_pass(material(own, s[k]), 0);
        draw_mesh_now(q, -1, Matrix4::identity());
    }
    gl_pop_matrix();
    const uint64_t ev = tp::snapshot().evictions;
    gfx::Texture* d = tp::acquire(3 * kPagesPerSource);
    const uint64_t evicted = tp::snapshot().evictions - ev;
    const bool b = tp::page_state(kPagesPerSource).resident, c = tp::page_state(2 * kPagesPerSource).resident;
    if (d) tp::release(3 * kPagesPerSource);
    set_active_target(nullptr);
    check(d && evicted <= 1 && b && c, "evict: D loaded under a three-page budget after A, B and C were drawn: " +
                                           std::to_string(evicted) + " evicted, B " + (b ? "kept" : "evicted") + ", C " +
                                           (c ? "kept" : "evicted"));
}

// Render textures made by the cases below, kept to the probe's end: on Vita3K a freed target's
// memory keeps being read as that target (see camera_target).
std::vector<std::unique_ptr<RenderTexture>> g_kept_rts;

// Finding 2 of radical#26: the cache can't crowd out a render target made later.
void case_reclaim(const std::string& dir) {
    tp::OpenOptions options;
    options.pages_fast_memory_only = true;
    if (!tp::open(dir + "/manifest.bin", tp::kNoBudget, options)) {
        check(false, "reclaim: the pack opens");
        return;
    }
    Owned own;
    // Pages 0 and 1 of every source resident (frames 0 and 2; frame 4 has no border, so its quad
    // decodes its source with this sampler).
    std::vector<Draw> pack, ref;
    for (int k = 0; k < kSources; k++) {
        Texture2D *s = stand_in(own, k, 0), *r = decoded(own, k, 0);
        for (int f : {0, 2}) {
            Mesh* m = frame_quad(own, f, float(2 + 15 * k), float(2 + 20 * (f / 2)));
            pack.push_back({m, material(own, s)});
            ref.push_back({m, material(own, r)});
        }
    }
    const auto want = draw_now(ref);
    expect_same("reclaim: every page drawn", draw_now(pack), want);
    tp::trim();
    const tp::Snapshot full = tp::snapshot();
    const size_t page_count = size_t(kSources * 2);
    size_t resident_pages = 0;
    for (int k = 0; k < kSources; k++)
        for (int p : {0, 1}) resident_pages += tp::page_state(k * kPagesPerSource + p).resident;
    auto z = [](uint64_t v) { return std::to_string(v); };
    check(resident_pages == page_count, "reclaim: the cache is full: " + z(resident_pages) + " of " + z(page_count) +
                                            " pages resident, " + z(full.resident) + " bytes");
    // A render texture bigger than what is left, but not than what the pages hold.
    std::unique_ptr<RenderTexture> big(new RenderTexture());
    big->width = big->height = kS;
    big->color_format = fmt::R8G8B8A8_UNorm;
    big->depth_format = fmt::None;
#ifdef __vita__
    // CDRAM full: 4 KiB more may be taken, and the target needs 16 KiB.
    const size_t lpddr_before = gfx::gxm::memory_stats().lpddr.used;
    gfx::gxm::limit_cdram_for_tests(4096);
#else
    // D3D11 has no memory to fill here: the device has none for the target until pages go.
    gfx::inject_texture_failures(1);
#endif
    big->create();
#ifdef __vita__
    const size_t lpddr_after = gfx::gxm::memory_stats().lpddr.used;
#else
    gfx::inject_texture_failures(0);
#endif
    const tp::Snapshot after = tp::snapshot();
    std::string line = "reclaim: a " + z(kS) + "x" + z(kS) + " render texture made with the cache full: " +
                       (big->created() ? "made" : "NOT made") + "; " + z(after.reclaims - full.reclaims) + " reclaims evicted " +
                       z(after.reclaim_evictions - full.reclaim_evictions) + " pages (" + z(after.reclaimed - full.reclaimed) +
                       " bytes back), " + z(after.resident) + " bytes still resident";
    bool ok = big->created() && after.reclaims > full.reclaims && after.reclaim_evictions >= 1 && after.resident < full.resident;
#ifdef __vita__
    line += "; LPDDR used " + z(lpddr_before) + " -> " + z(lpddr_after) + " bytes";
    ok = ok && lpddr_after == lpddr_before;  // the target went to CDRAM the pages gave back
#endif
    check(ok, line);
    g_kept_rts.push_back(std::move(big));
#ifdef __vita__
    // CDRAM still full: pages that may only go there aren't loaded (nor put in LPDDR), and their
    // draws come from the fallback, drawn the same.
    gfx::gxm::limit_cdram_for_tests(1);
    const tp::Snapshot before = tp::snapshot();
    const size_t lpddr_pages = gfx::gxm::memory_stats().lpddr.used;
    const auto got = draw_now(pack);
    const tp::Snapshot then = tp::snapshot();
    expect_same("reclaim: with CDRAM full, every page drawn again", got, want);
    const uint64_t fell_back = then.outcomes[int(tp::Outcome::FallbackNoMemory)] - before.outcomes[int(tp::Outcome::FallbackNoMemory)];
    check(then.failed_allocations > before.failed_allocations && fell_back > 0,
          "reclaim: ... pages with no CDRAM failed to load (" + z(then.failed_allocations - before.failed_allocations) +
              ") rather than go to LPDDR, and " + z(fell_back) + " draws came from the fallback; resident " +
              z(before.resident) + " -> " + z(then.resident) + " bytes; LPDDR " + z(lpddr_pages) + " -> " +
              z(gfx::gxm::memory_stats().lpddr.used) + " bytes (fallbacks only)");
    gfx::gxm::limit_cdram_for_tests(0);
#endif
    tp::trim();
}

// The device's fast memory full, for the slower-memory cases: GXM's CDRAM limited to nothing, or on D3D11 the
// simulated full fast memory (gfx::simulate_fast_memory_full), which fails fast_memory_only textures and counts the
// others as in slower memory, as GXM's LPDDR spill does.
void fast_memory_full(bool full) {
#ifdef __vita__
    gfx::gxm::limit_cdram_for_tests(full ? 1 : 0);
#else
    gfx::simulate_fast_memory_full(full);
#endif
}

// Pages that find no fast memory go to slower memory when the pack allows it (OpenOptions::slow_memory_bytes), once,
// and stay while they are drawn: the next frame loads none of them again and none fails. With a cap smaller than a
// page, a page finds no room there either and its draws come from the fallback, as before. Then the rules that keep
// that memory from thrashing or growing: a numeric budget's pages that the device put in slower memory stay the
// budget's; a page there drawn in the last frame isn't evicted for another; a refusal by the host evicts nothing; a
// fallback outlives its frame only while the host's headroom holds; a scene named for now retries what had no memory.
void case_slow(const std::string& dir) {
    auto z = [](uint64_t v) { return std::to_string(v); };
    auto draws = [&](Owned& own, std::vector<Draw>& pack, std::vector<Draw>& ref, const std::vector<int>& sources) {
        for (int k : sources) {
            Texture2D *s = stand_in(own, k, 0), *r = decoded(own, k, 0);
            Mesh* m = frame_quad(own, 0, float(2 + 15 * k), 2);
            pack.push_back({m, material(own, s)});
            ref.push_back({m, material(own, r)});
        }
    };
    for (const bool room : {true, false}) {
        tp::OpenOptions options;
        options.pages_fast_memory_only = true;
        options.slow_memory_bytes = room ? size_t(64) << 20 : 1024;
        if (!tp::open(dir + "/manifest.bin", tp::kNoBudget, options)) {
            check(false, "slow: the pack opens");
            return;
        }
        Owned own;
        std::vector<Draw> pack, ref;
        draws(own, pack, ref, {0, 1, 2, 3});
        const auto want = draw_now(ref);
        tp::trim();
        fast_memory_full(true);
        const tp::Snapshot s0 = tp::snapshot();
        const auto first = draw_now(pack);
        tp::trim();
        const tp::Snapshot s1 = tp::snapshot();
        const auto second = draw_now(pack);
        tp::trim();
        const tp::Snapshot s2 = tp::snapshot();
        fast_memory_full(false);
        const std::string tag = room ? "slow: with fast memory full and room in slower memory"
                                     : "slow: with fast memory full and no room in slower memory";
        expect_same(tag + ", every page drawn", first, want);
        expect_same(tag + ", ... and in the next frame", second, want);
        size_t slow_pages = 0;
        for (int k = 0; k < kSources; k++) slow_pages += tp::page_state(k * kPagesPerSource).slow;
        const std::string figures = z(s1.slow_loads - s0.slow_loads) + " pages loaded there, " + z(slow_pages) +
                                    " there now; " + z(s1.failed_allocations - s0.failed_allocations) + " + " +
                                    z(s2.failed_allocations - s1.failed_allocations) + " failed allocations, " +
                                    z(s2.loads - s1.loads) + " loads in the next frame, " +
                                    z(s2.slow_refused - s0.slow_refused) + " refused there; " + z(s2.slow_resident) +
                                    " bytes there";
        if (room)
            check(s1.slow_loads - s0.slow_loads == uint64_t(kSources) && slow_pages == size_t(kSources) &&
                      s2.failed_allocations == s0.failed_allocations && s2.loads == s1.loads && s2.slow_resident > 0,
                  tag + ": the pages went there once and stayed: " + figures);
        else
            check(s2.slow_loads == s0.slow_loads && slow_pages == 0 && s1.failed_allocations > s0.failed_allocations &&
                      s2.slow_refused > s0.slow_refused,
                  tag + ": no page went there, their draws came from the fallback: " + figures);
        tp::close();
    }

    // A numeric budget (pages not fast_memory_only): the device puts pages in slower memory itself once the fast
    // memory is full. They stay the budget's: counted as resident, evicted back within it, never the slower memory's.
    {
        size_t page = 0;
        if (tp::open(dir + "/manifest.bin", tp::kNoBudget)) {
            Owned own;
            std::vector<Draw> pack, ref;
            draws(own, pack, ref, {0});
            draw_now(pack);
            page = tp::page_state(0).device_bytes;
            tp::close();
        }
        tp::OpenOptions options;
        options.slow_memory_bytes = size_t(64) << 20;  // ignored without pages_fast_memory_only
        if (page == 0 || !tp::open(dir + "/manifest.bin", 2 * page, options)) {
            check(false, "slow: numeric budget: the pack opens");
            return;
        }
        Owned own;
        std::vector<Draw> pack, ref;
        draws(own, pack, ref, {0, 1, 2, 3});
        const auto want = draw_now(ref);
        tp::trim();
        fast_memory_full(true);
        const auto got = draw_now(pack);
        tp::trim();
        fast_memory_full(false);
        const tp::Snapshot sn = tp::snapshot();
        size_t slow_pages = 0;
        for (int k = 0; k < kSources; k++) slow_pages += tp::page_state(k * kPagesPerSource).slow;
        expect_same("slow: numeric budget with fast memory full, every page drawn", got, want);
        check(slow_pages == 0 && sn.slow_resident == 0 && sn.slow_loads == 0 && sn.resident <= 2 * page &&
                  sn.evictions >= 2,
              "slow: numeric budget: pages the device put in slower memory stay the budget's: " + z(slow_pages) +
                  " marked slow, " + z(sn.slow_resident) + " bytes counted there; resident " + z(sn.resident) +
                  " of a " + z(2 * page) + "-byte budget after " + z(sn.evictions) + " evictions");
        tp::close();
    }

    // A cap of one page; pages 0 and 1 drawn in every frame. Page 0 goes there; page 1 doesn't evict it (it was drawn
    // in the last frame) but fails into its retry schedule, so the next frame loads nothing.
    {
        size_t page = 0;
        bool allow = true;
        tp::OpenOptions options;
        options.pages_fast_memory_only = true;
        options.slow_memory_allows = [&](size_t) { return allow; };
        if (tp::open(dir + "/manifest.bin", tp::kNoBudget)) {
            Owned own;
            std::vector<Draw> pack, ref;
            draws(own, pack, ref, {0});
            draw_now(pack);
            page = tp::page_state(0).device_bytes;
            tp::close();
        }
        options.slow_memory_bytes = page;
        if (page == 0 || !tp::open(dir + "/manifest.bin", tp::kNoBudget, options)) {
            check(false, "slow: one-page cap: the pack opens");
            return;
        }
        Owned own;
        std::vector<Draw> pack, ref, pack0, ref0, pack1, ref1;
        draws(own, pack, ref, {0, 1});
        pack0 = {pack[0]}, pack1 = {pack[1]}, ref0 = {ref[0]}, ref1 = {ref[1]};
        const auto want = draw_now(ref);
        tp::trim();
        fast_memory_full(true);
        draw_now(pack);
        tp::trim();
        const tp::Snapshot a = tp::snapshot();
        const auto again = draw_now(pack);
        tp::trim();
        const tp::Snapshot b = tp::snapshot();
        expect_same("slow: one-page cap, two pages drawn, the next frame", again, want);
        check(tp::page_state(0).slow && !tp::page_state(kPagesPerSource).resident && b.loads == a.loads &&
                  b.slow_evictions == 0,
              "slow: one-page cap: page 0 stayed there, page 1 didn't evict it and wasn't tried again in the next frame (" +
                  z(b.loads - a.loads) + " loads, " + z(b.slow_evictions) + " evictions there)");
        // Page 0 idle for two frames; then the host refuses page 1: page 0 is not evicted for a load that fails anyway.
        for (int f = 0; f < 3; f++) tp::trim();
        allow = false;
        const tp::Snapshot c = tp::snapshot();
        for (int f = 0; f < 200 && tp::snapshot().slow_refused == c.slow_refused; f++) {
            draw_now(pack1);
            tp::trim();
        }
        const tp::Snapshot d = tp::snapshot();
        check(d.slow_refused > c.slow_refused && tp::page_state(0).slow && d.slow_evictions == c.slow_evictions,
              "slow: the host refused page 1 (" + z(d.slow_refused - c.slow_refused) + " refusals) and page 0 stayed there (" +
                  z(d.slow_evictions - c.slow_evictions) + " evictions)");
        // With no headroom, page 1's fallback goes at each frame's end (made again for the next): it can't be what keeps
        // its page out. With headroom it stays while drawn.
        auto fallbacks_over = [&](int frames) {
            const uint64_t f0 = tp::snapshot().fallbacks;
            for (int f = 0; f < frames; f++) {
                draw_now(pack1);
                tp::trim();
            }
            return tp::snapshot().fallbacks - f0;
        };
        const uint64_t refused_made = fallbacks_over(3);
        allow = true;
        const uint64_t allowed_made = fallbacks_over(3);
        check(refused_made == 3 && allowed_made <= 1,
              "slow: page 1's fallback, with no headroom, was made at each of 3 frames (" + z(refused_made) +
                  "); with headroom, at most once in 3 (" + z(allowed_made) + ")");
        fast_memory_full(false);
        tp::close();
    }
}

// Finding 3 of radical#26: a budget of 0 is a cache of no capacity, not no budget.
void case_zero(const std::string& dir) {
    auto z = [](uint64_t v) { return std::to_string(v); };
    for (const size_t budget : {size_t(0), tp::kNoBudget}) {
        if (!tp::open(dir + "/manifest.bin", budget)) {
            check(false, "zero: the pack opens");
            return;
        }
        Owned own;
        Texture2D *s = stand_in(own, 0, 0), *r = decoded(own, 0, 0);
        Mesh* q = frame_quad(own, 0, 3, 3);
        const uint64_t red = redirected();
        const auto want = draw_now({{q, material(own, r)}});
        const auto got = draw_now({{q, material(own, s)}});
        const bool to_page = redirected() == red + 1;
        tp::trim();
        const tp::Snapshot snap = tp::snapshot();
        const std::string name = budget == 0 ? "budget 0" : "no budget";
        expect_same("zero: " + name + ": a draw", got, want);
        if (budget == 0)
            check(to_page && snap.budget == 0 && snap.resident == 0 && snap.loads == 1,
                  "zero: budget 0: the draw went to its page (" + std::string(to_page ? "yes" : "no") + "), and after the "
                  "frame " + z(snap.resident) + " bytes stay resident (" + z(snap.loads) + " loads)");
        else
            check(to_page && snap.budget == tp::kNoBudget && snap.resident > 0,
                  "zero: no budget: the draw went to its page, and its " + z(snap.resident) + " bytes stay resident");
    }
}

// Finding 1 of radical#26: a host that can't pin the folder names the manifest's SHA-256.
void case_digest(const std::string& dir) {
    std::vector<uint8_t> bytes;
    std::string why;
    if (!tp::read_whole_file(dir + "/manifest.bin", size_t(64) << 20, bytes, why)) {
        check(false, "digest: the manifest reads: " + why);
        return;
    }
    uint8_t d[32];
    sha256(bytes.data(), bytes.size(), d);
    tp::OpenOptions right, wrong;
    right.manifest_sha256 = hex(d, 32);
    d[0] ^= 1;
    wrong.manifest_sha256 = hex(d, 32);
    const bool opened = tp::open(dir + "/manifest.bin", tp::kNoBudget, right);
    const bool same = opened && tp::manifest_sha256() == right.manifest_sha256;
    const bool refused = !tp::open(dir + "/manifest.bin", tp::kNoBudget, wrong) && !tp::active();
    check(opened && same && refused, std::string("digest: the manifest's own SHA-256 opens it (") + (opened ? "yes" : "no") +
                                         "), another is refused (" + (refused ? "yes" : "no") + ")");
}

// A manifest with one source and one page for the parser's dimension checks.
std::vector<uint8_t> cap_manifest(int source_side, int page_side) {
    std::vector<uint8_t> man = {'R', 'D', 'T', 'X', 'P', 'A', 'C', 'K'};
    put(man, tp::kManifestVersion, 4);
    put(man, 1, 4);
    put(man, 1, 4);
    put(man, 0, 4);
    put(man, 0, 4);
    put(man, 0, 4);  // groups
    put(man, 1, 4);  // containers
    const uint64_t bytes = uint64_t(page_side) * page_side * 4;
    const std::string name = "big.bin";
    put(man, name.size(), 2);
    man.insert(man.end(), name.begin(), name.end());
    put(man, bytes, 8);
    put(man, uint32_t(page_side), 2);
    put(man, uint32_t(page_side), 2);
    put(man, tp::kRGBA8, 1);
    put(man, tp::kCodecNone, 1);
    put(man, 0, 2);  // container index
    put(man, bytes, 4);
    put(man, bytes, 4);  // stored
    put(man, 0, 8);  // offset
    man.insert(man.end(), 32, 0);  // page SHA-256
    put(man, 1, 8);
    man.insert(man.end(), 32 + 16, 0);  // source SHA-256 and XXH3-128
    put(man, uint32_t(source_side), 2);
    put(man, uint32_t(source_side), 2);
    put(man, tp::kEdgeNone, 4);
    put(man, 1, 4);
    for (int v : {0, 0, 1, 1, 0}) put(man, uint32_t(v), 2);
    put(man, 0, 2);
    return man;
}

// Finding 6: pages no backend can make, and sources over the format's side, are refused when the
// manifest is read, before any page is.
void case_caps(const std::string& dir) {
    struct Cap {
        const char* what;
        int source, page;
    };
    const Cap caps[] = {{"an 8192x8192 page", 8192, 8192}, {"a 32768x32768 source", 32768, 16}};
    for (const Cap& c : caps) {
        const auto data = cap_manifest(c.source, c.page);
        tp::Manifest manifest;
        std::string why;
        const bool parsed = tp::parse_manifest(data.data(), data.size(), manifest, why);
        check(!parsed && why.find(c.page > tp::kMaxPageSide ? "over the 4096" : "over 16384") != std::string::npos,
              std::string("caps: a manifest with ") + c.what + " is refused: " + why);
    }
    tp::close();
    if (!tp::open(dir + "/manifest.bin", tp::kNoBudget)) {
        check(false, "caps: the pack opens again");
        return;
    }
    // No CPU memory for a page's bytes: as no device memory, this frame's draw falls back and the
    // page stays usable.
    Owned own;
    Texture2D *s = stand_in(own, 0, 0), *r = decoded(own, 0, 0);
    Mesh* q = frame_quad(own, 0, 3, 3);
    tp::inject_read_alloc_failures(1);
    uint64_t red = redirected();
    expect_same("caps: a page whose bytes have no CPU memory", draw_now({{q, material(own, s)}}), draw_now({{q, material(own, r)}}));
    tp::inject_read_alloc_failures(0);
    check(redirected() == red && tp::is_stand_in(s) && !tp::page_state(0).bad,
          "caps: ... fell back for the draw, and the stand-in and the page stayed usable");
    tp::trim();
    red = redirected();
    expect_same("caps: ... the next frame's draw", draw_now({{q, material(own, s)}}), draw_now({{q, material(own, r)}}));
    check(redirected() == red + 1, "caps: ... went to the page");
}

// Finding 4: on GXM a declaration holds only for the Cg programs it names, which are the ones GXM
// runs; Direct3D 11 runs the game's DXBC, which the declaration names too.
void case_binding(const std::string& root, const std::string& dir) {
    const std::string other = root + "/other-cg";
    if (!write_pack(other, PackKind::OtherCg) || !tp::open(other + "/manifest.bin", tp::kNoBudget)) {
        check(false, "binding: a pack declaring other Cg programs opens");
        return;
    }
    {
        Owned own;
        Texture2D *s = stand_in(own, 0, 0), *r = decoded(own, 0, 0);
        Mesh* q = frame_quad(own, 0, 3, 3);
        const uint64_t red = redirected(), pass = outcome(tp::Outcome::DecodedPass);
        expect_same("binding: a declaration of the game's programs with other Cg programs", draw_now({{q, material(own, s)}}),
                    draw_now({{q, material(own, r)}}));
#ifdef __vita__
        check(redirected() == red && !tp::is_stand_in(s) && outcome(tp::Outcome::DecodedPass) > pass,
              "binding: ... GXM runs Cg programs the declaration doesn't name: it decoded its source");
#else
        check(redirected() == red + 1 && tp::is_stand_in(s) && outcome(tp::Outcome::DecodedPass) == pass,
              "binding: ... Direct3D 11 runs the declared DXBC: it went to its page");
#endif
    }
    tp::close();
    if (!tp::open(dir + "/manifest.bin", tp::kNoBudget)) {
        check(false, "binding: the pack opens again");
        return;
    }
    Owned own;
    Texture2D *s = stand_in(own, 0, 0), *r = decoded(own, 0, 0);
    Mesh* q = frame_quad(own, 0, 3, 3);
    const uint64_t red = redirected();
    expect_same("binding: the declaration naming the Cg programs this build runs", draw_now({{q, material(own, s)}}),
                draw_now({{q, material(own, r)}}));
    check(redirected() == red + 1 && tp::is_stand_in(s), "binding: ... went to its page");
}

// Finding 7: pages are read from the folder the manifest was opened in, even if the path names
// another folder by the time they are first drawn.
void case_pinned(const std::string& root) {
#ifdef __vita__
    (void)root;
    info("pinned: the Vita has no relative opens: containers are opened by path and held open for page reads");
#else
    auto rename_dir = [](const std::string& from, const std::string& to) { return std::rename(from.c_str(), to.c_str()) == 0; };
    std::string dir;
    for (int n = 0; n < 1000 && dir.empty(); n++) {
        const std::string d = root + "/pinned" + std::to_string(n);
        if (RADICAL_MKDIR(d.c_str()) == 0) dir = d;
    }
    if (dir.empty() || !write_pack(dir, PackKind::Good) || !tp::open(dir + "/manifest.bin", tp::kNoBudget)) {
        check(false, "pinned: a copy of the pack opens");
        return;
    }
    const bool moved = rename_dir(dir, dir + "-moved");
    if (moved && !write_pack(dir, PackKind::Damaged)) check(false, "pinned: a damaged pack is written in the old place");
    Owned own;
    Texture2D *s = stand_in(own, 0, 0), *r = decoded(own, 0, 0);
    Mesh* q = frame_quad(own, 0, 3, 3);
    expect_same("pinned: a page first drawn after the folder was " + std::string(moved ? "moved and replaced" : "found pinned"),
                draw_now({{q, material(own, s)}}), draw_now({{q, material(own, r)}}));
    check(tp::is_stand_in(s) && !tp::page_state(0).bad,
          std::string("pinned: ... it was read from the folder the manifest was opened in (") +
              (moved ? "the folder could be moved" : "the folder can't be moved while the pack is open") + ")");
#endif
}

}  // namespace

// Loading ahead (texture_pack_preload.h): the pack names a group per source; a draw from one of a
// source's pages has the worker read the other two, and their draws upload what it prepared.
// Draws are made one frame at a time (a trim between them, as the player's frame end), and each is
// compared with the decoded source.
void case_preload(const std::string& root) {
    auto z = [](uint64_t v) { return std::to_string(v); };
    const std::string grouped = root + "/grouped", damaged = root + "/grouped-damaged", ungrouped = root + "/ungrouped";
    if (!write_pack(grouped, PackKind::Good, true) || !write_pack(damaged, PackKind::Damaged, true) ||
        !write_pack(ungrouped, PackKind::Good)) {
        check(false, "preload: the grouped packs are written");
        return;
    }
    // Frames 0, 2 and 4 are on source k's pages 0, 1 and 2. Frame 4 has no border: its quad is
    // inset by half a texel, so point sampling stays inside it and the draw goes to its page.
    auto draw_frame = [&](Owned& own, int k, int f, const std::string& what) {
        Texture2D *s = stand_in(own, k, 0), *r = decoded(own, k, 0);
        const FrameAt& fr = kFrames[f];
        Mesh* q = fr.border ? frame_quad(own, f, 3, 3)
                            : quad(own, 3, 3, float(fr.w - 1), float(fr.h - 1), fr.x + 0.5, fr.x + fr.w - 0.5, fr.y + 0.5,
                                   fr.y + fr.h - 0.5);
        const uint64_t red = redirected();
        const auto got = draw_now({{q, material(own, s)}});
        const bool to_page = redirected() == red + 1;
        expect_same("preload: " + what, got, draw_now({{q, material(own, r)}}));
        tp::trim();
        return to_page;
    };
    // The group's other pages are read on the worker, and their draws are hits.
    if (tp::open(grouped + "/manifest.bin", tp::kNoBudget)) {
        Owned own;
        const bool first = draw_frame(own, 0, 0, "a draw from source 0's page 0");
        const bool settled = tp::preload_settle(5);
        const tp::Snapshot a = tp::snapshot();
        const bool p1 = draw_frame(own, 0, 2, "a draw from page 1, prepared ahead");
        const bool p2 = draw_frame(own, 0, 4, "a draw from page 2, prepared ahead");
        draw_frame(own, 0, 0, "page 0 again");
        const tp::Snapshot b = tp::snapshot();
        check(tp::preloading() && first && settled && a.preload_queued == 2 && a.preloaded == 2 && a.main_loads == 1,
              "preload: the first draw from the group read its page on the main thread (" + z(a.main_loads) + ") and queued "
              "the other two (" + z(a.preload_queued) + "), which the worker read and checked (" + z(a.preloaded) + ")");
        check(p1 && p2 && b.preload_hits == 2 && b.main_loads == 1 && b.loads == 3 && b.preload_queued == 2 && b.bad == 0,
              "preload: their draws went to their pages from what was prepared (" + z(b.preload_hits) + " hits, " +
                  z(b.main_loads) + " main-thread load, " + z(b.loads) + " loads); the group isn't queued again (" +
                  z(b.preload_queued) + " queued)");
        tp::log_run_end();
    } else {
        check(false, "preload: the grouped pack opens");
    }
    // Damage the worker finds is never used: the main thread reads the page itself and refuses it.
    if (tp::open(damaged + "/manifest.bin", tp::kNoBudget)) {
        Owned own;
        draw_frame(own, 0, 4, "a draw from source 0's page 2 (its group's pages 0 and 1 are damaged)");
        tp::preload_settle(5);
        const tp::Snapshot a = tp::snapshot();
        draw_frame(own, 0, 0, "a draw from the damaged page");
        const tp::Snapshot b = tp::snapshot();
        check(a.preload_queued == 2 && a.preload_failed == 2 && b.preload_hits == 0 && tp::page_state(0).bad &&
                  b.outcomes[int(tp::Outcome::DecodedPage)] >= 1,
              "preload: the worker's reads of both damaged pages failed (" + z(a.preload_failed) + "), nothing it "
              "read was used (" + z(b.preload_hits) + " hits), and the main thread refused the damaged page and decoded");
        tp::log_run_end();
    }
    // The budget's headroom: only pages that fit it without evicting are queued.
    {
        const size_t big = page_bytes_here(32), small = page_bytes_here(16);
        if (tp::open(grouped + "/manifest.bin", big)) {
            Owned own;
            draw_frame(own, 0, 0, "page 0 under a one-page budget");
            tp::preload_settle(5);
            const tp::Snapshot a = tp::snapshot();
            check(a.preload_queued == 0 && a.preload_skipped == 2 && a.evictions == 0,
                  "preload: under a one-page budget the group's other pages aren't queued (" + z(a.preload_skipped) +
                      " past the headroom, " + z(a.preload_queued) + " queued, " + z(a.evictions) + " evictions)");
            tp::log_run_end();
        }
        if (tp::open(grouped + "/manifest.bin", big + small)) {
            Owned own;
            draw_frame(own, 0, 0, "page 0 under a budget with room for one more 16x16 page");
            tp::preload_settle(5);
            const tp::Snapshot a = tp::snapshot();
            check(a.preload_queued == 1 && a.preload_skipped == 1 && a.preloaded == 1,
                  "preload: with room for one more page, one is queued (" + z(a.preload_queued) + ") and one isn't (" +
                      z(a.preload_skipped) + ")");
            // Source 1's page 0 needs room: the load evicts, which is budget pressure, and what was
            // prepared is dropped.
            draw_frame(own, 1, 0, "source 1's page 0, which has to evict");
            const tp::Snapshot b = tp::snapshot();
            check(b.preload_pressure >= 1 && b.preload_wasted >= 1 && b.evictions >= 1 && b.resident <= big + small,
                  "preload: a load that evicts cancels the queue and drops what was prepared (" + z(b.preload_pressure) +
                      " pressure, " + z(b.preload_wasted) + " wasted, " + z(b.evictions) + " evictions, " + z(b.resident) +
                      " bytes resident of " + z(big + small) + ")");
            const uint64_t main_before = b.main_loads;
            const bool p1 = draw_frame(own, 0, 2, "source 0's page 1 after its prepared bytes were dropped");
            const tp::Snapshot c = tp::snapshot();
            check(p1 && c.main_loads == main_before + 1 && c.preload_hits == 0,
                  "preload: ... it is read on the main thread (" + z(c.main_loads - main_before) + "), not from what was dropped");
            tp::log_run_end();
        }
    }
    // Turned off, and a manifest with no groups: every page is read at its draw.
    {
        tp::OpenOptions off;
        off.preload_bytes = 0;
        for (int which = 0; which < 2; which++) {
            const std::string path = (which == 0 ? grouped : ungrouped) + "/manifest.bin";
            if (!tp::open(path, tp::kNoBudget, which == 0 ? off : tp::OpenOptions())) {
                check(false, "preload: " + std::string(which == 0 ? "the grouped pack" : "the ungrouped pack") + " opens");
                continue;
            }
            Owned own;
            draw_frame(own, 0, 0, which == 0 ? "page 0, loading ahead off" : "page 0 from an ungrouped pack");
            draw_frame(own, 0, 2, which == 0 ? "page 1, loading ahead off" : "page 1 from an ungrouped pack");
            const tp::Snapshot a = tp::snapshot();
            check(!tp::preloading() && a.preload_queued == 0 && a.main_loads == 2 && a.preload_hits == 0,
                  std::string("preload: ") + (which == 0 ? "with preload_bytes 0" : "without groups") +
                      " nothing is read ahead (" + z(a.main_loads) + " main-thread loads)");
            tp::log_run_end();
        }
    }
    // Closing the pack while the worker has work: it stops and the pack closes.
    if (tp::open(grouped + "/manifest.bin", tp::kNoBudget)) {
        Owned own;
        Texture2D* s = stand_in(own, 2, 0);
        Mesh* q = frame_quad(own, 0, 3, 3);
        draw_now({{q, material(own, s)}});
        tp::close();
        check(!tp::active() && !tp::preloading(), "preload: the pack closes with the worker's work queued");
    }

    // The fixes of loading ahead's review (radical#30). Each failed, or couldn't be made to happen, before.
    const std::string overlap = root + "/grouped-overlap";
    if (!write_pack(overlap, PackKind::Good, true, true)) {
        check(false, "preload: the pack with overlapping groups is written");
        return;
    }
    const size_t big = page_bytes_here(32), small = page_bytes_here(16);
    // Overlapping groups {A, B} and {B, C} (source 0's pages 0, 1 and 2; A is 32x32, B and C 16x16)
    // under a budget of exactly A + B + C. A's draw queues B. B's draw queues C: B was counted once as
    // the page being loaded and again as a pending one, which left no headroom, and C wasn't queued.
    if (tp::open(overlap + "/manifest.bin", big + 2 * small)) {
        Owned own;
        draw_frame(own, 0, 0, "A, under a budget of A + B + C, with groups {A, B} and {B, C}");
        tp::preload_settle(5);
        const bool b = draw_frame(own, 0, 2, "B, prepared ahead");
        tp::preload_settle(5);
        const tp::Snapshot a = tp::snapshot();
        const bool c = draw_frame(own, 0, 4, "C, prepared ahead");
        const tp::Snapshot d = tp::snapshot();
        check(b && c && a.preload_queued == 2 && a.preload_skipped == 0 && d.preload_hits == 2 && d.evictions == 0,
              "preload: overlapping groups: B's draw queues C, which fits (" + z(a.preload_queued) + " queued, " +
                  z(a.preload_skipped) + " past the headroom), and both are hits (" + z(d.preload_hits) + ") with no eviction");
        tp::log_run_end();
    }
    // A group that left a page out for the headroom tries again once there is room. Budget A + B:
    // B's draw can't queue C. Then source 1's page 1 (D) loads and evicts A, the least recently
    // drawn, and the next frame's draw from B queues C, which is then a hit.
    if (tp::open(overlap + "/manifest.bin", big + small)) {
        Owned own;
        draw_frame(own, 0, 0, "A, under a budget of A + B");
        tp::preload_settle(5);
        draw_frame(own, 0, 2, "B, prepared ahead");
        const tp::Snapshot a = tp::snapshot();
        draw_frame(own, 1, 2, "source 1's page 1, which evicts A");
        draw_frame(own, 0, 2, "B again: its group {B, C} tries C again");
        tp::preload_settle(5);
        const tp::Snapshot b = tp::snapshot();
        const bool c = draw_frame(own, 0, 4, "C, prepared ahead after the retry");
        const tp::Snapshot d = tp::snapshot();
        check(a.preload_skipped == 1 && b.group_retries >= 1 && b.preload_retried == 1 && c && d.preload_hits == 2,
              "preload: a group that skipped C (" + z(a.preload_skipped) + ") queues it when the headroom comes back (" +
                  z(b.preload_retried) + " queued by " + z(b.group_retries) + " retries), and C's draw is a hit (" +
                  z(d.preload_hits) + " hits)");
        tp::log_run_end();
    }
    // The loader's memory is heap bytes, held until the upload is done, with a pool. A cap of one and
    // a half 16x16 pages: B is read, C waits for room. B's draw uploads it and gives the buffer back
    // to the pool; C is read into it. A's read on the main thread (32x32, more than the cap) is charged
    // to the same cap and goes ahead alone: the worker is held back until it has started, so B's read
    // doesn't race it (that case, B dropped for A, is the unit test's and `lz4`'s one-page cap).
    {
        // Polls until `n` pages were prepared (at most 5 s): page 2 stays queued, so the worker
        // isn't idle.
        auto prepared = [](uint64_t n) {
            const double end = platform::now() + 5;
            while (tp::snapshot().preloaded < n && platform::now() < end) platform::sleep_until(platform::now() + 0.01);
        };
        const size_t small_file = 16 * 16 * 4;  // an RGBA8 16x16 page's file, and its texels
        tp::OpenOptions o;
        o.preload_bytes = small_file + small_file / 2;
        if (tp::open(grouped + "/manifest.bin", tp::kNoBudget, o)) {
            Owned own;
            tp::preload_test_pause(true);
            draw_frame(own, 0, 0, "page 0, with room for one 16x16 page ahead");
            tp::preload_test_pause(false);
            prepared(1);
            const tp::Snapshot a = tp::snapshot();
            const bool p1 = draw_frame(own, 0, 2, "page 1, prepared ahead");
            prepared(2);
            const tp::Snapshot b = tp::snapshot();
            const bool p2 = draw_frame(own, 0, 4, "page 2, read into page 1's buffer");
            const tp::Snapshot c = tp::snapshot();
            check(a.preloaded == 1 && a.prepared_bytes == small_file && b.preloaded == 2 && b.pool_reuses == 1 && p1 && p2 &&
                      c.preload_hits == 2 && c.preload_leased == 0 && c.prepared_peak <= o.preload_bytes &&
                      c.buffers_peak == 32 * 32 * 4,
                  "preload: one 16x16 page fits the cap at a time (" + z(a.preloaded) + " prepared, " + z(a.prepared_bytes) +
                      " bytes held); the next is read into the buffer its upload gave back (" + z(b.pool_reuses) +
                      " reuses); nothing is leased after the uploads, and at most " + z(c.prepared_peak) + " of " +
                      z(o.preload_bytes) + " bytes were held; A's main-thread read, bigger than the cap, held " +
                      z(c.buffers_peak) + " alone");
            tp::log_run_end();
        }
    }
    // A read on the worker that fails (here its buffer can't be allocated) while a draw waits for it is
    // a cache miss: the draw is woken, reads the page itself, and the page isn't marked unusable.
    if (tp::open(grouped + "/manifest.bin", tp::kNoBudget)) {
        Owned own;
        tp::preload_test_delay_ms(300);
        draw_frame(own, 0, 0, "page 0; the worker sleeps 300 ms before each read");
        tp::inject_read_alloc_failures(1);  // the worker's read of page 1, next
        const bool p1 = draw_frame(own, 0, 2, "page 1, whose read on the worker has no memory, while the draw waits");
        tp::inject_read_alloc_failures(0);
        tp::preload_test_delay_ms(0);
        const tp::Snapshot a = tp::snapshot();
        check(p1 && a.preload_failed == 1 && a.preload_waits == 0 && a.main_loads == 2 && !tp::page_state(1).bad,
              "preload: the worker's failed read is a miss: the waiting draw read page 1 itself (" + z(a.main_loads) +
                  " main-thread loads, " + z(a.preload_failed) + " failed on the worker) and it isn't unusable");
        tp::log_run_end();
    }
    // A draw that needs the page the worker is reading, after budget pressure cancelled it, gets
    // that read's result. Before, it waited for the read, which was then dropped, and read the page again.
    if (tp::open(grouped + "/manifest.bin", tp::kNoBudget)) {
        Owned own;
        tp::preload_test_delay_ms(300);
        draw_frame(own, 0, 0, "page 0; the worker sleeps 300 ms before each read");
        // Source 1's page 0 finds no device memory twice: budget pressure, which cancels the read
        // of source 0's page 1. Its draw comes from the fallback.
        gfx::inject_texture_failures(2);
        draw_frame(own, 1, 0, "source 1's page 0 with no device memory (budget pressure)");
        gfx::inject_texture_failures(0);
        const tp::Snapshot a = tp::snapshot();
        const bool p1 = draw_frame(own, 0, 2, "source 0's page 1, cancelled while being read");
        tp::preload_test_delay_ms(0);
        const tp::Snapshot b = tp::snapshot();
        check(a.preload_pressure >= 1 && p1 && b.preload_waits == 1 && b.preload_reclaimed == 1 &&
                  b.main_loads == a.main_loads,
              "preload: budget pressure cancelled the read of page 1 (" + z(a.preload_pressure) + "), and its draw waited " +
                  "for it and used it (" + z(b.preload_waits) + " waits, " + z(b.preload_reclaimed) + " claimed back, " +
                  z(b.main_loads - a.main_loads) + " main-thread loads for it)");
        tp::log_run_end();
    }
}

// LZ4 pages: read on the main thread and prepared on the worker, the very
// texels; damage refused on both, before or by the decode.
// Groups the game's code names (texture_pack::preload_group, the icall Radical.TexturePack.Preload):
// read ahead when named, never at a draw; queued in the group's order within the budget's headroom;
// a later name moves pages up; unknown names and no pack are -1; a wrong name changes nothing drawn.
// And radical#43's review: a request from another thread (request_preload, the icall's path) is only
// kept, and the main thread applies it at its next draw or frame's end; pages pending for later that a
// name for now takes over are charged to its headroom; a draw's group moves up pages queued for later.
void case_named(const std::string& root) {
    auto z = [](uint64_t v) { return std::to_string(v); };
    const std::string dir = root + "/named", both = root + "/named-and-draw";
    if (!write_pack(dir, PackKind::Good, false, false, tp::kCodecNone, Lz4Damage::None, IdDamage::None,
                    true) ||
        !write_pack(both, PackKind::Good, true, false, tp::kCodecNone, Lz4Damage::None, IdDamage::None,
                    true)) {
        check(false, "named: the packs are written");
        return;
    }
    auto draw_frame = [&](Owned& own, int k, int f, const std::string& what) {
        Texture2D *s = stand_in(own, k, 0), *r = decoded(own, k, 0);
        const FrameAt& fr = kFrames[f];
        Mesh* q = fr.border ? frame_quad(own, f, 3, 3)
                            : quad(own, 3, 3, float(fr.w - 1), float(fr.h - 1), fr.x + 0.5, fr.x + fr.w - 0.5, fr.y + 0.5,
                                   fr.y + fr.h - 0.5);
        const uint64_t red = redirected();
        const auto got = draw_now({{q, material(own, s)}});
        const bool to_page = redirected() == red + 1;
        expect_same("named: " + what, got, draw_now({{q, material(own, r)}}));
        tp::trim();
        return to_page;
    };
    tp::close();
    check(tp::preload_group("scene:0", tp::PreloadPriority::kNow) == -1, "named: with no pack open, naming a group is -1");
    if (tp::open(dir + "/manifest.bin", tp::kNoBudget)) {
        Owned own;
        check(tp::preloading(), "named: a format 8 pack with named groups only reads ahead");
        // A draw from a named group's page reads nothing ahead.
        draw_frame(own, 1, 0, "source 1's page 0, in no draw group");
        tp::preload_settle(5);
        const tp::Snapshot a = tp::snapshot();
        check(a.preload_queued == 0 && a.main_loads == 1,
              "named: a draw from a page of a named group queues nothing (" + z(a.preload_queued) + " queued)");
        // Named: the group's three pages are queued, read and checked; their draws are hits.
        const int queued = tp::preload_group("scene:0", tp::PreloadPriority::kNow);
        const bool settled = tp::preload_settle(5);
        const tp::Snapshot b = tp::snapshot();
        bool all = true;
        for (int f : {4, 2, 0}) all = draw_frame(own, 0, f, "source 0's frame " + z(uint64_t(f)) + " after scene:0 was named") && all;
        const tp::Snapshot c = tp::snapshot();
        check(queued == 3 && settled && b.preload_queued == 3 && b.preloaded == 3 && b.hints == 1 && b.hint_queued == 3,
              "named: naming scene:0 queued its three pages (" + z(uint64_t(queued)) + "), which the worker read (" +
                  z(b.preloaded) + ")");
        check(all && c.preload_hits == 3 && c.main_loads == 1 && c.bad == 0,
              "named: their draws went to their pages from what was prepared (" + z(c.preload_hits) + " hits, " +
                  z(c.main_loads - 1) + " main-thread loads)");
        // Named again: everything is resident, so nothing is queued.
        check(tp::preload_group("scene:0", tp::PreloadPriority::kNow) == 0 && tp::snapshot().hint_present >= 3,
              "named: naming it again queues nothing: its pages are resident");
        // A name no group has: -1, counted, and nothing changes.
        check(tp::preload_group("scene:99", tp::PreloadPriority::kNow) == -1 && tp::snapshot().hints_unknown == 1,
              "named: a name no group has is -1");
        // Later, then now: the second call moves the queued pages up instead of queuing them twice.
        tp::preload_test_pause(true);
        const int later = tp::preload_group("scene:2", tp::PreloadPriority::kLater);
        const int now = tp::preload_group("scene:2", tp::PreloadPriority::kNow);
        const tp::Snapshot d = tp::snapshot();
        tp::preload_test_pause(false);
        tp::preload_settle(5);
        const tp::Snapshot e = tp::snapshot();
        check(later == 3 && now == 3 && d.preload_queued == 6 && d.preload_promoted == 3 && e.preloaded == 6,
              "named: scene:2 named for later and then for now: 3 queued, then the same 3 moved up (" +
                  z(d.preload_promoted) + "), each read once (" + z(e.preloaded - 3) + ")");
        // A guess that is never drawn costs only memory: draws from another source are as before.
        draw_frame(own, 3, 0, "source 3's page 0, with scene:2's pages prepared and undrawn");
        tp::log_run_end();
    } else {
        check(false, "named: the pack opens");
    }
    // The budget's headroom, in the group's order (2, 1, 0): with room for one 32x32 page, the two 16x16
    // pages are queued and the 32x32 one isn't, and nothing is evicted.
    if (tp::open(dir + "/manifest.bin", page_bytes_here(32))) {
        const int queued = tp::preload_group("scene:0", tp::PreloadPriority::kNow);
        tp::preload_settle(5);
        const tp::Snapshot a = tp::snapshot();
        check(queued == 2 && a.hint_skipped == 1 && a.preloaded == 2 && a.evictions == 0 && a.resident == 0,
              "named: under a one-page budget, 2 pages are queued (" + z(uint64_t(queued)) + "), 1 is past the headroom (" +
                  z(a.hint_skipped) + "), and nothing is loaded or evicted");
        tp::log_run_end();
    }
    // Pages pending for later don't take a scene named for now's headroom: under a budget of one source's three
    // pages, scene:1 named for later queues its three; scene:0 named for now then queues its three too (before: none,
    // past the headroom the later pages held).
    if (tp::open(dir + "/manifest.bin", page_bytes_here(32) + 2 * page_bytes_here(16))) {
        tp::preload_test_pause(true);
        const int later = tp::preload_group("scene:1", tp::PreloadPriority::kLater);
        const int now = tp::preload_group("scene:0", tp::PreloadPriority::kNow);
        tp::preload_test_pause(false);
        tp::preload_settle(5);
        const tp::Snapshot a = tp::snapshot();
        check(later == 3 && now == 3 && a.hint_skipped == 0 && a.evictions == 0,
              "named: under a one-source budget, scene:1 for later queues 3 (" + z(uint64_t(later)) + ") and scene:0 for now "
              "3 more (" + z(uint64_t(now)) + "): pages pending for later don't hold the headroom");
        tp::log_run_end();
    }
    // A page pending for later and then named for now is charged to the headroom for now. Under a one-32x32-page
    // budget, scene:1 named for later queues its two 16x16 pages (the 32x32 one is past the headroom); named for now,
    // the two are moved up and charged, so its 32x32 page is still past the headroom. Before, the two were moved up
    // free, and the 32x32 page was queued beside them: half again the budget reserved.
    if (tp::open(dir + "/manifest.bin", page_bytes_here(32))) {
        tp::preload_test_pause(true);
        const int later = tp::preload_group("scene:1", tp::PreloadPriority::kLater);
        const int now = tp::preload_group("scene:1", tp::PreloadPriority::kNow);
        const tp::Snapshot a = tp::snapshot();
        tp::preload_test_pause(false);
        tp::preload_settle(5);
        check(later == 2 && now == 2 && a.preload_promoted == 2 && a.preload_queued == 2 && a.hint_skipped == 2,
              "named: under a one-page budget, scene:1 for later queues 2 (" + z(uint64_t(later)) + "); for now, those 2 are "
              "moved up (" + z(a.preload_promoted) + ") and charged, so its third is still past the headroom (" +
                  z(a.preload_queued) + " queued in all, " + z(a.hint_skipped) + " past it)");
        tp::log_run_end();
    }
    // Loading ahead off: naming a group is 0, and nothing is read.
    {
        tp::OpenOptions off;
        off.preload_bytes = 0;
        if (tp::open(dir + "/manifest.bin", tp::kNoBudget, off))
            check(tp::preload_group("scene:0", tp::PreloadPriority::kNow) == 0 && tp::snapshot().preload_queued == 0,
                  "named: with loading ahead off, naming a group queues nothing");
    }
    // Draw groups and named groups in one pack: a draw queues its draw group, and a name its named group.
    if (tp::open(both + "/manifest.bin", tp::kNoBudget)) {
        Owned own;
        draw_frame(own, 1, 0, "source 1's page 0, in draw group src1");
        tp::preload_settle(5);
        const tp::Snapshot a = tp::snapshot();
        const int queued = tp::preload_group("scene:1", tp::PreloadPriority::kNow);
        check(a.preload_queued == 2 && queued == 0,
              "named: with both kinds, a draw queues its draw group's other pages (" + z(a.preload_queued) +
                  "), and naming the named group of the same pages then queues none (" + z(uint64_t(queued)) + ")");
        tp::log_run_end();
    }
    // A draw's group moves up pages queued for later: scene:2 named for later queues source 2's three pages; a draw
    // from its page 0 then takes over the other two for its draw group (read before guesses, dropped after them),
    // and takes page 0 off the queue to read it itself. Before, the draw's group left them in the lower band.
    if (tp::open(both + "/manifest.bin", tp::kNoBudget)) {
        Owned own;
        tp::preload_test_pause(true);
        const int later = tp::preload_group("scene:2", tp::PreloadPriority::kLater);
        draw_frame(own, 2, 0, "source 2's page 0, its pages queued for later");
        const tp::Snapshot a = tp::snapshot();
        tp::preload_test_pause(false);
        tp::preload_settle(5);
        check(later == 3 && a.draw_promoted == 2 && a.preload_promoted == 2 && a.preload_queued == 3,
              "named: a draw's group moves up the 2 pages of its group queued for later (" + z(a.draw_promoted) +
                  "), and queues none again (" + z(a.preload_queued) + " queued in all)");
        tp::log_run_end();
    }
    // From other threads (the icall may be called on any): request_preload only keeps the request; the main thread
    // applies it at its next draw from the pack or the frame's end. Nothing of the pack is touched on the caller's
    // thread (the review found preload_group erasing the in-flight list and polling the GPU's fences there).
    if (tp::open(dir + "/manifest.bin", tp::kNoBudget)) {
        Owned own;
        std::atomic<int> got{-2};
        auto on_thread = [&](const std::string& name, tp::PreloadPriority pr) {
            got = -2;
            platform::NativeThread t;
            if (!t.start("probe_tp_request", [&, name, pr] { got = tp::request_preload(name, pr); })) return -3;
            t.join();
            return got.load();
        };
        const int r = on_thread("scene:3", tp::PreloadPriority::kNow);
        const tp::Snapshot a = tp::snapshot();
        tp::trim();  // the frame's end applies it
        tp::preload_settle(5);
        const tp::Snapshot b = tp::snapshot();
        check(r == 1 && a.hints == 0 && a.preload_queued == 0 && b.hints == 1 && b.hint_queued == 3 && b.preloaded == 3,
              "named: a request from another thread is kept (" + std::to_string(r) + "), nothing queued on that thread (" +
                  z(a.preload_queued) + "), and applied at the frame's end on the main thread (" + z(b.hint_queued) +
                  " pages queued, " + z(b.preloaded) + " read)");
        // Applied at the next draw too, before the draw's own load.
        const int r2 = on_thread("scene:1", tp::PreloadPriority::kLater);
        bool drawn = draw_frame(own, 3, 0, "source 3's page 0, after scene:1 was requested on another thread");
        tp::preload_settle(5);
        const tp::Snapshot c = tp::snapshot();
        check(r2 == 1 && drawn && c.hints == 2 && c.hint_queued == 6 && c.preload_hits == 1,
              "named: a request is applied at the next draw (" + z(c.hint_queued - 3) + " queued), and the draw is a hit "
              "from scene:3's pages");
        const int unknown = on_thread("scene:99", tp::PreloadPriority::kNow);
        tp::trim();
        check(unknown == -1 && tp::snapshot().hints_unknown == 1, "named: a name no group has is -1 on another thread too");
        // Many threads naming groups while the main thread draws and ends frames: every request is kept or counted,
        // and every draw is still its source's texels.
        std::atomic<int> kept{0}, refused{0};
        std::atomic<bool> stop{false};
        platform::NativeThread threads[4];
        int started = 0;
        for (int k = 0; k < 4; k++)
            started += threads[k].start("probe_tp_requests", [&, k] {
                for (int n = 0; !stop.load(); n++) {
                    const int v = tp::request_preload("scene:" + std::to_string((n + k) % kSources),
                                                      (n & 1) ? tp::PreloadPriority::kLater : tp::PreloadPriority::kNow);
                    (v >= 0 ? kept : refused)++;
                }
            });
        bool all = true;
        for (int f = 0; f < 40; f++)
            all = draw_frame(own, f % kSources, f % 5, "a draw while 4 threads name groups") && all;
        stop = true;
        for (platform::NativeThread& t : threads) t.join();
        tp::trim();
        tp::preload_settle(5);
        const tp::Snapshot d = tp::snapshot();
        check(started == 4 && all && refused == 0 && kept > 0 && d.bad == 0,
              "named: 4 threads named groups " + z(uint64_t(kept.load())) + " times while 40 frames were drawn: none refused, "
              "every draw from its page and identical (" + z(d.hints) + " applied, the rest the same group already waiting)");
        tp::log_run_end();
        tp::close();
        const int closed = on_thread("scene:0", tp::PreloadPriority::kNow);
        check(closed == -1, "named: with the pack closed, a request from another thread is -1");
    }
    // Finding 7b: keep_request moves an upgraded group to the back of the request queue, so
    // Preload(A, later), Preload(B, now), Preload(A, now) gives A a newer serial than B.
    {
        tp::OpenOptions o;
        // Exact size of one scene's 3 pages (32x32 + 16x16 + 16x16 RGBA8 = 6144 bytes on PC; on
        // Vita RGBA8 is also 6144 because synthetic pages are RGBA8): only the highest-serial scene fits.
        o.preload_bytes = (32 * 32 + 16 * 16 + 16 * 16) * 4;
        if (tp::open(dir + "/manifest.bin", tp::kNoBudget, o)) {
            Owned own;
            check(tp::request_preload("scene:0", tp::PreloadPriority::kLater) == 1 &&
                      tp::request_preload("scene:1", tp::PreloadPriority::kNow) == 1 &&
                      tp::request_preload("scene:0", tp::PreloadPriority::kNow) == 1,
                  "named: Preload(scene:0, later), Preload(scene:1, now), Preload(scene:0, now) all kept");
            tp::trim();  // applies requests in order; worker prepares the highest-serial scene's 3 pages
            const auto t_end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (tp::snapshot().preloaded < 3 && std::chrono::steady_clock::now() < t_end)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            const tp::Snapshot before = tp::snapshot();
            bool all = true;
            for (int f : {4, 2, 0}) all = draw_frame(own, 0, f, "scene:0 upgraded after scene:1") && all;
            const tp::Snapshot after = tp::snapshot();
            check(all && before.preloaded == 3 && after.preload_hits == 3 && after.main_loads == 0,
                  "named: upgrading scene:0 after scene:1 gave scene:0 the newer serial (3 hits, 0 main loads; got " +
                      z(after.preload_hits) + " hits, " + z(after.main_loads) + " main loads)");
            tp::log_run_end();
        } else {
            check(false, "named: the pack opens for upgrade-ordering check");
        }
    }
    tp::close();
    // A scene named for now retries what had no memory at once, rather than after its backoff: a page that failed in
    // two frames in a row (not tried again in the next) goes to its page in that frame once a scene is named now. One
    // named for later changes nothing.
    if (tp::open(dir + "/manifest.bin", tp::kNoBudget)) {
        Owned own;
        Texture2D *s = stand_in(own, 0, 0), *r = decoded(own, 0, 0);
        Mesh* q = frame_quad(own, 0, 3, 3);
        const auto want = draw_now({{q, material(own, r)}});
        for (int f = 0; f < 2; f++) {
            gfx::inject_texture_failures(2);
            draw_now({{q, material(own, s)}});
            gfx::inject_texture_failures(0);
            tp::trim();
        }
        uint64_t red = redirected();
        tp::preload_group("scene:0", tp::PreloadPriority::kLater);
        draw_now({{q, material(own, s)}});
        const bool later_waited = redirected() == red;
        red = redirected();
        tp::preload_group("scene:0", tp::PreloadPriority::kNow);
        const auto got = draw_now({{q, material(own, s)}});
        expect_same("named: after a scene named now, the draw of a page that had no memory", got, want);
        check(later_waited && redirected() == red + 1,
              std::string("named: a scene named for later left the failed page waiting (") +
                  (later_waited ? "yes" : "no") + "); one named now had it tried again at once");
        tp::close();
    } else {
        check(false, "named: the pack opens for the retry check");
    }
}

void case_lz4(const std::string& root) {
    auto z = [](uint64_t v) { return std::to_string(v); };
    const std::string good = root + "/lz4", plain = root + "/lz4-uncompressed";
    if (!write_pack(good, PackKind::Good, true, false, tp::kCodecLz4) || !write_pack(plain, PackKind::Good, true)) {
        check(false, "lz4: the compressed and uncompressed packs are written");
        return;
    }
    // Every frame of every source, one frame a draw (a trim between, as the player's frame end).
    auto draw_all = [&](const std::string& what, int& to_page, int& draws) {
        Owned own;
        to_page = draws = 0;
        for (int k = 0; k < kSources; k++)
            for (int f = 0; f < kFrameCount; f++) {
                Texture2D *s = stand_in(own, k, 0), *r = decoded(own, k, 0);
                const FrameAt& fr = kFrames[f];
                Mesh* q = fr.border ? frame_quad(own, f, 3, 3)
                                    : quad(own, 3, 3, float(fr.w - 1), float(fr.h - 1), fr.x + 0.5, fr.x + fr.w - 0.5, fr.y + 0.5,
                                           fr.y + fr.h - 0.5);
                const uint64_t red = redirected();
                const auto got = draw_now({{q, material(own, s)}});
                to_page += redirected() == red + 1;
                draws++;
                expect_same("lz4: " + what + ", source " + z(uint64_t(k)) + " frame " + z(uint64_t(f)), got,
                            draw_now({{q, material(own, r)}}));
                tp::trim();
                tp::preload_settle(5);
            }
    };
    int to_page = 0, draws = 0;
    if (tp::open(good + "/manifest.bin", tp::kNoBudget)) {
        draw_all("an LZ4 pack", to_page, draws);
        const tp::Snapshot a = tp::snapshot();
        check(to_page == draws && a.bad == 0 && a.main_loads >= 1 && a.preload_hits >= 1 && a.main_loads + a.preload_hits == a.loads &&
                  a.preload_failed == 0,
              "lz4: every draw went to its LZ4 page (" + z(uint64_t(to_page)) + " of " + z(uint64_t(draws)) + "), " +
                  z(a.main_loads) + " decoded on the main thread and " + z(a.preload_hits) + " on the worker, none unusable");
        check(a.main_decode_seconds > 0 && a.worker_decode_seconds > 0 && a.main_buffers_peak >= 32 * 32 * 4,
              "lz4: decoding was timed on both threads, and the main thread's buffers counted (" + z(a.main_buffers_peak) +
                  " bytes at most)");
        tp::log_run_end();
    } else {
        check(false, "lz4: the LZ4 pack opens");
    }
    // One budget for both threads' reads: with a cap of about one page's read, every main-thread
    // read is charged to it, and the loader's buffers and a main read never hold more than
    // max(cap, the biggest main read) together.
    {
        tp::OpenOptions o;
        o.preload_bytes = 32 * 32 * 4 + 32 * 32;  // a 32x32 page's texels on PC and part of its block
        if (tp::open(good + "/manifest.bin", tp::kNoBudget, o)) {
            size_t biggest = 0;
            for (const tp::ManifestPage& pg : tp::manifest().pages)
                biggest = std::max(biggest, size_t(pg.bytes) + size_t(pg.stored));  // RGBA8 pages: none expanded
            draw_all("an LZ4 pack, a loading-ahead cap of one page", to_page, draws);
            const tp::Snapshot a = tp::snapshot();
            check(to_page == draws && a.bad == 0 && a.main_loads >= 1 && a.buffers_peak <= std::max(o.preload_bytes, biggest),
                  "lz4: under a one-page cap every draw went to its page (" + z(uint64_t(to_page)) + " of " +
                      z(uint64_t(draws)) + "), " + z(a.main_loads) + " read on the main thread in the same cap, and the " +
                      "loader's and the main thread's buffers held at most " + z(a.buffers_peak) + " bytes together (bound " +
                      z(std::max(o.preload_bytes, biggest)) + "; " + z(a.main_yields) + " main reads made room, " +
                      z(a.main_dropped) + " prepared pages dropped, " + z(a.main_drains) + " reads waited for)");
            tp::log_run_end();
        } else {
            check(false, "lz4: the LZ4 pack opens with a one-page cap");
        }
    }
    if (tp::open(plain + "/manifest.bin", tp::kNoBudget)) {
        draw_all("the same pack uncompressed", to_page, draws);
        check(to_page == draws && tp::snapshot().bad == 0,
              "lz4: the uncompressed pack draws from its pages (" + z(uint64_t(to_page)) + " of " + z(uint64_t(draws)) + ")");
        tp::log_run_end();
    } else {
        check(false, "lz4: the uncompressed pack opens");
    }
    // Damage in source 0's page 0. Each pack is drawn twice: once with the page read on the worker
    // (a draw from page 1 queues the group), once on the main thread (no loading ahead).
    struct Bad {
        Lz4Damage d;
        const char* name;
        const char* what;
    };
    const Bad bads[] = {{Lz4Damage::Flipped, "lz4-flipped", "a flipped byte in the LZ4 file"},
                        {Lz4Damage::Short, "lz4-short", "a block (its digest declared) of 4 bytes fewer than the page"},
                        {Lz4Damage::Malformed, "lz4-malformed", "a malformed block (its digest declared)"}};
    for (const Bad& b : bads) {
        const std::string dir = root + "/" + b.name;
        if (!write_pack(dir, PackKind::Good, true, false, tp::kCodecLz4, b.d)) {
            check(false, std::string("lz4: the pack with ") + b.what + " is written");
            continue;
        }
        for (int ahead = 1; ahead >= 0; ahead--) {
            tp::OpenOptions o;
            o.preload_bytes = ahead ? tp::kDefaultPreloadBytes : 0;
            if (!tp::open(dir + "/manifest.bin", tp::kNoBudget, o)) {
                check(false, std::string("lz4: the pack with ") + b.what + " opens");
                continue;
            }
            Owned own;
            if (ahead) {
                // Page 1 (frame 2) first: the group queues pages 0 and 2 for the worker.
                Texture2D *s = stand_in(own, 0, 0), *r = decoded(own, 0, 0);
                Mesh* q = frame_quad(own, 2, 3, 3);
                expect_same(std::string("lz4: ") + b.what + ": a draw from page 1", draw_now({{q, material(own, s)}}),
                            draw_now({{q, material(own, r)}}));
                tp::trim();
                tp::preload_settle(5);
            }
            Texture2D *s = stand_in(own, 0, 0), *r = decoded(own, 0, 0);
            Mesh* q = frame_quad(own, 0, 3, 3);
            const uint64_t red = redirected(), dec = outcome(tp::Outcome::DecodedPage);
            expect_same(std::string("lz4: ") + b.what + (ahead ? ", read ahead" : ", read on the main thread"),
                        draw_now({{q, material(own, s)}}), draw_now({{q, material(own, r)}}));
            const tp::Snapshot a = tp::snapshot();
            check(redirected() == red && outcome(tp::Outcome::DecodedPage) == dec + 1 && tp::page_state(0).bad && !tp::is_stand_in(s) &&
                      (!ahead || (a.preload_failed == 1 && a.preload_hits == 0)),
                  std::string("lz4: ") + b.what + ": refused" + (ahead ? " on the worker (" + z(a.preload_failed) + " failed there) and" : "") +
                      " on the main thread, for good, and its draw decoded its source");
            tp::log_run_end();
        }
    }
    tp::close();
}

bool read_file(const std::string& path, std::vector<uint8_t>& out) {
    std::string why;
    return tp::read_whole_file(path, size_t(64) << 20, out, why);
}

// Pages in one container.
void case_container(const std::string& root) {
    auto z = [](uint64_t v) { return std::to_string(v); };
    const std::string good = root + "/container", flipped = root + "/container-flipped",
                      gone = root + "/container-missing", shorter = root + "/container-short", longer = root + "/container-long";
    bool written = write_pack(good, PackKind::Good, true, false, tp::kCodecLz4);
    for (const std::string& d : {flipped, gone, shorter, longer})
        written = written && write_pack(d, PackKind::Good, true, false, tp::kCodecLz4);
    if (!written) {
        check(false, "container: the packs are written");
        return;
    }
    // Every frame of every source, read on both threads from one container.
    {
        if (!tp::open(good + "/manifest.bin", tp::kNoBudget)) {
            check(false, "container: " + good + " opens");
            return;
        }
        Owned own;
        int to_page = 0, draws = 0;
        for (int k = 0; k < kSources; k++)
            for (int f = 0; f < kFrameCount; f++) {
                Texture2D *s = stand_in(own, k, 0), *r = decoded(own, k, 0);
                const FrameAt& fr = kFrames[f];
                Mesh* q = fr.border ? frame_quad(own, f, 3, 3)
                                    : quad(own, 3, 3, float(fr.w - 1), float(fr.h - 1), fr.x + 0.5, fr.x + fr.w - 0.5, fr.y + 0.5,
                                           fr.y + fr.h - 0.5);
                const uint64_t red = redirected();
                const auto got = draw_now({{q, material(own, s)}});
                to_page += redirected() == red + 1;
                draws++;
                expect_same("container: source " + z(uint64_t(k)) +
                                " frame " + z(uint64_t(f)),
                            got, draw_now({{q, material(own, r)}}));
                tp::trim();
                tp::preload_settle(5);
            }
        const tp::Snapshot a = tp::snapshot();
        check(to_page == draws && a.bad == 0 && a.main_loads >= 1 && a.preload_hits >= 1 && a.main_io == a.main_loads,
              "container: every draw went to its page (" + z(uint64_t(to_page)) + " of " + z(uint64_t(draws)) + "), " +
                  z(a.main_loads) + " read on the main thread and " + z(a.preload_hits) + " on the worker");
        tp::log_run_end();
        tp::close();
    }
    // A flipped byte in source 0 page 0's range: that page alone is damage.
    uint64_t at = 0;
    if (tp::open(flipped + "/manifest.bin", tp::kNoBudget)) {
        at = tp::manifest().pages[0].offset + tp::manifest().pages[0].stored / 2;
        tp::close();
    }
    std::vector<uint8_t> box;
    if (!read_file(flipped + "/pages.bin", box) || at >= box.size()) {
        check(false, "container: the container to damage is read");
        return;
    }
    box[size_t(at)] ^= 0x40;
    write_file(flipped + "/pages.bin", box);
    for (int ahead = 1; ahead >= 0; ahead--) {
        tp::OpenOptions o;
        o.preload_bytes = ahead ? tp::kDefaultPreloadBytes : 0;
        if (!tp::open(flipped + "/manifest.bin", tp::kNoBudget, o)) {
            check(false, "container: the pack with a flipped byte opens (its container is the size the manifest says)");
            continue;
        }
        Owned own;
        Texture2D *s1 = stand_in(own, 0, 0), *r1 = decoded(own, 0, 0);
        Mesh* q1 = frame_quad(own, 2, 3, 3);  // page 1: the group queues pages 0 and 2
        const uint64_t red1 = redirected();
        expect_same("container: a flipped byte in page 0's range, a draw from page 1", draw_now({{q1, material(own, s1)}}),
                    draw_now({{q1, material(own, r1)}}));
        const bool page1 = redirected() == red1 + 1;
        tp::trim();
        tp::preload_settle(5);
        Texture2D *s = stand_in(own, 0, 0), *r = decoded(own, 0, 0);
        Mesh* q = frame_quad(own, 0, 3, 3);
        const uint64_t red = redirected(), dec = outcome(tp::Outcome::DecodedPage);
        expect_same(std::string("container: a flipped byte in page 0's range") + (ahead ? ", read ahead" : ", read on the main thread"),
                    draw_now({{q, material(own, s)}}), draw_now({{q, material(own, r)}}));
        const tp::Snapshot a = tp::snapshot();
        check(page1 && redirected() == red && outcome(tp::Outcome::DecodedPage) == dec + 1 && tp::page_state(0).bad &&
                  !tp::page_state(1).bad && a.bad == 1 && (!ahead || (a.preload_failed == 1 && a.preloaded >= 1)),
              std::string("container: the flipped byte fails page 0 alone") +
                  (ahead ? " (on the worker: " + z(a.preload_failed) + " failed, " + z(a.preloaded) + " beside it prepared)" : "") +
                  "; page 1 beside it draws from its page, and page 0's draw decodes its source");
        tp::log_run_end();
        tp::close();
    }
    // The container must be there, and of its size.
    std::vector<uint8_t> whole;
    if (!read_file(gone + "/pages.bin", whole) || whole.empty()) {
        check(false, "container: the container to cut is read");
        return;
    }
    std::remove((gone + "/pages.bin").c_str());
    std::vector<uint8_t> cut(whole.begin(), whole.end() - 1), more = whole;
    more.push_back(0);
    // The damaged containers must be the sizes written, or the checks below test the writer, not the pack.
    std::vector<uint8_t> back_cut, back_more;
    if (!write_file(shorter + "/pages.bin", cut) || !write_file(longer + "/pages.bin", more) ||
        !read_file(shorter + "/pages.bin", back_cut) || !read_file(longer + "/pages.bin", back_more) ||
        back_cut.size() != cut.size() || back_more.size() != more.size()) {
        check(false, "container: the damaged containers are written a byte short (" + z(uint64_t(back_cut.size())) + " of " +
                         z(uint64_t(cut.size())) + ") and a byte long (" + z(uint64_t(back_more.size())) + " of " +
                         z(uint64_t(more.size())) + ")");
        return;
    }
    for (const auto& c : {std::make_pair(gone, "missing"), std::make_pair(shorter, "a byte short"), std::make_pair(longer, "a byte long")}) {
        const bool opened = tp::open(c.first + "/manifest.bin", tp::kNoBudget);
        check(!opened && !tp::active(), std::string("container: a container ") + c.second + " is a pack that doesn't open");
        tp::close();
    }
#ifdef _WIN32
    if (tp::open(good + "/manifest.bin", tp::kNoBudget)) {
        const bool deleted = std::remove((good + "/pages.bin").c_str()) == 0;
        check(!deleted, "container: an open container can't be deleted");
        tp::close();
    }
#endif
}

// Source matching uses the encoded size and XXH3-128.
void case_identity(const std::string& root) {
    auto z = [](uint64_t v) { return std::to_string(v); };
    const std::string good = root + "/identity", bad_x = root + "/id-wrong-xxh3", bad_sha = root + "/id-wrong-sha256";
    if (!write_pack(good, PackKind::Good) ||
        !write_pack(bad_x, PackKind::Good, false, false, tp::kCodecNone, Lz4Damage::None, IdDamage::Xxh3) ||
        !write_pack(bad_sha, PackKind::Good, false, false, tp::kCodecNone, Lz4Damage::None, IdDamage::Sha256)) {
        check(false, "identity: the packs are written");
        return;
    }
    // Whether LoadImage's bytes make a stand-in, and of which source (-1: none). A texture they don't
    // make one of is left as it was.
    auto adopts = [](Owned& own, const std::vector<uint8_t>& bytes, int& source) {
        auto* t = own.keep(new Texture2D());
        auto copy = std::make_shared<std::vector<uint8_t>>(bytes);
        const bool ok = tp::adopt(t, copy->data(), copy->size(), false, [copy](std::vector<uint8_t>&, const uint8_t*& d, size_t& n) {
            d = copy->data();
            n = copy->size();
            return true;
        });
        source = ok ? t->pack_source : -1;
        return ok && tp::is_stand_in(t);
    };
    {
        const std::string at = "identity: ";
        if (!tp::open(good + "/manifest.bin", tp::kNoBudget)) {
            check(false, at + "the pack opens");
            return;
        }
        Owned own;
        for (int k = 0; k < kSources; k++) {
            int got = -1;
            const bool ok = adopts(own, g_synth.png[k], got);
            check(ok && got == k,
                  at + "source " + z(uint64_t(k)) + "'s own bytes make its stand-in (" + z(uint64_t(g_synth.png[k].size())) + " bytes)");
            Texture2D *s = stand_in(own, k, 0), *r = decoded(own, k, 0);
            Mesh* q = frame_quad(own, 0, 3, 3);
            const uint64_t red = redirected();
            expect_same(at + "source " + z(uint64_t(k)) + " frame 0", draw_now({{q, material(own, s)}}), draw_now({{q, material(own, r)}}));
            check(redirected() == red + 1, at + "source " + z(uint64_t(k)) + "'s draw went to its page");
        }
        const std::vector<uint8_t>& png = g_synth.png[0];
        std::vector<uint8_t> longer = png, shorter = png;
        longer.push_back(0);
        shorter.pop_back();
        // A size no source has isn't hashed at all.
        bool other_size = true;
        for (int k = 0; k < kSources; k++)
            other_size = other_size && g_synth.png[k].size() != longer.size() && g_synth.png[k].size() != shorter.size();
        const uint64_t hashes = tp::snapshot().source_hashes;
        int got = -1;
        const bool l = adopts(own, longer, got), sh = adopts(own, shorter, got);
        check(!l && !sh && (!other_size || tp::snapshot().source_hashes == hashes),
              at + "source 0's bytes with one byte more, and with one fewer, make no stand-in" +
                  (other_size ? " and aren't hashed (no source has their size)" : ""));
        for (size_t pos : {size_t(0), png.size() / 2, png.size() - 1}) {
            std::vector<uint8_t> flipped = png;
            flipped[pos] ^= 0x01;
            const uint64_t before = tp::snapshot().source_hashes;
            check(!adopts(own, flipped, got) && tp::snapshot().source_hashes == before + 1,
                  at + "source 0's size with one bit flipped at byte " + z(pos) + " of " + z(png.size()) +
                      ": hashed, and no stand-in");
        }
        tp::log_run_end();
    }
    struct Wrong {
        std::string dir;
        bool adopted;
        const char* what;
    };
    const Wrong wrongs[] = {
        {bad_x, false, "source 0 with a wrong XXH3-128 makes no stand-in"},
        {bad_sha, true, "source 0 with the correct XXH3-128 and a wrong SHA-256 makes a stand-in"},
    };
    for (const Wrong& w : wrongs) {
        if (!tp::open(w.dir + "/manifest.bin", tp::kNoBudget)) {
            check(false, std::string("identity: ") + w.what + ": the pack opens");
            continue;
        }
        Owned own;
        int got0 = -1, got1 = -1;
        const bool a0 = adopts(own, g_synth.png[0], got0), a1 = adopts(own, g_synth.png[1], got1);
        check(a0 == w.adopted && (!a0 || got0 == 0) && a1 && got1 == 1, std::string("identity: ") + w.what + "; source 1's do");
        tp::log_run_end();
    }
    tp::close();
}

uint32_t png_crc(const uint8_t* p, size_t n) {
    uint32_t c = 0xffffffffu;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int b = 0; b < 8; b++) c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1)));
    }
    return ~c;
}

// Whether a and b (of one size) agree where radical#37's first hint check looked: the first and last
// 4 KiB, and 256 bytes spread between.
bool agree_where_sampled(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    const size_t size = a.size(), edge = std::min<size_t>(size, 4096);
    if (b.size() != size || std::memcmp(a.data(), b.data(), edge) != 0 ||
        std::memcmp(a.data() + size - edge, b.data() + size - edge, edge) != 0)
        return false;
    for (size_t i = 0; i < 256; i++)
        if (a[size / 256 * i] != b[size / 256 * i]) return false;
    return true;
}

// Two valid PNGs of one size and one image, A and B: `base` with a private ancillary chunk after IHDR
// whose data is zeros in A and has one byte set in B. The byte and the chunk's CRC are where
// agree_where_sampled doesn't look.
bool same_sample_pair(const std::vector<uint8_t>& base, std::vector<uint8_t>& a, std::vector<uint8_t>& b) {
    constexpr size_t kAt = 8 + 25;  // after the signature and IHDR
    for (size_t len = 20000; len < 20200; len++) {
        const size_t size = base.size() + 12 + len, stride = size / 256;
        size_t flip = kAt + 8 + len / 2;
        if (flip % stride == 0) flip++;
        const size_t crc = kAt + 8 + len;
        bool clear = flip % stride != 0 && crc + 4 <= size - 4096;
        for (size_t i = crc; i < crc + 4; i++) clear = clear && i % stride != 0;
        if (!clear) continue;
        auto make = [&](std::vector<uint8_t>& out, bool flipped) {
            std::vector<uint8_t> chunk = {'r', 'd', 'X', 't'};  // ancillary, private, safe to copy
            chunk.resize(4 + len, 0);
            if (flipped) chunk[flip - (kAt + 4)] = 1;
            const uint32_t c = png_crc(chunk.data(), chunk.size());
            out.assign(base.begin(), base.begin() + kAt);
            for (int i = 3; i >= 0; i--) out.push_back(uint8_t(len >> (8 * i)));
            out.insert(out.end(), chunk.begin(), chunk.end());
            for (int i = 3; i >= 0; i--) out.push_back(uint8_t(c >> (8 * i)));
            out.insert(out.end(), base.begin() + kAt, base.end());
        };
        make(a, false);
        make(b, true);
        return a.size() == size && a != b && agree_where_sampled(a, b);
    }
    return false;
}

void case_hint(const std::string& root) {
    auto z = [](uint64_t v) { return std::to_string(v); };
    // The sources as the other cases know them, given back at the end.
    std::vector<uint8_t> saved[kSources];
    std::vector<uint8_t> a, b;
    if (!write_pack(root + "/hint-base", PackKind::Good) || !same_sample_pair(g_synth.png[0], a, b)) {
        check(false, "hint: two PNGs of one size that agree where sampled are made");
        return;
    }
    for (int k = 0; k < kSources; k++) saved[k] = g_synth.png[k];
    info("hint: A and B are " + z(a.size()) + " bytes, and agree in their first and last 4 KiB and at 256 points between");
    TextAsset ta_a, ta_b;
    ta_a.name = "A";
    ta_b.name = "B";
    ta_a.bytes.assign(a.begin(), a.end());
    ta_b.bytes.assign(b.begin(), b.end());
    std::map<const TextAsset*, int> reads;
    auto reread = [&reads](const TextAsset* t) -> tp::Reread {
        return [t, &reads](std::vector<uint8_t>&, const uint8_t*& d, size_t& n) {
            reads[t]++;
            d = reinterpret_cast<const uint8_t*>(t->bytes.data());
            n = t->bytes.size();
            return true;
        };
    };
    auto run = [&] {
        const std::string at = "hint: ", dir = root + "/hint-pair";
        g_png_override[0] = a;
        g_png_override[1] = b;
        const bool written = write_pack(dir, PackKind::Good);
        g_png_override[0].clear();
        g_png_override[1].clear();
        if (!written || !tp::open(dir + "/manifest.bin", tp::kNoBudget)) {
            check(false, at + "the pack of A and B opens");
            return;
        }
        std::vector<uint8_t> ref;  // B (and A: one image) decoded as LoadImage decodes it
        {
            Owned own;
            ref = decoded(own, 1, 0)->pixels;
        }
        // Each block's textures go before the pack closes.
        Owned* own = nullptr;
        // LoadImage of an array TextAsset.bytes made of `hint` (none: no hint), its bytes first changed
        // to `changed_to`'s if given; the stand-in, or null.
        auto adopt = [&](const std::vector<uint8_t>& bytes, const TextAsset* hint, const std::vector<uint8_t>* changed_to,
                         tp::Reread r = nullptr) -> Texture2D* {
            auto* t = own->keep(new Texture2D());
            auto array = std::make_shared<std::vector<uint8_t>>(bytes);
            if (hint) tp::note_text_asset_bytes(array->data(), array->size(), hint);
            if (changed_to) std::memcpy(array->data(), changed_to->data(), array->size());
            return tp::adopt(t, array->data(), array->size(), false, std::move(r)) ? t : nullptr;
        };
        // Materialized from B's bytes: B's image. (From A's, which fail B's digest, it would be left empty.)
        auto materializes = [&](Texture2D* t) {
            if (!t) return false;
            tp::materialize(t);
            return !tp::is_stand_in(t) && t->pack_source < 0 && !t->pixels.empty() && t->pixels == ref;
        };
        {
            Owned owned;
            own = &owned;
            reads.clear();
            tp::set_text_assets_for_tests({&ta_a, &ta_b}, reread);
            const tp::Snapshot before = tp::snapshot();
            Texture2D* t = adopt(a, &ta_a, &b);
            const tp::Snapshot after = tp::snapshot();
            check(t && t->pack_source == 1 && after.text_hints_wrong == before.text_hints_wrong + 1 &&
                      after.text_scans == before.text_scans + 1 && after.text_hints == before.text_hints,
                  at + "A's array from TextAsset.bytes, changed to B's bytes before LoadImage: a stand-in of B; the hint "
                       "(A's TextAsset) is found wrong, and B's TextAsset is found by comparing bytes");
            const bool ok = materializes(t);
            check(ok && reads[&ta_b] > 0 && reads[&ta_a] == 0,
                  at + "it materializes B's image from B's TextAsset (read " + z(uint64_t(reads[&ta_b])) + " times; A's " +
                      z(uint64_t(reads[&ta_a])) + ")");
            Texture2D* direct = adopt(b, &ta_b, nullptr);
            check(direct && direct->pack_source == 1 && materializes(direct), at + "then B's own array materializes B's image");
        }
        tp::close();
        if (!tp::open(dir + "/manifest.bin", tp::kNoBudget)) {
            check(false, at + "the pack of A and B reopens");
            return;
        }
        {
            Owned owned;
            own = &owned;
            reads.clear();
            tp::set_text_assets_for_tests({&ta_a}, reread);
            Texture2D* t = adopt(a, &ta_a, &b);
            check(!t, at + "the same with B's TextAsset not loaded: no stand-in (the bytes are decoded as usual)");
            tp::set_text_assets_for_tests({&ta_a, &ta_b}, reread);
            const tp::Snapshot before = tp::snapshot();
            Texture2D* direct = adopt(b, &ta_b, nullptr);
            const bool hinted = tp::snapshot().text_hints == before.text_hints + 1;
            check(direct && direct->pack_source == 1 && hinted && materializes(direct) && reads[&ta_a] == 0,
                  at + "B's TextAsset loaded later: B's own array makes a stand-in by its hint, and it materializes B's image");
        }
        tp::close();
        if (!tp::open(dir + "/manifest.bin", tp::kNoBudget)) {
            check(false, at + "the pack of A and B reopens");
            return;
        }
        {
            // A reread that gives other bytes (A's, for source B) is dropped when it is read.
            Owned owned;
            own = &owned;
            reads.clear();
            tp::set_text_assets_for_tests({&ta_a}, reread);
            Texture2D* t = adopt(b, nullptr, nullptr, reread(&ta_a));
            const tp::Snapshot before = tp::snapshot();
            if (t) tp::materialize(t);
            check(t && !tp::is_stand_in(t) && t->pixels.empty() && tp::snapshot().reread_rejected == before.reread_rejected + 1,
                  at + "a stand-in of B whose reread gives A's bytes, with no TextAsset of B's loaded: the reread is dropped, "
                       "and the texture is left empty");
            tp::set_text_assets_for_tests({&ta_a, &ta_b}, reread);
            const tp::Snapshot mid = tp::snapshot();
            Texture2D* later = adopt(b, &ta_b, nullptr);
            const tp::Snapshot after = tp::snapshot();
            check(later && after.text_hints == mid.text_hints + 1 && after.text_known == mid.text_known && materializes(later),
                  at + "a later LoadImage of B's own array isn't held to the dropped reread: B's TextAsset by its hint, and "
                       "B's image");
        }
        tp::close();
        if (!tp::open(dir + "/manifest.bin", tp::kNoBudget)) {
            check(false, at + "the pack of A and B reopens");
            return;
        }
        {
            Owned owned;
            own = &owned;
            reads.clear();
            tp::set_text_assets_for_tests({&ta_a, &ta_b}, reread);
            Texture2D* t = adopt(b, nullptr, nullptr, reread(&ta_a));
            const tp::Snapshot before = tp::snapshot();
            const bool ok = materializes(t);
            check(ok && tp::snapshot().reread_rejected == before.reread_rejected + 1 && reads[&ta_b] > 0,
                  at + "a stand-in of B whose reread gives A's bytes, B's TextAsset loaded: the reread is dropped for B's "
                       "TextAsset found by its XXH3-128, and B's image");
            const tp::Snapshot mid = tp::snapshot();
            Texture2D* again = adopt(b, nullptr, nullptr);
            check(again && tp::snapshot().text_known == mid.text_known + 1 && materializes(again),
                  at + "B's bytes again: its TextAsset is known, not looked for");
        }
        tp::log_run_end();
    };
    run();
    tp::set_text_assets_for_tests({}, nullptr);
    tp::close();
    for (int k = 0; k < kSources; k++) g_synth.png[k] = saved[k];
}

void texture_pack_synthetic(const std::string& dir_in, const std::string& cases, const ProbeCheck& check_fn, const ProbeInfo& info_fn) {
    g_check = check_fn;
    g_info = info_fn;
    auto want = [&](const char* name) {
        if (cases == "all") return true;
        std::stringstream ss(cases);
        for (std::string c; std::getline(ss, c, ',');)
            if (c == name) return true;
        return false;
    };
    if (!device()) {
        check(false, "needs a device");
        return;
    }
    if (!find_shader("Hidden/BlitCopy")) {
        check(false, "needs Hidden/BlitCopy");
        return;
    }
    RADICAL_MKDIR(dir_in.c_str());
    const std::string dir = dir_in + "/good", bad = dir_in + "/damaged", undeclared = dir_in + "/undeclared";
    g_png_dir = dir_in;
    g_failed_pngs = 0;
    g_synth.blit = program_pairs("Hidden/BlitCopy");
    g_synth.sprite = program_pairs("Sprites/Default");
    if (g_synth.blit.empty()) {
        check(false, "Hidden/BlitCopy has program variants");
        return;
    }
    if (!write_pack(dir, PackKind::Good) || !write_pack(bad, PackKind::Damaged) || !write_pack(undeclared, PackKind::Undeclared)) {
        check(false, "the synthetic packs are written (and no two frames want one page cell)");
        return;
    }
    std::unique_ptr<RenderTexture> rt(new RenderTexture());
    rt->width = rt->height = kS;
    rt->color_format = fmt::R8G8B8A8_UNorm;
    rt->depth_format = fmt::None;
    rt->create();
    g_rt = rt.get();
    if (tp::active()) info("closes the texture pack this run opened");
    check(tp::open(dir + "/manifest.bin", tp::kNoBudget), "the synthetic pack opens");
    if (want("queue")) case_queue();
    if (want("unmapped")) case_unmapped();
    if (want("independent")) case_independent(undeclared, dir);
    if (want("edits")) case_edits();
    if (want("samplers")) case_samplers();
    if (want("filters")) case_filters();
    if (want("loads")) case_loads();
    if (want("st")) case_st();
    if (want("passes")) case_passes();
    if (want("shared-sampler")) case_shared_sampler();
    tp::log_run_end();
    if (want("nomemory")) {
        case_nomemory(dir);
        tp::log_run_end();
    }
    if (want("evict")) {
        case_evict(dir);
        tp::log_run_end();
    }
    if (want("caps")) {
        case_caps(dir);
        tp::log_run_end();
    }
    if (want("binding")) case_binding(dir_in, dir);
    if (want("pinned")) {
        case_pinned(dir_in);
        tp::log_run_end();
    }
    if (want("pages")) {
        case_pages(bad);
        tp::log_run_end();
    }
    if (want("budget")) {
        case_budget(dir);
        tp::log_run_end();
    }
    if (want("abab")) {
        case_abab(dir);
        tp::log_run_end();
    }
    if (want("unbind")) case_unbind(dir);
    if (want("zero")) {
        case_zero(dir);
        tp::log_run_end();
    }
    if (want("digest")) case_digest(dir);
    if (want("preload")) case_preload(dir_in);
    if (want("named")) case_named(dir_in);
    if (want("lz4")) case_lz4(dir_in);
    if (want("container")) case_container(dir_in);
    if (want("identity")) case_identity(dir_in);
    if (want("hint")) case_hint(dir_in);
    if (want("reclaim")) {
        case_reclaim(dir);
        tp::log_run_end();
    }
    if (want("slow")) {
        case_slow(dir);
        tp::log_run_end();
    }
    if (want("check")) case_check(dir);
    if (want("close")) case_close(dir);
    tp::close();
    g_rt = nullptr;
    g_cam_rts.clear();
    g_kept_rts.clear();
}

void probe_texture_pack_synthetic() {
    texture_pack_synthetic("texture-pack-synthetic", "all", probe_check, probe_info);
}

}  // namespace radical::player
