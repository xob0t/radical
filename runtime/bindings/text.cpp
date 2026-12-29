// Icalls of UnityEngine.Font and UnityEngine.TextGenerator (legacy text: UI.Text, and what lays out TextMesh): the
// native side is runtime/text (font.h, layout.h).
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

#include "bindings/direct.h"
#include "bindings/managed_list.h"
#include "bindings/marshal.h"
#include "core/log.h"
#include "core/native_handle_table.h"
#include "core/object.h"
#include "player/player.h"
#include "render/objects.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "text/font.h"
#include "text/layout.h"

using namespace radical;
using radical::managed::BlittableArrayWrapper;
using radical::managed::ManagedSpanWrapper;
using radical::text::Font;

namespace {

std::u16string_view span_u16(const ManagedSpanWrapper* s) {
    if (!s || !s->begin || s->length <= 0) return {};
    return {static_cast<const char16_t*>(s->begin), size_t(s->length)};
}

// UnityEngine.CharacterInfo.
struct ManagedCharacterInfo {
    int32_t index;
    float uv[4];
    float vert[4];
    float width;  // the advance
    int32_t size;
    int32_t style;
    bool flipped;
};
static_assert(sizeof(ManagedCharacterInfo) == 52, "UnityEngine.CharacterInfo layout");

ManagedCharacterInfo to_managed(const Font::CharacterRect& r, int size, int style) {
    ManagedCharacterInfo m{};
    m.index = int32_t(r.index);
    std::memcpy(m.uv, r.uv, sizeof m.uv);
    std::memcpy(m.vert, r.vert, sizeof m.vert);
    m.width = r.advance;
    m.size = size;
    m.style = style;
    m.flipped = r.flipped;
    return m;
}

using bindings::string_array;

std::vector<std::string> strings_of(Il2CppArray* arr) {
    std::vector<std::string> out;
    if (!arr) return out;
    auto** slots = static_cast<Il2CppString**>(managed::array_data(arr));
    for (uint32_t i = 0, n = il2cpp::il2cpp_array_length(arr); i < n; i++)
        out.push_back(slots[i] ? managed::to_utf8(slots[i]) : std::string());
    return out;
}

// Raises Font.textureRebuilt if the font's texture was rebuilt during the call (after the call's own work is done,
// so the handlers' regenerating texts find every glyph in place).
void after_font_work(Font* f) {
    if (f && f->take_rebuilt()) text::notify_texture_rebuilt(f);
}

}  // namespace

// --- Font ------------------------------------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Font::Internal_CreateFont_Injected(UnityEngine.Font,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, font_create, (Il2CppObject* self, ManagedSpanWrapper* name)) {
    auto* f = new Font();
    managed::bind_wrapper(f, self);
    f->name = managed::to_utf8(name);
}

RADICAL_ICALL("UnityEngine.Font::Internal_CreateFont(UnityEngine.Font,System.String)", void, font_create_direct,
              (Il2CppObject* self, Il2CppString* name)) {
    auto* f = new Font();
    managed::bind_wrapper(f, self);
    f->name = managed::to_utf8(name);
}

// new Font(path): a font file from disk.
RADICAL_ICALL("UnityEngine.Font::Internal_CreateFontFromPath_Injected(UnityEngine.Font,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, font_create_from_path, (Il2CppObject* self, ManagedSpanWrapper* path)) {
    auto* f = new Font();
    managed::bind_wrapper(f, self);
    const std::string p = managed::to_utf8(path);
    f->name = p.substr(p.find_last_of("/\\") + 1);
    if (FILE* file = std::fopen(p.c_str(), "rb")) {
        char buf[16384];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, file)) > 0) f->data_bytes.insert(f->data_bytes.end(), buf, buf + n);
        std::fclose(file);
    } else {
        RWARN("text", "new Font(\"%s\"): no such file", p.c_str());
    }
}

// Font.CreateDynamicFontFromOSFont: Radical has no operating system fonts; the font draws nothing.
RADICAL_ICALL("UnityEngine.Font::Internal_CreateDynamicFont(UnityEngine.Font,System.String[],System.Int32)", void,
              font_create_dynamic, (Il2CppObject* self, Il2CppArray* names, int32_t size)) {
    auto* f = new Font();
    managed::bind_wrapper(f, self);
    f->font_names = strings_of(names);
    if (!f->font_names.empty()) f->name = f->font_names[0];
    f->font_size = float(size > 0 ? size : 16);
    RLOG_ONCE("text", "Font.CreateDynamicFontFromOSFont: no operating system fonts; such fonts draw nothing");
}

// The built-in LegacyRuntime.ttf: not shipped with a game's data.
RADICAL_ICALL("UnityEngine.Font::GetDefault_Injected()", intptr_t, font_get_default, ()) { return 0; }

RADICAL_ICALL("UnityEngine.Font::GetOSFallbacks()", Il2CppArray*, font_get_os_fallbacks, ()) { return string_array({}); }
RADICAL_ICALL("UnityEngine.Font::GetOSInstalledFontNames()", Il2CppArray*, font_get_os_font_names, ()) {
    return string_array({});
}
RADICAL_ICALL("UnityEngine.Font::GetPathsToOSFonts()", Il2CppArray*, font_get_os_font_paths, ()) {
    return string_array({});
}
RADICAL_ICALL("UnityEngine.Font::IsFontSmoothingEnabled()", bool, font_smoothing_enabled, ()) { return true; }

RADICAL_ICALL("UnityEngine.Font::HasCharacter_Injected(System.IntPtr,System.Int32)", bool, font_has_character,
              (intptr_t self, int32_t c)) {
    auto* f = object_cast<Font>(self);
    return f && c >= 0 && f->has_character(uint32_t(c));
}

RADICAL_ICALL("UnityEngine.Font::RequestCharactersInTexture_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32,UnityEngine.FontStyle)",
              void, font_request_characters, (intptr_t self, ManagedSpanWrapper* chars, int32_t size, int32_t style)) {
    auto* f = object_cast<Font>(self);
    if (!f) return;
    f->request(span_u16(chars), size, style);
    after_font_work(f);
}

RADICAL_ICALL("UnityEngine.Font::GetCharacterInfo_Injected(System.IntPtr,System.Char,UnityEngine.CharacterInfo&,System.Int32,UnityEngine.FontStyle)",
              bool, font_get_character_info,
              (intptr_t self, uint16_t c, ManagedCharacterInfo* info, int32_t size, int32_t style)) {
    auto* f = object_cast<Font>(self);
    if (!f || !info) return false;
    Font::CharacterRect r;
    int out_size = 0, out_style = 0;
    const bool ok = f->character_info(c, size, style, r, out_size, out_style);
    *info = to_managed(r, out_size, out_style);
    return ok;
}

RADICAL_ICALL("UnityEngine.Font::get_ascent_Injected(System.IntPtr)", float, font_get_ascent, (intptr_t self)) {
    auto* f = object_cast<Font>(self);
    return f ? f->ascent : 0.0f;
}

RADICAL_ICALL("UnityEngine.Font::get_lineHeight_Injected(System.IntPtr)", float, font_get_line_height, (intptr_t self)) {
    auto* f = object_cast<Font>(self);
    return f ? f->line_spacing : 0.0f;
}

RADICAL_ICALL("UnityEngine.Font::get_fontSize_Injected(System.IntPtr)", int32_t, font_get_font_size, (intptr_t self)) {
    auto* f = object_cast<Font>(self);
    return f ? int32_t(f->font_size) : 0;
}

RADICAL_ICALL("UnityEngine.Font::get_dynamic_Injected(System.IntPtr)", bool, font_get_dynamic, (intptr_t self)) {
    auto* f = object_cast<Font>(self);
    return f && f->dynamic();
}

RADICAL_ICALL("UnityEngine.Font::get_material_Injected(System.IntPtr)", intptr_t, font_get_material, (intptr_t self)) {
    auto* f = object_cast<Font>(self);
    return managed::return_object(f ? f->material() : nullptr);
}

RADICAL_ICALL("UnityEngine.Font::set_material_Injected(System.IntPtr,System.IntPtr)", void, font_set_material,
              (intptr_t self, intptr_t mat)) {
    if (auto* f = object_cast<Font>(self)) f->set_material(object_cast<render::Material>(mat));
}

RADICAL_ICALL("UnityEngine.Font::get_material()", Il2CppObject*, font_get_material_direct, (Il2CppObject* self)) {
    auto* f = object_cast<Font>(managed::cached_ptr(self));
    return managed::wrapper_of(f ? f->material() : nullptr);
}

RADICAL_DIRECT_SET_OBJ("UnityEngine.Font::set_material(UnityEngine.Material)", font_set_material_direct,
                       font_set_material)
RADICAL_DIRECT_CALL1("UnityEngine.Font::HasCharacter(System.Int32)", bool, font_has_character_direct,
                     font_has_character, int32_t)
RADICAL_DIRECT_GET("UnityEngine.Font::get_fontSize()", int32_t, font_get_font_size_direct, font_get_font_size)
RADICAL_DIRECT_GET("UnityEngine.Font::get_dynamic()", bool, font_get_dynamic_direct, font_get_dynamic)

RADICAL_ICALL("UnityEngine.Font::get_fontNames_Injected(System.IntPtr)", Il2CppArray*, font_get_font_names,
              (intptr_t self)) {
    auto* f = object_cast<Font>(self);
    return string_array(f ? f->font_names : std::vector<std::string>{});
}

RADICAL_ICALL("UnityEngine.Font::set_fontNames_Injected(System.IntPtr,System.String[])", void, font_set_font_names,
              (intptr_t self, Il2CppArray* names)) {
    if (auto* f = object_cast<Font>(self)) f->font_names = strings_of(names);
}

// Font.characterInfo: a custom font's rects.
RADICAL_ICALL("UnityEngine.Font::get_characterInfo_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&)",
              void, font_get_character_infos, (intptr_t self, BlittableArrayWrapper* ret)) {
    std::vector<ManagedCharacterInfo> out;
    if (auto* f = object_cast<Font>(self))
        for (const Font::CharacterRect& r : f->character_rects()) out.push_back(to_managed(r, 0, 0));
    bindings::fill_blittable_array(ret, out);
}

RADICAL_ICALL("UnityEngine.Font::set_characterInfo_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, font_set_character_infos, (intptr_t self, ManagedSpanWrapper* infos)) {
    auto* f = object_cast<Font>(self);
    if (!f) return;
    std::vector<Font::CharacterRect> rects;
    if (infos && infos->begin && infos->length > 0) {
        const auto* src = static_cast<const ManagedCharacterInfo*>(infos->begin);
        rects.reserve(size_t(infos->length));
        for (int32_t i = 0; i < infos->length; i++) {
            Font::CharacterRect r;
            r.index = uint32_t(src[i].index);
            std::memcpy(r.uv, src[i].uv, sizeof r.uv);
            std::memcpy(r.vert, src[i].vert, sizeof r.vert);
            r.advance = src[i].width;
            r.flipped = src[i].flipped;
            rects.push_back(r);
        }
    }
    f->set_character_rects(std::move(rects));
}

// --- TextGenerator ---------------------------------------------------------------------------------------------------

namespace {

struct TextGeneratorHandle {
    text::TextLayout layout;
};

NativeHandleTable<TextGeneratorHandle>& text_generators() {
    return NativeHandleTable<TextGeneratorHandle>::global();
}

TextGeneratorHandle* handle(intptr_t p) { return text_generators().lookup(p); }

// Fills a managed List<T> of a blittable struct in place.
template <class T>
void fill_list(Il2CppObject* list, const std::vector<T>& v) {
    bindings::fill_list(list, v.data(), v.size(), "TextGenerator");
}

}  // namespace

namespace radical::text {
size_t text_generator_live_count_for_test() { return text_generators().live_count(); }
size_t text_generator_graveyard_size_for_test() { return text_generators().graveyard_size(); }
}  // namespace radical::text

RADICAL_ICALL("UnityEngine.TextGenerator::Internal_Create()", intptr_t, text_generator_create, ()) {
    return text_generators().create();
}

RADICAL_ICALL("UnityEngine.TextGenerator::Internal_Destroy(System.IntPtr)", void, text_generator_destroy, (intptr_t ptr)) {
    text_generators().destroy(ptr);
}

RADICAL_ICALL("UnityEngine.TextGenerator::Populate_Internal_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.IntPtr,UnityEngine.Color&,System.Int32,System.Single,System.Single,UnityEngine.FontStyle,System.Boolean,System.Boolean,System.Int32,System.Int32,System.Int32,System.Int32,System.Boolean,UnityEngine.TextAnchor,System.Single,System.Single,System.Single,System.Single,System.Boolean,System.Boolean,System.UInt32&)",
              bool, text_generator_populate,
              (intptr_t ptr, ManagedSpanWrapper* str, intptr_t font_ptr, const Color* color, int32_t font_size,
               float scale, float line_spacing, int32_t style, bool rich, bool best_fit, int32_t min_size,
               int32_t max_size, int32_t v_overflow, int32_t h_overflow, bool /*update_bounds*/, int32_t anchor,
               float extents_x, float extents_y, float pivot_x, float pivot_y, bool /*out_of_bounds*/,
               bool align_by_geometry, uint32_t* error)) {
    TextGeneratorHandle* h = handle(ptr);
    if (error) *error = 0;
    if (!h) return false;
    auto* f = object_cast<Font>(font_ptr);
    if (!f) {
        h->layout = text::TextLayout{};
        if (error) *error = 4;  // TextGenerationError.NoFont
        return false;
    }
    text::TextSettings s;
    if (color) s.color = text::Color4{color->r, color->g, color->b, color->a};
    s.font_size = font_size;
    s.scale_factor = scale;
    s.line_spacing = line_spacing;
    s.style = style;
    s.rich_text = rich;
    s.best_fit = best_fit;
    s.min_size = min_size;
    s.max_size = max_size;
    s.vertical_overflow = v_overflow;
    s.horizontal_overflow = h_overflow;
    s.anchor = anchor;
    s.extents_x = extents_x;
    s.extents_y = extents_y;
    s.pivot_x = pivot_x;
    s.pivot_y = pivot_y;
    s.align_by_geometry = align_by_geometry;
    if (!f->dynamic() && error) {  // the managed side has already warned and reset these
        if (font_size != 0) *error |= 1;  // CustomSizeOnNonDynamicFont
        if (style != 0) *error |= 2;      // CustomStyleOnNonDynamicFont
    }
    text::populate(*f, span_u16(str), s, h->layout);
    return true;
}

RADICAL_ICALL("UnityEngine.TextGenerator::get_rectExtents_Injected(System.IntPtr,UnityEngine.Rect&)", void,
              text_generator_rect_extents, (intptr_t ptr, Rect* ret)) {
    if (!ret) return;
    TextGeneratorHandle* h = handle(ptr);
    *ret = h ? Rect{h->layout.extents[0], h->layout.extents[1], h->layout.extents[2], h->layout.extents[3]}
             : Rect{0, 0, 0, 0};
}

RADICAL_ICALL("UnityEngine.TextGenerator::get_vertexCount_Injected(System.IntPtr)", int32_t, text_generator_vertex_count,
              (intptr_t ptr)) {
    TextGeneratorHandle* h = handle(ptr);
    return h ? int32_t(h->layout.verts.size()) : 0;
}

RADICAL_ICALL("UnityEngine.TextGenerator::get_characterCount_Injected(System.IntPtr)", int32_t,
              text_generator_character_count, (intptr_t ptr)) {
    TextGeneratorHandle* h = handle(ptr);
    return h ? int32_t(h->layout.chars.size()) : 0;
}

RADICAL_ICALL("UnityEngine.TextGenerator::get_lineCount_Injected(System.IntPtr)", int32_t, text_generator_line_count,
              (intptr_t ptr)) {
    TextGeneratorHandle* h = handle(ptr);
    return h ? int32_t(h->layout.lines.size()) : 0;
}

RADICAL_ICALL("UnityEngine.TextGenerator::get_fontSizeUsedForBestFit_Injected(System.IntPtr)", int32_t,
              text_generator_best_fit_size, (intptr_t ptr)) {
    TextGeneratorHandle* h = handle(ptr);
    return h ? h->layout.font_size_used : 0;
}

RADICAL_ICALL("UnityEngine.TextGenerator::GetVerticesInternal_Injected(System.IntPtr,System.Object)", void,
              text_generator_get_vertices, (intptr_t ptr, Il2CppObject* list)) {
    if (TextGeneratorHandle* h = handle(ptr)) fill_list(list, h->layout.verts);
}

RADICAL_ICALL("UnityEngine.TextGenerator::GetCharactersInternal_Injected(System.IntPtr,System.Object)", void,
              text_generator_get_characters, (intptr_t ptr, Il2CppObject* list)) {
    if (TextGeneratorHandle* h = handle(ptr)) fill_list(list, h->layout.chars);
}

RADICAL_ICALL("UnityEngine.TextGenerator::GetLinesInternal_Injected(System.IntPtr,System.Object)", void,
              text_generator_get_lines, (intptr_t ptr, Il2CppObject* list)) {
    if (TextGeneratorHandle* h = handle(ptr)) fill_list(list, h->layout.lines);
}

RADICAL_ICALL("UnityEngine.TextGenerator::GetVerticesArray_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&)",
              void, text_generator_get_vertices_array, (intptr_t ptr, BlittableArrayWrapper* ret)) {
    TextGeneratorHandle* h = handle(ptr);
    bindings::fill_blittable_array(ret, h ? h->layout.verts : std::vector<text::UIVertex>{});
}

RADICAL_ICALL("UnityEngine.TextGenerator::GetCharactersArray_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&)",
              void, text_generator_get_characters_array, (intptr_t ptr, BlittableArrayWrapper* ret)) {
    TextGeneratorHandle* h = handle(ptr);
    bindings::fill_blittable_array(ret, h ? h->layout.chars : std::vector<text::UICharInfo>{});
}

RADICAL_ICALL("UnityEngine.TextGenerator::GetLinesArray_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&)",
              void, text_generator_get_lines_array, (intptr_t ptr, BlittableArrayWrapper* ret)) {
    TextGeneratorHandle* h = handle(ptr);
    bindings::fill_blittable_array(ret, h ? h->layout.lines : std::vector<text::UILineInfo>{});
}

// Unity 2020 TextGenerator is a System.Object storing its native handle in m_Ptr.
static intptr_t text_generator_ptr(Il2CppObject* self) {
    intptr_t ptr = 0;
    managed::instance_field(self, "m_Ptr", &ptr);
    return ptr;
}

RADICAL_ICALL(
    "UnityEngine.TextGenerator::Populate_Internal_Injected(System.String,UnityEngine.Font,UnityEngine.Color&,System.Int32,System.Single,System.Single,UnityEngine.FontStyle,System.Boolean,System.Boolean,System.Int32,System.Int32,System.Int32,System.Int32,System.Boolean,UnityEngine.TextAnchor,System.Single,System.Single,System.Single,System.Single,System.Boolean,System.Boolean,System.UInt32&)",
    bool, text_generator_populate_direct,
    (Il2CppObject* self, Il2CppString* str, Il2CppObject* font, const Color* color, int32_t font_size, float scale,
     float line_spacing, int32_t style, bool rich, bool best_fit, int32_t min_size, int32_t max_size,
     int32_t v_overflow, int32_t h_overflow, bool update_bounds, int32_t anchor, float extents_x, float extents_y,
     float pivot_x, float pivot_y, bool out_of_bounds, bool align_by_geometry, uint32_t* error)) {
    ManagedSpanWrapper span =
        str ? ManagedSpanWrapper{il2cpp::il2cpp_string_chars(str), il2cpp::il2cpp_string_length(str)}
            : ManagedSpanWrapper{nullptr, 0};
    return text_generator_populate(text_generator_ptr(self), &span, managed::cached_ptr(font), color, font_size, scale,
                                   line_spacing, style, rich, best_fit, min_size, max_size, v_overflow, h_overflow,
                                   update_bounds, anchor, extents_x, extents_y, pivot_x, pivot_y, out_of_bounds,
                                   align_by_geometry, error);
}

RADICAL_ICALL("UnityEngine.TextGenerator::get_rectExtents_Injected(UnityEngine.Rect&)", void,
              text_generator_rect_extents_direct, (Il2CppObject* self, Rect* ret)) {
    text_generator_rect_extents(text_generator_ptr(self), ret);
}

RADICAL_ICALL("UnityEngine.TextGenerator::get_vertexCount()", int32_t, text_generator_vertex_count_direct,
              (Il2CppObject* self)) {
    return text_generator_vertex_count(text_generator_ptr(self));
}

RADICAL_ICALL("UnityEngine.TextGenerator::get_characterCount()", int32_t, text_generator_character_count_direct,
              (Il2CppObject* self)) {
    return text_generator_character_count(text_generator_ptr(self));
}

RADICAL_ICALL("UnityEngine.TextGenerator::get_lineCount()", int32_t, text_generator_line_count_direct,
              (Il2CppObject* self)) {
    return text_generator_line_count(text_generator_ptr(self));
}

RADICAL_ICALL("UnityEngine.TextGenerator::get_fontSizeUsedForBestFit()", int32_t, text_generator_best_fit_size_direct,
              (Il2CppObject* self)) {
    return text_generator_best_fit_size(text_generator_ptr(self));
}

RADICAL_ICALL("UnityEngine.TextGenerator::GetVerticesInternal(System.Object)", void,
              text_generator_get_vertices_direct, (Il2CppObject* self, Il2CppObject* list)) {
    text_generator_get_vertices(text_generator_ptr(self), list);
}

RADICAL_ICALL("UnityEngine.TextGenerator::GetCharactersInternal(System.Object)", void,
              text_generator_get_characters_direct, (Il2CppObject* self, Il2CppObject* list)) {
    text_generator_get_characters(text_generator_ptr(self), list);
}

RADICAL_ICALL("UnityEngine.TextGenerator::GetLinesInternal(System.Object)", void, text_generator_get_lines_direct,
              (Il2CppObject* self, Il2CppObject* list)) {
    text_generator_get_lines(text_generator_ptr(self), list);
}

// --- TextMesh --------------------------------------------------------------------------------------------------------

namespace {

struct TextMeshState {
    std::string text;
    Color color{1.0f, 1.0f, 1.0f, 1.0f};
    float character_size = 1.0f;
    int32_t font_size = 0;
};

std::unordered_map<int32_t, TextMeshState>& text_meshes() {
    static auto* map = new std::unordered_map<int32_t, TextMeshState>();
    return *map;
}

void on_text_mesh_placeholder_retire(Placeholder* p) {
    if (!p) return;
    auto& map = text_meshes();
    if (!map.empty()) map.erase(p->instance_id);
}

TextMeshState* find_text_mesh_state(intptr_t self) {
    Object* o = object_from_ptr(self);
    if (!o) return nullptr;
    auto& map = text_meshes();
    auto it = map.find(o->instance_id);
    return it != map.end() ? &it->second : nullptr;
}

TextMeshState* edit_text_mesh_state(intptr_t self) {
    Object* o = object_from_ptr(self);
    if (!o) return nullptr;
    return &text_meshes()[o->instance_id];
}

const bool g_text_mesh_registered = [] {
    add_placeholder_retire_hook(on_text_mesh_placeholder_retire);
    player::register_component_maker(
        "UnityEngine.TextMesh",
        []() -> Component* {
            auto* p = new Placeholder();
            p->serialized_class_id = 102;
            p->component = true;
            return p;
        },
        [](const Component* src) -> Component* {
            auto* p = new Placeholder();
            p->serialized_class_id = 102;
            p->component = true;
            if (src) {
                auto& map = text_meshes();
                if (auto it = map.find(src->instance_id); it != map.end()) map[p->instance_id] = it->second;
            }
            return p;
        });
    return true;
}();

}  // namespace

namespace radical::text {
size_t text_mesh_live_count_for_test() { return text_meshes().size(); }
}  // namespace radical::text

RADICAL_ICALL("UnityEngine.TextMesh::get_text_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              text_mesh_get_text, (intptr_t self, ManagedSpanWrapper* ret)) {
    (void)g_text_mesh_registered;
    const TextMeshState* st = find_text_mesh_state(self);
    managed::set_out_string(ret, st ? std::string_view(st->text) : std::string_view{});
}

RADICAL_ICALL("UnityEngine.TextMesh::set_text_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              text_mesh_set_text, (intptr_t self, ManagedSpanWrapper* value)) {
    if (TextMeshState* st = edit_text_mesh_state(self)) st->text = managed::to_utf8(value);
}

RADICAL_ICALL("UnityEngine.TextMesh::set_text(System.String)", void, text_mesh_set_text_direct,
              (Il2CppObject* self, Il2CppString* value)) {
    if (TextMeshState* st = edit_text_mesh_state(managed::cached_ptr(self))) st->text = managed::to_utf8(value);
}

RADICAL_ICALL("UnityEngine.TextMesh::get_color_Injected(System.IntPtr,UnityEngine.Color&)", void, text_mesh_get_color,
              (intptr_t self, Color* ret)) {
    if (!ret) return;
    const TextMeshState* st = find_text_mesh_state(self);
    *ret = st ? st->color : Color{1.0f, 1.0f, 1.0f, 1.0f};
}

RADICAL_ICALL("UnityEngine.TextMesh::set_color_Injected(System.IntPtr,UnityEngine.Color&)", void, text_mesh_set_color,
              (intptr_t self, const Color* value)) {
    if (TextMeshState* st = edit_text_mesh_state(self); st && value) st->color = *value;
}

RADICAL_ICALL("UnityEngine.TextMesh::get_characterSize_Injected(System.IntPtr)", float, text_mesh_get_character_size,
              (intptr_t self)) {
    const TextMeshState* st = find_text_mesh_state(self);
    return st ? st->character_size : 1.0f;
}

RADICAL_ICALL("UnityEngine.TextMesh::set_characterSize_Injected(System.IntPtr,System.Single)", void,
              text_mesh_set_character_size, (intptr_t self, float value)) {
    if (TextMeshState* st = edit_text_mesh_state(self)) st->character_size = value;
}

RADICAL_ICALL("UnityEngine.TextMesh::get_fontSize_Injected(System.IntPtr)", int32_t, text_mesh_get_font_size,
              (intptr_t self)) {
    const TextMeshState* st = find_text_mesh_state(self);
    return st ? st->font_size : 0;
}

RADICAL_ICALL("UnityEngine.TextMesh::set_fontSize_Injected(System.IntPtr,System.Int32)", void, text_mesh_set_font_size,
              (intptr_t self, int32_t value)) {
    if (TextMeshState* st = edit_text_mesh_state(self)) st->font_size = value;
}
