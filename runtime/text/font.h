// UnityEngine.Font: legacy font assets and the glyph texture their text draws from.
//
// A dynamic font (one with its font file, m_FontData) renders glyphs on request, at the size and style asked, into
// its own Alpha8 texture: the Texture2D its asset names (m_Texture, the one its material samples), resized and filled
// at run time as Unity's player does. Glyphs are packed on shelves with the asset's character padding between them.
// When the texture is full it grows (power-of-two sides, up to kMaxAtlasSide); at that size, it is cleared and
// refilled with only the glyphs used in the current frame. Either way texture coordinates change, so the font raises
// Font.textureRebuilt and the texts that use it regenerate (UI.Text listens through FontUpdateTracker).
//
// The texture counts as changed by a script (Texture2D::revoke_prewarm_eviction): Resources.UnloadAsset doesn't drop
// it and reload the asset's empty data over the glyphs.
//
// A font without font data ("custom" fonts) draws from its serialized character rects (m_CharacterRects) over its
// own texture.
//
// Glyphs are rendered the first time a text needs them and kept, so a steady frame renders none; the font file is
// read on first use, not at load.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/heap_bytes.h"
#include "core/object.h"
#include "serialize/classes.h"
#include "serialize/program.h"
#include "text/layout.h"
#include "text/raster.h"
#include "text/sfnt.h"

namespace radical::serialize {
class SerializedFile;
}
namespace radical::render {
class Material;
class Texture2D;
}  // namespace radical::render

namespace radical::text {

class FontFace;

constexpr int kInitialAtlasSide = 256;
constexpr int kMaxAtlasSide = 2048;
constexpr int kMaxPadding = 16;  // m_CharacterPadding beyond this is corrupt data

class Font final : public Object, public GlyphSource {
public:
    Font();
    ~Font() override;
    void on_retire() override;

    // As serialized (Unity's Font asset).
    float line_spacing = 0;  // at font_size
    float font_size = 16;
    float ascent = 0, descent = 0;
    int character_spacing = 0;
    int character_padding = 1;
    int rendering_mode = 0;  // FontRenderingMode: 0 Smooth, 1 HintedSmooth, 2 HintedRaster, 3 OSDefault
    bool round_advance = true;
    std::vector<std::string> font_names;
    // The asset's material (font.material), the texture it samples (m_Texture) and its fallback fonts, loaded on
    // first use and held by instance id. set_material is Font.material's setter.
    render::Material* material();
    void set_material(render::Material* m);
    render::Texture2D* texture();
    std::vector<Font*> fallbacks();
    // What it references, for Resources.UnloadUnusedAssets (only what is loaded already).
    template <class F>
    void for_each_ref(F&& f) const {
        auto invoke = [&](int32_t id) { f(id); };
        for_each_ref_impl([](int32_t id, void* ctx) { (*static_cast<decltype(invoke)*>(ctx))(id); }, &invoke);
    }
    // Where the references are (a loaded asset's file and PPtrs), resolved by the accessors above.
    serialize::SerializedFile* ref_file = nullptr;
    serialize::unity::PPtr material_ref, texture_ref;
    std::vector<serialize::unity::PPtr> fallback_refs;
    struct CharacterRect {  // UnityEngine.CharacterInfo of a custom font
        uint32_t index = 0;
        float uv[4] = {0, 0, 0, 0};    // x, y, width, height
        float vert[4] = {0, 0, 0, 0};  // x, y (top), width, height (negative: down)
        float advance = 0;
        bool flipped = false;
    };
    const std::vector<CharacterRect>& character_rects() const { return character_rects_; }
    void set_character_rects(std::vector<CharacterRect> rects);
    struct KerningPair {
        uint32_t pair;  // first << 16 | second (characters)
        float value;    // pixels at font_size
    };
    std::vector<KerningPair> kerning_values;  // sorted

    // The font file: in the asset's serialized file (read on first use), or bytes given at run time.
    const serialize::SerializedFile* data_file = nullptr;
    serialize::BlobRef data_blob;
    std::vector<uint8_t> data_bytes;
    bool has_font_data() const { return data_blob.size > 0 || !data_bytes.empty(); }

    // GlyphSource.
    bool dynamic() const override { return has_font_data(); }
    int base_size() const override { return std::max(1, int(font_size + 0.5f)); }
    void line_metrics(int size, float& asc, float& desc, float& line_height, float& line_advance) override;
    bool glyph(uint32_t codepoint, int size, int style, GlyphQuad& out) override;
    bool measure(uint32_t codepoint, int size, int style, GlyphQuad& out) override;
    float kerning(uint32_t left, uint32_t right, int size) override;

    // Font.HasCharacter: the font file (or a fallback's) has a glyph for it; a custom font, a rect.
    bool has_character(uint32_t codepoint);
    // Font.RequestCharactersInTexture for each character.
    void request(std::u16string_view chars, int size, int style);
    // Font.GetCharacterInfo for a character already in the texture (size 0: the font's size).
    bool character_info(uint32_t codepoint, int size, int style, CharacterRect& out, int& out_size, int& out_style);
    // Whether the texture was rebuilt (its coordinates changed) since the last call; clears the flag.
    bool take_rebuilt();
    // Bumped whenever texture coordinates change (the texture grew or was rebuilt).
    uint64_t atlas_generation() const { return generation_; }

    // Heap bytes this Font owns directly (including parsed FontFace if resident, excluding the separate Texture2D).
    HeapBytes native_bytes() const;

    // True when `face_` is loaded and backed by an open SerializedFile blob (not runtime `data_bytes`),
    // so dropping it frees the raw font buffer and subsequent uncached glyph requests reload it on demand.
    bool is_face_reloadable() const;
    // Drops `face_` if reloadable, returning raw font bytes freed (0 if not loaded or not reloadable).
    size_t release_face();
    // Evicts reloadable faces >= `min_bytes` that have been idle for at least `idle_frames` frames.
    static size_t evict_idle_faces(uint64_t current_frame, uint64_t idle_frames = 60, size_t min_bytes = 256u << 10);
    // Evicts all reloadable faces unconditionally (e.g. during UnloadUnusedAssets / before LoadScene).
    static size_t evict_all_reloadable_faces();
    // Non-blocking, zero-allocation eviction of reloadable FontFace buffers for operator new's OOM handler.
    // Uses try_lock on the intrusive reloadable-font registry and destroys evicted faces outside the lock.
    static size_t try_evict_reloadable_for_oom() noexcept;

    // TEST-ONLY: glyphs held, loaded face state, and the texture's size.
    bool has_loaded_face_for_test() const;
    static size_t reloadable_face_count_for_test();
    size_t glyph_count_for_test() const { return glyphs_.size(); }
    size_t placed_count_for_test() const {
        size_t n = 0;
        for (const auto& [k, g] : glyphs_) n += g.rendered && g.x >= 0;
        return n;
    }
    void atlas_size_for_test(int& w, int& h) const { w = atlas_w_, h = atlas_h_; }
    void set_texture_for_test(render::Texture2D* t);
    void set_fallbacks_for_test(const std::vector<Font*>& fbs);

private:
    struct Glyph {
        bool found = false;
        float advance = 0;
        int left = 0, top = 0, width = 0, height = 0;  // the bitmap box (top: above the baseline)
        int x = -1, y = -1;                            // in the texture, bottom-left, rows bottom first
        uint64_t last_use = 0;  // the frame it was last drawn (glyphs only measured don't count)
        bool rendered = false;  // in the texture (or nothing to draw); false: measured only, or left out of a rebuild
        int32_t source_id = 0;  // instance id of the font whose file drew it (this one or a fallback)
        uint32_t glyph_index = 0;
    };
    static uint64_t key(uint32_t cp, int size, int style) {
        return uint64_t(cp) | uint64_t(uint32_t(size) & 0xffff) << 32 | uint64_t(style & 3) << 48;
    }
    class ScopedFace {
    public:
        ScopedFace() = default;
        ScopedFace(Font* owner, FontFace* f) noexcept : owner_(owner), face_(f) {}
        ~ScopedFace() {
            if (owner_) owner_->face_pin_.fetch_sub(1, std::memory_order_release);
        }
        ScopedFace(const ScopedFace&) = delete;
        ScopedFace& operator=(const ScopedFace&) = delete;
        ScopedFace(ScopedFace&& o) noexcept : owner_(o.owner_), face_(o.face_) {
            o.owner_ = nullptr;
            o.face_ = nullptr;
        }
        ScopedFace& operator=(ScopedFace&& o) noexcept {
            if (this != &o) {
                if (owner_) owner_->face_pin_.fetch_sub(1, std::memory_order_release);
                owner_ = o.owner_;
                face_ = o.face_;
                o.owner_ = nullptr;
                o.face_ = nullptr;
            }
            return *this;
        }
        explicit operator bool() const noexcept { return face_ != nullptr; }
        FontFace* get() const noexcept { return face_; }
        FontFace* operator->() const noexcept { return face_; }

    private:
        Font* owner_ = nullptr;
        FontFace* face_ = nullptr;
    };
    ScopedFace lock_face();
    bool is_face_reloadable_locked() const;
    size_t release_face_if_idle(uint64_t current_frame, uint64_t idle_frames, size_t min_bytes);
    void link_reloadable_locked() noexcept;
    void unlink_reloadable_locked() noexcept;
    Glyph* entry(uint32_t cp, int size, int style);
    Glyph* find_or_render(uint32_t cp, int size, int style);
    static RasterParams raster_params(const Font& source, int size, int style);
    int padding() const;
    bool render_into_atlas(Glyph& g, uint32_t cp, int size, int style);
    bool place(int w, int h, int& x, int& y);
    void setup_texture();
    void grow_or_reset();
    void sync_texture(bool resized);
    const CharacterRect* rect_of(uint32_t cp) const;
    void quad_of(const Glyph& g, GlyphQuad& out) const;

    void resolve_refs();
    void for_each_ref_impl(void (*fn)(int32_t, void*), void* ctx) const;
    bool refs_resolved_ = false;
    int32_t material_id_ = 0, texture_id_ = 0;
    std::vector<int32_t> fallback_ids_;
    struct RectIndex {
        uint32_t codepoint = 0;
        uint32_t slot = 0;
    };
    std::vector<CharacterRect> character_rects_;   // original insertion/deserialization order
    std::vector<RectIndex> character_rect_index_;  // sorted by codepoint (stable_sort) for rect_of()
    std::unique_ptr<FontFace> face_;
    std::atomic<uint32_t> face_pin_{0};
    Font* reloadable_prev_ = nullptr;
    Font* reloadable_next_ = nullptr;
    bool face_tried_ = false;
    FaceMetrics cached_metrics_;
    bool has_cached_metrics_ = false;
    bool face_has_kerning_ = false;
    bool face_counted_ = false;
    uint64_t face_last_use_frame_ = 0;
    std::unordered_map<uint64_t, Glyph> glyphs_;
    struct Shelf {
        int y, height, x;
    };
    std::vector<Shelf> shelves_;
    int atlas_w_ = 0, atlas_h_ = 0;
    bool rebuilt_ = false;
    uint64_t generation_ = 0;
    bool resetting_ = false;
};

}  // namespace radical::text

namespace radical {
RADICAL_OBJECT_CAST_CLASS_ID(text::Font, ClassID::Font);
}

namespace radical::text {
// Raises Font.textureRebuilt for a font whose texture was rebuilt (Font.InvokeTextureRebuilt_Internal, or the event's
// delegate where the backend didn't keep that method). Call outside any layout in progress.
void notify_texture_rebuilt(Font* font);

// TextGenerator.Populate on a font: lays the text out, raises Font.textureRebuilt if that moved the font's glyphs, and
// lays it out again when the handlers (other texts regenerating) moved them once more, so the texture coordinates it
// returns are current. `notify` is notify_texture_rebuilt but for tests.
void populate(Font& font, std::u16string_view text, const TextSettings& settings, TextLayout& out,
              void (*notify)(Font*) = notify_texture_rebuilt);

// TEST-ONLY (bindings/text.cpp): TextGenerator native handle table counts.
size_t text_generator_live_count_for_test();
size_t text_generator_graveyard_size_for_test();
}  // namespace radical::text
