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
//   pages        a damaged page and a missing one: their draws fall back to the source;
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
#include "player/probe_texture_pack.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "core/log.h"
#include "core/sha256.h"
#include "gfx/device.h"
#include "render/formats.h"
#include "render/image.h"
#include "render/material.h"
#include "render/matrix.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/shader.h"
#include "render/texture_pack.h"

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

struct Synth {
    std::vector<uint8_t> png[kSources];
    std::vector<uint8_t> rgba[kSources];  // rows bottom first
    std::vector<std::pair<std::vector<uint8_t>, std::vector<uint8_t>>> blit, sprite;  // (vs, ps) SHA-256 pairs
};
Synth g_synth;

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

bool write_file(const std::string& path, const std::vector<uint8_t>& data) {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    bool ok = std::fwrite(data.data(), 1, data.size(), f) == data.size();
    return std::fclose(f) == 0 && ok;
}

// Every (vertex, fragment) pair of a shader's pass-0 variants with the same keywords.
std::vector<std::pair<std::vector<uint8_t>, std::vector<uint8_t>>> program_pairs(const char* shader) {
    std::vector<std::pair<std::vector<uint8_t>, std::vector<uint8_t>>> out;
    Shader* sh = find_shader(shader);
    if (!sh || !sh->data || !sh->data->active() || sh->data->active()->passes.empty()) return out;
    const ShaderPass& pass = sh->data->active()->passes[0];
    for (const ProgramVariant& vs : pass.vs.variants)
        for (const ProgramVariant& ps : pass.ps.variants)
            if (vs.keywords == ps.keywords)
                out.push_back({std::vector<uint8_t>(vs.sha256, vs.sha256 + 32), std::vector<uint8_t>(ps.sha256, ps.sha256 + 32)});
    return out;
}

// Whether a shader's pass 0 has device programs here (Sprites/Default has no Cg port on the Vita).
bool drawable_here(const char* shader) {
    Shader* sh = find_shader(shader);
    if (!sh || !sh->data || !sh->data->active() || sh->data->active()->passes.empty()) return false;
    const ShaderPass& pass = sh->data->active()->passes[0];
    const ProgramVariant* vs = select_variant(*sh->data, pass.vs, {});
    const ProgramVariant* ps = select_variant(*sh->data, pass.ps, {});
    return vs && ps && vs->program && ps->program;
}

enum class PackKind { Good, Damaged, Undeclared };

// The sources, their pages and a manifest in `dir`. Damaged: source 0's page 0 gets a flipped byte
// and its page 1 isn't written. Undeclared: no pass declarations.
bool write_pack(const std::string& dir, PackKind kind) {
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
    }
    std::vector<uint8_t> pages, passes, sources;
    int npasses = 0;
    if (kind != PackKind::Undeclared) {
        auto declare = [&](const std::vector<std::pair<std::vector<uint8_t>, std::vector<uint8_t>>>& pairs, int k, int mask,
                           const std::string& prop) {
            for (const auto& pr : pairs) {
                passes.insert(passes.end(), pr.first.begin(), pr.first.end());
                passes.insert(passes.end(), pr.second.begin(), pr.second.end());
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
            uint8_t digest[32];
            sha256(page.data(), page.size(), digest);
            char name[32];
            std::snprintf(name, sizeof name, "s%dp%d.bin", s, p);
            std::vector<uint8_t> file = page;
            if (kind == PackKind::Damaged && s == 0 && p == 0) file[100] ^= 0x40;
            if (!(kind == PackKind::Damaged && s == 0 && p == 1) && !write_file(dir + "/" + name, file)) return false;
            put(pages, std::strlen(name), 2);
            pages.insert(pages.end(), name, name + std::strlen(name));
            put(pages, side, 2);
            put(pages, side, 2);
            put(pages, tp::kRGBA8, 4);
            put(pages, page.size(), 4);
            pages.insert(pages.end(), digest, digest + 32);
        }
    for (int s = 0; s < kSources; s++) {
        put(sources, g_synth.png[s].size(), 8);
        uint8_t digest[32];
        sha256(g_synth.png[s].data(), g_synth.png[s].size(), digest);
        sources.insert(sources.end(), digest, digest + 32);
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
    man.insert(man.end(), pages.begin(), pages.end());
    man.insert(man.end(), passes.begin(), passes.end());
    man.insert(man.end(), sources.begin(), sources.end());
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
        cams.push_back(cam);
    }
    // For no camera in particular, so every camera draws the same queue entries.
    const Matrix4 to_centre = Matrix4::trs({-kS / 2.0f, -kS / 2.0f, 0}, Quaternion{0, 0, 0, 1}, {1, 1, 1});
    for (const Draw& d : draws) queue_mesh(d.mesh, 0, to_centre, d.mat, 0, nullptr, nullptr);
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
    if (!tp::open(undeclared_dir + "/manifest.bin", 0)) {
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
    if (!tp::open(dir + "/manifest.bin", 0)) check(false, "independent: the pack opens again");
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
    if (!tp::open(bad_dir + "/manifest.bin", 0)) {
        check(false, "pages: the damaged pack's manifest opens");
        return;
    }
    Owned own;
    Texture2D *s = stand_in(own, 0, 0), *r = decoded(own, 0, 0);
    Mesh* q0 = frame_quad(own, 0, 3, 3);   // in the damaged page
    Mesh* q2 = frame_quad(own, 2, 30, 30);  // in the missing page
    const uint64_t before = outcome(tp::Outcome::DecodedPage);
    expect_same("pages: a damaged page", draw_now({{q0, material(own, s)}}), draw_now({{q0, material(own, r)}}));
    check(outcome(tp::Outcome::DecodedPage) == before + 1 && !tp::is_stand_in(s) && tp::page_state(0).bad,
          "pages: ... was refused for good, and its draw fell back to the source mesh and texture");
    Texture2D* s2 = stand_in(own, 0, 0);
    expect_same("pages: a missing page", draw_now({{q2, material(own, s2)}}), draw_now({{q2, material(own, r)}}));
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
    if (!tp::open(dir + "/manifest.bin", 0)) return;
    std::vector<tp::CheckResult> results = tp::check_draws(0, 64, "");
    int failed = 0;
    for (const tp::CheckResult& r : results) failed += r.failed;
    check(int(results.size()) == kSources && failed == kSources,
          "check: " + std::to_string(failed) + " failed results of " + std::to_string(results.size()) + " for " +
              std::to_string(kSources) + " sources the game's data doesn't hold" + (results.empty() ? "" : " (" + results[0].why + ")"));
}

void case_close(const std::string& dir) {
    if (!tp::open(dir + "/manifest.bin", 0)) return;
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

}  // namespace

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
    check(tp::open(dir + "/manifest.bin", 0), "the synthetic pack opens");
    if (want("queue")) case_queue();
    if (want("unmapped")) case_unmapped();
    if (want("independent")) case_independent(undeclared, dir);
    if (want("edits")) case_edits();
    if (want("samplers")) case_samplers();
    if (want("filters")) case_filters();
    if (want("loads")) case_loads();
    tp::log_run_end();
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
    if (want("check")) case_check(dir);
    if (want("close")) case_close(dir);
    tp::close();
    g_rt = nullptr;
    g_cam_rts.clear();
}

void probe_texture_pack_synthetic() {
    texture_pack_synthetic("texture-pack-synthetic", "all", probe_check, probe_info);
}

}  // namespace radical::player
