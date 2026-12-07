// Texture2D and RenderTexture: native objects, their device textures, loading from data.
#include <algorithm>
#include <cstring>
#include <unordered_set>

#include "assets/assets.h"
#include "core/log.h"
#include "player/player.h"
#include "render/bc_decode.h"
#include "render/formats.h"
#include "render/image.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/sprite.h"
#include "render/texture_pack.h"
#include "render/texture_subst.h"
#include "render/ui.h"
#include "scripting/managed.h"

namespace radical::render {

const RenderClasses& render_classes() {
    static RenderClasses c;
    static bool done = false;
    if (!done && managed::classes.object) {
        done = true;
        c.texture2d = managed::find_class("UnityEngine", "Texture2D");
        c.render_texture = managed::find_class("UnityEngine", "RenderTexture");
        c.mesh = managed::find_class("UnityEngine", "Mesh");
        c.shader = managed::find_class("UnityEngine", "Shader");
        c.material = managed::find_class("UnityEngine", "Material");
        c.sprite = managed::find_class("UnityEngine", "Sprite");
        c.sprite_renderer = managed::find_class("UnityEngine", "SpriteRenderer");
        c.mesh_renderer = managed::find_class("UnityEngine", "MeshRenderer");
        c.mesh_filter = managed::find_class("UnityEngine", "MeshFilter");
        c.canvas = managed::find_class("UnityEngine", "Canvas");
        c.canvas_renderer = managed::find_class("UnityEngine", "CanvasRenderer");
        c.canvas_group = managed::find_class("UnityEngine", "CanvasGroup");
        c.sprite_mask = managed::find_class("UnityEngine", "SpriteMask");
    }
    return c;
}

gfx::Sampler Texture::sampler() const {
    gfx::Sampler s;
    s.filter = filter == 0 ? gfx::Filter::Point : filter == 1 ? gfx::Filter::Bilinear : gfx::Filter::Trilinear;
    s.wrap_u = gfx::Wrap(std::clamp(wrap_u, 0, 3));
    s.wrap_v = gfx::Wrap(std::clamp(wrap_v, 0, 3));
    s.aniso = uint8_t(std::clamp(aniso, 1, 16));
    if (mip_count <= 1 && s.filter == gfx::Filter::Trilinear) s.filter = gfx::Filter::Bilinear;
    return s;
}

namespace {
// white_texture()/black_texture(), created on first use; forget_texture() clears them when they retire (scene
// unload or UnloadUnusedAssets), so the next call makes new ones instead of returning a dangling pointer.
Texture2D* g_white_texture = nullptr;
Texture2D* g_black_texture = nullptr;
}  // namespace

void forget_texture(Texture* t) {
    if (t && t == g_white_texture) g_white_texture = nullptr;
    if (t && t == g_black_texture) g_black_texture = nullptr;
    for (Object* o : objects_of_class_raw(ClassID::Material)) static_cast<Material*>(o)->props.forget_texture(t);
    for (Object* o : objects_of_class_raw(ClassID::Camera)) {
        auto* cam = static_cast<Camera*>(o);
        if (cam->target_texture == t) cam->target_texture = nullptr;
    }
    global_properties().forget_texture(t);
    forget_texture_in_property_blocks(t);
    forget_texture_in_renderer(t);
    forget_texture_in_ui(t);
    forget_texture_in_sprites(t);
}

void forget_material(Material* m) {
    if (!m) return;
    forget_material_in_ui(m);
    forget_material_in_sprites(m);
}

void forget_mesh(Mesh* m) {
    if (!m) return;
    forget_mesh_in_ui(m);
    forget_mesh_in_sprites(m);
}

void forget_camera_in_render(Camera* c) {
    if (!c) return;
    forget_camera_in_ui(c);
}

Texture2D* white_texture() {
    Texture2D*& tex = g_white_texture;
    if (!tex) {
        tex = new Texture2D();
        tex->name = "UnityWhite";
        tex->managed_class = render_classes().texture2d;
        tex->hide_flags = 61;
        tex->reinitialize(4, 4, false, 0xffffffffu);
        tex->readable = false;
    }
    return tex;
}

Texture2D* black_texture() {
    Texture2D*& tex = g_black_texture;
    if (!tex) {
        tex = new Texture2D();
        tex->name = "UnityBlack";
        tex->managed_class = render_classes().texture2d;
        tex->hide_flags = 61;
        tex->reinitialize(4, 4, false, 0xff000000u);
        tex->readable = false;
    }
    return tex;
}

namespace {

int mip_levels(int w, int h) {
    int n = 1;
    while (w > 1 || h > 1) {
        w = std::max(1, w / 2);
        h = std::max(1, h / 2);
        n++;
    }
    return n;
}

}  // namespace

// --- Texture2D ---------------------------------------------------------------------------

void Texture2D::on_retire() {
    if (pack_source >= 0) {
        texture_pack::stand_in_gone(this);
        pack_source = -1;
    }
    forget_texture(this);
}

Texture2D::~Texture2D() {
    begin_destroy();
    if (!retired_) {
        if (pack_source >= 0) texture_pack::stand_in_gone(this);
        forget_texture(this);
    }
}

void Texture2D::reinitialize(int w, int h, bool mips, uint32_t fill) {
    if (pack_source >= 0) texture_pack::stand_in_gone(this);
    pack_source = -1;
    stored_width = stored_height = stored_mips = 0;
    source_loaded = true;  // the asset's own contents are gone: a pending lazy load mustn't bring them back
    width = std::max(1, w);
    height = std::max(1, h);
    mip_count = mips ? mip_levels(width, height) : 1;
    pixels.assign(size_t(width) * height * 4, 0);
    for (size_t i = 0; i < pixels.size(); i += 4) std::memcpy(&pixels[i], &fill, 4);
    pixel_format = gfx::Format::RGBA8;
    pixels_have_mips = false;
    pixels_level = 0;
    tex.reset();
    dirty = true;
}

bool Texture2D::load_image(const uint8_t* data, size_t size, bool mark_non_readable) {
    int w = 0, h = 0;
    std::vector<uint8_t> decoded;
    // Unity's rows run bottom first; image files top first. A failed decode leaves the texture
    // as it was, a texture pack's stand-in included.
    if (!image::decode(data, size, decoded, w, h, true)) return false;
    if (pack_source >= 0) texture_pack::stand_in_gone(this);
    pack_source = -1;
    set_loaded_image(w, h, std::move(decoded));
    if (mark_non_readable) apply(true, true);
    return true;
}

void Texture2D::set_loaded_image(int w, int h, std::vector<uint8_t> rgba) {
    const bool mips = mip_count > 1;
    width = w;
    height = h;
    mip_count = mips ? mip_levels(w, h) : 1;
    pixels = std::move(rgba);
    pixel_format = gfx::Format::RGBA8;
    pixels_have_mips = false;
    pixels_level = 0;
    stored_width = stored_height = stored_mips = 0;
    source_loaded = true;  // as reinitialize()
    texture_format = fmt::tex::RGBA32;
    graphics_format = fmt::R8G8B8A8_UNorm;
    tex.reset();
    dirty = true;
    readable = true;
}

void Texture2D::apply(bool update_mips, bool make_non_readable) {
    if (pack_source >= 0) {  // a texture pack's stand-in has no pixels to upload (render/texture_pack.h)
        if (make_non_readable) readable = false;
        return;
    }
    dirty = true;
    gpu();
    if (make_non_readable) {
        readable = false;
        if (tex) std::vector<uint8_t>().swap(pixels);
    }
}

namespace {

// Ensures a SerializedFile's object table is loaded for a deferred lookup (e.g. a Texture2D
// embedded in a level* scene file whose table was released after load_scene()) and releases it
// again on scope exit if it was released on entry.
struct ScopedObjectTable {
    serialize::AssetDatabase& db;
    serialize::SerializedFile* file = nullptr;
    bool release_on_exit = false;

    ScopedObjectTable(serialize::AssetDatabase& d, serialize::SerializedFile* f) : db(d), file(f) {
        if (file && file->object_table_released() && file->ensure_object_table()) release_on_exit = true;
    }
    ~ScopedObjectTable() {
        if (release_on_exit) db.release_object_table(file);
    }
};

}  // namespace

void Texture2D::load_source() {
    if (source_loaded || !source) return;
    source_loaded = true;
    serialize::AssetDatabase& db = assets::db();
    ScopedObjectTable table(db, source.file);
    serialize::ObjectHandle h = db.find(source.file, source.path_id);
    serialize::unity::Texture2D t;
    if (!db.load(h, t)) return;
    // A port's substitution pack lists it: its stored texels (render/texture_subst.h). One it lists but can't serve
    // falls through to the asset's own data. The reader is for the check of its own texels, on data the pack isn't
    // bound to.
    auto own = [&](std::vector<uint8_t>& out) {
        return !t.stream_data.empty() ? db.read_stream(t.stream_data, out)
                                      : t.image_data.size && db.read_blob(source.file, t.image_data, out);
    };
    if (texture_subst::load(*this, source.file->name(), source.path_id, t, own) == texture_subst::Load::Loaded)
        return;
    // A non-readable texture over the device's size limit is read from the first of its mips that fits: the larger
    // ones are never uploaded, and nothing on the CPU reads them. A readable one keeps its whole chain (GetPixels).
    const int mips = std::max(1, t.mip_count);
    int skip = 0;
    uint64_t skip_bytes = 0;
    if (gfx::Device* dev = device(); dev && !readable) {
        skip = std::min(fmt::fit_level(t.width, t.height, dev->max_texture_side()), mips - 1);
        skip_bytes = skip ? fmt::mip_offset(t.texture_format, t.width, t.height, skip) : 0;
        if (!skip_bytes) skip = 0;  // a chain that can't be entered part way (crunched) is read whole
    }
    std::vector<uint8_t> raw;
    bool ok = false;
    if (!t.stream_data.empty()) ok = db.read_stream(t.stream_data, skip_bytes, raw);
    else if (t.image_data.size) ok = db.read_blob(source.file, t.image_data, skip_bytes, raw);
    if (!ok) {
        RWARN("texture", "%s: no pixel data", name.c_str());
        return;
    }
    gfx::Format f;
    std::vector<uint8_t> out;
    if (!fmt::decode(t.texture_format, std::max(1, t.width >> skip), std::max(1, t.height >> skip), mips - skip,
                     std::move(raw), f, out)) {
        RWARN("texture", "%s: TextureFormat %d not decoded; drawn magenta", name.c_str(), t.texture_format);
        reinitialize(t.width, t.height, false, 0xffff00ffu);
        return;
    }
    if (skip)
        RLOG("texture", "%s: %dx%d is over the device's size limit; read from mip %d (%dx%d)", name.c_str(), t.width,
             t.height, skip, std::max(1, t.width >> skip), std::max(1, t.height >> skip));
    pixels = std::move(out);
    pixel_format = f;
    pixels_have_mips = true;
    pixels_level = skip;
    dirty = true;
}

bool Texture2D::is_readable() {
    if (readable && source && !source_loaded) {
        serialize::AssetDatabase& db = assets::db();
        ScopedObjectTable table(db, source.file);
        serialize::ObjectHandle h = db.find(source.file, source.path_id);
        serialize::unity::Texture2D t;
        if (db.load(h, t) && texture_subst::approved_readable(source.file->name(), source.path_id, t))
            load_source();
    }
    return readable;
}

bool Texture2D::read_rgba8(int x, int y, int w, int h, std::vector<uint8_t>& out) {
    if (source && !source_loaded) load_source();
    if (!readable || stored_width > 0 || pixels_level != 0 || w <= 0 || h <= 0 || x < 0 || y < 0 || x + w > width ||
        y + h > height)
        return false;
    const size_t level0 = size_t(width) * size_t(height);
    const uint8_t* src = nullptr;
    std::vector<uint8_t> decoded;
    if (pixel_format == gfx::Format::RGBA8 && pixels.size() >= level0 * 4) {
        src = pixels.data();
    } else if (bc::decodable(pixel_format) &&
               bc::decode(pixel_format, width, height, pixels.data(), pixels.size(), decoded) &&
               decoded.size() >= level0 * 4) {
        src = decoded.data();  // only the first mip's blocks are read
    } else {
        return false;
    }
    out.resize(size_t(w) * size_t(h) * 4);
    for (int row = 0; row < h; row++)
        std::memcpy(&out[size_t(row) * size_t(w) * 4], src + (size_t(y + row) * size_t(width) + size_t(x)) * 4,
                    size_t(w) * 4);
    return true;
}

bool Texture2D::cpu_rgba8() {
    const size_t want = size_t(width) * size_t(height) * 4;
    if (!stored_width && pixels.size() == want && pixel_format == gfx::Format::RGBA8) return false;
    stored_width = stored_height = stored_mips = 0;
    pixels.assign(want, 0);
    pixel_format = gfx::Format::RGBA8;
    pixels_level = 0;
    return true;
}

void Texture2D::sampled_size(int& w, int& h) const {
    // Substituted texels: their stored size (texture_subst.h), from the pack's manifest before they are read, so the
    // first draw's _TexelSize is right too.
    if (stored_width > 0) {
        w = stored_width;
        h = stored_height;
        return;
    }
    if (source && !source_loaded && texture_subst::stored_size(source.file->name(), source.path_id, w, h)) {
        if (!readable) return;
        // A readable asset is substituted only when the pack approves it (texture_subst.h).
        serialize::AssetDatabase& db = assets::db();
        ScopedObjectTable table(db, source.file);
        serialize::ObjectHandle h = db.find(source.file, source.path_id);
        serialize::unity::Texture2D t;
        if (db.load(h, t) && texture_subst::approved_readable(source.file->name(), source.path_id, t))
            return;
    }
    // A texture pack's stand-in keeps the original's (texture_pack.h); anything else is uploaded from the first mip
    // that fits the device (gpu()).
    gfx::Device* dev = pack_source >= 0 ? nullptr : device();
    const int level = dev ? fmt::fit_level(width, height, dev->max_texture_side()) : 0;
    w = std::max(1, width >> level);
    h = std::max(1, height >> level);
}

gfx::Texture* Texture2D::gpu() {
    if (pack_source >= 0) texture_pack::materialize(this);
    if (source && !source_loaded) load_source();
    if (!dirty) return tex.get();
    // `dirty` stays set until the pixels are on the device: with no device, or no memory for the
    // texture now, a use in a later frame tries again.
    gfx::Device* dev = device();
    if (!dev || upload_failed_frame == player::state.frame_count) return tex.get();
    if (pixels.empty()) {
        dirty = false;  // nothing to upload
        return tex.get();
    }
    if (stored_width > 0) return upload_stored(dev);
    // What goes to the device, checked against its limits before anything is allocated: `pixels` hold mip
    // `pixels_level` onward. A texture over the device's largest side starts at the first mip that fits, taken from
    // the data's own mips when it has them; a block format the device can't sample at that size (GXM: BC7, or sides
    // that aren't powers of two) is decoded to RGBA8 on the CPU, mip `level` only (the device draws mip 0 of these
    // anyway), downscaled on the way when the data has no mip that small.
    const int max_side = std::max(1, dev->max_texture_side());
    const int level = std::max(pixels_level, fmt::fit_level(width, height, max_side));
    auto side = [](int s, int l) { return std::max(1, s >> l); };
    const uint8_t* src = pixels.data();  // mip `level` (or the first held one, when the data has no mip `level`)
    int src_level = pixels_level;
    int held = pixels_have_mips ? mip_count - pixels_level : 1;  // mips in `pixels`
    if (pixels_have_mips) {
        size_t pos = 0;
        while (src_level < level && src_level - pixels_level + 1 < held) {
            pos += gfx::image_size(pixel_format, side(width, src_level), side(height, src_level));
            src_level++;
        }
        if (pos > pixels.size()) pos = pixels.size();
        src = pixels.data() + pos;
        held -= src_level - pixels_level;
    }
    gfx::TextureDesc d;
    d.width = side(width, level);
    d.height = side(height, level);
    d.format = pixel_format;
    gfx::Format upload_format = pixel_format;
    bool upload_mips = pixels_have_mips && src_level == level;
    std::vector<uint8_t> decoded;
    bool was_decoded = false;
    if (src_level != level || !dev->texture_supported(d)) {
        const size_t n = gfx::image_size(pixel_format, side(width, src_level), side(height, src_level));
        const size_t have = size_t(pixels.data() + pixels.size() - src);
        if (bc::decodable(pixel_format) && have >= n &&
            bc::decode(pixel_format, side(width, src_level), side(height, src_level), src, n, decoded, level - src_level)) {
            RLOG("texture", "%s: %dx%d format %d drawn as %dx%d RGBA8, decoded on the CPU (%s)", name.c_str(), width,
                 height, int(pixel_format), d.width, d.height,
                 level ? "over the device's size limit" : "the device can't sample it");
            src = decoded.data();
            was_decoded = true;
            upload_format = d.format = gfx::Format::RGBA8;
            upload_mips = false;
            held = 1;
            if (!readable) {
                // Nothing else reads the block data: the decoded copy replaces it now, not after the upload.
                pixels = std::move(decoded);
                src = pixels.data();
                pixel_format = gfx::Format::RGBA8;
                pixels_have_mips = false;
                pixels_level = level;
                mip_count = 1;
            }
        } else if (src_level != level) {
            RERROR("texture", "%s: %dx%d is over the device's %d limit and has no mip that fits", name.c_str(), width,
                   height, max_side);
            dirty = false;  // it never will
            return tex.get();
        }
    }
    // Mips the data doesn't carry are generated, for uncompressed formats; a CPU decode has mip 0 only.
    const int levels = upload_mips ? held : !was_decoded && !gfx::is_block(upload_format) ? mip_count : 1;
    d.mips = std::max(1, levels);
    if (!tex || tex->desc.width != d.width || tex->desc.height != d.height || tex->desc.format != d.format ||
        tex->desc.mips != d.mips)
        tex = dev->create_texture(d, nullptr);
    if (!tex) {
        upload_failed_frame = player::state.frame_count;
        return nullptr;
    }
    dirty = false;
    if (upload_mips) {
        size_t pos = size_t(src - pixels.data());
        for (int m = 0; m < d.mips; m++) {
            size_t n = gfx::image_size(upload_format, side(width, level + m), side(height, level + m));
            if (pos + n > pixels.size()) break;
            dev->update_texture(tex.get(), m, pixels.data() + pos);
            pos += n;
        }
    } else {
        dev->update_texture(tex.get(), 0, src);
        if (d.mips > 1) dev->generate_mips(tex.get());
    }
    if (!readable) std::vector<uint8_t>().swap(pixels);
    return tex.get();
}

gfx::Texture* Texture2D::upload_stored(gfx::Device* dev) {
    // A substitution pack's texels (texture_subst.h): powers of two, at most 4096, in a format the device samples,
    // with their own mip chain, uploaded as they are. A device whose largest side is smaller starts at the first mip
    // that fits, if the chain has it.
    auto side = [](int s, int l) { return std::max(1, s >> l); };
    const int level = std::min(fmt::fit_level(stored_width, stored_height, std::max(1, dev->max_texture_side())),
                               std::max(0, stored_mips - 1));
    size_t pos = 0;
    for (int m = 0; m < level; m++) pos += gfx::image_size(pixel_format, side(stored_width, m), side(stored_height, m));
    gfx::TextureDesc d;
    d.width = side(stored_width, level);
    d.height = side(stored_height, level);
    d.format = pixel_format;
    d.mips = std::max(1, stored_mips - level);
    if (!dev->texture_supported(d) && bc::decodable(d.format)) {
        // A block size the device can't take (D3D11: sides that aren't multiples of 4): decoded to RGBA8 once.
        std::vector<uint8_t> rgba, level_rgba;
        for (int m = 0; m < d.mips; m++) {
            const size_t n = gfx::image_size(d.format, side(d.width, m), side(d.height, m));
            if (pos + n > pixels.size() || !bc::decode(d.format, side(d.width, m), side(d.height, m), pixels.data() + pos, n,
                                                       level_rgba))
                break;
            rgba.insert(rgba.end(), level_rgba.begin(), level_rgba.end());
            pos += n;
        }
        pixels = std::move(rgba);
        pixel_format = d.format = gfx::Format::RGBA8;
        pos = 0;
    }
    if (!dev->texture_supported(d)) {
        RERROR("texture", "%s: stored %dx%d format %d isn't a texture the device takes", name.c_str(), d.width, d.height,
               int(d.format));
        dirty = false;
        return tex.get();
    }
    if (!tex || tex->desc.width != d.width || tex->desc.height != d.height || tex->desc.format != d.format ||
        tex->desc.mips != d.mips)
        tex = dev->create_texture(d, nullptr);
    if (!tex) {
        upload_failed_frame = player::state.frame_count;
        return nullptr;
    }
    dirty = false;
    for (int m = 0; m < d.mips; m++) {
        const size_t n = gfx::image_size(d.format, side(d.width, m), side(d.height, m));
        if (pos + n > pixels.size()) break;
        dev->update_texture(tex.get(), m, pixels.data() + pos);
        pos += n;
    }
    // Nothing on the CPU reads these texels: they aren't the asset's pixels, and a substituted texture isn't readable
    // (a readable asset is substituted only when its port approved it, and is then created not readable).
    std::vector<uint8_t>().swap(pixels);
    return tex.get();
}

// --- RenderTexture -----------------------------------------------------------------------

void RenderTexture::on_retire() {
    forget_temporary(this);
    forget_texture(this);
    unbind_render_target(this);
}

RenderTexture::~RenderTexture() {
    begin_destroy();
    if (!retired_) {
        forget_temporary(this);
        forget_texture(this);
        unbind_render_target(this);
    }
}

namespace {
bool is_hdr_target_format(gfx::Format f) {
    switch (f) {
        case gfx::Format::R16F:
        case gfx::Format::RG16F:
        case gfx::Format::RGBA16F:
        case gfx::Format::RG11B10F:
        case gfx::Format::R32F:
        case gfx::Format::RG32F:
        case gfx::Format::RGBA32F:
            return true;
        default:
            return false;
    }
}
}  // namespace

bool RenderTexture::create() { return create_on(device()); }

bool RenderTexture::create_on(gfx::Device* dev) {
    released = false;
    if (!dev || width <= 0 || height <= 0) return false;
    int levels = use_mipmap ? std::max(1, mip_count < 1 ? mip_levels(width, height) : mip_count) : 1;
    bool want_color = color_format != fmt::None;
    bool want_depth = depth_format != fmt::None;
    gfx::Format cf = fmt::to_device(color_format), df = fmt::to_device(depth_format);
    if (want_color && is_hdr_target_format(cf)) {
        if (!dev->hdr_targets()) {
            // Backends without HDR render targets (sceGxm): draw as 8-bit UNorm without a format mismatch on later
            // create(). RG11B10F has no alpha channel (reads 1), so preserve opaque alpha with RGBX8 where supported.
            if (cf == gfx::Format::RG11B10F) {
                gfx::TextureDesc probe;
                probe.width = width;
                probe.height = height;
                probe.format = gfx::Format::RGBX8;
                probe.render_target = true;
                cf = dev->texture_supported(probe) ? gfx::Format::RGBX8 : gfx::Format::RGBA8;
            } else {
                cf = gfx::Format::RGBA8;
            }
        } else if (cf == gfx::Format::RG11B10F) {
            gfx::TextureDesc probe;
            probe.width = width;
            probe.height = height;
            probe.format = cf;
            probe.render_target = true;
            if (!dev->texture_supported(probe)) cf = gfx::Format::RGBA16F;
        }
    }
    if (want_color && (!color || color->desc.width != width || color->desc.height != height ||
                       (color->desc.format != cf && created_color_format != cf) ||
                       (color->desc.mips != levels && created_mips != levels))) {
        gfx::TextureDesc d;
        d.width = width;
        d.height = height;
        d.mips = levels;
        d.format = cf;
        d.render_target = true;
        color = dev->create_texture(d, nullptr);
        created_color_format = color ? cf : gfx::Format::Unknown;
        created_mips = color ? levels : 0;
    }
    if (!want_color) {
        color.reset();
        created_color_format = gfx::Format::Unknown;
        created_mips = 0;
    }
    if (want_depth && (!depth || depth->desc.width != width || depth->desc.height != height || depth->desc.format != df)) {
        gfx::TextureDesc d;
        d.width = width;
        d.height = height;
        d.format = df;
        d.render_target = true;
        depth = dev->create_texture(d, nullptr);
    }
    if (!want_depth) depth.reset();
    return created();
}

void RenderTexture::release() {
    unbind_render_target(this);
    color.reset();
    depth.reset();
    created_color_format = gfx::Format::Unknown;
    created_mips = 0;
    released = false;
}

gfx::Texture* RenderTexture::gpu() {
    if (released || !created()) create();
    return color.get();
}

// --- factories ---------------------------------------------------------------------------

namespace {

Object* load_texture2d(serialize::ObjectHandle h) {
    serialize::unity::Texture2D t;
    if (!assets::db().load(h, t)) return nullptr;
    auto* tex = new Texture2D();
    tex->name = std::move(t.name);
    tex->width = t.width;
    tex->height = t.height;
    tex->mip_count = std::max(1, t.mip_count);
    tex->texture_format = t.texture_format;
    tex->graphics_format = fmt::from_texture_format(t.texture_format, false);
    // A readable asset the port's substitution pack approved stays readable until its stored texels are actually used
    // (texture_subst::load clears it then); a refused substitution leaves it as the asset says, with its CPU copy.
    tex->readable = t.is_readable;
    tex->filter = t.filter_mode;
    tex->aniso = t.aniso;
    tex->mip_bias = t.mip_bias;
    tex->wrap_u = t.wrap_u;
    tex->wrap_v = t.wrap_v;
    tex->source = serialize::ObjectRef::from(h);
    tex->managed_class = render_classes().texture2d;
    return tex;
}

struct RenderTextureData {
    std::string name;
    int32_t width = 256;
    int32_t height = 256;
    int32_t color_format = fmt::R8G8B8A8_UNorm;
    int32_t depth_format = fmt::None;
    bool use_mipmap = false;
};
const serialize::Field kRenderTextureFields[] = {
    RADICAL_SER_FIELD_OPT(RenderTextureData, "m_Name", String, name),
    RADICAL_SER_FIELD_OPT(RenderTextureData, "m_Width", I32, width),
    RADICAL_SER_FIELD_OPT(RenderTextureData, "m_Height", I32, height),
    RADICAL_SER_FIELD_OPT(RenderTextureData, "m_ColorFormat", I32, color_format),
    RADICAL_SER_FIELD_OPT(RenderTextureData, "m_DepthStencilFormat", I32, depth_format),
    RADICAL_SER_FIELD_OPT(RenderTextureData, "m_MipMap", Bool, use_mipmap),
};
const serialize::FieldTable kRenderTextureTable = {
    "RenderTexture", kRenderTextureFields,
    static_cast<uint32_t>(sizeof(kRenderTextureFields) / sizeof(kRenderTextureFields[0]))};

Object* load_render_texture(serialize::ObjectHandle h) {
    RenderTextureData d;
    if (!assets::db().load_into(h, kRenderTextureTable, &d)) return nullptr;
    auto* rt = new RenderTexture();
    rt->name = std::move(d.name);
    rt->width = d.width;
    rt->height = d.height;
    rt->color_format = d.color_format;
    rt->depth_format = d.depth_format;
    rt->use_mipmap = d.use_mipmap;
    rt->managed_class = render_classes().render_texture;
    return rt;
}

const bool g_registered = (assets::register_factory(ClassID::Texture2D, load_texture2d),
                           assets::register_factory(ClassID::RenderTexture, load_render_texture), true);

}  // namespace

}  // namespace radical::render
