#include "text/font.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <mutex>

#include "assets/asset_bundle.h"
#include "assets/assets.h"
#include "core/log.h"
#include "core/mutex.h"
#include "player/player.h"
#include "render/formats.h"
#include "render/objects.h"
#include "render/properties.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "serialize/asset_db.h"
#include "serialize/classes.h"
#include "text/raster.h"
#include "text/sfnt.h"

namespace radical::text {

namespace ser = serialize;
namespace u = serialize::unity;

namespace {
platform::Mutex g_reloadable_mu;
Font* g_reloadable_head = nullptr;
Font* g_reloadable_tail = nullptr;
std::atomic<size_t> g_reloadable_faces{0};

uint64_t current_frame_number() {
    return player::state.frame_count > 0 ? uint64_t(player::state.frame_count) : 0;
}
}  // namespace

Font::Font() : Object(ClassID::Font, DeferRegister{}) { register_object(); }

Font::~Font() {
    {
        std::lock_guard<platform::Mutex> lk(g_reloadable_mu);
        unlink_reloadable_locked();
    }
    begin_destroy();
}

void Font::link_reloadable_locked() noexcept {
    if (face_counted_) return;
    reloadable_prev_ = g_reloadable_tail;
    reloadable_next_ = nullptr;
    if (g_reloadable_tail) g_reloadable_tail->reloadable_next_ = this;
    else g_reloadable_head = this;
    g_reloadable_tail = this;
    face_counted_ = true;
    g_reloadable_faces.fetch_add(1, std::memory_order_relaxed);
}

void Font::unlink_reloadable_locked() noexcept {
    if (!face_counted_) return;
    if (reloadable_prev_) reloadable_prev_->reloadable_next_ = reloadable_next_;
    else g_reloadable_head = reloadable_next_;
    if (reloadable_next_) reloadable_next_->reloadable_prev_ = reloadable_prev_;
    else g_reloadable_tail = reloadable_prev_;
    reloadable_prev_ = nullptr;
    reloadable_next_ = nullptr;
    face_counted_ = false;
    g_reloadable_faces.fetch_sub(1, std::memory_order_relaxed);
}

void Font::on_retire() {
    glyphs_.clear();
    shelves_.clear();
    std::unique_ptr<FontFace> gone;
    {
        std::lock_guard<platform::Mutex> lk(g_reloadable_mu);
        gone = std::move(face_);
        face_tried_ = false;
        unlink_reloadable_locked();
    }
    gone.reset();
    data_file = nullptr;
    ref_file = nullptr;
    std::vector<uint8_t>().swap(data_bytes);
    assets::note_possible_retired_bundle_release();
}

HeapBytes Font::native_bytes() const {
    HeapBytes h;
    h.add(sizeof(Font));
    {
        std::lock_guard<platform::Mutex> lk(g_reloadable_mu);
        if (face_) h.add(face_->memory_bytes());
    }
    h.add(vector_heap_bytes(data_bytes));
    h.add(vector_heap_bytes(character_rects_));
    h.add(vector_heap_bytes(character_rect_index_));
    h.add(vector_heap_bytes(kerning_values));
    h.add(vector_heap_bytes(font_names));
    for (const std::string& s : font_names) h.add(string_heap_bytes(s));
    h.add(vector_heap_bytes(fallback_refs));
    h.add(vector_heap_bytes(fallback_ids_));
    h.add(unordered_heap_bytes(glyphs_));
    h.add(vector_heap_bytes(shelves_));
    return h;
}

bool Font::is_face_reloadable_locked() const {
    if (!face_ || !data_bytes.empty() || data_blob.size == 0 || !data_file) return false;
    if (data_file->is_closing()) return false;
    if (assets::is_open() && assets::db().is_file_closing(data_file)) return false;
    return true;
}

bool Font::is_face_reloadable() const {
    std::lock_guard<platform::Mutex> lk(g_reloadable_mu);
    return is_face_reloadable_locked();
}

bool Font::has_loaded_face_for_test() const {
    std::lock_guard<platform::Mutex> lk(g_reloadable_mu);
    return face_ != nullptr;
}

size_t Font::release_face() {
    std::unique_ptr<FontFace> gone;
    size_t bytes = 0;
    {
        std::lock_guard<platform::Mutex> lk(g_reloadable_mu);
        if (!is_face_reloadable_locked() || face_pin_.load(std::memory_order_acquire) != 0) return 0;
        bytes = face_->raw_bytes();
        gone = std::move(face_);
        face_tried_ = false;
        unlink_reloadable_locked();
    }
    return bytes;
}

size_t Font::release_face_if_idle(uint64_t current_frame, uint64_t idle_frames, size_t min_bytes) {
    std::unique_ptr<FontFace> gone;
    size_t bytes = 0;
    {
        std::lock_guard<platform::Mutex> lk(g_reloadable_mu);
        if (!is_face_reloadable_locked() || face_pin_.load(std::memory_order_acquire) != 0) return 0;
        if (face_->raw_bytes() < min_bytes) return 0;
        if (current_frame < face_last_use_frame_ || current_frame - face_last_use_frame_ < idle_frames) return 0;
        bytes = face_->raw_bytes();
        gone = std::move(face_);
        face_tried_ = false;
        unlink_reloadable_locked();
    }
    return bytes;
}

size_t Font::evict_idle_faces(uint64_t current_frame, uint64_t idle_frames, size_t min_bytes) {
    if (g_reloadable_faces.load(std::memory_order_relaxed) == 0) return 0;
    size_t freed = 0;
    size_t count = 0;
    ObjectSnapshot snap = objects_of_class_raw(ClassID::Font);
    for (Object* o : snap) {
        if (!o || o->is_destroyed() || o->destroying) continue;
        auto* f = static_cast<Font*>(o);
        const size_t b = f->release_face_if_idle(current_frame, idle_frames, min_bytes);
        if (b > 0) {
            freed += b;
            count++;
        }
    }
    if (freed > 0) {
        RLOG("text", "evicted %zu idle font face%s (%.2f MiB / %.1f KiB)", count, count == 1 ? "" : "s",
             double(freed) / (1024.0 * 1024.0), double(freed) / 1024.0);
    }
    return freed;
}

size_t Font::evict_all_reloadable_faces() {
    if (g_reloadable_faces.load(std::memory_order_relaxed) == 0) return 0;
    size_t freed = 0;
    size_t count = 0;
    ObjectSnapshot snap = objects_of_class_raw(ClassID::Font);
    for (Object* o : snap) {
        if (!o || o->is_destroyed() || o->destroying) continue;
        auto* f = static_cast<Font*>(o);
        const size_t b = f->release_face();
        if (b > 0) {
            freed += b;
            count++;
        }
    }
    if (freed > 0) {
        RLOG("text", "evicted %zu reloadable font face%s (%.2f MiB / %.1f KiB)", count, count == 1 ? "" : "s",
             double(freed) / (1024.0 * 1024.0), double(freed) / 1024.0);
    }
    return freed;
}

size_t Font::try_evict_reloadable_for_oom() noexcept {
    if (g_reloadable_faces.load(std::memory_order_relaxed) == 0) return 0;
    constexpr size_t kBatch = 16;
    std::unique_ptr<FontFace> batch[kBatch];
    size_t total_freed = 0;
    for (;;) {
        size_t count = 0;
        {
            std::unique_lock<platform::Mutex> lk(g_reloadable_mu, std::try_to_lock);
            if (!lk.owns_lock()) break;
            for (Font* f = g_reloadable_head; f && count < kBatch;) {
                Font* next = f->reloadable_next_;
                if (!f->destroying && !f->is_destroyed() &&
                    f->face_pin_.load(std::memory_order_acquire) == 0 && f->face_ && f->data_bytes.empty() &&
                    f->data_blob.size > 0 && f->data_file && !f->data_file->is_closing()) {
                    total_freed += f->face_->raw_bytes();
                    batch[count++] = std::move(f->face_);
                    f->face_tried_ = false;
                    f->unlink_reloadable_locked();
                }
                f = next;
            }
        }
        if (count == 0) break;
        for (size_t i = 0; i < count; i++) batch[i].reset();
    }
    return total_freed;
}

size_t Font::reloadable_face_count_for_test() { return g_reloadable_faces.load(std::memory_order_relaxed); }

void Font::resolve_refs() {
    if (refs_resolved_) return;
    refs_resolved_ = true;
    if (!ref_file) return;
    if (auto* m = fast_object_cast<render::Material>(assets::load(ref_file, material_ref))) material_id_ = m->instance_id;
    if (auto* t = fast_object_cast<render::Texture2D>(assets::load(ref_file, texture_ref))) texture_id_ = t->instance_id;
    for (const u::PPtr& p : fallback_refs)
        if (auto* fb = fast_object_cast<Font>(assets::load(ref_file, p)); fb && fb != this)
            fallback_ids_.push_back(fb->instance_id);
}

void Font::for_each_ref_impl(void (*fn)(int32_t, void*), void* ctx) const {
    if (refs_resolved_) {
        if (material_id_) fn(material_id_, ctx);
        if (texture_id_) fn(texture_id_, ctx);
        for (int32_t id : fallback_ids_)
            if (id) fn(id, ctx);
        return;
    }
    if (!ref_file) return;
    if (material_ref.path_id != 0)
        if (auto* m = fast_object_cast<render::Material>(
                assets::find_loaded(ref_file, material_ref.file_id, material_ref.path_id)))
            fn(m->instance_id, ctx);
    if (texture_ref.path_id != 0)
        if (auto* t = fast_object_cast<render::Texture2D>(
                assets::find_loaded(ref_file, texture_ref.file_id, texture_ref.path_id)))
            fn(t->instance_id, ctx);
    for (const u::PPtr& p : fallback_refs) {
        if (p.path_id == 0) continue;
        if (auto* fb = fast_object_cast<Font>(assets::find_loaded(ref_file, p.file_id, p.path_id)); fb && fb != this)
            fn(fb->instance_id, ctx);
    }
}

void Font::set_character_rects(std::vector<CharacterRect> rects) {
    character_rects_ = std::move(rects);
    character_rect_index_.clear();
    character_rect_index_.reserve(character_rects_.size());
    for (size_t i = 0; i < character_rects_.size(); i++)
        character_rect_index_.push_back({character_rects_[i].index, uint32_t(i)});
    std::stable_sort(character_rect_index_.begin(), character_rect_index_.end(),
                     [](const RectIndex& a, const RectIndex& b) { return a.codepoint < b.codepoint; });
}

render::Material* Font::material() {
    resolve_refs();
    return material_id_ ? fast_object_cast<render::Material>(find_object(material_id_)) : nullptr;
}

void Font::set_material(render::Material* m) {
    resolve_refs();
    material_id_ = m ? m->instance_id : 0;
}

render::Texture2D* Font::texture() {
    resolve_refs();
    return texture_id_ ? fast_object_cast<render::Texture2D>(find_object(texture_id_)) : nullptr;
}

void Font::set_texture_for_test(render::Texture2D* t) {
    resolve_refs();
    texture_id_ = t ? t->instance_id : 0;
}

void Font::set_fallbacks_for_test(const std::vector<Font*>& fbs) {
    resolve_refs();
    fallback_ids_.clear();
    for (Font* fb : fbs)
        if (fb && fb != this) fallback_ids_.push_back(fb->instance_id);
}

std::vector<Font*> Font::fallbacks() {
    resolve_refs();
    std::vector<Font*> out;
    for (int32_t id : fallback_ids_)
        if (auto* f = fast_object_cast<Font>(find_object(id)); f && f != this) out.push_back(f);
    return out;
}

Font::ScopedFace Font::lock_face() {
    {
        std::lock_guard<platform::Mutex> lk(g_reloadable_mu);
        if (face_) {
            face_last_use_frame_ = current_frame_number();
            face_pin_.fetch_add(1, std::memory_order_relaxed);
            return ScopedFace(this, face_.get());
        }
        if (face_tried_) return {};
        face_tried_ = true;
    }
    std::vector<uint8_t> bytes;
    bool from_blob = false;
    if (!data_bytes.empty()) {
        bytes = data_bytes;
    } else if (data_blob.size > 0 && data_file) {
        bool ok = false;
        if (assets::is_open()) {
            ok = assets::db().read_blob(const_cast<ser::SerializedFile*>(data_file), data_blob, bytes);
        } else {
            bytes.resize(size_t(data_blob.size));
            ok = const_cast<ser::SerializedFile*>(data_file)->read_range(data_blob.file_offset, bytes.data(),
                                                                         bytes.size());
        }
        if (ok) from_blob = true;
        else bytes.clear();
    }
    if (bytes.empty()) return {};
    std::unique_ptr<FontFace> parsed = FontFace::parse(std::move(bytes));
    if (!parsed) {
        RWARN("text", "Font '%s': its font data isn't a TrueType or OpenType font this reads", name.c_str());
        return {};
    }
    cached_metrics_ = parsed->metrics();
    has_cached_metrics_ = true;
    face_has_kerning_ = parsed->has_kerning();
    std::lock_guard<platform::Mutex> lk(g_reloadable_mu);
    face_ = std::move(parsed);
    face_last_use_frame_ = current_frame_number();
    if (from_blob) link_reloadable_locked();
    face_pin_.fetch_add(1, std::memory_order_relaxed);
    return ScopedFace(this, face_.get());
}

void Font::line_metrics(int size, float& asc, float& desc, float& line_height, float& line_advance) {
    if (line_spacing > 0 && font_size > 0) {  // the asset's own metrics, at its size
        const float k = float(size) / font_size;
        asc = ascent * k;
        desc = descent * k;
        line_advance = line_spacing * k;
        // Unity's Custom Font inspector does not expose m_Descent, so custom bitmap fonts routinely serialize
        // m_Ascent > 0 with m_Descent == 0 and m_LineSpacing > m_Ascent. Only treat asc - desc as the single-line
        // height when descent is populated (< 0), or when a dynamic font's FontFace confirms descender == 0.
        bool has_valid_descent = descent < 0.0f;
        if (!has_valid_descent && descent == 0.0f && has_font_data()) {
            if (has_cached_metrics_) {
                if (cached_metrics_.descender == 0) has_valid_descent = true;
            } else if (ScopedFace f = lock_face(); f && f->metrics().descender == 0) {
                has_valid_descent = true;
            }
        }
        const float span = asc - desc;
        line_height = (has_valid_descent && span > 0.0f) ? span : line_advance;
        return;
    }
    FaceMetrics fm;
    bool have_metrics = false;
    if (has_cached_metrics_) {
        fm = cached_metrics_;
        have_metrics = true;
    } else if (ScopedFace f = lock_face()) {
        fm = f->metrics();
        have_metrics = true;
    }
    if (have_metrics) {
        const float k = float(size) / float(fm.units_per_em);
        asc = fm.ascender * k;
        desc = fm.descender * k;
        const float span = asc - desc;
        const float step = float(fm.ascender - fm.descender + fm.line_gap) * k;
        line_height = span > 0.0f ? span : (step > 0.0f ? step : float(size));
        line_advance = step > 0.0f ? step : line_height;
        return;
    }
    asc = float(size);
    desc = 0;
    line_height = float(size);
    line_advance = float(size);
}

const Font::CharacterRect* Font::rect_of(uint32_t cp) const {
    const auto it = std::lower_bound(character_rect_index_.begin(), character_rect_index_.end(), cp,
                                     [](const RectIndex& e, uint32_t c) { return e.codepoint < c; });
    return (it != character_rect_index_.end() && it->codepoint == cp) ? &character_rects_[it->slot] : nullptr;
}

bool Font::has_character(uint32_t cp) {
    if (!dynamic()) return rect_of(cp) != nullptr;
    if (ScopedFace f = lock_face(); f && f->glyph_index(cp)) return true;
    for (Font* fb : fallbacks()) {
        if (!fb->dynamic()) continue;
        if (ScopedFace f = fb->lock_face(); f && f->glyph_index(cp)) return true;
    }
    return false;
}

// --- the texture -----------------------------------------------------------------------------------------------------

void Font::setup_texture() {
    render::Texture2D* t = texture();
    if (t && t->pack_source >= 0) t = nullptr;  // a texture pack's stand-in isn't ours to fill
    if (!t) {
        t = new render::Texture2D();
        t->name = "Font Texture";
        t->managed_class = render::render_classes().texture2d;
        t->filter = 1;
        texture_id_ = t->instance_id;
        if (render::Material* m = material()) m->props.set_texture(render::property_id("_MainTex"), t);
    }
    atlas_w_ = atlas_h_ = kInitialAtlasSide;
    shelves_.clear();
    t->pixels.assign(size_t(atlas_w_) * size_t(atlas_h_), 0);
    sync_texture(true);
}

// The texture takes the atlas's size and pixels: Alpha8, one mip, kept on the CPU for the next glyphs, and no longer
// its asset's data (so Resources.UnloadAsset leaves it alone).
void Font::sync_texture(bool resized) {
    render::Texture2D* t = texture();
    if (!t) return;
    if (resized) {
        t->revoke_prewarm_eviction();
        t->width = atlas_w_;
        t->height = atlas_h_;
        t->mip_count = 1;
        t->texture_format = render::fmt::tex::Alpha8;
        t->graphics_format = render::fmt::R8_UNorm;
        t->pixel_format = gfx::Format::A8;
        t->pixels_have_mips = false;
        t->pixels_level = 0;
        t->clear_stored();
        t->readable = true;
        t->tex.reset();
        t->upload_failed_frame = INT64_MIN;
        render::bump_texture_state_generation();
        generation_++;
    }
    t->dirty = true;
}

int Font::padding() const { return std::clamp(character_padding, 0, kMaxPadding); }

bool Font::place(int w, int h, int& x, int& y) {
    const int pad = padding();
    if (w <= 0 || h <= 0 || int64_t(w) + 2 * pad > atlas_w_ || int64_t(h) + 2 * pad > atlas_h_) return false;
    Shelf* best = nullptr;
    for (Shelf& s : shelves_)
        if (s.height >= h && int64_t(s.x) + w + pad <= atlas_w_ && (!best || s.height < best->height)) best = &s;
    if (best && best->height <= h + h / 2 + 2) {
        x = best->x;
        y = best->y;
        best->x += w + pad;
        return true;
    }
    // A new shelf, a little taller than the glyph so the next ones of about its size share it.
    const int sh = std::min((h + 7) & ~7, std::max(h, atlas_h_ - 2 * pad));
    const int64_t sy = shelves_.empty() ? pad : int64_t(shelves_.back().y) + shelves_.back().height + pad;
    if (sy + sh + pad <= atlas_h_) {
        shelves_.push_back(Shelf{int(sy), sh, pad + w + pad});
        x = pad;
        y = int(sy);
        return true;
    }
    if (best) {  // a taller shelf than ideal still beats a rebuild
        x = best->x;
        y = best->y;
        best->x += w + pad;
        return true;
    }
    return false;
}

void Font::grow_or_reset() {
    render::Texture2D* t = texture();
    if (!t) return;
    rebuilt_ = true;
    if (atlas_w_ < kMaxAtlasSide || atlas_h_ < kMaxAtlasSide) {
        if (atlas_w_ <= atlas_h_) {  // wider: rows restrided
            const int nw = atlas_w_ * 2;
            std::vector<uint8_t> wide(size_t(nw) * size_t(atlas_h_), 0);
            for (int r = 0; r < atlas_h_; r++)
                std::memcpy(&wide[size_t(r) * nw], &t->pixels[size_t(r) * atlas_w_], size_t(atlas_w_));
            t->pixels = std::move(wide);
            atlas_w_ = nw;
        } else {  // taller: rows are bottom first, so the new ones go on top
            atlas_h_ *= 2;
            t->pixels.resize(size_t(atlas_w_) * size_t(atlas_h_), 0);
        }
        sync_texture(true);
        return;
    }
    // Full at the largest size: start over with the glyphs this frame uses, in a fixed order (by key: character,
    // size, style), so the result doesn't depend on the map's. Those that don't fit stay unplaced and are tried again
    // when next asked for.
    const uint64_t frame = uint64_t(player::state.frame_count);
    RLOG("text", "Font '%s': glyph texture full at %dx%d; rebuilt with this frame's glyphs", name.c_str(), atlas_w_,
         atlas_h_);
    std::fill(t->pixels.begin(), t->pixels.end(), 0);
    shelves_.clear();
    generation_++;
    std::vector<std::pair<uint64_t, Glyph>> keep;
    for (auto& [k, g] : glyphs_)
        if (g.last_use >= frame) keep.emplace_back(k, g);
    std::sort(keep.begin(), keep.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    glyphs_.clear();
    resetting_ = true;
    size_t unplaced = 0;
    for (auto& [k, g] : keep) {
        const bool was_drawn = g.rendered && g.x >= 0;  // one being rendered right now is placed by its caller
        Glyph& ng = glyphs_[k] = g;
        ng.x = ng.y = -1;
        ng.rendered = !(ng.found && ng.width > 0 && ng.height > 0);
        if (was_drawn &&
            !render_into_atlas(ng, uint32_t(k & 0xffffffffu), int((k >> 32) & 0xffff), int((k >> 48) & 3)))
            unplaced++;
    }
    resetting_ = false;
    if (unplaced)
        RWARN_ONCE("text", "Font '%s': this frame's glyphs don't all fit a %dx%d texture; %zu left out", name.c_str(),
                   atlas_w_, atlas_h_, unplaced);
    sync_texture(false);
}

bool Font::take_rebuilt() {
    const bool r = rebuilt_;
    rebuilt_ = false;
    return r;
}

// --- glyphs ----------------------------------------------------------------------------------------------------------

bool Font::render_into_atlas(Glyph& g, uint32_t cp, int size, int style) {
    Font* src = !g.source_id ? nullptr
                : (g.source_id == instance_id ? this : fast_object_cast<Font>(find_object(g.source_id)));
    Path path;
    int units_per_em = 0;
    {
        ScopedFace f = src ? src->lock_face() : ScopedFace{};
        if (!f) return false;
        if (!f->outline(g.glyph_index, path)) return false;
        units_per_em = f->metrics().units_per_em;
    }
    const RasterParams p = raster_params(*src, size, style);
    GlyphBitmap bm;
    rasterize(path, units_per_em, p, bm);
    g.left = bm.left;
    g.top = bm.top;
    g.width = bm.width;
    g.height = bm.height;
    if (bm.width <= 0 || bm.height <= 0) {
        g.rendered = true;  // nothing to place (a space, or a glyph too large to draw)
        return true;
    }
    if (atlas_w_ == 0 || !texture()) setup_texture();
    render::Texture2D* tex = texture();
    if (!tex || tex->pixels.size() != size_t(atlas_w_) * size_t(atlas_h_)) {  // changed under us: start over
        setup_texture();
        tex = texture();
        rebuilt_ = true;
    }
    int x, y;
    const int pad = padding();
    if (int64_t(bm.width) + 2 * pad > kMaxAtlasSide || int64_t(bm.height) + 2 * pad > kMaxAtlasSide) {
        RWARN_ONCE("text", "Font '%s': a %dx%d glyph is larger than the glyph texture can be", name.c_str(), bm.width,
                   bm.height);
        return false;  // never fits: not worth a rebuild
    }
    if (!place(bm.width, bm.height, x, y)) {
        if (resetting_) return false;
        grow_or_reset();
        while (!place(bm.width, bm.height, x, y)) {
            if (atlas_w_ >= kMaxAtlasSide && atlas_h_ >= kMaxAtlasSide) {
                RWARN_ONCE("text", "Font '%s': a %dx%d glyph doesn't fit the glyph texture", name.c_str(), bm.width,
                           bm.height);
                return false;
            }
            grow_or_reset();
        }
    }
    tex = texture();
    if (!tex || x < 0 || y < 0 || int64_t(x) + bm.width > atlas_w_ || int64_t(y) + bm.height > atlas_h_ ||
        tex->pixels.size() != size_t(atlas_w_) * size_t(atlas_h_))
        return false;
    g.x = x;
    g.y = y;
    g.rendered = true;
    uint8_t* px = tex->pixels.data();
    for (int r = 0; r < bm.height; r++)  // bitmap rows top first, texture rows bottom first
        std::memcpy(px + size_t(y + bm.height - 1 - r) * atlas_w_ + x, &bm.coverage[size_t(r) * bm.width],
                    size_t(bm.width));
    (void)cp;
    sync_texture(false);
    return true;
}

// The glyph's entry: whether some font has it, its advance and its bitmap box. Made on first ask, without rendering.
Font::Glyph* Font::entry(uint32_t cp, int size, int style) {
    size = std::clamp(size, 1, 1000);
    const uint64_t k = key(cp, size, style);
    if (auto it = glyphs_.find(k); it != glyphs_.end()) return &it->second;
    Glyph g;
    // This font's file, then its fallbacks'.
    Font* src = nullptr;
    ScopedFace src_face;
    uint32_t gi = 0;
    if (ScopedFace f = lock_face()) {
        gi = f->glyph_index(cp);
        if (gi) {
            src = this;
            src_face = std::move(f);
        }
    }
    if (!src)
        for (Font* fb : fallbacks()) {
            ScopedFace f = fb->lock_face();
            if (!f) continue;
            if (uint32_t fgi = f->glyph_index(cp)) {
                src = fb;
                src_face = std::move(f);
                gi = fgi;
                break;
            }
        }
    if (src && src_face) {
        FontFace* f = src_face.get();
        g.found = true;
        g.source_id = src->instance_id;
        g.glyph_index = gi;
        float adv = advance_pixels(f->advance(gi), size, f->metrics().units_per_em);
        if (style & kStyleBold) adv += float(embolden_pixels(size));
        g.advance = round_advance ? std::floor(adv + 0.5f) : adv;
        Path path;
        if (f->outline(gi, path)) {
            RasterParams p = raster_params(*src, size, style);
            if (!glyph_box(path, f->metrics().units_per_em, p, g.left, g.top, g.width, g.height))
                g.left = g.top = g.width = g.height = 0;
        }
    }
    return &(glyphs_[k] = g);
}

RasterParams Font::raster_params(const Font& source, int size, int style) {
    RasterParams p;
    p.pixel_size = size;
    p.mode = source.rendering_mode == 2 ? RasterMode::Mono : RasterMode::Smooth;
    p.oblique = (style & kStyleItalic) != 0;
    p.embolden = (style & kStyleBold) != 0;
    p.max_side = kMaxAtlasSide;
    return p;
}

// The glyph, used this frame: rendered into the texture if it isn't yet (or was left out of a rebuild).
Font::Glyph* Font::find_or_render(uint32_t cp, int size, int style) {
    Glyph* g = entry(cp, size, style);
    g->last_use = uint64_t(player::state.frame_count);
    if (g->found && !g->rendered && !resetting_) {
        // Rendered on a copy: a rebuild while it is placed re-renders the map's glyphs, not this one.
        Glyph copy = *g;
        const uint64_t k = key(cp, std::clamp(size, 1, 1000), style);
        render_into_atlas(copy, cp, std::clamp(size, 1, 1000), style);
        g = &(glyphs_[k] = copy);
    }
    return g;
}

bool Font::measure(uint32_t cp, int size, int style, GlyphQuad& out) {
    out = GlyphQuad{};
    if (!dynamic()) return glyph(cp, size, style, out);
    if (!has_cached_metrics_ && !lock_face()) return false;
    const Glyph* g = entry(cp, size, style);
    out.found = g->found;
    out.advance = g->advance;
    if (g->width > 0 && g->height > 0) {
        out.x0 = float(g->left);
        out.x1 = float(g->left + g->width);
        out.y1 = float(g->top);
        out.y0 = float(g->top - g->height);
    }
    return g->found;
}

void Font::quad_of(const Glyph& g, GlyphQuad& out) const {
    out.found = g.found;
    out.advance = g.advance;
    if (g.x < 0 || g.width <= 0 || g.height <= 0 || atlas_w_ <= 0) {
        out.x0 = out.x1 = out.y0 = out.y1 = 0;
        return;
    }
    out.x0 = float(g.left);
    out.x1 = float(g.left + g.width);
    out.y1 = float(g.top);
    out.y0 = float(g.top - g.height);
    const float u0 = float(g.x) / atlas_w_, u1 = float(g.x + g.width) / atlas_w_;
    const float vb = float(g.y) / atlas_h_, vt = float(g.y + g.height) / atlas_h_;
    const float us[4] = {u0, u1, u1, u0}, vs[4] = {vt, vt, vb, vb};
    std::memcpy(out.u, us, sizeof us);
    std::memcpy(out.v, vs, sizeof vs);
}

bool Font::glyph(uint32_t cp, int size, int style, GlyphQuad& out) {
    out = GlyphQuad{};
    if (!dynamic()) {
        const CharacterRect* r = rect_of(cp);
        if (!r) return false;
        out.found = true;
        out.advance = r->advance;
        out.x0 = r->vert[0];
        out.x1 = r->vert[0] + r->vert[2];
        out.y1 = r->vert[1];
        out.y0 = r->vert[1] + r->vert[3];
        if (out.y0 > out.y1) std::swap(out.y0, out.y1);
        const float ux0 = r->uv[0], ux1 = r->uv[0] + r->uv[2], vy0 = r->uv[1], vy1 = r->uv[1] + r->uv[3];
        if (!r->flipped) {
            const float us[4] = {ux0, ux1, ux1, ux0}, vs[4] = {vy1, vy1, vy0, vy0};
            std::memcpy(out.u, us, sizeof us);
            std::memcpy(out.v, vs, sizeof vs);
        } else {  // stored turned a quarter: the glyph's top runs along the rect's left
            const float us[4] = {ux0, ux0, ux1, ux1}, vs[4] = {vy0, vy1, vy1, vy0};
            std::memcpy(out.u, us, sizeof us);
            std::memcpy(out.v, vs, sizeof vs);
        }
        return true;
    }
    if (!has_cached_metrics_ && !lock_face()) return false;
    const Glyph* g = find_or_render(cp, size, style);
    if (!g) return false;
    quad_of(*g, out);
    return g->found;
}

float Font::kerning(uint32_t left, uint32_t right, int size) {
    if (!dynamic()) {
        const uint32_t pair = left << 16 | (right & 0xffff);
        auto it = std::lower_bound(kerning_values.begin(), kerning_values.end(), pair,
                                   [](const KerningPair& p, uint32_t v) { return p.pair < v; });
        return it != kerning_values.end() && it->pair == pair ? it->value : 0.0f;
    }
    if (has_cached_metrics_ && !face_has_kerning_) return 0.0f;
    ScopedFace f = lock_face();
    if (!f || !f->has_kerning()) return 0;
    const uint32_t a = f->glyph_index(left), b = f->glyph_index(right);
    if (!a || !b) return 0;
    const int units = f->kerning(a, b);
    if (!units) return 0;
    // FT_Get_Kerning (FT_KERNING_DEFAULT): scaled, then rounded to whole pixels.
    const int32_t v = to_26_6(float(units), scale_16_16(size, f->metrics().units_per_em));
    return float((v + 32) >> 6);
}

void Font::request(std::u16string_view chars, int size, int style) {
    if (!dynamic() || (!has_cached_metrics_ && !lock_face())) return;
    if (size <= 0) size = base_size();
    for (size_t i = 0; i < chars.size(); i++) {
        uint32_t c = chars[i];
        if (c >= 0xd800 && c < 0xdc00 && i + 1 < chars.size() && chars[i + 1] >= 0xdc00 && chars[i + 1] < 0xe000)
            c = 0x10000 + ((c - 0xd800) << 10) + (chars[++i] - 0xdc00);
        find_or_render(c, size, style);
    }
}

bool Font::character_info(uint32_t cp, int size, int style, CharacterRect& out, int& out_size, int& out_style) {
    out = CharacterRect{};
    out.index = cp;
    if (!dynamic()) {
        const CharacterRect* r = rect_of(cp);
        if (!r) return false;
        out = *r;
        out_size = 0;
        out_style = 0;
        return true;
    }
    if (size <= 0) size = base_size();
    auto it = glyphs_.find(key(cp, std::clamp(size, 1, 1000), style));
    if (it == glyphs_.end() || !it->second.found) return false;
    const Glyph& g = it->second;
    GlyphQuad q;
    quad_of(g, q);
    out.uv[0] = q.u[0];
    out.uv[1] = q.v[2];
    out.uv[2] = q.u[1] - q.u[0];
    out.uv[3] = q.v[0] - q.v[2];
    out.vert[0] = float(g.left);
    out.vert[1] = float(g.top);
    out.vert[2] = float(g.width);
    out.vert[3] = -float(g.height);
    out.advance = g.advance;
    out_size = size;
    out_style = style;
    return true;
}

// --- Font.textureRebuilt -------------------------------------------------------------------------------------------

void notify_texture_rebuilt(Font* font) {
    if (!font || font->is_destroyed()) return;
    Il2CppClass* k = assets::engine_class(int32_t(ClassID::Font));
    if (!k) return;
    Il2CppObject* wrapper = managed::wrapper_of(font);
    if (!wrapper) return;
    static Il2CppClass* cached_class = nullptr;
    static const MethodInfo* method = nullptr;
    static FieldInfo* field = nullptr;
    if (cached_class != k) {
        cached_class = k;
        method = il2cpp::il2cpp_class_get_method_from_name(k, "InvokeTextureRebuilt_Internal", 1);
        if (method && il2cpp::radical_method_invokable && !il2cpp::radical_method_invokable(method)) method = nullptr;
        field = !method && il2cpp::il2cpp_array_data_ptr ? il2cpp::il2cpp_class_get_field_from_name(k, "textureRebuilt")
                                                         : nullptr;
    }
    if (method) {
        void* args[1] = {wrapper};
        managed::invoke(method, nullptr, args, "Font.textureRebuilt");
        return;
    }
    if (!field) return;
    // dn2cpp kept no invoker for the [RequiredByNativeCode] method: call the event's delegates (Action<Font>) as the
    // method would, isolating exceptions per listener so other texts still rebuild.
    Il2CppObject* del = nullptr;
    il2cpp::il2cpp_field_static_get_value(field, &del);
    if (!del) return;
    managed::DispatchScope dispatch;
    managed::for_each_dn2cpp_delegate_entry(del, managed::object_header_size(), [wrapper](void* target, void* fn) {
        try {
            reinterpret_cast<void (*)(void*, Il2CppObject*)>(fn)(target, wrapper);
        } catch (...) {
            managed::record_delegate_exception("Font.textureRebuilt");
        }
    });
}

void populate(Font& font, std::u16string_view text, const TextSettings& settings, TextLayout& out,
              void (*notify)(Font*)) {
    for (int pass = 0;; pass++) {
        layout_text(font, text, settings, out);
        const uint64_t laid_out_at = font.atlas_generation();
        if (!font.take_rebuilt()) return;
        if (notify) notify(&font);  // texts sharing the font regenerate; they may grow its texture again
        if (font.is_destroyed() || font.atlas_generation() == laid_out_at || pass >= 3) return;
    }
}

// --- loading -------------------------------------------------------------------------------------------------------

namespace {

struct CharRectData {
    uint32_t index = 0;
    float uv[4] = {0, 0, 0, 0};
    float vert[4] = {0, 0, 0, 0};
    float advance = 0;
    bool flipped = false;
};
struct KernData {
    uint16_t first = 0, second = 0;
    float value = 0;
};
struct FontData {
    std::string name;
    float line_spacing = 0;
    u::PPtr material;
    float font_size = 16;
    u::PPtr texture;
    int32_t character_spacing = 0;
    int32_t character_padding = 1;
    std::vector<CharRectData> rects;
    std::vector<KernData> kerning;
    ser::BlobRef font_data;
    float ascent = 0, descent = 0;
    std::vector<std::string> names;
    std::vector<u::PPtr> fallbacks;
    int32_t rendering_mode = 0;
    bool round_advance = true;
};

#define F(T, path, kind, member) RADICAL_SER_FIELD(T, path, kind, member)
#define FO(T, path, kind, member) RADICAL_SER_FIELD_OPT(T, path, kind, member)
const ser::Field kRectFields[] = {
    F(CharRectData, "index", U32, index),
    F(CharRectData, "uv.x", F32, uv[0]),
    F(CharRectData, "uv.y", F32, uv[1]),
    F(CharRectData, "uv.width", F32, uv[2]),
    F(CharRectData, "uv.height", F32, uv[3]),
    F(CharRectData, "vert.x", F32, vert[0]),
    F(CharRectData, "vert.y", F32, vert[1]),
    F(CharRectData, "vert.width", F32, vert[2]),
    F(CharRectData, "vert.height", F32, vert[3]),
    F(CharRectData, "advance|width", F32, advance),
    FO(CharRectData, "flipped", Bool, flipped),
};
const ser::FieldTable kRectTable = {"CharacterInfo", kRectFields, sizeof(kRectFields) / sizeof(kRectFields[0])};
const ser::ArrayOps kRectVec = {&kRectTable, ser::vec_resize<std::vector<CharRectData>>,
                                ser::vec_at<std::vector<CharRectData>>};
const ser::Field kKernFields[] = {
    F(KernData, "first.first", U16, first),
    F(KernData, "first.second", U16, second),
    F(KernData, "second", F32, value),
};
const ser::FieldTable kKernTable = {"KerningPair", kKernFields, sizeof(kKernFields) / sizeof(kKernFields[0])};
const ser::ArrayOps kKernVec = {&kKernTable, ser::vec_resize<std::vector<KernData>>, ser::vec_at<std::vector<KernData>>};
const ser::Field kStringElemFields[] = {{"", ser::FieldKind::String, 0}};
const ser::FieldTable kStringElem = {"string", kStringElemFields, 1};
const ser::ArrayOps kStringVec = {&kStringElem, ser::vec_resize<std::vector<std::string>>,
                                  ser::vec_at<std::vector<std::string>>};
const ser::Field kPPtrElemFields[] = {{"", ser::FieldKind::Struct, 0, &u::PPtr::kFields}};
const ser::FieldTable kPPtrElem = {"PPtr", kPPtrElemFields, 1};
const ser::ArrayOps kPPtrVec = {&kPPtrElem, ser::vec_resize<std::vector<u::PPtr>>, ser::vec_at<std::vector<u::PPtr>>};

const ser::Field kFontFields[] = {
    F(FontData, "m_Name", String, name),
    FO(FontData, "m_LineSpacing", F32, line_spacing),
    RADICAL_SER_STRUCT_OPT(FontData, "m_DefaultMaterial", material, &u::PPtr::kFields),
    FO(FontData, "m_FontSize", F32, font_size),
    RADICAL_SER_STRUCT_OPT(FontData, "m_Texture", texture, &u::PPtr::kFields),
    FO(FontData, "m_CharacterSpacing", I32, character_spacing),
    FO(FontData, "m_CharacterPadding", I32, character_padding),
    RADICAL_SER_ARRAY_OPT(FontData, "m_CharacterRects", rects, &kRectVec),
    RADICAL_SER_ARRAY_OPT(FontData, "m_KerningValues", kerning, &kKernVec),
    FO(FontData, "m_FontData", BlobRef, font_data),
    FO(FontData, "m_Ascent", F32, ascent),
    FO(FontData, "m_Descent", F32, descent),
    RADICAL_SER_ARRAY_OPT(FontData, "m_FontNames", names, &kStringVec),
    RADICAL_SER_ARRAY_OPT(FontData, "m_FallbackFonts", fallbacks, &kPPtrVec),
    FO(FontData, "m_FontRenderingMode", I32, rendering_mode),
    FO(FontData, "m_ShouldRoundAdvanceValue", Bool, round_advance),
};
#undef F
#undef FO
const ser::FieldTable kFontTable = {"Font", kFontFields, sizeof(kFontFields) / sizeof(kFontFields[0])};

Object* load_font(ser::ObjectHandle h) {
    FontData d;
    if (!assets::db().load_into(h, kFontTable, &d)) return nullptr;
    auto* f = new Font();
    f->managed_class = assets::engine_class(int32_t(ClassID::Font));
    assets::adopt(h, f);
    f->name = std::move(d.name);
    f->line_spacing = d.line_spacing;
    f->font_size = d.font_size;
    f->ascent = d.ascent;
    f->descent = d.descent;
    f->character_spacing = d.character_spacing;
    f->character_padding = d.character_padding;
    f->rendering_mode = d.rendering_mode;
    f->round_advance = d.round_advance;
    f->font_names = std::move(d.names);
    f->data_file = h.file;
    f->data_blob = d.font_data;
    std::vector<Font::CharacterRect> rects;
    rects.reserve(d.rects.size());
    for (const CharRectData& r : d.rects) {
        Font::CharacterRect c;
        c.index = r.index;
        std::memcpy(c.uv, r.uv, sizeof c.uv);
        std::memcpy(c.vert, r.vert, sizeof c.vert);
        c.advance = r.advance;
        c.flipped = r.flipped;
        rects.push_back(c);
    }
    f->set_character_rects(std::move(rects));
    for (const KernData& k : d.kerning) f->kerning_values.push_back({uint32_t(k.first) << 16 | k.second, k.value});
    std::sort(f->kerning_values.begin(), f->kerning_values.end(),
              [](const Font::KerningPair& a, const Font::KerningPair& b) { return a.pair < b.pair; });
    // Loaded when first needed: the material and its texture are the objects font.material and its mainTexture give.
    f->ref_file = h.file;
    f->material_ref = d.material;
    f->texture_ref = d.texture;
    f->fallback_refs = std::move(d.fallbacks);
    return f;
}

const bool g_registered = (assets::register_factory(ClassID::Font, load_font), true);

}  // namespace

}  // namespace radical::text
