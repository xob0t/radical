// Icalls of UnityEngine.Font and UnityEngine.TextGenerator (legacy text: UI.Text, and what lays out TextMesh): the
// native side is runtime/text (font.h, layout.h).
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

#include "bindings/marshal.h"
#include "core/log.h"
#include "core/object.h"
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

Il2CppArray* string_array(const std::vector<std::string>& v) {
    Il2CppClass* k = bindings::string_class();
    if (!k) return nullptr;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(k, v.size());
    auto** slots = static_cast<Il2CppObject**>(managed::array_data(arr));
    for (size_t i = 0; i < v.size(); i++)
        managed::store_ref(reinterpret_cast<Il2CppObject*>(arr), &slots[i],
                           reinterpret_cast<Il2CppObject*>(il2cpp::il2cpp_string_new_len(v[i].data(), uint32_t(v[i].size()))));
    return arr;
}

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
        for (const Font::CharacterRect& r : f->character_rects) out.push_back(to_managed(r, 0, 0));
    bindings::fill_blittable_array(ret, out);
}

RADICAL_ICALL("UnityEngine.Font::set_characterInfo_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, font_set_character_infos, (intptr_t self, ManagedSpanWrapper* infos)) {
    auto* f = object_cast<Font>(self);
    if (!f) return;
    f->character_rects.clear();
    if (!infos || !infos->begin || infos->length <= 0) return;
    const auto* src = static_cast<const ManagedCharacterInfo*>(infos->begin);
    for (int32_t i = 0; i < infos->length; i++) {
        Font::CharacterRect r;
        r.index = uint32_t(src[i].index);
        std::memcpy(r.uv, src[i].uv, sizeof r.uv);
        std::memcpy(r.vert, src[i].vert, sizeof r.vert);
        r.advance = src[i].width;
        r.flipped = src[i].flipped;
        f->character_rects.push_back(r);
    }
}

// --- TextGenerator ---------------------------------------------------------------------------------------------------

namespace {

struct TextGeneratorHandle {
    text::TextLayout layout;
};

TextGeneratorHandle* handle(intptr_t p) { return reinterpret_cast<TextGeneratorHandle*>(p); }

// Fills a managed List<T> of a blittable struct in place (its _items, _size and _version).
struct ListLayout {
    size_t items = 0, size = 0, version = 0;
    bool has_version = false;
    Il2CppClass* elem = nullptr;
    int elem_size = 0;
};

const ListLayout* list_layout(Il2CppClass* k) {
    static std::mutex mu;
    static std::unordered_map<Il2CppClass*, ListLayout> cache;
    std::lock_guard<std::mutex> lock(mu);
    if (auto it = cache.find(k); it != cache.end()) return it->second.elem ? &it->second : nullptr;
    ListLayout l;
    FieldInfo* items = il2cpp::il2cpp_class_get_field_from_name(k, "_items");
    FieldInfo* size = il2cpp::il2cpp_class_get_field_from_name(k, "_size");
    if (items && size) {
        l.items = il2cpp::il2cpp_field_get_offset(items);
        l.size = il2cpp::il2cpp_field_get_offset(size);
        if (FieldInfo* v = il2cpp::il2cpp_class_get_field_from_name(k, "_version")) {
            l.has_version = true;
            l.version = il2cpp::il2cpp_field_get_offset(v);
        }
        if (Il2CppClass* arr = il2cpp::il2cpp_class_from_type(il2cpp::il2cpp_field_get_type(items))) {
            l.elem = il2cpp::il2cpp_class_get_element_class(arr);
            l.elem_size = l.elem ? il2cpp::il2cpp_class_array_element_size(l.elem) : 0;
        }
    }
    auto& stored = cache[k] = l;
    return stored.elem ? &stored : nullptr;
}

template <class T>
void fill_list(Il2CppObject* list, const std::vector<T>& v) {
    if (!list) return;
    const ListLayout* l = list_layout(il2cpp::il2cpp_object_get_class(list));
    if (!l || l->elem_size != int(sizeof(T))) {
        RWARN_ONCE("text", "TextGenerator: a List<> whose element isn't the %zu-byte struct expected; left empty",
                   sizeof(T));
        return;
    }
    auto* base = reinterpret_cast<uint8_t*>(list);
    Il2CppArray* arr = *reinterpret_cast<Il2CppArray**>(base + l->items);
    if (!v.empty() && (!arr || il2cpp::il2cpp_array_length(arr) < v.size())) {
        arr = il2cpp::il2cpp_array_new(l->elem, std::max<size_t>(v.size(), 4));
        managed::store_ref(list, base + l->items, reinterpret_cast<Il2CppObject*>(arr));
    }
    if (!v.empty()) std::memcpy(managed::array_data(arr), v.data(), v.size() * sizeof(T));
    const int32_t n = int32_t(v.size());
    std::memcpy(base + l->size, &n, 4);
    if (l->has_version) {
        int32_t ver;
        std::memcpy(&ver, base + l->version, 4);
        ver++;
        std::memcpy(base + l->version, &ver, 4);
    }
}

}  // namespace

RADICAL_ICALL("UnityEngine.TextGenerator::Internal_Create()", intptr_t, text_generator_create, ()) {
    return reinterpret_cast<intptr_t>(new TextGeneratorHandle());
}

RADICAL_ICALL("UnityEngine.TextGenerator::Internal_Destroy(System.IntPtr)", void, text_generator_destroy, (intptr_t ptr)) {
    delete handle(ptr);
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
    text::layout_text(*f, span_u16(str), s, h->layout);
    after_font_work(f);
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
