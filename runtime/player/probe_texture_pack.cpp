// `radical --probe texture-pack-synthetic`: texture packs (render/texture_pack.h) on a pack this probe
// writes itself, under the run folder: four 64x64 sources with four frames each, in eight RGBA8
// pages. Every check draws the same thing twice, once with stand-ins and once with the sources
// decoded as LoadImage decodes them, and compares the read-backs byte for byte. Each check is a
// case one of the texture pack's reviews found:
//   queue     two draws of one mesh from two sources in one camera, and the queue drawn by two
//             cameras: each draw owns its page copy, and the queue is left as it was queued;
//   unmapped  a quad over two frames and one over the Repeat seam draw their source (decoded), a
//             pass that ignores the texture draws without it, and one that doesn't decodes;
//   edits     a base vertex change with the same indices, a bounds change that reorders two
//             transparent draws, and a new mesh in place of a deleted one;
//   samplers  two stand-ins of one source in one page, Repeat and Clamp, in one camera; a pass
//             reading a non-identity _MainTex_ST decodes;
//   loads     a LoadImage that fails leaves the stand-in; a stand-in of a mipped texture keeps its
//             mips and draws from its source;
//   pages     a damaged page and a missing one: their draws fall back to the source mesh and texture;
//   budget    pages over a one-page budget: only the pending draw's page is pinned, and the budget
//             holds once the GPU is done;
//   check     the draw check gives a failed result for every source the game's data doesn't hold.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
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

constexpr int kS = 64;  // source side
constexpr int kSources = 4;
struct FrameAt {
    int x, y, w, h;   // in the source, y from the bottom
    int page, px, py;  // page 0: 32x32, page 1: 16x16 (of the source's two)
};
const FrameAt kFrames[] = {
    {2, 3, 10, 7, 0, 1, 1},
    {20, 5, 12, 9, 0, 15, 1},
    {40, 40, 8, 8, 1, 2, 2},
    {0, 0, 6, 6, 0, 1, 12},
};
const int kPageSide[2] = {32, 16};

struct Synth {
    std::vector<uint8_t> png[kSources];
    std::vector<uint8_t> rgba[kSources];  // rows bottom first
};
Synth g_synth;

uint32_t texel(int s, int x, int y) {
    uint32_t h = uint32_t(x * 2654435761u) ^ uint32_t(y * 40503u) ^ uint32_t((s + 1) * 2246822519u);
    h ^= h >> 15;
    h *= 0x2c1b3c6du;
    h ^= h >> 12;
    return h | 0xff000000u;  // opaque: the blit copies alpha too, but keep the read-backs simple
}

void put32(std::vector<uint8_t>& o, uint32_t v) {
    for (int i = 0; i < 4; i++) o.push_back(uint8_t(v >> (8 * i)));
}
void put16(std::vector<uint8_t>& o, uint32_t v) {
    o.push_back(uint8_t(v));
    o.push_back(uint8_t(v >> 8));
}

bool write_file(const std::string& path, const std::vector<uint8_t>& data) {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    bool ok = std::fwrite(data.data(), 1, data.size(), f) == data.size();
    return std::fclose(f) == 0 && ok;
}

// The sources, their pages and a manifest in `dir`. damage: page 0 of source 0 gets a flipped
// byte, page 1 of source 0 isn't written.
bool write_pack(const std::string& dir, bool damage) {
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
    std::vector<uint8_t> man = {'R', 'D', 'T', 'X', 'P', 'A', 'C', 'K'};
    put32(man, 1);
    put32(man, kSources);
    put32(man, kSources * 2);
    put32(man, 0);
    for (int s = 0; s < kSources; s++)
        for (int p = 0; p < 2; p++) {
            const int side = kPageSide[p];
            std::vector<uint8_t> page(size_t(side) * side * 4, 0);
            for (const FrameAt& f : kFrames) {
                if (f.page != p) continue;
                for (int j = 0; j < f.h; j++)
                    std::memcpy(&page[(size_t(f.py + j) * side + f.px) * 4], &g_synth.rgba[s][(size_t(f.y + j) * kS + f.x) * 4],
                                size_t(f.w) * 4);
            }
            uint8_t digest[32];
            sha256(page.data(), page.size(), digest);
            char name[32];
            std::snprintf(name, sizeof name, "s%dp%d.bin", s, p);
            std::vector<uint8_t> file = page;
            if (damage && s == 0 && p == 0) file[100] ^= 0x40;
            if (!(damage && s == 0 && p == 1) && !write_file(dir + "/" + name, file)) return false;
            put16(man, uint32_t(std::strlen(name)));
            man.insert(man.end(), name, name + std::strlen(name));
            put16(man, side);
            put16(man, side);
            man.push_back(tp::kRGBA8);
            man.push_back(0);
            man.push_back(0);
            man.push_back(0);
            put32(man, uint32_t(page.size()));
            man.insert(man.end(), digest, digest + 32);
        }
    for (int s = 0; s < kSources; s++) {
        put32(man, uint32_t(g_synth.png[s].size()));
        put32(man, 0);
        uint8_t digest[32];
        sha256(g_synth.png[s].data(), g_synth.png[s].size(), digest);
        man.insert(man.end(), digest, digest + 32);
        put16(man, kS);
        put16(man, kS);
        put32(man, uint32_t(sizeof kFrames / sizeof kFrames[0]));
        for (const FrameAt& f : kFrames) {
            put16(man, f.x);
            put16(man, f.y);
            put16(man, f.w);
            put16(man, f.h);
            put16(man, s * 2 + f.page);
            put16(man, f.px);
            put16(man, f.py);
        }
    }
    return write_file(dir + "/manifest.bin", man);
}

Texture2D* decoded(int s, int wrap, int mips = 1) {
    auto* t = new Texture2D();
    t->mip_count = mips;
    t->load_image(g_synth.png[s].data(), g_synth.png[s].size(), false);
    t->filter = 0;
    t->wrap_u = t->wrap_v = wrap;
    return t;
}

Texture2D* stand_in(int s, int wrap, int mips = 1) {
    auto* t = new Texture2D();
    t->mip_count = mips;
    const std::vector<uint8_t>* png = &g_synth.png[s];
    bool ok = tp::adopt(t, png->data(), png->size(), false, [png](std::vector<uint8_t>&, const uint8_t*& d, size_t& n) {
        d = png->data();
        n = png->size();
        return true;
    });
    if (!ok) probe_check(false, "texture-pack-synthetic: source " + std::to_string(s) + " makes a stand-in");
    t->filter = 0;
    t->wrap_u = t->wrap_v = wrap;
    return t;
}

Material* material(Texture* t, const char* shader = "Hidden/BlitCopy") {
    auto* m = new Material();
    m->shader = find_shader(shader);
    m->apply_shader_defaults();
    m->props.set_texture(property_id("_MainTex"), t);
    return m;
}

// A quad from (x, y) to (x + w, y + h) at depth z (0..1: in front of the probe's cameras and inside
// the pixel matrix's depth range), with UVs [u0, u1] x [v0, v1] (in source texels
// / kS), and vertex colour white.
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

Mesh* quad(float x, float y, float w, float h, double u0, double u1, double v0, double v1, float z = 0.5f) {
    auto* m = new Mesh();
    set_quad(m, x, y, w, h, z, u0, u1, v0, v1);
    return m;
}

// A frame's texels, at 1:1, moved by `shift` whole units.
Mesh* frame_quad(int f, float x, float y, double shift = 0, float z = 0.5f) {
    const FrameAt& fr = kFrames[f];
    return quad(x, y, float(fr.w), float(fr.h), fr.x - shift * kS, fr.x + fr.w - shift * kS, fr.y - shift * kS,
                fr.y + fr.h - shift * kS, z);
}

RenderTexture* g_rt = nullptr;

struct Draw {
    Mesh* mesh;
    Material* mat;
};

// DrawMeshNow, pixel matrix over the 64x64 target.
std::vector<uint8_t> draw_now(const std::vector<Draw>& draws) {
    set_active_target(g_rt);
    gl_clear(true, true, Color{0, 0, 0, 0}, 0.0f);
    gl_push_matrix();
    gl_load_pixel_matrix(0, float(kS), 0, float(kS));
    for (const Draw& d : draws) {
        if (!set_pass(d.mat, 0)) probe_check(false, "texture-pack-synthetic: SetPass");
        draw_mesh_now(d.mesh, -1, Matrix4::identity());
    }
    gl_pop_matrix();
    set_active_target(nullptr);
    std::vector<uint8_t> out;
    read_back(g_rt, 0, 0, kS, kS, out);
    return out;
}

// Graphics.DrawMesh for the camera(s), each camera rendered into its own target. Positions are
// world units = pixels, the origin at the target's bottom-left corner.
std::vector<std::vector<uint8_t>> draw_queued(const std::vector<Draw>& draws, int cameras) {
    std::vector<Camera*> cams;
    std::vector<RenderTexture*> rts;
    for (int c = 0; c < cameras; c++) {
        auto* rt = new RenderTexture();
        rt->width = rt->height = kS;
        rt->color_format = fmt::R8G8B8A8_UNorm;
        rt->depth_format = fmt::D24_UNorm_S8_UInt;
        rt->create();
        auto* cam = new Camera();
        cam->orthographic = true;
        cam->orthographic_size = kS / 2.0f;
        cam->target_texture = rt;
        cam->clear_flags = 2;
        cams.push_back(cam);
        rts.push_back(rt);
    }
    // For no camera in particular, so every camera draws the same queue entries.
    const Matrix4 to_centre = Matrix4::trs({-kS / 2.0f, -kS / 2.0f, 0}, Quaternion{0, 0, 0, 1}, {1, 1, 1});
    for (const Draw& d : draws) queue_mesh(d.mesh, 0, to_centre, d.mat, 0, nullptr, nullptr);
    std::vector<std::vector<uint8_t>> out;
    for (size_t c = 0; c < cams.size(); c++) {
        render_camera_scene(cams[c]);
        out.emplace_back();
        read_back(rts[c], 0, 0, kS, kS, out.back());
    }
    discard_frame_queue();
    for (Camera* c : cams) delete c;
    for (RenderTexture* r : rts) delete r;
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

void expect_same(const char* what, const std::vector<uint8_t>& with_pack, const std::vector<uint8_t>& reference) {
    probe_check(same(with_pack, reference),
                std::string("texture-pack-synthetic: ") + what + ": the same as the decoded sources (" + diff(with_pack, reference) + ")");
}

uint64_t outcome(tp::Outcome o) { return tp::snapshot().outcomes[int(o)]; }

void check_queue() {
    // One mesh, its UVs on frame 0, drawn from sources 0 and 1 (different pages) in one camera, and
    // the same queue drawn by a second camera.
    Mesh* m = frame_quad(0, 0, 0);
    Texture2D *s0 = stand_in(0, 0), *s1 = stand_in(1, 0), *r0 = decoded(0, 0), *r1 = decoded(1, 0);
    Material *a = material(s0), *b = material(s1), *ra = material(r0), *rb = material(r1);
    Mesh* m2 = frame_quad(0, 20, 20);
    Mesh* m3 = frame_quad(0, 40, 40);
    // m drawn three times, alternating sources, at three places: a copy per source, held per draw.
    std::vector<Draw> pack = {{m, a}, {m2, b}, {m, b}, {m3, a}};
    std::vector<Draw> ref = {{m, ra}, {m2, rb}, {m, rb}, {m3, ra}};
    const uint64_t rev = m->revision();
    auto got = draw_queued(pack, 2), want = draw_queued(ref, 2);
    expect_same("queue: camera 1, one mesh from two sources", got[0], want[0]);
    expect_same("queue: camera 2 draws the same queue", got[1], want[1]);
    probe_check(m->revision() == rev && tp::is_stand_in(s0) && tp::is_stand_in(s1),
                "texture-pack-synthetic: queue: the queued mesh is untouched and both stand-ins stay stand-ins");
    for (Material* x : {a, b, ra, rb}) delete x;
    for (Texture2D* x : {s0, s1, r0, r1}) delete x;
    for (Mesh* x : {m, m2, m3}) delete x;
}

void check_unmapped() {
    // Over frames 0 and 1 (x 2..32): no single frame. Over the Repeat seam at the corner frame.
    Mesh* across = quad(1, 1, 30, 10, 2, 32, 3, 12);
    Mesh* seam = quad(30, 30, 10, 10, -3, 3, -3, 3);
    Texture2D *s2 = stand_in(2, 0), *r2 = decoded(2, 0);
    const uint64_t before = outcome(tp::Outcome::DecodedNoFrame);
    auto got = draw_now({{across, material(s2)}}), want = draw_now({{across, material(r2)}});
    expect_same("unmapped: a quad over two frames", got, want);
    probe_check(!tp::is_stand_in(s2) && outcome(tp::Outcome::DecodedNoFrame) > before,
                "texture-pack-synthetic: unmapped: it decoded its source");
    Texture2D *s3 = stand_in(3, 0), *r3 = decoded(3, 0);
    got = draw_now({{seam, material(s3)}});
    want = draw_now({{seam, material(r3)}});
    expect_same("unmapped: a quad over the Repeat seam", got, want);
    probe_check(!tp::is_stand_in(s3), "texture-pack-synthetic: unmapped: the seam quad decoded its source");
    // A pass that doesn't read the texture at the draw's values: Sprites/Default at _Color 0.
    if (find_shader("Sprites/Default")) {
        Texture2D* s3b = stand_in(3, 0);
        Material *mp = material(s3b, "Sprites/Default"), *mr = material(r3, "Sprites/Default");
        const float zero[4] = {0, 0, 0, 0}, one[4] = {1, 1, 1, 1};
        mp->props.set_vector(property_id("_Color"), zero);
        mr->props.set_vector(property_id("_Color"), zero);
        const uint64_t ind = outcome(tp::Outcome::Independent);
        got = draw_now({{across, mp}});
        want = draw_now({{across, mr}});
        const bool kept = tp::is_stand_in(s3b), counted = outcome(tp::Outcome::Independent) > ind;
        probe_check(got == want && !got.empty() && kept && counted,
                    "texture-pack-synthetic: unmapped: Sprites/Default at _Color 0 draws the same without the texture (" +
                        diff(got, want) + "), and the stand-in stays (" + (kept ? "yes" : "no") + ", counted " +
                        (counted ? "yes" : "no") + ")");
        mp->props.set_vector(property_id("_Color"), one);
        mr->props.set_vector(property_id("_Color"), one);
        got = draw_now({{across, mp}});
        want = draw_now({{across, mr}});
        expect_same("unmapped: Sprites/Default at _Color 1 reads the texture", got, want);
        probe_check(!tp::is_stand_in(s3b), "texture-pack-synthetic: unmapped: ... so it decoded its source");
        delete mp;
        delete mr;
        delete s3b;
    } else {
        probe_info("texture-pack-synthetic: no Sprites/Default in this game's data: the texture-independence case is skipped");
    }
    for (Texture2D* x : {s2, r2, s3, r3}) delete x;
    delete across;
    delete seam;
}

void check_edits() {
    Texture2D *s0 = stand_in(0, 0), *r0 = decoded(0, 0);
    Material *mp = material(s0), *mr = material(r0);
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
    auto got = draw_now({{m, mp}}), want = draw_now({{m, mr}});
    expect_same("edits: base vertex 0", got, want);
    m->set_indices(0, 0, idx, 6, true, 4);  // the same indices, now on frame 1's vertices
    got = draw_now({{m, mp}});
    want = draw_now({{m, mr}});
    expect_same("edits: base vertex 4 with the same indices", got, want);
    // Two transparent quads over each other; then the front one's bounds move behind the other.
    Material *tp_ = material(s0), *tr = material(r0);
    tp_->render_queue = tr->render_queue = 3000;
    Mesh* back = frame_quad(1, 8, 8, 0, 0.8f);
    Mesh* front = frame_quad(0, 10, 10, 0, 0.4f);
    got = draw_queued({{back, tp_}, {front, tp_}}, 1)[0];
    want = draw_queued({{back, tr}, {front, tr}}, 1)[0];
    expect_same("edits: two transparent quads sorted by their bounds", got, want);
    set_quad(front, 10, 10, float(f0.w), float(f0.h), 0.9f, f0.x, f0.x + f0.w, f0.y, f0.y + f0.h);  // now behind
    got = draw_queued({{back, tp_}, {front, tp_}}, 1)[0];
    auto want2 = draw_queued({{back, tr}, {front, tr}}, 1)[0];
    expect_same("edits: ... sorted again after the bounds changed", got, want2);
    probe_check(want2 != want, "texture-pack-synthetic: edits: the bounds change changed the order");
    // A new mesh where a deleted one was (often the same address): its own UVs.
    delete m;
    Mesh* n = frame_quad(2, 4, 4);
    got = draw_now({{n, mp}});
    want = draw_now({{n, mr}});
    expect_same("edits: a new mesh after a deleted one", got, want);
    probe_check(tp::is_stand_in(s0), "texture-pack-synthetic: edits: every draw went to a page");
    for (Material* x : {mp, mr, tp_, tr}) delete x;
    for (Mesh* x : {back, front, n}) delete x;
    delete s0;
    delete r0;
}

void check_samplers() {
    // Frames 0 and 1 share source 1's first page. One stand-in wraps (its quad sits at uv - 1), the
    // other clamps; both in one camera.
    Texture2D *rep = stand_in(1, 0), *clamp = stand_in(1, 1), *rrep = decoded(1, 0), *rclamp = decoded(1, 1);
    Material *mr = material(rep), *mc = material(clamp), *rr = material(rrep), *rc = material(rclamp);
    Mesh* shifted = frame_quad(0, 2, 2, 1.0);
    Mesh* inside = frame_quad(1, 30, 30);
    auto got = draw_queued({{shifted, mr}, {inside, mc}}, 1)[0];
    auto want = draw_queued({{shifted, rr}, {inside, rc}}, 1)[0];
    expect_same("samplers: Repeat and Clamp stand-ins on one page", got, want);
    probe_check(tp::is_stand_in(rep) && tp::is_stand_in(clamp), "texture-pack-synthetic: samplers: both went to the page");
    // _MainTex_ST at half scale: Hidden/BlitCopy reads it, so the draw can't move to a page.
    Texture2D* st = stand_in(1, 0);
    Material *ms = material(st), *rs = material(rrep);
    const float half[4] = {0.5f, 0.5f, 0, 0};
    ms->props.set_texture_st(property_id("_MainTex"), half);
    rs->props.set_texture_st(property_id("_MainTex"), half);
    got = draw_now({{inside, ms}});
    want = draw_now({{inside, rs}});
    expect_same("samplers: _MainTex_ST (0.5, 0.5, 0, 0)", got, want);
    probe_check(!tp::is_stand_in(st), "texture-pack-synthetic: samplers: ... drew from its decoded source");
    for (Material* x : {mr, mc, rr, rc, ms, rs}) delete x;
    for (Texture2D* x : {rep, clamp, rrep, rclamp, st}) delete x;
    delete shifted;
    delete inside;
}

void check_loads() {
    Texture2D* s = stand_in(2, 0);
    const uint8_t junk[64] = {0x89, 'P', 'N', 'G', 1, 2, 3};
    const bool loaded = s->load_image(junk, sizeof junk, false);
    probe_check(!loaded && tp::is_stand_in(s) && s->width == kS,
                "texture-pack-synthetic: loads: a LoadImage that fails leaves the stand-in as it was");
    Texture2D *r = decoded(2, 0);
    Mesh* q = frame_quad(0, 3, 3);
    expect_same("loads: ... and it still draws from its page", draw_now({{q, material(s)}}), draw_now({{q, material(r)}}));
    probe_check(tp::is_stand_in(s), "texture-pack-synthetic: loads: ... the page");
    // A texture made with mips (new Texture2D(w, h) in Unity): LoadImage keeps them, and so does
    // its stand-in, which then draws from its source: the pages have no mips.
    Texture2D* mipped = stand_in(2, 0, 3);
    Texture2D* rm = decoded(2, 0, 3);
    probe_check(mipped->mip_count == rm->mip_count && rm->mip_count == 7,
                "texture-pack-synthetic: loads: a mipped stand-in has LoadImage's mip count (" + std::to_string(mipped->mip_count) +
                    ", decoded " + std::to_string(rm->mip_count) + ")");
    expect_same("loads: a mipped stand-in draws as its source", draw_now({{q, material(mipped)}}), draw_now({{q, material(rm)}}));
    probe_check(!tp::is_stand_in(mipped), "texture-pack-synthetic: loads: ... decoded");
    for (Texture2D* x : {s, r, mipped, rm}) delete x;
    delete q;
}

void check_pages(const std::string& bad_dir) {
    if (!tp::open(bad_dir + "/manifest.bin", 0)) {
        probe_check(false, "texture-pack-synthetic: pages: the damaged pack's manifest opens");
        return;
    }
    Texture2D *s = stand_in(0, 0), *r = decoded(0, 0);
    Mesh* q0 = frame_quad(0, 3, 3);  // in the damaged page
    Mesh* q2 = frame_quad(2, 30, 30);  // in the missing page
    const uint64_t before = outcome(tp::Outcome::DecodedPage);
    expect_same("pages: a damaged page", draw_now({{q0, material(s)}}), draw_now({{q0, material(r)}}));
    probe_check(outcome(tp::Outcome::DecodedPage) == before + 1 && !tp::is_stand_in(s),
                "texture-pack-synthetic: pages: ... was refused, and its draw fell back to the source mesh and texture");
    Texture2D* s2 = stand_in(0, 0);
    expect_same("pages: a missing page", draw_now({{q2, material(s2)}}), draw_now({{q2, material(r)}}));
    probe_check(!tp::is_stand_in(s2), "texture-pack-synthetic: pages: ... fell back too");
    for (Texture2D* x : {s, r, s2}) delete x;
    delete q0;
    delete q2;
}

void check_budget(const std::string& dir) {
    // Room for one 32x32 RGBA8 page and nothing else.
    const size_t budget = 32 * 32 * 4;
    if (!tp::open(dir + "/manifest.bin", budget)) return;
    Texture2D* s[kSources];
    Texture2D* r[kSources];
    std::vector<Draw> pack, ref;
    std::vector<Mesh*> meshes;
    for (int k = 0; k < kSources; k++) {
        s[k] = stand_in(k, 0);
        r[k] = decoded(k, 0);
    }
    for (int i = 0; i < 8; i++) {
        meshes.push_back(frame_quad(i % 2, float(4 + 7 * i), float(3 + 6 * i)));
        pack.push_back({meshes.back(), material(s[i % kSources])});
        ref.push_back({meshes.back(), material(r[i % kSources])});
    }
    auto got = draw_queued(pack, 1)[0];
    tp::Snapshot after_camera = tp::snapshot();
    auto want = draw_queued(ref, 1)[0];
    expect_same("budget: eight draws from four pages under a one-page budget", got, want);
    // The read-backs waited for the GPU, so the evicted pages' fences have passed.
    tp::Snapshot snap = tp::snapshot();
    char line[256];
    std::snprintf(line, sizeof line,
                  "texture-pack-synthetic: budget: nothing pinned after the camera (%d), %zu bytes resident of %zu, %llu loads, "
                  "%llu evictions, peak %zu with frees in flight, %llu loads over budget",
                  after_camera.pinned, snap.resident, budget, (unsigned long long)snap.loads, (unsigned long long)snap.evictions,
                  snap.peak, (unsigned long long)snap.over_budget);
    probe_check(after_camera.pinned == 0 && snap.resident <= budget && snap.loads >= 4, line);
    for (const Draw& d : pack) delete d.mat;
    for (const Draw& d : ref) delete d.mat;
    for (Mesh* m : meshes) delete m;
    for (int k = 0; k < kSources; k++) {
        delete s[k];
        delete r[k];
    }
}

void check_check(const std::string& dir) {
    if (!tp::open(dir + "/manifest.bin", 0)) return;
    std::vector<tp::CheckResult> results = tp::check_draws(0, 64, "");
    int failed = 0;
    for (const tp::CheckResult& r : results) failed += r.failed;
    probe_check(int(results.size()) == kSources && failed == kSources,
                "texture-pack-synthetic: check: " + std::to_string(failed) + " failed results of " + std::to_string(results.size()) +
                    " for " + std::to_string(kSources) + " sources the game's data doesn't hold" +
                    (results.empty() ? "" : " (" + results[0].why + ")"));
}

}  // namespace

void probe_texture_pack_synthetic() {
    if (!device()) {
        probe_check(false, "texture-pack-synthetic: needs a device");
        return;
    }
    if (!find_shader("Hidden/BlitCopy")) {
        probe_check(false, "texture-pack-synthetic: needs Hidden/BlitCopy");
        return;
    }
    const std::string dir = "texture-pack-synthetic", bad = "texture-pack-synthetic-damaged";
    if (!write_pack(dir, false) || !write_pack(bad, true)) {
        probe_check(false, "texture-pack-synthetic: the synthetic packs are written");
        return;
    }
    g_rt = new RenderTexture();
    g_rt->width = g_rt->height = kS;
    g_rt->color_format = fmt::R8G8B8A8_UNorm;
    g_rt->depth_format = fmt::None;
    g_rt->create();
    const bool was = tp::active();
    if (was) probe_info("texture-pack-synthetic: closes the texture pack this run opened");
    probe_check(tp::open(dir + "/manifest.bin", 0), "texture-pack-synthetic: the synthetic pack opens");
    check_queue();
    check_unmapped();
    check_edits();
    check_samplers();
    check_loads();
    tp::log_run_end();
    check_pages(bad);
    tp::log_run_end();
    check_budget(dir);
    tp::log_run_end();
    check_check(dir);
    tp::close();
    delete g_rt;
    g_rt = nullptr;
}

}  // namespace radical::player
