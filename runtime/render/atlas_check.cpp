// The repacked atlases' draw check (atlas.h, `radical --probe atlas`): every rect of every pack is
// drawn as the game draws a frame, once from the pack decoded as the game decodes it and once from
// its stand-in (so from its page), through the renderer and the device, and the two images compared.
// RADICAL_ATLAS_CHECK_PNG=<folder> also writes each variant's first target, both ways.
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "assets/asset_objects.h"
#include "assets/assets.h"
#include "core/log.h"
#include "render/atlas.h"
#include "render/formats.h"
#include "render/image.h"
#include "render/material.h"
#include "render/matrix.h"
#include "render/objects.h"
#include "render/renderer.h"
#ifdef __vita__
#include "gfx/gxm/gxm.h"
#endif

namespace radical::render::atlas {

namespace {


struct Placed {
    int rect;
    float x, y;  // where the quad's corner goes, in target pixels
};

// A quad mesh as BitmapData.CreateMultiMeshFrames bakes it: corners (0,0) (0,h) (w,0) (w,h), UVs the
// rect's in the pack, flipped and shifted by -1 for the variants.
void set_quad(Mesh* m, const AtlasRect& r, int pack_w, int pack_h, bool hflip, bool vflip, bool shift) {
    const float w = float(r.w), h = float(r.h);
    const float pos[12] = {0, 0, 0, 0, h, 0, w, 0, 0, w, h, 0};
    const double s = shift ? 1.0 : 0.0;
    float u0 = float(double(r.x) / pack_w - s), u1 = float(double(r.x + r.w) / pack_w - s);
    float v0 = float(double(r.y) / pack_h - s), v1 = float(double(r.y + r.h) / pack_h - s);
    if (hflip) std::swap(u0, u1);
    if (vflip) std::swap(v0, v1);
    const float uv[8] = {u0, v0, u0, v1, u1, v0, u1, v1};
    const uint32_t idx[6] = {0, 1, 2, 2, 1, 3};
    m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 4, true);
    m->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(uv), 4, false);
    m->set_indices(0, 0, idx, 6, true, 0);
}

// Draws the placed quads with `mat` into `rt` and reads it back.
bool draw(RenderTexture* rt, int target, Material* mat, const std::vector<Placed>& placed, const std::vector<Mesh*>& meshes,
          float scale, float degrees, std::vector<uint8_t>& out) {
    set_active_target(rt);
    gl_clear(true, true, Color{0, 0, 0, 0}, 0.0f);
    gl_push_matrix();
    gl_load_pixel_matrix(0, float(target), 0, float(target));
    if (!set_pass(mat, 0)) return false;
    const float a = degrees * 3.14159265f / 180;
    const Quaternion q{0, 0, std::sin(a / 2), std::cos(a / 2)};
    for (size_t i = 0; i < placed.size(); i++)
        draw_mesh_now(meshes[i], -1, Matrix4::trs({placed[i].x, placed[i].y, 0}, q, {scale, scale, 1}));
    gl_pop_matrix();
    set_active_target(nullptr);
    return read_back(rt, 0, 0, target, target, out);
}

}  // namespace

std::vector<CheckResult> check_draws(int pack_limit, int target) {
    std::vector<CheckResult> results;
    Shader* shader = find_shader("Unlit/NormalShader");
    if (!shader || !shader->data) {
        RERROR("atlas", "check: no Unlit/NormalShader");
        return results;
    }
    auto* rt = new RenderTexture();
    rt->width = rt->height = target;
    rt->color_format = fmt::R8G8B8A8_UNorm;
    rt->depth_format = fmt::None;
    if (!rt->create()) {
        RERROR("atlas", "check: no %dx%d target", target, target);
        delete rt;
        return results;
    }
    auto* mat_a = new Material();
    auto* mat_b = new Material();
    mat_a->shader = mat_b->shader = shader;
    mat_a->apply_shader_defaults();
    mat_b->apply_shader_defaults();
    const int32_t main_tex = property_id("_MainTex");
    std::vector<Mesh*> meshes;
    std::vector<uint8_t> img_a, img_b;
    struct Variant {
        const char* name;
        bool hflip, vflip, shift;
        float scale, degrees;
    };
    // All eight flips and shifts at 1:1, then two of them scaled and rotated (texel edges fall anywhere).
    const Variant variants[] = {
        {"1:1", false, false, false, 1, 0},           {"1:1 h", true, false, false, 1, 0},
        {"1:1 v", false, true, false, 1, 0},          {"1:1 hv", true, true, false, 1, 0},
        {"1:1 -1", false, false, true, 1, 0},         {"1:1 h -1", true, false, true, 1, 0},
        {"1:1 v -1", false, true, true, 1, 0},        {"1:1 hv -1", true, true, true, 1, 0},
        {"x1.37", false, false, false, 1.37f, 0},     {"x1.37 h -1", true, false, true, 1.37f, 0},
        {"x0.61 30deg", false, false, false, 0.61f, 30}, {"x1.5 -17deg v -1", false, true, true, 1.5f, -17},
    };
    const char* png_dir = std::getenv("RADICAL_ATLAS_CHECK_PNG");
    const bool rgba4444 = pages_rgba4444();
    const int packs = std::min(pack_count(), pack_limit > 0 ? pack_limit : pack_count());
    for (int k = 0; k < packs; k++) {
        char path[64];
        std::snprintf(path, sizeof path, "texturepack/texturepack%d", k);
        std::vector<serialize::ObjectHandle> found = assets::db().find_resources(path);
        auto* text = found.empty() ? nullptr : dynamic_cast<TextAsset*>(assets::load(found[0]));
        if (!text) {
            RERROR("atlas", "check: no TextAsset %s", path);
            continue;
        }
        const auto* bytes = reinterpret_cast<const uint8_t*>(text->bytes.data());
        auto* tex_a = new Texture2D();
        auto* tex_b = new Texture2D();
        bool ok_a = tex_a->load_image(bytes, text->bytes.size(), false);
        // RGBA 4444 pages hold each channel rounded to 4 bits (tools/vita-pack/pack.py): the pack is
        // drawn rounded the same way, so the two draws blend the same texels.
        if (ok_a && rgba4444) {
#ifdef __vita__
            // On the Vita the pack itself is uploaded as RGBA 4444 too (GXM U4U4U4U4_ABGR, the pages' layout).
            std::vector<uint8_t> packed(tex_a->pixels.size() / 2);
            gfx::gxm::pack_rgba4444(tex_a->pixels.data(), tex_a->pixels.size() / 4, reinterpret_cast<uint16_t*>(packed.data()));
            tex_a->pixels = std::move(packed);
            tex_a->pixel_format = gfx::Format::RGBA4;
#else
            for (uint8_t& c : tex_a->pixels) c = uint8_t((c * 15 + 127) / 255 * 17);
#endif
        }
        if (ok_a) tex_a->apply(false, true);
        bool ok_b = adopt(tex_b, bytes, text->bytes.size(), true);
        for (Texture2D* t : {tex_a, tex_b}) {
            t->filter = 0;  // as BitmapData.loadTexturePacks: point; Repeat by default
            t->wrap_u = t->wrap_v = 0;
        }
        if (!ok_a || !ok_b) {
            RERROR("atlas", "check: pack %d: %s", k, ok_a ? "not one of the manifest's packs" : "its PNG does not decode");
            delete tex_a;
            delete tex_b;
            continue;
        }
        mat_a->props.set_texture(main_tex, tex_a);
        mat_b->props.set_texture(main_tex, tex_b);
        const int n = rect_count(k);
        for (const Variant& v : variants) {
            CheckResult res;
            res.pack = k;
            res.variant = v.name;
            int next = 0;
            while (next < n) {
                // Shelves of quads, 2 pixels apart, scaled; rotated ones get a cell their diagonal fits.
                std::vector<Placed> placed;
                float x = 2, y = 2, shelf = 0;
                for (; next < n; next++) {
                    AtlasRect r = rect(k, next);
                    float w = r.w * v.scale, h = r.h * v.scale;
                    float cw = w, ch = h, ox = 0, oy = 0;
                    if (v.degrees != 0) {
                        float d = std::ceil(std::sqrt(w * w + h * h));
                        cw = ch = d;
                        ox = d / 2 - (w / 2 * std::cos(v.degrees * 3.14159265f / 180) - h / 2 * std::sin(v.degrees * 3.14159265f / 180));
                        oy = d / 2 - (w / 2 * std::sin(v.degrees * 3.14159265f / 180) + h / 2 * std::cos(v.degrees * 3.14159265f / 180));
                    }
                    if (cw + 4 > target || ch + 4 > target) {
                        res.skipped++;
                        continue;
                    }
                    if (x + cw + 2 > target) {
                        x = 2;
                        y += shelf + 2;
                        shelf = 0;
                    }
                    if (y + ch + 2 > target) break;
                    placed.push_back({next, std::floor(x + ox), std::floor(y + oy)});
                    x += std::ceil(cw) + 2;
                    shelf = std::max(shelf, std::ceil(ch));
                }
                while (meshes.size() < placed.size()) meshes.push_back(new Mesh());
                for (size_t i = 0; i < placed.size(); i++)
                    set_quad(meshes[i], rect(k, placed[i].rect), pack_size(k), pack_size(k), v.hflip, v.vflip, v.shift);
                if (!draw(rt, target, mat_a, placed, meshes, v.scale, v.degrees, img_a) ||
                    !draw(rt, target, mat_b, placed, meshes, v.scale, v.degrees, img_b)) {
                    res.failed = true;
                    break;
                }
                if (png_dir && res.rects == 0) {  // the first target of each variant, both ways
                    std::string base = std::string(png_dir) + "/atlas-check-p" + std::to_string(k) + "-";
                    for (const char* c = v.name; *c; c++) base += std::isalnum(uint8_t(*c)) ? *c : '_';
                    image::write_png(base + "-pack.png", img_a.data(), target, target);
                    image::write_png(base + "-page.png", img_b.data(), target, target);
                }
                res.rects += int(placed.size());
                for (size_t i = 0; i < img_a.size(); i += 4) {
                    bool drawn = img_a[i] | img_a[i + 1] | img_a[i + 2] | img_a[i + 3];
                    res.pixels_drawn += drawn;
                    if (std::memcmp(&img_a[i], &img_b[i], 4) != 0) {
                        res.pixels_differing++;
                        int worst = 0;
                        for (int c = 0; c < 4; c++) worst = std::max(worst, std::abs(int(img_a[i + c]) - int(img_b[i + c])));
                        res.max_channel_difference = std::max(res.max_channel_difference, worst);
                    }
                }
            }
            results.push_back(res);
        }
        mat_a->props.set_texture(main_tex, nullptr);
        mat_b->props.set_texture(main_tex, nullptr);
        delete tex_a;  // 64 MiB of device memory each
        delete tex_b;
    }
    for (Mesh* m : meshes) delete m;
    delete mat_a;
    delete mat_b;
    delete rt;
    return results;
}

}  // namespace radical::render::atlas
