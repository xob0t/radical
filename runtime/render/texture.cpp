// Texture2D, Cubemap and RenderTexture: native objects, their device textures, loading from data.
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <new>
#include <optional>
#include <unordered_set>

#include "assets/asset_bundle.h"
#include "assets/assets.h"
#include "assets/settings.h"
#include "core/log.h"
#include "core/platform.h"
#include "core/profile.h"
#include "core/sha256.h"
#include "particles/particles.h"
#include "player/first_use.h"
#include "player/player.h"
#include "render/bc_decode.h"
#include "render/camera.h"
#include "render/formats.h"
#include "render/half_color.h"
#include "render/image.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/scene_prewarm.h"
#include "render/sprite.h"
#include "render/texture_pack.h"
#include "render/texture_subst.h"
#include "render/ui.h"
#include "scripting/managed.h"
#include "serialize/asset_db.h"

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
    if (texture_dimension() == 3) s.wrap_w = gfx::Wrap(std::clamp(wrap_w, 0, 3));
    s.aniso = uint8_t(std::clamp(aniso, 1, 16));
#ifndef __vita__
    // The quality override changes sampling without changing Texture.anisoLevel.
    // Zero opts out of ForceEnable, including on textures with no mip chain.
    if (aniso > 0 && s.filter != gfx::Filter::Point) {
        const int mode = assets::settings().anisotropic_filtering;
        if (mode == 0) s.aniso = 1;
        else if (mode == 2 && s.aniso < 9) s.aniso = 9;
    }
#endif
    if (mip_count <= 1 && s.filter == gfx::Filter::Trilinear) s.filter = gfx::Filter::Bilinear;
    return s;
}

namespace {
// white_texture()/black_texture(), created on first use; forget_texture() clears them when they retire (scene
// unload or UnloadUnusedAssets), so the next call makes new ones instead of returning a dangling pointer.
Texture2D* g_white_texture = nullptr;
Texture2D* g_black_texture = nullptr;

int g_render_forget_batch = 0;
std::vector<const Texture*> g_textures_to_forget;
std::vector<const Material*> g_materials_to_forget;
std::vector<const Mesh*> g_meshes_to_forget;
std::vector<const Sprite*> g_sprites_to_forget_render;

template <typename T>
void sort_unique_ptrs(std::vector<const T*>& v) {
    std::sort(v.begin(), v.end(), std::less<const T*>{});
    v.erase(std::unique(v.begin(), v.end()), v.end());
}
}  // namespace

void begin_render_forget_batch() { g_render_forget_batch++; }

bool defer_sprite_forget_in_render_batch(const Sprite* s) {
    if (g_render_forget_batch <= 0) return false;
    if (s) g_sprites_to_forget_render.push_back(s);
    return true;
}

void end_render_forget_batch() {
    if (g_render_forget_batch <= 0 || --g_render_forget_batch > 0) return;
    std::vector<const Texture*> textures;
    std::vector<const Material*> materials;
    std::vector<const Mesh*> meshes;
    std::vector<const Sprite*> sprites;
    textures.swap(g_textures_to_forget);
    materials.swap(g_materials_to_forget);
    meshes.swap(g_meshes_to_forget);
    sprites.swap(g_sprites_to_forget_render);
    sort_unique_ptrs(textures);
    sort_unique_ptrs(materials);
    sort_unique_ptrs(meshes);
    sort_unique_ptrs(sprites);

    if (!textures.empty()) {
        std::vector<const Object*> tex_objs(textures.begin(), textures.end());
        const std::less<const Object*> obj_lt;
        std::sort(tex_objs.begin(), tex_objs.end(), obj_lt);
        const Object* obj_lo = tex_objs.front();
        const Object* obj_hi = tex_objs.back();
        auto tex_obj_gone = [&](const Object* o) {
            return o && !obj_lt(o, obj_lo) && !obj_lt(obj_hi, o) &&
                   std::binary_search(tex_objs.begin(), tex_objs.end(), o, obj_lt);
        };
        for (Object* o : objects_of_class_raw(ClassID::Material))
            static_cast<Material*>(o)->props.forget_textures(textures);
        for (Object* o : objects_of_class_raw(ClassID::Camera)) {
            auto* cam = static_cast<Camera*>(o);
            if (tex_obj_gone(cam->target_texture)) cam->target_texture = nullptr;
        }
        global_properties().forget_textures(textures);
        forget_textures_in_property_blocks(textures);
        forget_textures_in_renderer(textures);
    }
    if (!textures.empty() || !materials.empty() || !meshes.empty()) {
        forget_assets_in_ui(textures, materials, meshes);
    }
    if (!textures.empty() || !materials.empty() || !meshes.empty() || !sprites.empty()) {
        forget_assets_in_sprites(textures, materials, meshes, sprites);
    }
}

void forget_texture(Texture* t) {
    if (!t) return;
    if (t == g_white_texture) g_white_texture = nullptr;
    if (t == g_black_texture) g_black_texture = nullptr;
    if (g_render_forget_batch > 0) {
        g_textures_to_forget.push_back(t);
        return;
    }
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
    forget_primitive_material(m);
    if (g_render_forget_batch > 0) {
        g_materials_to_forget.push_back(m);
        return;
    }
    forget_material_in_ui(m);
    forget_material_in_sprites(m);
}

void forget_mesh(Mesh* m) {
    if (!m) return;
    forget_primitive_mesh(m);
    // Scan the tiny 8-slot particle mesh-template cache immediately while `m` is guaranteed alive
    // (particles::forget_mesh reads `m->instance_id`, unlike pointer-only batched helpers).
    particles::forget_mesh(m);
    if (g_render_forget_batch > 0) {
        g_meshes_to_forget.push_back(m);
        return;
    }
    forget_mesh_in_ui(m);
    forget_mesh_in_sprites(m);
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

namespace {
std::atomic<uint64_t> g_texture_state_gen{1};
std::atomic<uint64_t> g_texture_asset_state_gen{1};
}  // namespace

uint64_t texture_state_generation() noexcept { return g_texture_state_gen.load(std::memory_order_acquire); }
void bump_texture_state_generation() noexcept {
    g_texture_state_gen.fetch_add(1, std::memory_order_release);
    g_texture_asset_state_gen.fetch_add(1, std::memory_order_release);
}
uint64_t texture_asset_state_generation() noexcept {
    return g_texture_asset_state_gen.load(std::memory_order_acquire);
}
void bump_render_texture_state_generation() noexcept { g_texture_state_gen.fetch_add(1, std::memory_order_release); }

// --- Texture2D ---------------------------------------------------------------------------

void Texture2D::on_retire() {
    bump_texture_state_generation();
    if (pack_source >= 0) {
        texture_pack::stand_in_gone(this);
        pack_source = -1;
    }
    forget_texture(this);
    tex.reset();
    clear_stored();
    source = {};
    last_used_frame = 0;
    cold_evicted = false;
    std::vector<uint8_t>().swap(pixels);
    assets::note_possible_retired_bundle_release();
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
    clear_stored();
    revoke_prewarm_eviction();  // clears source & marks source_loaded=true so lazy load never restores old asset pixels
    width = std::max(1, w);
    height = std::max(1, h);
    mip_count = mips ? mip_levels(width, height) : 1;
    const bool half = texture_format == fmt::tex::RGBAHalf;
    const bool a8 = texture_format == fmt::tex::Alpha8;
    const bool r8 = texture_format == fmt::tex::R8;
    const bool rgb24 = texture_format == fmt::tex::RGB24;
    if (half) {
        pixel_format = gfx::Format::RGBA16F;
        uint8_t pixel[8];
        expand_half_colors(pixel, reinterpret_cast<const uint8_t*>(&fill), 1);
        pixels.resize(size_t(width) * height * 8);
        for (size_t i = 0; i < pixels.size(); i += 8) std::memcpy(&pixels[i], pixel, 8);
    } else if (a8 || r8) {
        pixel_format = a8 ? gfx::Format::A8 : gfx::Format::R8;
        const uint8_t v = uint8_t(a8 ? ((fill >> 24) & 0xffu) : (fill & 0xffu));
        pixels.assign(size_t(width) * height, v);
    } else {
        pixel_format = gfx::Format::RGBA8;
        const uint32_t packed = rgb24 ? (fill | 0xff000000u) : fill;
        pixels.resize(size_t(width) * height * 4);
        for (size_t i = 0; i < pixels.size(); i += 4) std::memcpy(&pixels[i], &packed, 4);
    }
    pixels_have_mips = false;
    pixels_level = 0;
    tex.reset();
    last_used_frame = 0;
    dirty = true;
    bump_texture_state_generation();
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
    clear_stored();
    revoke_prewarm_eviction();  // as reinitialize()
    texture_format = fmt::tex::RGBA32;
    graphics_format = fmt::R8G8B8A8_UNorm;
    tex.reset();
    last_used_frame = 0;
    dirty = true;
    readable = true;
    bump_texture_state_generation();
}

void Texture2D::apply(bool update_mips, bool make_non_readable) {
    if (pack_source >= 0) {  // a texture pack's stand-in has no pixels to upload (render/texture_pack.h)
        if (make_non_readable) readable = false;
        return;
    }
    revoke_prewarm_eviction();
    dirty = true;
    gpu();
    if (make_non_readable) {
        readable = false;
        if (tex) std::vector<uint8_t>().swap(pixels);
    }
}

namespace {

// Computes the SHA-256 of a texture asset's own texel bytes in fixed-size chunks without
// buffering the whole texture in memory (used by unbound texture-substitution verification).
bool hash_texture_source(serialize::AssetDatabase& db, serialize::SerializedFile* file,
                         const serialize::unity::Texture2D& t, uint8_t out_sha256[32]) {
    const bool streamed = !t.stream_data.empty();
    const uint64_t total = streamed ? t.stream_data.size : uint64_t(t.image_data.size);
    if (total == 0) return false;
    constexpr uint64_t kChunk = 64 * 1024;
    std::vector<uint8_t> buf(static_cast<size_t>(std::min<uint64_t>(total, kChunk)));
    Sha256 h;
    for (uint64_t pos = 0; pos < total;) {
        const size_t n = static_cast<size_t>(std::min<uint64_t>(buf.size(), total - pos));
        const bool ok = streamed ? db.read_stream_range(file, t.stream_data, pos, buf.data(), n)
                                 : db.read_blob_range(file, t.image_data, pos, buf.data(), n);
        if (!ok) return false;
        h.update(buf.data(), n);
        pos += n;
    }
    h.finish(out_sha256);
    return true;
}

}  // namespace

void Texture2D::load_source_pixels(serialize::AssetDatabase& db, const serialize::unity::Texture2D& t) {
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
    const bool streamed = !t.stream_data.empty();
    const uint64_t total_avail = streamed ? t.stream_data.size : uint64_t(t.image_data.size);
    if (total_avail == 0 || skip_bytes >= total_avail) {
        RWARN("texture", "%s: no pixel data", name.c_str());
        return;
    }
    auto read_data = [&](uint64_t off, void* dst, size_t len) {
        return streamed ? db.read_stream_range(source.file, t.stream_data, off, dst, len)
                        : db.read_blob_range(source.file, t.image_data, off, dst, len);
    };
    gfx::Format f;
    std::vector<uint8_t> out;
    if (!fmt::decode_stream(t.texture_format, std::max(1, t.width >> skip), std::max(1, t.height >> skip),
                            mips - skip, skip_bytes, total_avail - skip_bytes, read_data, f, out)) {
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
    bump_texture_state_generation();
}

void Texture2D::load_source() {
    if (source_loaded || !source) return;
    source_loaded = true;
    first_use::TexelsScope traced(source.file, source.path_id, name.c_str());
    serialize::AssetDatabase& db = assets::db();
    serialize::ScopedSourceRead lookup(db, source, source_info);
    serialize::ObjectHandle h = lookup.handle;
    serialize::unity::Texture2D t;
    if (!db.load(h, t)) return;
    // A port's substitution pack lists it: its stored texels (render/texture_subst.h). Refused/mismatched entries
    // fall through to the asset's own data; transient pack read/decode failures leave source_loaded=false to retry.
    auto hash_own = [&](uint8_t out_sha256[32]) { return hash_texture_source(db, source.file, t, out_sha256); };
    const texture_subst::Load sub = texture_subst::load(*this, source.file->name(), source.path_id, t, hash_own);
    if (sub == texture_subst::Load::Loaded) return;
    if (sub == texture_subst::Load::Failed) {
        source_loaded = false;
        dirty = true;
        return;
    }
    load_source_pixels(db, t);
}

namespace {
constexpr size_t kStreamDecodeScratchMinBytes = 256 * 1024;
constexpr int64_t kStreamDecodeLowHeapMargin = int64_t(8) << 20;

bool stream_decode_scratch_always() {
    const char* v = std::getenv("RADICAL_TEXTURE_DECODE_SCRATCH_ALWAYS");
    return v && *v && std::strcmp(v, "0") != 0;
}

std::unique_ptr<gfx::DeviceImage> try_alloc_stream_scratch(gfx::Device* dev, size_t need, bool& tried_scratch) {
    if (!dev || need == 0) return nullptr;
    int64_t free_heap = texture_subst::c_heap_free_bytes();
    bool low_heap = (need >= kStreamDecodeScratchMinBytes && free_heap >= 0 &&
                     uint64_t(free_heap) < uint64_t(need) + uint64_t(kStreamDecodeLowHeapMargin));
    if (low_heap && (texture_subst::prefetched_bytes() + texture_subst::staged_bytes()) > 0) {
        const size_t dropped = texture_subst::drop_prefetched(nullptr);
        if (dropped > 0) {
            free_heap = texture_subst::c_heap_free_bytes();
            low_heap = (free_heap >= 0 &&
                        uint64_t(free_heap) < uint64_t(need) + uint64_t(kStreamDecodeLowHeapMargin));
        }
    }
    if (!low_heap && !stream_decode_scratch_always()) return nullptr;
    tried_scratch = true;
    auto scratch = dev->alloc_texture_decode_scratch(need);
    if (scratch && (!scratch->mutable_data() || scratch->size() < need)) scratch.reset();
    return scratch;
}

bool mem_log_enabled() {
    static const bool on = [] {
        const char* v = std::getenv("RADICAL_MEM_LOG");
        return v && *v && std::strcmp(v, "0") != 0;
    }();
    return on;
}

void log_if_spilled(const char* kind, const std::string& name, gfx::Device* dev, const gfx::Texture* tex,
                    bool is_subst, bool is_readable, Texture2D::UploadOrigin origin = Texture2D::UploadOrigin::Game) {
    if (!tex || !dev || dev->texture_in_fast_memory(tex) || !mem_log_enabled()) return;
    const char* org = origin == Texture2D::UploadOrigin::ScenePrewarm   ? "scene_prewarm"
                      : origin == Texture2D::UploadOrigin::TilemapPrewarm ? "tilemap_prewarm"
                                                                          : "game";
    RLOG("mem", "LPDDR spill: %s '%s' %dx%d fmt=%d %.1f KiB (origin=%s, subst=%d, readable=%d)", kind, name.c_str(),
         tex->desc.width, tex->desc.height, int(tex->desc.format), double(dev->texture_memory(tex)) / 1024.0, org,
         int(is_subst), int(is_readable));
}
}  // namespace

bool Texture2D::stream_upload(gfx::Device* dev, bool fast_memory_only, bool no_reclaim) {
    // Direct non-readable upload from source stream/blob straight into the GPU texture mip by mip
    // (or via row-by-row BC decode), avoiding buffering the full mip chain or compressed blocks in CPU RAM.
    first_use::TexelsScope traced(source.file, source.path_id, name.c_str());
    serialize::AssetDatabase& db = assets::db();
    serialize::ScopedSourceRead lookup(db, source, source_info);
    serialize::ObjectHandle h = lookup.handle;
    const auto cached = bound_header.generation && h && h.class_id() == int32_t(ClassID::Texture2D)
                            ? texture_subst::load_bound_header(*this) : texture_subst::Load::NotListed;
    if (cached == texture_subst::Load::Loaded) {
        source_loaded = true;
        dirty = true;
        return false;
    }
    if (cached == texture_subst::Load::Failed) {
        // Listed and matched in a bound pack, but reading/decoding stored bytes failed transiently (OOM/I/O).
        // Do not fall back to uncompressed source decode; retry on a later frame.
        if (!fast_memory_only && !no_reclaim) upload_failed_frame = player::state.frame_count;
        dirty = true;
        return true;
    }
    serialize::unity::Texture2D t;
    if (!db.load(h, t)) {
        source_loaded = true;
        dirty = false;
        bump_texture_state_generation();
        return true;
    }
    auto hash_own = [&](uint8_t out_sha256[32]) { return hash_texture_source(db, source.file, t, out_sha256); };
    if (cached == texture_subst::Load::NotListed) {
        const texture_subst::Load sub = texture_subst::load(*this, source.file->name(), source.path_id, t, hash_own);
        if (sub == texture_subst::Load::Loaded) {
            source_loaded = true;
            dirty = true;
            return false;  // caller uploads the substituted texels through upload_stored(dev)
        }
        if (sub == texture_subst::Load::Failed) {
            // Listed and matched pack entry failed transiently (OOM/I/O); do not fall back to uncompressed decode.
            if (!fast_memory_only && !no_reclaim) upload_failed_frame = player::state.frame_count;
            dirty = true;
            return true;
        }
    }
    gfx::Format pixel_fmt = gfx::Format::Unknown;
    bool expand = false;
    if (!fmt::mip_layout(t.texture_format, pixel_fmt, expand)) {
        source_loaded = true;
        load_source_pixels(db, t);
        return false;  // crunched or unknown format: finish through the regular gpu() path
    }
    const bool streamed = !t.stream_data.empty();
    const uint64_t total_avail = streamed ? t.stream_data.size : uint64_t(t.image_data.size);
    const int mips = std::max(1, t.mip_count);
    const int max_side = std::max(1, dev->max_texture_side());
    const int fit = fmt::fit_level(t.width, t.height, max_side);
    const int skip = std::min(fit, mips - 1);
    const uint64_t skip_bytes = skip ? fmt::mip_offset(t.texture_format, t.width, t.height, skip) : 0;
    if (total_avail == 0 || skip_bytes >= total_avail) {
        RWARN("texture", "%s: no pixel data", name.c_str());
        source_loaded = true;
        dirty = false;
        bump_texture_state_generation();
        return true;
    }
    auto side = [](int s, int l) { return std::max(1, s >> l); };
    uint64_t scan = skip_bytes;
    int held = 0;
    for (int m = skip; m < mips; m++) {
        const size_t n = fmt::mip_size(t.texture_format, side(t.width, m), side(t.height, m));
        if (n == 0 || scan + n > total_avail) break;
        scan += n;
        held++;
    }
    if (held == 0) {
        RWARN("texture", "%s: TextureFormat %d not decoded; drawn magenta", name.c_str(), t.texture_format);
        reinitialize(t.width, t.height, false, 0xffff00ffu);
        return false;
    }
    auto read_data = [&](uint64_t off, void* dst, size_t len) {
        return streamed ? db.read_stream_range(source.file, t.stream_data, off, dst, len)
                        : db.read_blob_range(source.file, t.image_data, off, dst, len);
    };
    const int level = std::max(skip, fit);
    const int src_level = skip;
    gfx::TextureDesc d;
    d.width = side(t.width, level);
    d.height = side(t.height, level);
    d.format = pixel_fmt;
    if (src_level != level || !dev->texture_supported(d)) {
        if (bc::decodable(pixel_fmt)) {
            const int sw = side(t.width, src_level), sh = side(t.height, src_level);
            const size_t src_bytes = fmt::mip_size(t.texture_format, sw, sh);
            d.format = gfx::Format::RGBA8;
            d.mips = 1;
            d.fast_memory_only = fast_memory_only;
            d.no_reclaim = no_reclaim;
            if (!tex || tex->desc.width != d.width || tex->desc.height != d.height || tex->desc.format != d.format ||
                tex->desc.mips != d.mips)
                tex = dev->create_texture(d, nullptr);
            if (!tex) {
                if (!fast_memory_only && !no_reclaim) upload_failed_frame = player::state.frame_count;
                return true;  // source_loaded stays false so a later draw/frame retries
            }
            const size_t decoded_bytes = bc::decoded_size(pixel_fmt, sw, sh, level - src_level);
            bool read_failed = false;
            auto read_blocks = [&](uint64_t off, void* dst, size_t len) {
                if (read_data(skip_bytes + off, dst, len)) return true;
                read_failed = true;
                return false;
            };
            bool tried_scratch = false;
            std::unique_ptr<gfx::DeviceImage> scratch = try_alloc_stream_scratch(dev, decoded_bytes, tried_scratch);
            std::vector<uint8_t> decoded;
            bool ok = false;
            bool oom = false;
            if (scratch) {
                try {
                    ok = bc::decode_stream_into(pixel_fmt, sw, sh, src_bytes, read_blocks, scratch->mutable_data(),
                                                scratch->size(), level - src_level);
                } catch (const std::bad_alloc&) {
                    oom = true;
                }
            } else {
                try {
                    ok = bc::decode_stream(pixel_fmt, sw, sh, src_bytes, read_blocks, decoded, level - src_level);
                } catch (const std::bad_alloc&) {
                    std::vector<uint8_t>().swap(decoded);
                    oom = true;
                }
                if (oom) {
                    texture_subst::drop_prefetched(nullptr);
                    if (!tried_scratch && decoded_bytes > 0) {
                        scratch = dev->alloc_texture_decode_scratch(decoded_bytes);
                        if (scratch && (!scratch->mutable_data() || scratch->size() < decoded_bytes)) scratch.reset();
                    }
                    if (scratch) {
                        oom = false;
                        read_failed = false;
                        try {
                            ok = bc::decode_stream_into(pixel_fmt, sw, sh, src_bytes, read_blocks,
                                                        scratch->mutable_data(), scratch->size(), level - src_level);
                        } catch (const std::bad_alloc&) {
                            oom = true;
                        }
                    }
                }
            }
            if (oom || !ok) {
                scratch.reset();
                tex.reset();
                if (oom || read_failed) {
                    RWARN("texture", "%s: %s %dx%d format %d blocks; releasing partial texture", name.c_str(),
                          oom ? "out of memory decoding" : "failed to read", sw, sh, int(pixel_fmt));
                    if (!fast_memory_only && !no_reclaim) upload_failed_frame = player::state.frame_count;
                    return true;  // source_loaded stays false and dirty stays true so a later frame retries
                }
                RERROR("texture", "%s: %dx%d format %d failed to decode", name.c_str(), t.width, t.height,
                       int(pixel_fmt));
                source_loaded = true;
                dirty = false;
                return true;
            }
            if (skip)
                RLOG("texture", "%s: %dx%d is over the device's size limit; read from mip %d (%dx%d)", name.c_str(),
                     t.width, t.height, skip, sw, sh);
            RLOG("texture", "%s: %dx%d format %d drawn as %dx%d RGBA8, decoded on the CPU (%s)", name.c_str(), width,
                 height, int(pixel_fmt), d.width, d.height,
                 level ? "over the device's size limit" : "the device can't sample it");
            dev->update_texture(tex.get(), 0, scratch ? scratch->data() : decoded.data());
            scratch.reset();
            std::vector<uint8_t>().swap(decoded);
            log_if_spilled("Texture2D(stream-bc)", name, dev, tex.get(), false, readable, upload_origin);
            pixel_format = gfx::Format::RGBA8;
            pixels_have_mips = false;
            pixels_level = level;
            mip_count = 1;
            source_loaded = true;
            dirty = false;
            bump_texture_state_generation();
            return true;
        }
        if (src_level != level) {
            RERROR("texture", "%s: %dx%d is over the device's %d limit and has no mip that fits", name.c_str(), width,
                   height, max_side);
            source_loaded = true;
            dirty = false;
            return true;
        }
    }
    d.mips = std::max(1, held);
    d.fast_memory_only = fast_memory_only;
    d.no_reclaim = no_reclaim;
    if (!tex || tex->desc.width != d.width || tex->desc.height != d.height || tex->desc.format != d.format ||
        tex->desc.mips != d.mips)
        tex = dev->create_texture(d, nullptr);
    if (!tex) {
        if (!fast_memory_only && !no_reclaim) upload_failed_frame = player::state.frame_count;
        return true;  // source_loaded stays false so a later draw/frame retries without having read pixels
    }
    // Only read the mips the device actually keeps (sceGxm keeps one for sides that aren't powers of two).
    const int upload_levels = std::min(d.mips, std::max(1, tex->desc.mips));
    std::vector<uint8_t> mip_buf;
    uint64_t mip_off = skip_bytes;
    for (int m = 0; m < upload_levels; m++) {
        const int mw = side(t.width, level + m), mh = side(t.height, level + m);
        const size_t need = fmt::decoded_mip_size(t.texture_format, mw, mh);
        if (need == 0) {
            RWARN("texture", "%s: invalid mip %d (%dx%d); releasing partial texture", name.c_str(), level + m, mw, mh);
            tex.reset();
            if (!fast_memory_only && !no_reclaim) upload_failed_frame = player::state.frame_count;
            return true;
        }
        bool tried_scratch = false;
        std::unique_ptr<gfx::DeviceImage> scratch = try_alloc_stream_scratch(dev, need, tried_scratch);
        bool uploaded = false;
        if (scratch) {
            std::vector<uint8_t>().swap(mip_buf);
            if (!fmt::decode_mip_stream_into(t.texture_format, mw, mh, mip_off, read_data, scratch->mutable_data(),
                                             scratch->size())) {
                RWARN("texture", "%s: failed to read mip %d (%dx%d) into device scratch; releasing partial texture",
                      name.c_str(), level + m, mw, mh);
                scratch.reset();
                tex.reset();
                if (!fast_memory_only && !no_reclaim) upload_failed_frame = player::state.frame_count;
                return true;
            }
            dev->update_texture(tex.get(), m, scratch->data());
            scratch.reset();
            uploaded = true;
        }
        if (!uploaded) {
            bool oom = false;
            bool ok = false;
            try {
                ok = fmt::decode_mip_stream(t.texture_format, mw, mh, mip_off, read_data, mip_buf);
            } catch (const std::bad_alloc&) {
                std::vector<uint8_t>().swap(mip_buf);
                oom = true;
            }
            if (oom) {
                texture_subst::drop_prefetched(nullptr);
                if (!tried_scratch) {
                    scratch = dev->alloc_texture_decode_scratch(need);
                    if (scratch && (!scratch->mutable_data() || scratch->size() < need)) scratch.reset();
                }
                if (scratch) {
                    if (!fmt::decode_mip_stream_into(t.texture_format, mw, mh, mip_off, read_data,
                                                     scratch->mutable_data(), scratch->size())) {
                        RWARN("texture", "%s: failed to read mip %d (%dx%d) into device scratch after OOM; releasing partial texture",
                              name.c_str(), level + m, mw, mh);
                        scratch.reset();
                        tex.reset();
                        if (!fast_memory_only && !no_reclaim) upload_failed_frame = player::state.frame_count;
                        return true;
                    }
                    dev->update_texture(tex.get(), m, scratch->data());
                    scratch.reset();
                } else {
                    RWARN("texture", "%s: out of memory reading mip %d (%dx%d, %zu bytes); releasing partial texture",
                          name.c_str(), level + m, mw, mh, need);
                    tex.reset();
                    if (!fast_memory_only && !no_reclaim) upload_failed_frame = player::state.frame_count;
                    return true;
                }
            } else if (!ok) {
                RWARN("texture", "%s: failed to read mip %d (%dx%d); releasing partial texture", name.c_str(), level + m,
                      mw, mh);
                tex.reset();
                if (!fast_memory_only && !no_reclaim) upload_failed_frame = player::state.frame_count;
                return true;  // source_loaded stays false and dirty stays true so a later frame retries
            } else {
                dev->update_texture(tex.get(), m, mip_buf.data());
            }
        }
        mip_off += fmt::mip_size(t.texture_format, mw, mh);
    }
    log_if_spilled("Texture2D(stream)", name, dev, tex.get(), false, readable, upload_origin);
    if (skip)
        RLOG("texture", "%s: %dx%d is over the device's size limit; read from mip %d (%dx%d)", name.c_str(), t.width,
             t.height, skip, side(t.width, skip), side(t.height, skip));
    pixel_format = pixel_fmt;
    pixels_have_mips = true;
    pixels_level = skip;
    source_loaded = true;
    dirty = false;
    bump_texture_state_generation();
    return true;
}

bool Texture2D::is_readable() {
    if (readable && source && !source_loaded &&
        texture_subst::is_approved_readable_listed(source.file->name(), source.path_id)) {
        serialize::AssetDatabase& db = assets::db();
        serialize::ScopedSourceRead lookup(db, source, source_info);
        serialize::ObjectHandle h = lookup.handle;
        serialize::unity::Texture2D t;
        if (db.load(h, t) && texture_subst::approved_readable(source.file->name(), source.path_id, t)) {
            source_loaded = true;
            auto hash_own = [&](uint8_t out_sha256[32]) { return hash_texture_source(db, source.file, t, out_sha256); };
            const texture_subst::Load sub = texture_subst::load(*this, source.file->name(), source.path_id, t, hash_own);
            if (sub == texture_subst::Load::Failed) {
                source_loaded = false;
            } else if (sub != texture_subst::Load::Loaded) {
                load_source_pixels(db, t);
            }
        }
    }
    return readable;
}

namespace {

inline uint8_t float_to_u8(float f) { return uint8_t(std::clamp(f, 0.0f, 1.0f) * 255.0f + 0.5f); }

inline Color read_rgba32f_color(const uint8_t* p) {
    float c[4];
    std::memcpy(c, p, sizeof c);
    return {c[0], c[1], c[2], c[3]};
}

// Bytes per pixel for directly-readable uncompressed CPU formats, or 0 for block/other formats.
inline size_t uncompressed_read_bpp(gfx::Format f) {
    switch (f) {
        case gfx::Format::RGBA8:
        case gfx::Format::BGRA8: return 4;
        case gfx::Format::R8:
        case gfx::Format::A8: return 1;
        case gfx::Format::RG8: return 2;
        case gfx::Format::RGBA16F: return 8;
        case gfx::Format::RGBA32F: return 16;
        default: return 0;
    }
}

inline void read_uncompressed_rgba8_row(gfx::Format f, const uint8_t* src, int w, uint8_t* dst) {
    switch (f) {
        case gfx::Format::RGBA8:
            std::memcpy(dst, src, size_t(w) * 4);
            return;
        case gfx::Format::BGRA8:
            for (int col = 0; col < w; ++col, src += 4, dst += 4) {
                dst[0] = src[2];
                dst[1] = src[1];
                dst[2] = src[0];
                dst[3] = src[3];
            }
            return;
        case gfx::Format::R8:
            for (int col = 0; col < w; ++col, ++src, dst += 4) {
                dst[0] = src[0];
                dst[1] = 255;
                dst[2] = 255;
                dst[3] = 255;
            }
            return;
        case gfx::Format::A8:
            for (int col = 0; col < w; ++col, ++src, dst += 4) {
                dst[0] = 255;
                dst[1] = 255;
                dst[2] = 255;
                dst[3] = src[0];
            }
            return;
        case gfx::Format::RG8:
            for (int col = 0; col < w; ++col, src += 2, dst += 4) {
                dst[0] = src[0];
                dst[1] = src[1];
                dst[2] = 0;
                dst[3] = 255;
            }
            return;
        case gfx::Format::RGBA16F:
            for (int col = 0; col < w; ++col, src += 8, dst += 4) {
                const Color c = read_half_color(src);
                dst[0] = float_to_u8(c.r);
                dst[1] = float_to_u8(c.g);
                dst[2] = float_to_u8(c.b);
                dst[3] = float_to_u8(c.a);
            }
            return;
        case gfx::Format::RGBA32F:
            for (int col = 0; col < w; ++col, src += 16, dst += 4) {
                const Color c = read_rgba32f_color(src);
                dst[0] = float_to_u8(c.r);
                dst[1] = float_to_u8(c.g);
                dst[2] = float_to_u8(c.b);
                dst[3] = float_to_u8(c.a);
            }
            return;
        default:
            return;
    }
}

template <bool Div255>
inline void read_uncompressed_color_row_impl(gfx::Format f, const uint8_t* src, int w, Color* dst) {
    auto cvt = [](uint8_t b) -> float {
        if constexpr (Div255) return float(b) / 255.0f;
        else return float(b) * (1.0f / 255.0f);
    };
    switch (f) {
        case gfx::Format::RGBA8:
            for (int col = 0; col < w; ++col, src += 4)
                dst[col] = {cvt(src[0]), cvt(src[1]), cvt(src[2]), cvt(src[3])};
            return;
        case gfx::Format::BGRA8:
            for (int col = 0; col < w; ++col, src += 4)
                dst[col] = {cvt(src[2]), cvt(src[1]), cvt(src[0]), cvt(src[3])};
            return;
        case gfx::Format::R8:
            for (int col = 0; col < w; ++col, ++src)
                dst[col] = {cvt(src[0]), 1.0f, 1.0f, 1.0f};
            return;
        case gfx::Format::A8:
            for (int col = 0; col < w; ++col, ++src)
                dst[col] = {1.0f, 1.0f, 1.0f, cvt(src[0])};
            return;
        case gfx::Format::RG8:
            for (int col = 0; col < w; ++col, src += 2)
                dst[col] = {cvt(src[0]), cvt(src[1]), 0.0f, 1.0f};
            return;
        case gfx::Format::RGBA16F:
            for (int col = 0; col < w; ++col, src += 8) dst[col] = read_half_color(src);
            return;
        case gfx::Format::RGBA32F:
            for (int col = 0; col < w; ++col, src += 16) dst[col] = read_rgba32f_color(src);
            return;
        default:
            return;
    }
}

inline void read_uncompressed_color_row(gfx::Format f, const uint8_t* src, int w, Color* dst) {
    read_uncompressed_color_row_impl<false>(f, src, w, dst);
}

inline void read_uncompressed_pixel_color(gfx::Format f, const uint8_t* src, Color& dst) {
    read_uncompressed_color_row_impl<true>(f, src, 1, &dst);
}

}  // namespace

bool Texture2D::can_read_uncompressed_mip0(int x, int y, int w, int h) {
    if (source && !source_loaded) load_source();
    if (!readable || stored_width > 0 || pixels_level != 0 || w <= 0 || h <= 0 || x < 0 || y < 0 || x > width - w ||
        y > height - h)
        return false;
    const size_t bpp = uncompressed_read_bpp(pixel_format);
    if (!bpp) return false;
    const size_t level0 = size_t(width) * size_t(height);
    return pixels.size() >= level0 * bpp;
}

bool Texture2D::read_rgba8_into(int x, int y, int w, int h, uint8_t* out) {
    if (!out) return false;
    if (source && !source_loaded) load_source();
    if (!readable || stored_width > 0 || pixels_level != 0 || w <= 0 || h <= 0 || x < 0 || y < 0 || x > width - w ||
        y > height - h)
        return false;
    const size_t level0 = size_t(width) * size_t(height);
    const size_t bpp = uncompressed_read_bpp(pixel_format);
    if (bpp > 0) {
        if (pixels.size() < level0 * bpp) return false;
        if (pixel_format == gfx::Format::RGBA8 && x == 0 && w == width) {
            std::memcpy(out, pixels.data() + size_t(y) * size_t(width) * 4, size_t(w) * size_t(h) * 4);
            return true;
        }
        for (int row = 0; row < h; ++row) {
            const uint8_t* src = pixels.data() + (size_t(y + row) * size_t(width) + size_t(x)) * bpp;
            read_uncompressed_rgba8_row(pixel_format, src, w, out + size_t(row) * size_t(w) * 4);
        }
        return true;
    }
    std::vector<uint8_t> decoded;
    if (bc::decodable(pixel_format) &&
        bc::decode(pixel_format, width, height, pixels.data(), pixels.size(), decoded) &&
        decoded.size() >= level0 * 4) {
        if (x == 0 && w == width) {
            std::memcpy(out, decoded.data() + size_t(y) * size_t(width) * 4, size_t(w) * size_t(h) * 4);
        } else {
            for (int row = 0; row < h; ++row)
                std::memcpy(out + size_t(row) * size_t(w) * 4,
                            decoded.data() + (size_t(y + row) * size_t(width) + size_t(x)) * 4, size_t(w) * 4);
        }
        return true;
    }
    return false;
}

bool Texture2D::read_colors_into(int x, int y, int w, int h, Color* out) {
    if (!out) return false;
    if (can_read_uncompressed_mip0(x, y, w, h)) {
        const size_t bpp = uncompressed_read_bpp(pixel_format);
        for (int row = 0; row < h; ++row) {
            const uint8_t* src = pixels.data() + (size_t(y + row) * size_t(width) + size_t(x)) * bpp;
            read_uncompressed_color_row(pixel_format, src, w, out + size_t(row) * size_t(w));
        }
        return true;
    }
    std::vector<uint8_t> rgba;
    if (!read_rgba8(x, y, w, h, rgba)) return false;
    const size_t count = size_t(w) * size_t(h);
    for (size_t i = 0; i < count; ++i)
        out[i] = {rgba[4 * i] / 255.0f, rgba[4 * i + 1] / 255.0f, rgba[4 * i + 2] / 255.0f, rgba[4 * i + 3] / 255.0f};
    return true;
}

bool Texture2D::read_pixel_color(int x, int y, Color& out) {
    if (source && !source_loaded) load_source();
    if (!readable || stored_width > 0 || pixels_level != 0 || x < 0 || y < 0 || x >= width || y >= height)
        return false;
    const size_t level0 = size_t(width) * size_t(height);
    const size_t bpp = uncompressed_read_bpp(pixel_format);
    if (bpp > 0) {
        if (pixels.size() < level0 * bpp) return false;
        const uint8_t* src = pixels.data() + (size_t(y) * size_t(width) + size_t(x)) * bpp;
        read_uncompressed_pixel_color(pixel_format, src, out);
        return true;
    }
    uint8_t px[4];
    if (!read_rgba8_into(x, y, 1, 1, px)) return false;
    out = {px[0] / 255.0f, px[1] / 255.0f, px[2] / 255.0f, px[3] / 255.0f};
    return true;
}

bool Texture2D::read_rgba8(int x, int y, int w, int h, std::vector<uint8_t>& out) {
    if (can_read_uncompressed_mip0(x, y, w, h)) {
        out.resize(size_t(w) * size_t(h) * 4);
        return read_rgba8_into(x, y, w, h, out.data());
    }
    if (!readable || stored_width > 0 || pixels_level != 0 || w <= 0 || h <= 0 || x < 0 || y < 0 || x > width - w ||
        y > height - h)
        return false;
    const size_t level0 = size_t(width) * size_t(height);
    std::vector<uint8_t> decoded;
    if (bc::decodable(pixel_format) &&
        bc::decode(pixel_format, width, height, pixels.data(), pixels.size(), decoded) &&
        decoded.size() >= level0 * 4) {
        out.resize(size_t(w) * size_t(h) * 4);
        if (x == 0 && w == width) {
            std::memcpy(out.data(), decoded.data() + size_t(y) * size_t(width) * 4, size_t(w) * size_t(h) * 4);
        } else {
            for (int row = 0; row < h; ++row)
                std::memcpy(&out[size_t(row) * size_t(w) * 4],
                            decoded.data() + (size_t(y + row) * size_t(width) + size_t(x)) * 4, size_t(w) * 4);
        }
        return true;
    }
    return false;
}

bool Texture2D::cpu_rgba8() {
    // A texture whose asset data isn't read in (never yet, or dropped by Resources.UnloadAsset) reads it first: the
    // write changes some pixels and keeps the others, which come from the asset, not zeros.
    if (source && !source_loaded) load_source();
    revoke_prewarm_eviction();
    const size_t want = size_t(width) * size_t(height) * 4;
    if (!stored_width && pixels.size() == want && pixel_format == gfx::Format::RGBA8) return false;
    clear_stored();
    pixels.assign(want, 0);
    pixel_format = gfx::Format::RGBA8;
    pixels_level = 0;
    bump_texture_state_generation();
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
        if (texture_subst::is_approved_readable_listed(source.file->name(), source.path_id)) {
            serialize::AssetDatabase& db = assets::db();
            serialize::ScopedSourceRead lookup(db, source, source_info);
            serialize::ObjectHandle h = lookup.handle;
            serialize::unity::Texture2D t;
            if (db.load(h, t) && texture_subst::approved_readable(source.file->name(), source.path_id, t)) return;
        }
    }
    // A texture pack's stand-in keeps the original's (texture_pack.h); anything else is uploaded from the first mip
    // that fits the device (gpu()).
    gfx::Device* dev = pack_source >= 0 ? nullptr : device();
    const int level = dev ? fmt::fit_level(width, height, dev->max_texture_side()) : 0;
    w = std::max(1, width >> level);
    h = std::max(1, height >> level);
}

bool Texture2D::unload_asset_data() {
    if (is_destroyed() || !source || pack_source >= 0) return false;
    if (tex && texture_pending_draw(tex.get())) return false;
    if (!tex && pixels.empty() && !source_loaded) return true;  // nothing loaded yet
    tex.reset();
    std::vector<uint8_t>().swap(pixels);
    source_loaded = false;
    clear_stored();
    pixels_level = 0;
    pixels_have_mips = false;
    dirty = true;
    upload_failed_frame = INT64_MIN;
    upload_origin = UploadOrigin::Game;
    prewarm_from_inactive = false;
    prewarm_scene_handle = 0;
    last_used_frame = 0;
    cold_evicted = false;
    bump_texture_state_generation();
    return true;
}

gfx::Texture* Texture2D::gpu() {
    // Fast path for already-resident textures: avoids setting up gpu_upload's stack frame and
    // FirstUploadTimer optional on every draw.
    if (!dirty && !cold_evicted && pack_source < 0 && (!source || source_loaded)) {
        gfx::Texture* g = tex.get();
        if (g) {
            const uint32_t stamp = uint32_t(frame_number()) + 1u;
            if (last_used_frame != stamp) last_used_frame = stamp;
        }
        return g;
    }
    const bool was_cold_evicted = cold_evicted;
    gfx::Texture* g = gpu_upload(false, false);
    if (g) {
        if (was_cold_evicted && !dirty) {
            cold_evicted = false;
            note_cold_texture_reupload(*this, g);
        }
        const uint32_t stamp = uint32_t(frame_number()) + 1u;
        if (last_used_frame != stamp) last_used_frame = stamp;
    }
    return g;
}

gfx::Texture* Texture2D::prewarm_gpu() {
    gfx::Texture* g = gpu_upload(true, true);
    if (g && !dirty) cold_evicted = false;
    return g;
}

namespace {
// A texture's first upload (its source read, substituted, decoded and put on the device) is lazy work that lands in
// whichever frame first draws it: timed on its own, and named in the log when it is slow, so a hitch says which
// texture it was.
struct FirstUploadTimer {
    FirstUploadTimer(const Texture2D& tex, bool prewarm) : t(tex), optional(prewarm) {}
    const Texture2D& t;
    const bool optional;
    const double t0 = platform::now();
    profile::Scope scope{counter()};
    static profile::Counter* counter() {
        static profile::Counter* const c = profile::counter("render: texture first upload");
        return c;
    }
    ~FirstUploadTimer() {
        const double ms = (platform::now() - t0) * 1000;
        if (ms >= 4)
            RLOG("texture", "frame %d: '%s' (%dx%d) first upload%s took %.1f ms", int(player::state.frame_count),
                 t.name.c_str(), t.width, t.height, optional ? " (prewarm)" : "", ms);
    }
};
}  // namespace

gfx::Texture* Texture2D::gpu_upload(bool fast_memory_only, bool no_reclaim, bool allow_staged_retry) {
    const bool optional_prewarm = fast_memory_only || no_reclaim;
    std::optional<FirstUploadTimer> first_upload;
    if (pack_source >= 0 || (source && !source_loaded) || dirty) {
        first_upload.emplace(*this, optional_prewarm);
        ensure_cold_texture_reclaim_installed();
    }
    if (pack_source >= 0) texture_pack::materialize(this);
    if (source && !source_loaded) {
        if (gfx::Device* dev = device(); dev && !readable) {
            if (!optional_prewarm && upload_failed_frame == player::state.frame_count) return tex.get();
            if (stream_upload(dev, fast_memory_only, no_reclaim)) return tex.get();
        } else {
            if (!optional_prewarm && upload_failed_frame == player::state.frame_count) return tex.get();
            load_source();
            if (!source_loaded) {
                if (!optional_prewarm) upload_failed_frame = player::state.frame_count;
                return tex.get();
            }
        }
    }
    if (!dirty) return tex.get();
    // `dirty` stays set until the pixels are on the device: with no device, or no memory for the
    // texture now, a use in a later frame tries again.
    gfx::Device* dev = device();
    if (!dev || (!optional_prewarm && upload_failed_frame == player::state.frame_count)) return tex.get();
    if (staged_image) return upload_stored(dev, fast_memory_only, no_reclaim, allow_staged_retry);
    if (pixels.empty()) {
        dirty = false;  // nothing to upload
        return tex.get();
    }
    if (stored_width > 0) return upload_stored(dev, fast_memory_only, no_reclaim, allow_staged_retry);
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
    // Mips the data doesn't carry are generated, for uncompressed renderable formats; a CPU decode, A8 (non-RT on
    // D3D11), or paletted format has mip 0 only unless prebuilt mips are uploaded.
#ifdef __vita__
    // sceGxm does not generate runtime mip chains (generate_mips is a no-op): allocate mip 0 only when the
    // pixels do not already carry a mip chain, avoiding +33% dead CDRAM and preserving update_texture() renaming.
    constexpr bool can_generate_mips = false;
#else
    constexpr bool can_generate_mips = true;
#endif
    const int levels = upload_mips ? held
                     : can_generate_mips && !was_decoded && upload_format != gfx::Format::A8 &&
                               !gfx::is_block(upload_format) && !gfx::is_paletted(upload_format)
                           ? mip_count
                           : 1;
    d.mips = std::max(1, levels);
    d.fast_memory_only = fast_memory_only;
    d.no_reclaim = no_reclaim;
    if (!tex || tex->desc.width != d.width || tex->desc.height != d.height || tex->desc.format != d.format ||
        tex->desc.mips != d.mips)
        tex = dev->create_texture(d, nullptr);
    if (!tex) {
        if (!optional_prewarm) {
            upload_failed_frame = player::state.frame_count;
        } else if (source && !readable) {
            // Optional prewarm failed: don't hold decoded texels in C-heap RAM.
            std::vector<uint8_t>().swap(pixels);
            source_loaded = false;
            clear_stored();
            pixels_level = 0;
            pixels_have_mips = false;
            dirty = true;
        }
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
    log_if_spilled("Texture2D(gpu)", name, dev, tex.get(), false, readable, upload_origin);
    return tex.get();
}

gfx::Texture* Texture2D::upload_stored(gfx::Device* dev, bool fast_memory_only, bool no_reclaim,
                                       bool allow_staged_retry) {
    // A substitution pack's texels (texture_subst.h): powers of two, at most 4096, in a format the device samples,
    // with their own mip chain, uploaded as they are. A device whose largest side is smaller starts at the first mip
    // that fits, if the chain has it.
    auto side = [](int s, int l) { return std::max(1, s >> l); };
    if (staged_image && !staged_image_linear) {
        // The device's memory image, staged ahead or decoded into device scratch (texture_subst.h): the texture as it
        // was made for, copied in whole.
        gfx::TextureDesc d;
        d.width = stored_width;
        d.height = stored_height;
        d.format = pixel_format;
        d.mips = std::max(1, stored_mips);
        d.fast_memory_only = fast_memory_only;
        d.no_reclaim = no_reclaim;
        if (!tex || tex->desc.width != d.width || tex->desc.height != d.height || tex->desc.format != d.format ||
            tex->desc.mips != d.mips)
            tex = dev->create_texture(d, nullptr);
        if (!tex) {
            if (!fast_memory_only && !no_reclaim) {
                upload_failed_frame = player::state.frame_count;
                if (source && !readable) {
                    // Release temporary device/scratch image so it does not stay resident across frames.
                    clear_stored();
                    source_loaded = false;
                    dirty = true;
                }
            } else {
                // Optional prewarm: the image goes; a use reads the texels again.
                clear_stored();
                source_loaded = false;
                dirty = true;
            }
            return nullptr;
        }
        if (dev->upload_device_image(tex.get(), *staged_image)) {
            dirty = false;
            staged_image.reset();  // the stored size stays: sampled_size
            staged_image_linear = false;
            log_if_spilled("Texture2D(subst)", name, dev, tex.get(), true, readable, upload_origin);
            return tex.get();
        }
        // Not an image this texture takes (never expected: the device made it for this description): read again once.
        RERROR("texture", "%s: the device didn't take its staged memory image; %s", name.c_str(),
               (allow_staged_retry && source) ? "its texels are read again" : "upload aborted");
        clear_stored();
        tex.reset();
        if (allow_staged_retry && source) {
            source_loaded = false;
            dirty = true;
            return gpu_upload(fast_memory_only, no_reclaim, /*allow_staged_retry=*/false);
        }
        dirty = false;
        return nullptr;
    }
    const uint8_t* src_data = staged_image ? staged_image->data() : pixels.data();
    size_t src_size = staged_image ? staged_image->size() : pixels.size();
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
            if (pos + n > src_size || !bc::decode(d.format, side(d.width, m), side(d.height, m), src_data + pos, n,
                                                  level_rgba))
                break;
            rgba.insert(rgba.end(), level_rgba.begin(), level_rgba.end());
            pos += n;
        }
        staged_image.reset();
        staged_image_linear = false;
        pixels = std::move(rgba);
        src_data = pixels.data();
        src_size = pixels.size();
        pixel_format = d.format = gfx::Format::RGBA8;
        pos = 0;
    }
    if (!dev->texture_supported(d) && gfx::is_paletted(d.format)) {
        std::vector<uint8_t> rgba;
        if (d.mips == 1 && pos <= src_size &&
            texture_subst::expand_paletted_to_rgba8(d.format, d.width, d.height, src_data + pos, src_size - pos,
                                                    rgba)) {
            staged_image.reset();
            staged_image_linear = false;
            pixels = std::move(rgba);
            src_data = pixels.data();
            src_size = pixels.size();
            pixel_format = d.format = gfx::Format::RGBA8;
            pos = 0;
        }
    }
    if (!dev->texture_supported(d)) {
        RERROR("texture", "%s: stored %dx%d format %d isn't a texture the device takes", name.c_str(), d.width, d.height,
               int(d.format));
        staged_image.reset();
        staged_image_linear = false;
        std::vector<uint8_t>().swap(pixels);
        dirty = false;
        return tex.get();
    }
    d.fast_memory_only = fast_memory_only;
    d.no_reclaim = no_reclaim;
    if (!tex || tex->desc.width != d.width || tex->desc.height != d.height || tex->desc.format != d.format ||
        tex->desc.mips != d.mips)
        tex = dev->create_texture(d, nullptr);
    if (!tex) {
        if (!fast_memory_only && !no_reclaim) {
            upload_failed_frame = player::state.frame_count;
            if (staged_image && source && !readable) {
                clear_stored();
                source_loaded = false;
                dirty = true;
            }
        } else if (source && !readable) {
            // Optional prewarm failed: drop the staged substitution texels so C-heap stays free.
            std::vector<uint8_t>().swap(pixels);
            source_loaded = false;
            clear_stored();
            pixels_level = 0;
            pixels_have_mips = false;
            dirty = true;
        }
        return nullptr;
    }
    dirty = false;
    for (int m = 0; m < d.mips; m++) {
        const size_t n = gfx::image_size(d.format, side(d.width, m), side(d.height, m));
        if (pos + n > src_size) break;
        dev->update_texture(tex.get(), m, src_data + pos);
        pos += n;
    }
    // Nothing on the CPU reads these texels: they aren't the asset's pixels, and a substituted texture isn't readable
    // (a readable asset is substituted only when its port approved it, and is then created not readable).
    // Release any temporary linear decode scratch immediately so it never stays resident.
    staged_image.reset();
    staged_image_linear = false;
    std::vector<uint8_t>().swap(pixels);
    log_if_spilled("Texture2D(subst)", name, dev, tex.get(), true, readable, upload_origin);
    return tex.get();
}

// --- Cubemap -----------------------------------------------------------------------------

Cubemap::~Cubemap() {
    begin_destroy();
    if (!retired_) forget_texture(this);
}

void Cubemap::on_retire() {
    bump_texture_state_generation();
    forget_texture(this);
    tex.reset();
    source = {};
    assets::note_possible_retired_bundle_release();
}

gfx::Texture* Cubemap::gpu() {
    if (tex || !source || upload_failed_frame == player::state.frame_count) return tex.get();
    auto* dev = device();
    if (!dev) return nullptr;

    auto& db = assets::db();
    serialize::ScopedSourceRead lookup(db, source, source_info);
    serialize::unity::Cubemap t;
    if (!db.load(lookup.handle, t)) return nullptr;
    gfx::TextureDesc d;
    bool expand;
    // Each face has its own complete mip chain, largest to smallest. Use serialized
    // sizes for offsets even when decoding expands the pixels (e.g. RGB24).
    const uint64_t face_bytes = fmt::mip_offset(t.texture_format, width, height, mip_count);
    const bool streamed = !t.stream_data.empty();
    const uint64_t available = streamed ? t.stream_data.size : uint64_t(t.image_data.size);
    if (!fmt::mip_layout(t.texture_format, d.format, expand) || !face_bytes || face_bytes * 6 != available) {
        RWARN("texture", "%s: unsupported or incomplete Cubemap (format %d)", name.c_str(), t.texture_format);
        source = {};
        return nullptr;
    }
    const int max_side = std::max(1, std::min(dev->max_cubemap_side(d.format), dev->max_texture_side()));
    int start_mip = 0;
    while (start_mip + 1 < mip_count && (width >> start_mip) > max_side) ++start_mip;
    d.width = d.height = std::max(1, width >> start_mip);
    d.mips = std::max(1, mip_count - start_mip);
    // When the smallest stored mip still exceeds max_side (single-mip skyboxes/cookies or partial
    // mip chains with d.mips == 1), CPU box-downsample uncompressed 8-bit UNorm faces in-place.
    int cpu_shrink = 0;
    int cpu_channels = 0;
    if (d.mips == 1 && d.width > max_side) {
        if (d.format == gfx::Format::RGBA8 || d.format == gfx::Format::BGRA8) cpu_channels = 4;
        else if (d.format == gfx::Format::RG8) cpu_channels = 2;
        else if (d.format == gfx::Format::A8 || d.format == gfx::Format::R8) cpu_channels = 1;
        if (cpu_channels > 0) {
            cpu_shrink = fmt::fit_level(d.width, d.width, max_side);
            d.width = d.height = std::max(1, d.width >> cpu_shrink);
        }
    }
    if (d.width > dev->max_texture_side()) {
        RERROR("texture", "%s: Cubemap %dx%d (format %d) exceeds device max texture side %d", name.c_str(),
               d.width, d.height, int(d.format), dev->max_texture_side());
        source = {};
        return nullptr;
    }
    const fmt::DataReader read = [&](uint64_t off, void* dst, size_t len) {
        return streamed ? db.read_stream_range(source.file, t.stream_data, off, dst, len)
                        : db.read_blob_range(source.file, t.image_data, off, dst, len);
    };
    tex = dev->create_cubemap(d, [&](int face, int mip, std::vector<uint8_t>& pixels) {
        const int src_mip = mip + start_mip;
        int cur_w = std::max(1, width >> src_mip);
        int cur_h = cur_w;
        const uint64_t offset = face * face_bytes + fmt::mip_offset(t.texture_format, width, height, src_mip);
        try {
            if (!fmt::decode_mip_stream(t.texture_format, cur_w, cur_h, offset, read, pixels)) return false;
            if (cpu_shrink > 0 && !fmt::box_downsample_unorm(pixels, cur_w, cur_h, cpu_channels, cpu_shrink))
                return false;
        } catch (const std::bad_alloc&) {
            std::vector<uint8_t>().swap(pixels);
            return false;
        }
        return true;
    });
    if (!tex) upload_failed_frame = player::state.frame_count;
    else log_if_spilled("Cubemap", name, dev, tex.get(), false, false);
    return tex.get();
}

// --- RenderTexture -----------------------------------------------------------------------

void RenderTexture::on_retire() {
    on_render_texture_retiring(this);
    bump_render_texture_state_generation();
    forget_temporary(this);
    forget_texture(this);
    unbind_render_target(this);
    color.reset();
    depth.reset();
}

RenderTexture::~RenderTexture() {
    begin_destroy();
    if (!retired_) {
        on_render_texture_retiring(this);
        forget_temporary(this);
        forget_texture(this);
        unbind_render_target(this);
    }
}

void RenderTexture::apply_descriptor(const RenderTextureDescriptor& d) {
    flush_deferred_blit_for(this);
    const bool size_changed = (width != d.width || height != d.height);
    width = d.width;
    height = d.height;
    msaa = d.msaa;
    volume_depth = d.volume;
    mip_count = d.mips;
    color_format = d.gformat;
    graphics_format = d.gformat;
    stencil_format = d.stencil;
    depth_format = d.depth;
    dimension = d.dimension;
    shadow_sampling = d.shadow;
    vr_usage = d.vr;
    creation_flags = d.flags;
    memoryless = d.memoryless;
    use_mipmap = (d.flags & 1u) != 0;
    auto_generate_mips = (d.flags & 2u) != 0;
    srgb = (d.flags & 4u) != 0;
    if (size_changed) bump_render_texture_state_generation();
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

bool RenderTexture::create_on(gfx::Device* dev, bool fast_memory_only, bool no_reclaim) {
    if (is_deferred_blit_dst(this)) flush_deferred_blit_for(this);
    released = false;
    if (!dev || width <= 0 || height <= 0) return false;
    int levels = use_mipmap ? std::max(1, mip_count < 1 ? mip_levels(width, height) : mip_count) : 1;
    bool want_color = color_format != fmt::None;
    bool want_depth = depth_format != fmt::None;
    const bool optional_prewarm = fast_memory_only || no_reclaim;
    gfx::Format cf = fmt::to_device(color_format), df = fmt::to_device(depth_format);
    // ARGB64 is normalized. Preserve its blend range on devices without 16-bit UNorm targets.
    if (want_color && cf == gfx::Format::RGBA16_UNorm) {
        gfx::TextureDesc probe;
        probe.width = width;
        probe.height = height;
        probe.format = cf;
        probe.render_target = true;
        if (!dev->texture_supported(probe)) cf = gfx::Format::RGBA8;
    }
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
        flush_deferred_blit_for(this);
        gfx::TextureDesc d;
        d.width = width;
        d.height = height;
        d.mips = levels;
        d.format = cf;
        d.render_target = true;
        d.fast_memory_only = fast_memory_only;
        d.no_reclaim = no_reclaim;
        buffer_token = 0;
        color = dev->create_texture(d, nullptr);
        created_color_format = color ? cf : gfx::Format::Unknown;
        created_gformat = color ? color_format : fmt::None;
        created_mips = color ? levels : 0;
        bump_render_texture_state_generation();
        if (color) log_if_spilled(temporary ? "RenderTexture(temp)" : "RenderTexture", name, dev, color.get(), false, false);
        if (!color && optional_prewarm) {
            depth.reset();
            return false;
        }
    } else if (want_color && color) {
        // Reused existing device color texture (e.g., Unity GraphicsFormat changed to another format
        // mapping to the same device gfx::Format); keep created_gformat/created_mips synchronized so
        // attachments_ready() holds immediately after create_on().
        created_gformat = color_format;
        if (color->desc.mips == levels) created_mips = levels;
    }
    if (!want_color) {
        flush_deferred_blit_for(this);
        buffer_token = 0;
        if (color) bump_render_texture_state_generation();
        color.reset();
        created_color_format = gfx::Format::Unknown;
        created_gformat = fmt::None;
        created_mips = 0;
    }
    if (want_depth && (!depth || depth->desc.width != width || depth->desc.height != height ||
                       depth->desc.format != df || depth->desc.sample_depth != sample_depth)) {
        gfx::TextureDesc d;
        d.width = width;
        d.height = height;
        d.format = df;
        d.render_target = true;
        d.sample_depth = sample_depth;
        d.no_reclaim = no_reclaim || sample_depth;
        buffer_token = 0;
        depth = dev->create_texture(d, nullptr);
        if (depth && sample_depth) bump_render_texture_state_generation();
        if (!depth && optional_prewarm) {
            color.reset();
            created_color_format = gfx::Format::Unknown;
            created_gformat = fmt::None;
            created_mips = 0;
            return false;
        }
    }
    if (!want_depth && depth) {
        buffer_token = 0;
        depth.reset();
    }
    return created();
}

bool RenderTexture::attachments_ready() const {
    if (!color && !depth) return false;
    if (color_format != fmt::None) {
        const int levels = use_mipmap ? std::max(1, mip_count < 1 ? mip_levels(width, height) : mip_count) : 1;
        if (!color || color->desc.width != width || color->desc.height != height ||
            created_gformat != color_format || (color->desc.mips != levels && created_mips != levels))
            return false;
    } else if (color) {
        return false;
    }
    if (depth_format != fmt::None) {
        if (!depth || depth->desc.width != width || depth->desc.height != height ||
            depth->desc.format != fmt::to_device(depth_format) || depth->desc.sample_depth != sample_depth)
            return false;
    } else if (depth) {
        return false;
    }
    return true;
}

void RenderTexture::release() {
    on_render_texture_releasing(this);
    unbind_render_target(this);
    buffer_token = 0;
    if (color || depth) bump_render_texture_state_generation();
    color.reset();
    depth.reset();
    created_color_format = gfx::Format::Unknown;
    created_gformat = fmt::None;
    created_mips = 0;
    released = false;
}

gfx::Texture* RenderTexture::gpu() {
    if (is_deferred_blit_dst(this)) flush_deferred_blit_for(this);
    if (released || !attachments_ready()) create();
    if (color) return color.get();
    return (depth && depth->desc.sample_depth) ? depth.get() : nullptr;
}

// --- factories ---------------------------------------------------------------------------

namespace {

void set_texture_header(Texture* tex, serialize::unity::Texture2D& t) {
    tex->name = std::move(t.name);
    tex->width = t.width;
    tex->height = t.height;
    tex->mip_count = std::max(1, t.mip_count);
    tex->graphics_format = fmt::from_texture_format(t.texture_format, false);
    tex->filter = t.filter_mode;
    tex->aniso = t.aniso;
    tex->mip_bias = t.mip_bias;
    tex->wrap_u = t.wrap_u;
    tex->wrap_v = t.wrap_v;
    tex->wrap_w = t.wrap_w;
}

Object* load_texture2d(serialize::ObjectHandle h) {
    serialize::unity::Texture2D t;
    if (!assets::db().load(h, t)) return nullptr;
    auto* tex = new Texture2D();
    tex->source = serialize::ObjectRef::from(h);
    tex->source_info.remember(h);
    texture_subst::remember_bound_header(*tex, t);
    set_texture_header(tex, t);
    tex->texture_format = t.texture_format;
    // A readable asset the port's substitution pack approved stays readable until its stored texels are actually used
    // (texture_subst::load clears it then); a refused substitution leaves it as the asset says, with its CPU copy.
    tex->readable = t.is_readable;
    tex->managed_class = render_classes().texture2d;
    return tex;
}

Object* load_cubemap(serialize::ObjectHandle h) {
    serialize::unity::Cubemap t;
    // Class 89 can store m_TextureDimension = 2. The six square images identify its faces.
    if (!assets::db().load(h, t) || t.image_count != 6 || t.width <= 0 || t.width != t.height ||
        t.mip_count < 1 || t.mip_count > mip_levels(t.width, t.height)) return nullptr;
    auto* tex = new Cubemap();
    tex->source = serialize::ObjectRef::from(h);
    tex->source_info.remember(h);
    set_texture_header(tex, t);
    return tex;
}

struct RenderTextureData {
    std::string name;
    int32_t width = 256;
    int32_t height = 256;
    int32_t color_format = fmt::R8G8B8A8_UNorm;
    int32_t depth_format = fmt::None;
    int32_t legacy_depth_format = 0;  // Unity <=2021 RenderTexture.m_DepthFormat (0=None, 1=16-bit, 2=24-bit, 3=32-bit)
    bool use_mipmap = false;
    int32_t filter = 1, aniso = 1, wrap_u = 1, wrap_v = 1, wrap_w = 1;
    float mip_bias = 0;
};
const serialize::Field kRenderTextureFields[] = {
    RADICAL_SER_FIELD_OPT(RenderTextureData, "m_Name", String, name),
    RADICAL_SER_FIELD_OPT(RenderTextureData, "m_Width", I32, width),
    RADICAL_SER_FIELD_OPT(RenderTextureData, "m_Height", I32, height),
    RADICAL_SER_FIELD_OPT(RenderTextureData, "m_ColorFormat", I32, color_format),
    RADICAL_SER_FIELD_OPT(RenderTextureData, "m_DepthStencilFormat", I32, depth_format),
    RADICAL_SER_FIELD_OPT(RenderTextureData, "m_DepthFormat", I32, legacy_depth_format),
    RADICAL_SER_FIELD_OPT(RenderTextureData, "m_MipMap", Bool, use_mipmap),
    RADICAL_SER_FIELD_OPT(RenderTextureData, "m_TextureSettings.m_FilterMode", I32, filter),
    RADICAL_SER_FIELD_OPT(RenderTextureData, "m_TextureSettings.m_Aniso", I32, aniso),
    RADICAL_SER_FIELD_OPT(RenderTextureData, "m_TextureSettings.m_MipBias", F32, mip_bias),
    RADICAL_SER_FIELD_OPT(RenderTextureData, "m_TextureSettings.m_WrapU|m_TextureSettings.m_WrapMode", I32, wrap_u),
    RADICAL_SER_FIELD_OPT(RenderTextureData, "m_TextureSettings.m_WrapV|m_TextureSettings.m_WrapMode", I32, wrap_v),
    RADICAL_SER_FIELD_OPT(RenderTextureData, "m_TextureSettings.m_WrapW|m_TextureSettings.m_WrapMode", I32, wrap_w),
};
const serialize::FieldTable kRenderTextureTable = {
    "RenderTexture", kRenderTextureFields,
    static_cast<uint32_t>(sizeof(kRenderTextureFields) / sizeof(kRenderTextureFields[0]))};

Object* load_render_texture(serialize::ObjectHandle h) {
    RenderTextureData d;
    if (!assets::db().load_into(h, kRenderTextureTable, &d)) return nullptr;
    if (d.depth_format == fmt::None && d.legacy_depth_format > 0) {
        switch (d.legacy_depth_format) {
            case 1: d.depth_format = fmt::D16_UNorm; break;
            case 2: d.depth_format = fmt::D24_UNorm_S8_UInt; break;
            case 3: d.depth_format = fmt::D32_SFloat_S8_UInt; break;
            default: d.depth_format = fmt::D24_UNorm_S8_UInt; break;
        }
    }
    auto* rt = new RenderTexture();
    rt->name = std::move(d.name);
    rt->width = d.width;
    rt->height = d.height;
    rt->color_format = d.color_format;
    rt->depth_format = d.depth_format;
    rt->use_mipmap = d.use_mipmap;
    rt->filter = d.filter;
    rt->aniso = d.aniso;
    rt->mip_bias = d.mip_bias;
    rt->wrap_u = d.wrap_u;
    rt->wrap_v = d.wrap_v;
    rt->wrap_w = d.wrap_w;
    rt->managed_class = render_classes().render_texture;
    return rt;
}

const bool g_registered = (assets::register_factory(ClassID::Texture2D, load_texture2d),
                           assets::register_factory(ClassID::Cubemap, load_cubemap),
                           assets::register_factory(ClassID::RenderTexture, load_render_texture), true);

}  // namespace

}  // namespace radical::render
