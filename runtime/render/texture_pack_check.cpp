// The texture pack draw check (texture_pack.h, `radical --probe texture-pack`): every frame of every
// source is drawn as quads (in tiles when it is bigger than the target), once from the source decoded
// as the game would decode it and once from its stand-in (so from its page), through the renderer
// and the device, and the two images compared. Every variant must be identical, and every draw from
// the stand-in must have gone to a page. The sources' bytes are found in the game's data by the
// manifest's size and SHA-256.
// RADICAL_TEXTURE_PACK_CHECK_PNG=<folder> also writes each variant's first target, both ways.
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#include "assets/asset_objects.h"
#include "assets/assets.h"
#include "core/log.h"
#include "core/sha256.h"
#include "core/xxh3.h"
#include "render/formats.h"
#include "render/image.h"
#include "render/material.h"
#include "render/matrix.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/texture_pack.h"
#include "serialize/classes.h"
#ifdef __vita__
#include "gfx/gxm/gxm.h"
#endif

namespace radical::render::texture_pack {

namespace {

// One quad: a rect of a frame (the whole frame, or a tile of a frame bigger than the target), and
// where its corner goes in target pixels.
struct Placed {
    int x, y, w, h;  // the rect in the source
    float px, py;
};

// A rect quad: corners (0,0) (0,h) (w,0) (w,h), UVs the rect's in the source, flipped and moved by
// -1 for the variants.
void set_quad(Mesh* m, const Placed& r, int sw, int sh, bool hflip, bool vflip, bool shift) {
    const float w = float(r.w), h = float(r.h);
    const float pos[12] = {0, 0, 0, 0, h, 0, w, 0, 0, w, h, 0};
    const double s = shift ? 1.0 : 0.0;
    float u0 = float(double(r.x) / sw - s), u1 = float(double(r.x + r.w) / sw - s);
    float v0 = float(double(r.y) / sh - s), v1 = float(double(r.y + r.h) / sh - s);
    if (hflip) std::swap(u0, u1);
    if (vflip) std::swap(v0, v1);
    const float uv[8] = {u0, v0, u0, v1, u1, v0, u1, v1};
    const uint32_t idx[6] = {0, 1, 2, 2, 1, 3};
    m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 4, true);
    m->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(uv), 4, false);
    m->set_indices(0, 0, idx, 6, true, 0);
}

bool draw(RenderTexture* rt, int target, Material* mat, const std::vector<Placed>& placed,
          const std::vector<std::unique_ptr<Mesh>>& meshes, float scale, float degrees, std::vector<uint8_t>& out) {
    set_active_target(rt);
    gl_clear(true, true, Color{0, 0, 0, 0}, 0.0f);
    gl_push_matrix();
    gl_load_pixel_matrix(0, float(target), 0, float(target));
    if (!set_pass(mat, 0)) {
        gl_pop_matrix();
        set_active_target(nullptr);
        return false;
    }
    const float a = degrees * 3.14159265f / 180;
    const Quaternion q{0, 0, std::sin(a / 2), std::cos(a / 2)};
    for (size_t i = 0; i < placed.size(); i++)
        draw_mesh_now(meshes[i].get(), -1, Matrix4::trs({placed[i].px, placed[i].py, 0}, q, {scale, scale, 1}));
    gl_pop_matrix();
    set_active_target(nullptr);
    return read_back(rt, 0, 0, target, target, out);
}

// The persistent TextAsset in the game's data whose bytes are the source's, by size and SHA-256.
serialize::ObjectHandle find_source(const ManifestSource& src) {
    serialize::AssetDatabase& db = assets::db();
    for (serialize::SerializedFile* f : db.files()) {
        for (const serialize::ObjectInfo& o : f->objects()) {
            // m_Name, then m_Script's length and bytes: the object is a little bigger than its bytes.
            if (o.class_id != int32_t(ClassID::TextAsset) || o.size < src.size || o.size > src.size + 4096) continue;
            serialize::ObjectHandle h{f, &o};
            serialize::unity::TextAsset data;
            if (!db.load_into(h, serialize::unity::TextAsset::kFields, &data) || data.bytes.size() != src.size) continue;
            uint8_t d[32];
            sha256(data.bytes.data(), data.bytes.size(), d);
            if (std::memcmp(d, src.sha256, 32) == 0) return h;
        }
    }
    return {};
}

struct Variant {
    const char* name;
    bool hflip, vflip, shift;
    float scale, degrees;
    int filter;  // Texture.filterMode: 0 point, 1 bilinear
};

// All eight flips and shifts at 1:1, then scaled and rotated ones (samples fall anywhere in a texel,
// and next to a frame's edges), with point and with bilinear filtering. Every one must be identical.
const Variant kVariants[] = {
    {"1:1", false, false, false, 1, 0, 0},
    {"1:1 h", true, false, false, 1, 0, 0},
    {"1:1 v", false, true, false, 1, 0, 0},
    {"1:1 hv", true, true, false, 1, 0, 0},
    {"1:1 -1", false, false, true, 1, 0, 0},
    {"1:1 h -1", true, false, true, 1, 0, 0},
    {"1:1 v -1", false, true, true, 1, 0, 0},
    {"1:1 hv -1", true, true, true, 1, 0, 0},
    {"x1.37", false, false, false, 1.37f, 0, 0},
    {"x1.37 h -1", true, false, true, 1.37f, 0, 0},
    {"x0.61 30deg", false, false, false, 0.61f, 30, 0},
    {"x1.5 -17deg v -1", false, true, true, 1.5f, -17, 0},
    {"bilinear 1:1", false, false, false, 1, 0, 1},
    {"bilinear x1.37 h -1", true, false, true, 1.37f, 0, 1},
    {"bilinear x0.61 30deg", false, false, false, 0.61f, 30, 1},
    {"bilinear x1.5 -17deg v -1", false, true, true, 1.5f, -17, 1},
};

}  // namespace

std::vector<CheckResult> check_draws(int source_limit, int target, const std::string& shader_name) {
    std::vector<CheckResult> results;
    const Manifest& man = manifest();
    const int sources = std::min(int(man.sources.size()), source_limit > 0 ? source_limit : int(man.sources.size()));
    auto fail_all = [&](int k, const std::string& why) {
        CheckResult r;
        r.source = k;
        r.variant = "-";
        r.failed = true;
        r.why = why;
        results.push_back(r);
    };
    if (sources == 0) {
        fail_all(-1, "the manifest has no sources");
        return results;
    }
    const std::string sname = shader_name.empty() ? "Hidden/BlitCopy" : shader_name;
    Shader* shader = find_shader(sname);
    if (!shader || !shader->data) {
        for (int k = 0; k < sources; k++) fail_all(k, "no shader " + sname);
        return results;
    }
    // Everything made here is owned here, and goes when the check ends.
    std::unique_ptr<RenderTexture> rt(new RenderTexture());
    rt->width = rt->height = target;
    rt->color_format = fmt::R8G8B8A8_UNorm;
    rt->depth_format = fmt::None;
    if (!rt->create()) {
        for (int k = 0; k < sources; k++) fail_all(k, "no " + std::to_string(target) + " square target");
        return results;
    }
    std::unique_ptr<Material> mat_a(new Material()), mat_b(new Material());
    mat_a->shader = mat_b->shader = shader;
    mat_a->apply_shader_defaults();
    mat_b->apply_shader_defaults();
    const int32_t main_tex = property_id("_MainTex");
    std::vector<std::unique_ptr<Mesh>> meshes;
    std::vector<uint8_t> img_a, img_b;
    const char* png_dir = std::getenv("RADICAL_TEXTURE_PACK_CHECK_PNG");
    const bool rgba4444 = pages_rgba4444();
    for (int k = 0; k < sources; k++) {
        const ManifestSource& src = man.sources[size_t(k)];
        serialize::ObjectHandle h = find_source(src);
        auto* text = h ? dynamic_cast<TextAsset*>(assets::load(h)) : nullptr;
        if (!text) {
            fail_all(k, "no TextAsset in the game's data has its bytes (" + std::to_string(src.size) + " bytes, SHA-256 " +
                            hex(src.sha256, 32).substr(0, 16) + "...)");
            continue;
        }
        std::vector<uint8_t> lazy_buf;
        const size_t nbytes = text->byte_size();
        const uint8_t* bytes = nullptr;
        if (text->is_lazy()) {
            lazy_buf.resize(nbytes);
            if (!text->read_bytes(lazy_buf.data(), nbytes)) {
                fail_all(k, "failed to read lazy TextAsset '" + text->name + "'");
                continue;
            }
            bytes = lazy_buf.data();
        } else {
            bytes = reinterpret_cast<const uint8_t*>(text->bytes.data());
        }
        // From format 6 the engine identifies a source by its XXH3-128, not its SHA-256: the bytes
        // the SHA-256 found must have the manifest's XXH3-128 too, or the game would decode them.
        if (man.sources_by_xxh3()) {
            uint8_t x[16];
            xxh3_128(bytes, nbytes, x);
            if (std::memcmp(x, src.xxh3, 16) != 0) {
                fail_all(k, "its bytes have the manifest's SHA-256 but XXH3-128 " + hex(x, 16) + ", not the manifest's " +
                                hex(src.xxh3, 16));
                continue;
            }
        }
        std::unique_ptr<Texture2D> tex_a(new Texture2D()), tex_b(new Texture2D());
        tex_a->mip_count = tex_b->mip_count = 1;
        bool ok_a = tex_a->load_image(bytes, nbytes, false);
        // RGBA 4444 pages hold each channel rounded to 4 bits, to nearest: the source is drawn
        // rounded the same way, so both draws blend the same texels.
        if (ok_a && rgba4444) {
#ifdef __vita__
            // On the Vita the source itself is uploaded as RGBA 4444 too (GXM U4U4U4U4_ABGR, the pages' layout).
            std::vector<uint8_t> packed(tex_a->pixels.size() / 2);
            gfx::gxm::pack_rgba4444(tex_a->pixels.data(), tex_a->pixels.size() / 4, reinterpret_cast<uint16_t*>(packed.data()));
            tex_a->pixels = std::move(packed);
            tex_a->pixel_format = gfx::Format::RGBA4;
#else
            for (uint8_t& c : tex_a->pixels) c = uint8_t((c * 15 + 127) / 255 * 17);
#endif
        }
        if (ok_a) tex_a->apply(false, true);
        bool ok_b = adopt(tex_b.get(), bytes, nbytes, true);
        if (!ok_a || !ok_b) {
            fail_all(k, ok_a ? "its bytes don't make a stand-in" : "its bytes don't decode");
            continue;
        }
        mat_a->props.set_texture(main_tex, tex_a.get());
        mat_b->props.set_texture(main_tex, tex_b.get());
        const int n = int(src.frames.size());
        for (const Variant& v : kVariants) {
            for (Texture2D* t : {tex_a.get(), tex_b.get()}) {
                t->filter = v.filter;
                t->wrap_u = t->wrap_v = 0;  // Repeat, as LoadImage leaves it
            }
            CheckResult res;
            res.source = k;
            res.variant = v.name;
            res.frames = n;
            // Every frame as rects that fit the target with room to spare: whole, or in tiles.
            const float grow = v.scale * (v.degrees != 0 ? 1.4143f : 1.0f);
            const int piece = std::max(1, int(std::floor((target - 8) / grow)));
            std::vector<Placed> rects;
            for (int i = 0; i < n; i++) {
                const ManifestFrame& f = src.frames[size_t(i)];
                res.tiles += f.w > piece || f.h > piece;
                for (int ty = 0; ty < f.h; ty += piece)
                    for (int tx = 0; tx < f.w; tx += piece)
                        rects.push_back({f.x + tx, f.y + ty, std::min(piece, f.w - tx), std::min(piece, f.h - ty), 0, 0});
            }
            const float rad = v.degrees * 3.14159265f / 180;
            size_t next = 0;
            while (next < rects.size() && !res.failed) {
                // Shelves of quads, 2 pixels apart, scaled; rotated ones get a cell their diagonal fits.
                std::vector<Placed> placed;
                float x = 2, y = 2, shelf = 0;
                for (; next < rects.size(); next++) {
                    const Placed& r = rects[next];
                    float w = r.w * v.scale, hh = r.h * v.scale;
                    float cw = w, ch = hh, ox = 0, oy = 0;
                    if (v.degrees != 0) {
                        float d = std::ceil(std::sqrt(w * w + hh * hh));
                        cw = ch = d;
                        ox = d / 2 - (w / 2 * std::cos(rad) - hh / 2 * std::sin(rad));
                        oy = d / 2 - (w / 2 * std::sin(rad) + hh / 2 * std::cos(rad));
                    }
                    if (x + cw + 2 > target) {
                        x = 2;
                        y += shelf + 2;
                        shelf = 0;
                    }
                    if (y + ch + 2 > target) break;
                    Placed p = r;
                    p.px = std::floor(x + ox);
                    p.py = std::floor(y + oy);
                    placed.push_back(p);
                    x += std::ceil(cw) + 2;
                    shelf = std::max(shelf, std::ceil(ch));
                }
                if (placed.empty()) {
                    res.failed = true;
                    res.why = "a rect doesn't fit the target";
                    break;
                }
                while (meshes.size() < placed.size()) meshes.emplace_back(new Mesh());
                for (size_t i = 0; i < placed.size(); i++)
                    set_quad(meshes[i].get(), placed[i], src.width, src.height, v.hflip, v.vflip, v.shift);
                const Snapshot before = snapshot();
                const bool drawn_b = draw(rt.get(), target, mat_b.get(), placed, meshes, v.scale, v.degrees, img_b);
                const Snapshot after = snapshot();
                if (!drawn_b || !draw(rt.get(), target, mat_a.get(), placed, meshes, v.scale, v.degrees, img_a)) {
                    res.failed = true;
                    res.why = "a draw or its read-back failed";
                    break;
                }
                res.draws += int(placed.size());
                res.redirected += int(after.outcomes[int(Outcome::Redirected)] - before.outcomes[int(Outcome::Redirected)]);
                if (png_dir && res.pixels_drawn == 0) {
                    std::string base = std::string(png_dir) + "/texture-pack-check-s" + std::to_string(k) + "-";
                    for (const char* c = v.name; *c; c++) base += std::isalnum(uint8_t(*c)) ? *c : '_';
                    image::write_png(base + "-source.png", img_a.data(), target, target);
                    image::write_png(base + "-page.png", img_b.data(), target, target);
                }
                for (size_t i = 0; i < img_a.size(); i += 4) {
                    res.pixels_drawn += (img_a[i] | img_a[i + 1] | img_a[i + 2] | img_a[i + 3]) != 0;
                    if (std::memcmp(&img_a[i], &img_b[i], 4) != 0) {
                        res.pixels_differing++;
                        int worst = 0;
                        for (int c = 0; c < 4; c++) worst = std::max(worst, std::abs(int(img_a[i + c]) - int(img_b[i + c])));
                        res.max_channel_difference = std::max(res.max_channel_difference, worst);
                    }
                }
            }
            // Every draw from the stand-in must have gone to a page: otherwise this compared the
            // source with itself, or with a fallback.
            if (!res.failed && res.redirected != res.draws) {
                res.failed = true;
                res.why = std::to_string(res.draws - res.redirected) + " of " + std::to_string(res.draws) +
                          " draws didn't go to a page (is the shader's pass declared kSamplesUV0?)";
            }
            if (!res.failed && !is_stand_in(tex_b.get())) {
                res.failed = true;
                res.why = "the stand-in decoded its source";
            }
            results.push_back(res);
            if (!is_stand_in(tex_b.get())) break;  // nothing more to check against
        }
        RLOG("texture-pack", "check: source %d, %d frames, %zu variants done", k, n, sizeof kVariants / sizeof kVariants[0]);
        mat_a->props.set_texture(main_tex, nullptr);
        mat_b->props.set_texture(main_tex, nullptr);
    }
    return results;
}

}  // namespace radical::render::texture_pack
