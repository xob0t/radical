// Regression tests for Font::rect_of() binary search and Font::for_each_ref() unresolved reference reporting:
// - Font::set_character_rects() / load_font() preserve character_rects() in original insertion/deserialization order
//   (for Font.characterInfo) while building a compact stable-sorted index for O(log N) rect_of() lookup, preserving
//   linear-scan first-entry semantics for duplicate codepoints, missing codepoints, and boundary codepoints (0, UINT32_MAX).
// - Managed Font.characterInfo setter/getter icall round-trip preserves unsorted order while rect_of() binary-searches.
// - Font::for_each_ref() before resolve_refs() emits already-loaded material_ref, texture_ref, and fallback_refs
//   via assets::find_loaded() without triggering disk loads (protecting them from Resources.UnloadUnusedAssets),
//   skips self-references, and emits resolved IDs after resolve_refs().
#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "assets/assets.h"
#include "bindings/marshal.h"
#include "core/object.h"
#include "player/player.h"
#include "render/formats.h"
#include "render/objects.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"
#include "serialize/asset_db.h"
#include "test_assert.h"
#include "text/font.h"
#include "test_runner.h"

namespace {

using namespace radical;
using namespace radical::text;
using radical::test::check;
namespace fs = std::filesystem;

Font::CharacterRect make_rect(uint32_t cp, float adv, float uvx = 0.1f, float vx = 1.0f, bool flipped = false) {
    Font::CharacterRect r;
    r.index = cp;
    r.uv[0] = uvx;
    r.uv[1] = 0.2f;
    r.uv[2] = 0.3f;
    r.uv[3] = 0.4f;
    r.vert[0] = vx;
    r.vert[1] = 12.0f;
    r.vert[2] = 8.0f;
    r.vert[3] = -12.0f;
    r.advance = adv;
    r.flipped = flipped;
    return r;
}

void test_rect_of_binary_search() {
    auto* font = new Font();
    font->font_size = 16.0f;
    font->line_spacing = 20.0f;

    // 1. Empty table: nothing found.
    Font::CharacterRect out;
    GlyphQuad q;
    int out_size = -1, out_style = -1;
    check(!font->has_character(0) && !font->has_character('A') && !font->has_character(UINT32_MAX),
          "empty character_rects reports no characters");
    check(!font->glyph('A', 16, 0, q) && !font->character_info('A', 16, 0, out, out_size, out_style),
          "empty character_rects returns false from glyph() and character_info()");

    // 2. Unsorted input including boundary codepoints (0, UINT32_MAX) and non-ASCII.
    font->set_character_rects({
        make_rect('Z', 26.0f, 0.26f, 2.6f, false),
        make_rect(0x2603u, 40.0f, 0.40f, 4.0f, true),
        make_rect(UINT32_MAX, 99.0f, 0.99f, 9.9f, true),
        make_rect('A', 10.0f, 0.10f, 1.0f, false),
        make_rect(0u, 5.0f, 0.05f, 0.5f, false),
        make_rect('M', 18.0f, 0.18f, 1.8f, true),
    });

    std::vector<uint32_t> stored_order;
    for (const Font::CharacterRect& r : font->character_rects()) stored_order.push_back(r.index);
    check(stored_order == std::vector<uint32_t>({'Z', 0x2603u, UINT32_MAX, 'A', 0u, 'M'}),
          "set_character_rects preserves exact original insertion order in character_rects()");

    struct ExpectHit {
        uint32_t cp;
        float adv;
        float uvx;
        bool flipped;
    };
    const ExpectHit hits[] = {
        {0u, 5.0f, 0.05f, false},
        {'A', 10.0f, 0.10f, false},
        {'M', 18.0f, 0.18f, true},
        {'Z', 26.0f, 0.26f, false},
        {0x2603u, 40.0f, 0.40f, true},
        {UINT32_MAX, 99.0f, 0.99f, true},
    };
    for (const ExpectHit& h : hits) {
        check(font->has_character(h.cp), "has_character finds codepoint %u", h.cp);
        check(font->character_info(h.cp, 16, 0, out, out_size, out_style) && out.index == h.cp &&
                  out.advance == h.adv && out.uv[0] == h.uvx && out.flipped == h.flipped,
              "character_info matches rect for codepoint %u", h.cp);
        check(font->measure(h.cp, 16, 0, q) && q.found && q.advance == h.adv,
              "measure() matches rect for codepoint %u", h.cp);
        check(font->glyph(h.cp, 16, 0, q) && q.found && q.advance == h.adv,
              "glyph() matches rect for codepoint %u", h.cp);
    }

    // Missing codepoints: adjacent to boundaries, between entries, and above ASCII.
    for (uint32_t miss : {1u, uint32_t('@'), uint32_t('B'), uint32_t('['), 0x2602u, 0x2604u, UINT32_MAX - 1}) {
        check(!font->has_character(miss) && !font->glyph(miss, 16, 0, q) &&
                  !font->character_info(miss, 16, 0, out, out_size, out_style),
              "missing codepoint %u returns false", miss);
    }

    // 3. Duplicate codepoints in unsorted input: stable_sort + lower_bound preserves first-entry semantics.
    font->set_character_rects({
        make_rect('B', 20.0f),
        make_rect('A', 11.0f, 0.11f),
        make_rect(UINT32_MAX, 91.0f, 0.91f),
        make_rect('A', 22.0f, 0.22f),
        make_rect(0u, 1.0f, 0.01f),
        make_rect('A', 33.0f, 0.33f),
        make_rect(0u, 2.0f, 0.02f),
        make_rect(UINT32_MAX, 92.0f, 0.92f),
    });

    check(font->character_info('A', 16, 0, out, out_size, out_style) && out.advance == 11.0f && out.uv[0] == 0.11f,
          "duplicate codepoint 'A' returns first entry (linear-scan semantics)");
    check(font->glyph('A', 16, 0, q) && q.found && q.advance == 11.0f,
          "glyph() on duplicate codepoint 'A' returns first entry");
    check(font->character_info(0u, 16, 0, out, out_size, out_style) && out.advance == 1.0f && out.uv[0] == 0.01f,
          "duplicate boundary codepoint 0 returns first entry");
    check(font->character_info(UINT32_MAX, 16, 0, out, out_size, out_style) && out.advance == 91.0f &&
              out.uv[0] == 0.91f,
          "duplicate boundary codepoint UINT32_MAX returns first entry");

    // Verify original insertion order (including duplicate relative order) is preserved in character_rects().
    std::vector<std::pair<uint32_t, float>> dup_order;
    for (const Font::CharacterRect& r : font->character_rects()) dup_order.emplace_back(r.index, r.advance);
    const std::vector<std::pair<uint32_t, float>> expected_dup_order = {
        {'B', 20.0f}, {'A', 11.0f}, {UINT32_MAX, 91.0f}, {'A', 22.0f},
        {0u, 1.0f},   {'A', 33.0f}, {0u, 2.0f},          {UINT32_MAX, 92.0f},
    };
    check(dup_order == expected_dup_order,
          "character_rects() preserves exact original order including duplicate entries");

    // 4. Managed Font.characterInfo icall round-trip: unsorted input preserves exact order on get_characterInfo
    //    while rect_of() still finds every glyph in O(log N) and returns first entry on duplicate codepoints.
    {
        struct ManagedCharacterInfo {
            int32_t index;
            float uv[4];
            float vert[4];
            float width;
            int32_t size;
            int32_t style;
            bool flipped;
        };
        static_assert(sizeof(ManagedCharacterInfo) == 52, "UnityEngine.CharacterInfo layout");

        auto set_ci = test::test_icall<void (*)(intptr_t, managed::ManagedSpanWrapper*)>(
            "UnityEngine.Font::set_characterInfo_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)");
        auto get_ci = test::test_icall<void (*)(intptr_t, managed::BlittableArrayWrapper*)>(
            "UnityEngine.Font::get_characterInfo_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&)");
        check(set_ci && get_ci, "Font.characterInfo setter/getter icalls are registered");
        if (set_ci && get_ci) {
            auto mk = [](int32_t cp, float adv, float uvx, bool flip) {
                ManagedCharacterInfo m{};
                m.index = cp;
                m.uv[0] = uvx;
                m.uv[1] = 0.2f;
                m.uv[2] = 0.3f;
                m.uv[3] = 0.4f;
                m.vert[0] = 1.0f;
                m.vert[1] = 12.0f;
                m.vert[2] = 8.0f;
                m.vert[3] = -12.0f;
                m.width = adv;
                m.flipped = flip;
                return m;
            };
            std::vector<ManagedCharacterInfo> input = {
                mk('Z', 26.0f, 0.26f, false),
                mk('A', 11.0f, 0.11f, true),
                mk('M', 18.0f, 0.18f, false),
                mk('A', 22.0f, 0.22f, false),
                mk(0, 5.0f, 0.05f, false),
            };
            managed::ManagedSpanWrapper span{input.data(), int32_t(input.size())};
            set_ci(reinterpret_cast<intptr_t>(font), &span);

            managed::BlittableArrayWrapper ret{};
            get_ci(reinterpret_cast<intptr_t>(font), &ret);
            check(ret.update_flags == bindings::BlittableUpdateFlags::kDataIsNativeOwnedMemory &&
                      ret.size == int32_t(input.size()) && ret.data != nullptr,
                  "get_characterInfo_Injected returns native-owned array with matching length");
            if (ret.data) {
                auto* owned = static_cast<bindings::NativeOwnedMemory*>(ret.data);
                const auto* got = static_cast<const ManagedCharacterInfo*>(owned->data);
                bool order_match = ret.size == int32_t(input.size());
                for (int32_t i = 0; order_match && i < ret.size; i++) {
                    if (got[i].index != input[size_t(i)].index || got[i].width != input[size_t(i)].width ||
                        got[i].uv[0] != input[size_t(i)].uv[0] || got[i].flipped != input[size_t(i)].flipped)
                        order_match = false;
                }
                check(order_match,
                      "set_characterInfo / get_characterInfo round-trip preserves exact unsorted input order");
                managed::bindings_free(ret.data);
            }

            check(font->has_character('Z') && font->has_character('M') && font->has_character(0u) &&
                      !font->has_character('B'),
                  "rect_of() finds all round-tripped unsorted glyphs and rejects missing glyphs");
            check(font->character_info('A', 16, 0, out, out_size, out_style) && out.advance == 11.0f &&
                      out.uv[0] == 0.11f && out.flipped,
                  "rect_of() returns first duplicate entry for 'A' after set_characterInfo");
        }
    }

    // 5. Clearing rects removes all lookups.
    font->set_character_rects({});
    check(font->character_rects().empty() && !font->has_character('A') && !font->has_character(0u),
          "set_character_rects({}) clears table");

    player::destroy_immediate(font);
    flush_graveyard();
}

// --- Minimal synthetic SerializedFile + RTTS builder for AssetDatabase / Font::for_each_ref tests --------------------

void push_le16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(uint8_t(v));
    b.push_back(uint8_t(v >> 8));
}
void push_le32(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 0; i < 4; i++) b.push_back(uint8_t(v >> (8 * i)));
}
void push_le64(std::vector<uint8_t>& b, uint64_t v) {
    for (int i = 0; i < 8; i++) b.push_back(uint8_t(v >> (8 * i)));
}
void push_f32(std::vector<uint8_t>& b, float v) {
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof bits);
    push_le32(b, bits);
}
void push_be32(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 3; i >= 0; i--) b.push_back(uint8_t(v >> (8 * i)));
}
void push_be64(std::vector<uint8_t>& b, uint64_t v) {
    for (int i = 7; i >= 0; i--) b.push_back(uint8_t(v >> (8 * i)));
}
void push_rtts_str(std::vector<uint8_t>& b, const std::string& s) {
    push_le32(b, uint32_t(s.size()));
    b.insert(b.end(), s.begin(), s.end());
}
void push_unity_str(std::vector<uint8_t>& b, const std::string& s) {
    push_le32(b, uint32_t(s.size()));
    b.insert(b.end(), s.begin(), s.end());
    while (b.size() % 4) b.push_back(0);
}
void push_pptr(std::vector<uint8_t>& b, int32_t file_id, int64_t path_id) {
    push_le32(b, uint32_t(file_id));
    push_le64(b, uint64_t(path_id));
}

struct NodeSpec {
    uint8_t level;
    const char* type;
    const char* name;
    int32_t byte_size;
    uint32_t meta_flag;
};

std::vector<uint8_t> build_schema() {
    constexpr uint32_t kAlign = 0x4000u;
    const std::vector<NodeSpec> mat_nodes = {
        {0, "Material", "Base", -1, 0},
        {1, "string", "m_Name", -1, 0},
        {2, "Array", "Array", -1, kAlign},
        {3, "int", "size", 4, 0},
        {3, "char", "data", 1, 0},
        {1, "PPtr<Shader>", "m_Shader", 12, 0},
        {2, "int", "m_FileID", 4, 0},
        {2, "SInt64", "m_PathID", 8, 0},
        {1, "int", "m_CustomRenderQueue", 4, 0},
        {1, "UnityPropertySheet", "m_SavedProperties", -1, 0},
        {2, "map", "m_TexEnvs", -1, 0},
        {3, "Array", "Array", -1, 0},
        {4, "int", "size", 4, 0},
        {4, "pair", "data", -1, 0},
        {5, "string", "first", -1, 0},
        {6, "Array", "Array", -1, kAlign},
        {7, "int", "size", 4, 0},
        {7, "char", "data", 1, 0},
        {5, "UnityTexEnv", "second", -1, 0},
        {6, "PPtr<Texture>", "m_Texture", 12, 0},
        {7, "int", "m_FileID", 4, 0},
        {7, "SInt64", "m_PathID", 8, 0},
        {6, "Vector2f", "m_Scale", 8, 0},
        {7, "float", "x", 4, 0},
        {7, "float", "y", 4, 0},
        {6, "Vector2f", "m_Offset", 8, 0},
        {7, "float", "x", 4, 0},
        {7, "float", "y", 4, 0},
        {2, "map", "m_Floats", -1, 0},
        {3, "Array", "Array", -1, 0},
        {4, "int", "size", 4, 0},
        {4, "pair", "data", -1, 0},
        {5, "string", "first", -1, 0},
        {6, "Array", "Array", -1, kAlign},
        {7, "int", "size", 4, 0},
        {7, "char", "data", 1, 0},
        {5, "float", "second", 4, 0},
        {2, "map", "m_Colors", -1, 0},
        {3, "Array", "Array", -1, 0},
        {4, "int", "size", 4, 0},
        {4, "pair", "data", -1, 0},
        {5, "string", "first", -1, 0},
        {6, "Array", "Array", -1, kAlign},
        {7, "int", "size", 4, 0},
        {7, "char", "data", 1, 0},
        {5, "ColorRGBA", "second", 16, 0},
        {6, "float", "r", 4, 0},
        {6, "float", "g", 4, 0},
        {6, "float", "b", 4, 0},
        {6, "float", "a", 4, 0},
    };
    const std::vector<NodeSpec> tex_nodes = {
        {0, "Texture2D", "Base", -1, 0},
        {1, "string", "m_Name", -1, 0},
        {2, "Array", "Array", -1, kAlign},
        {3, "int", "size", 4, 0},
        {3, "char", "data", 1, 0},
        {1, "int", "m_Width", 4, 0},
        {1, "int", "m_Height", 4, 0},
        {1, "int", "m_CompleteImageSize", 4, 0},
        {1, "int", "m_TextureFormat", 4, 0},
        {1, "int", "m_MipCount", 4, 0},
        {1, "bool", "m_IsReadable", 1, kAlign},
        {1, "TypelessData", "image data", -1, 0},
        {2, "int", "size", 4, 0},
        {2, "UInt8", "data", 1, 0},
        {1, "StreamingInfo", "m_StreamData", -1, 0},
        {2, "UInt64", "offset", 8, 0},
        {2, "unsigned int", "size", 4, 0},
        {2, "string", "path", -1, 0},
        {3, "Array", "Array", -1, kAlign},
        {4, "int", "size", 4, 0},
        {4, "char", "data", 1, 0},
    };
    const std::vector<NodeSpec> font_nodes = {
        {0, "Font", "Base", -1, 0},
        {1, "string", "m_Name", -1, 0},
        {2, "Array", "Array", -1, kAlign},
        {3, "int", "size", 4, 0},
        {3, "char", "data", 1, 0},
        {1, "PPtr<Material>", "m_DefaultMaterial", 12, 0},
        {2, "int", "m_FileID", 4, 0},
        {2, "SInt64", "m_PathID", 8, 0},
        {1, "PPtr<Texture>", "m_Texture", 12, 0},
        {2, "int", "m_FileID", 4, 0},
        {2, "SInt64", "m_PathID", 8, 0},
        {1, "vector", "m_CharacterRects", -1, 0},
        {2, "Array", "Array", -1, 0},
        {3, "int", "size", 4, 0},
        {3, "CharacterInfo", "data", 44, 0},
        {4, "unsigned int", "index", 4, 0},
        {4, "Rectf", "uv", 16, 0},
        {5, "float", "x", 4, 0},
        {5, "float", "y", 4, 0},
        {5, "float", "width", 4, 0},
        {5, "float", "height", 4, 0},
        {4, "Rectf", "vert", 16, 0},
        {5, "float", "x", 4, 0},
        {5, "float", "y", 4, 0},
        {5, "float", "width", 4, 0},
        {5, "float", "height", 4, 0},
        {4, "float", "advance", 4, 0},
        {4, "bool", "flipped", 1, kAlign},
        {1, "vector", "m_FallbackFonts", -1, 0},
        {2, "Array", "Array", -1, 0},
        {3, "int", "size", 4, 0},
        {3, "PPtr<Font>", "data", 12, 0},
        {4, "int", "m_FileID", 4, 0},
        {4, "SInt64", "m_PathID", 8, 0},
    };
    const std::vector<NodeSpec> bs_nodes = {
        {0, "BuildSettings", "Base", -1, 0},
        {1, "vector", "scenes", -1, 0},
        {2, "Array", "Array", -1, 0},
        {3, "int", "size", 4, 0},
        {3, "string", "data", -1, 0},
        {4, "Array", "Array", -1, kAlign},
        {5, "int", "size", 4, 0},
        {5, "char", "data", 1, 0},
    };

    std::vector<std::string> strings;
    std::unordered_map<std::string, uint32_t> str_idx;
    auto sid = [&](const std::string& s) -> uint32_t {
        auto it = str_idx.find(s);
        if (it != str_idx.end()) return it->second;
        uint32_t id = uint32_t(strings.size());
        strings.push_back(s);
        str_idx[s] = id;
        return id;
    };
    sid("");

    struct ClassDef {
        int32_t id;
        const char* name;
        const std::vector<NodeSpec>* nodes;
    };
    const ClassDef classes[] = {
        {21, "Material", &mat_nodes},
        {28, "Texture2D", &tex_nodes},
        {128, "Font", &font_nodes},
        {141, "BuildSettings", &bs_nodes},
    };
    for (const auto& c : classes) {
        sid(c.name);
        for (const auto& n : *c.nodes) {
            sid(n.type);
            sid(n.name);
        }
    }

    std::vector<uint8_t> out;
    out.insert(out.end(), {'R', 'T', 'T', 'S'});
    push_le32(out, 1);
    push_rtts_str(out, "6000.3.23f1");
    push_rtts_str(out, "synthetic font_rects_and_refs schema");
    push_le32(out, uint32_t(strings.size()));
    for (const std::string& s : strings) push_rtts_str(out, s);
    push_le32(out, 0);
    push_le32(out, uint32_t(sizeof(classes) / sizeof(classes[0])));
    for (const auto& c : classes) {
        push_le32(out, uint32_t(c.id));
        push_le32(out, sid(c.name));
        push_le32(out, sid(""));
        push_le32(out, 0);
        push_le64(out, 0);
        push_le32(out, uint32_t(c.nodes->size()));
        for (const auto& n : *c.nodes) {
            out.push_back(n.level);
            out.push_back(0);
            push_le16(out, 1);
            push_le32(out, sid(n.type));
            push_le32(out, sid(n.name));
            push_le32(out, uint32_t(n.byte_size));
            push_le32(out, n.meta_flag);
        }
    }
    return out;
}

struct ObjSpec {
    int64_t path_id;
    int32_t class_id;
    std::vector<uint8_t> payload;
};

std::vector<uint8_t> build_serialized_file(const std::vector<ObjSpec>& objs) {
    std::vector<uint8_t> meta;
    const char* ver = "6000.3.23f1";
    meta.insert(meta.end(), ver, ver + std::strlen(ver) + 1);
    push_le32(meta, 5);
    meta.push_back(0);
    push_le32(meta, uint32_t(objs.size()));
    for (const auto& o : objs) {
        push_le32(meta, uint32_t(o.class_id));
        meta.push_back(0);
        meta.push_back(0xFF);
        meta.push_back(0xFF);
        for (int i = 0; i < 16; i++) meta.push_back(0);
    }
    push_le32(meta, uint32_t(objs.size()));
    while (meta.size() % 4) meta.push_back(0);

    std::vector<uint8_t> data;
    std::vector<uint64_t> offsets;
    for (const auto& o : objs) {
        while (data.size() % 8) data.push_back(0);
        offsets.push_back(data.size());
        data.insert(data.end(), o.payload.begin(), o.payload.end());
    }
    for (size_t i = 0; i < objs.size(); i++) {
        push_le64(meta, uint64_t(objs[i].path_id));
        push_le64(meta, offsets[i]);
        push_le32(meta, uint32_t(objs[i].payload.size()));
        push_le32(meta, uint32_t(i));
    }
    push_le32(meta, 0);
    push_le32(meta, 0);
    push_le32(meta, 0);
    meta.push_back(0);

    const uint64_t header_size = 48;
    const uint64_t data_offset = (header_size + meta.size() + 15) & ~uint64_t(15);
    const uint64_t file_size = data_offset + data.size();

    std::vector<uint8_t> out;
    push_be32(out, 0);
    push_be32(out, 0);
    push_be32(out, 22);
    push_be32(out, 0);
    out.push_back(0);
    out.push_back(0);
    out.push_back(0);
    out.push_back(0);
    push_be32(out, uint32_t(meta.size()));
    push_be64(out, file_size);
    push_be64(out, data_offset);
    push_be64(out, 0);
    out.insert(out.end(), meta.begin(), meta.end());
    out.resize(size_t(data_offset), 0);
    out.insert(out.end(), data.begin(), data.end());
    return out;
}

std::vector<uint8_t> make_material_payload(const std::string& name) {
    std::vector<uint8_t> p;
    push_unity_str(p, name);
    push_pptr(p, 0, 0);  // m_Shader
    push_le32(p, 2000);  // m_CustomRenderQueue
    push_le32(p, 0);     // m_TexEnvs size
    push_le32(p, 0);     // m_Floats size
    push_le32(p, 0);     // m_Colors size
    return p;
}

std::vector<uint8_t> make_texture2d_payload(const std::string& name) {
    std::vector<uint8_t> p;
    push_unity_str(p, name);
    push_le32(p, 2);  // width
    push_le32(p, 2);  // height
    push_le32(p, 16);
    push_le32(p, uint32_t(render::fmt::tex::RGBA32));
    push_le32(p, 1);  // mip_count
    p.push_back(0);   // readable
    while (p.size() % 4) p.push_back(0);
    push_le32(p, 16);
    for (int i = 0; i < 16; i++) p.push_back(uint8_t(i));
    push_le64(p, 0);
    push_le32(p, 0);
    push_unity_str(p, "");
    return p;
}

std::vector<uint8_t> make_font_payload(const std::string& name, int64_t mat_path, int64_t tex_path,
                                       const std::vector<Font::CharacterRect>& rects,
                                       const std::vector<int64_t>& fallback_paths) {
    std::vector<uint8_t> p;
    push_unity_str(p, name);
    push_pptr(p, 0, mat_path);
    push_pptr(p, 0, tex_path);
    push_le32(p, uint32_t(rects.size()));
    for (const Font::CharacterRect& r : rects) {
        push_le32(p, r.index);
        for (float f : r.uv) push_f32(p, f);
        for (float f : r.vert) push_f32(p, f);
        push_f32(p, r.advance);
        p.push_back(r.flipped ? 1 : 0);
        while (p.size() % 4) p.push_back(0);
    }
    push_le32(p, uint32_t(fallback_paths.size()));
    for (int64_t fp : fallback_paths) push_pptr(p, 0, fp);
    return p;
}

void write_bytes(const fs::path& p, const std::vector<uint8_t>& bytes) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
}

std::vector<int32_t> collect_refs(const Font& f) {
    std::vector<int32_t> ids;
    f.for_each_ref([&](int32_t id) { ids.push_back(id); });
    return ids;
}

void test_for_each_ref_and_loaded_font() {
    // Standalone Font with no ref_file emits nothing before resolve_refs().
    {
        auto* standalone = new Font();
        check(collect_refs(*standalone).empty(), "unresolved Font with null ref_file emits no refs");
        player::destroy_immediate(standalone);
        flush_graveyard();
    }

    radical::test::TempDir tmp("radical_font_rects_and_refs_test_");
    const fs::path data_dir = tmp.path() / "data";
    const fs::path schema_dir = tmp.path() / "schemas";

    std::vector<uint8_t> bs_payload;
    push_le32(bs_payload, 1);
    push_unity_str(bs_payload, "Assets/Scene0.unity");

    const std::vector<Font::CharacterRect> serialized_rects = {
        make_rect('Z', 25.0f),
        make_rect('A', 15.0f, 0.15f),
        make_rect(0u, 3.0f, 0.03f),
        make_rect('A', 99.0f, 0.99f),
        make_rect(UINT32_MAX, 42.0f, 0.42f),
    };

    write_bytes(schema_dir / "6000.3.23f1.bin", build_schema());
    write_bytes(data_dir / "globalgamemanagers", build_serialized_file({{1, 141, bs_payload}}));
    write_bytes(data_dir / "sharedassets0.assets",
                build_serialized_file({
                    {10, 21, make_material_payload("LoadedMat")},
                    {11, 21, make_material_payload("UnloadedMat")},
                    {20, 28, make_texture2d_payload("LoadedTex")},
                    {21, 28, make_texture2d_payload("UnloadedTex")},
                    {30, 128, make_font_payload("LoadedFallback", 0, 0, {}, {})},
                    {31, 128, make_font_payload("UnloadedFallback", 0, 0, {}, {})},
                    {40, 128, make_font_payload("PrimaryFont", 10, 20, serialized_rects, {30, 31, 40})},
                    {41, 128, make_font_payload("UnloadedRefsFont", 11, 21, {}, {31})},
                }));

    check(assets::open(data_dir.string(), schema_dir.string()), "assets::open succeeds for synthetic font data");
    serialize::SerializedFile* sf = assets::db().file("sharedassets0.assets");
    check(sf != nullptr, "sharedassets0.assets opens");
    if (!sf) return;

    const serialize::ObjectHandle h_mat_loaded = assets::db().find(sf, 10);
    const serialize::ObjectHandle h_mat_unloaded = assets::db().find(sf, 11);
    const serialize::ObjectHandle h_tex_loaded = assets::db().find(sf, 20);
    const serialize::ObjectHandle h_tex_unloaded = assets::db().find(sf, 21);
    const serialize::ObjectHandle h_fb_loaded = assets::db().find(sf, 30);
    const serialize::ObjectHandle h_fb_unloaded = assets::db().find(sf, 31);
    const serialize::ObjectHandle h_primary = assets::db().find(sf, 40);
    const serialize::ObjectHandle h_unloaded_refs = assets::db().find(sf, 41);

    int32_t primary_id = 0;
    struct CleanupGuard {
        int32_t* primary_id_ptr;
        ~CleanupGuard() {
            if (primary_id_ptr && *primary_id_ptr) {
                if (Object* p = find_object(*primary_id_ptr)) p->hide_flags = 0;
            }
            player::unload_unused_assets("font-unresolved-refs-cleanup");
            flush_graveyard();
        }
    } cleanup{&primary_id};

    auto* loaded_mat = fast_object_cast<render::Material>(assets::load(h_mat_loaded));
    auto* loaded_tex = fast_object_cast<render::Texture2D>(assets::load(h_tex_loaded));
    auto* loaded_fb = fast_object_cast<Font>(assets::load(h_fb_loaded));
    auto* primary = fast_object_cast<Font>(assets::load(h_primary));
    auto* unloaded_refs_font = fast_object_cast<Font>(assets::load(h_unloaded_refs));

    check(loaded_mat && loaded_tex && loaded_fb && primary && unloaded_refs_font,
          "loaded Material, Texture2D, fallback Font, and primary Fonts from synthetic file");
    if (!loaded_mat || !loaded_tex || !loaded_fb || !primary || !unloaded_refs_font) return;

    primary_id = primary->instance_id;
    const int32_t loaded_mat_id = loaded_mat->instance_id;
    const int32_t loaded_tex_id = loaded_tex->instance_id;
    const int32_t loaded_fb_id = loaded_fb->instance_id;

    // 1. Deserialized Font preserves m_CharacterRects order and finds unsorted/duplicate/boundary entries via rect_of().
    {
        std::vector<uint32_t> loaded_order;
        for (const Font::CharacterRect& r : primary->character_rects()) loaded_order.push_back(r.index);
        check(loaded_order == std::vector<uint32_t>({'Z', 'A', 0u, 'A', UINT32_MAX}),
              "load_font() preserves original m_CharacterRects deserialization order");
    }
    Font::CharacterRect out;
    int out_size = 0, out_style = 0;
    check(primary->character_info('A', 16, 0, out, out_size, out_style) && out.advance == 15.0f && out.uv[0] == 0.15f,
          "load_font() preserves first duplicate entry for 'A' in rect_of()");
    check(primary->character_info(0u, 16, 0, out, out_size, out_style) && out.advance == 3.0f,
          "load_font() finds boundary codepoint 0");
    check(primary->character_info(UINT32_MAX, 16, 0, out, out_size, out_style) && out.advance == 42.0f,
          "load_font() finds boundary codepoint UINT32_MAX");
    check(!primary->has_character('B'), "load_font() returns false for missing codepoint");

    // 2. Before resolve_refs(): Font with only unloaded PPtrs emits nothing and does NOT load them.
    check(collect_refs(*unloaded_refs_font).empty(),
          "for_each_ref() before resolve_refs() emits nothing when all PPtrs are unloaded");
    check(!assets::is_loaded(h_mat_unloaded) && !assets::is_loaded(h_tex_unloaded) && !assets::is_loaded(h_fb_unloaded),
          "for_each_ref() never triggers disk loads for unloaded PPtrs");

    // 3. Before resolve_refs(): PrimaryFont emits already-loaded material_ref, texture_ref, and fallback_refs
    //    (skipping self and unloaded fallback) without loading path 31.
    const std::vector<int32_t> expected_before = {
        loaded_mat_id,
        loaded_tex_id,
        loaded_fb_id,
    };
    const std::vector<int32_t> got_before = collect_refs(*primary);
    check(got_before == expected_before,
          "for_each_ref() before resolve_refs() emits already-loaded material, texture, and fallback (no self/unloaded)");
    check(!assets::is_loaded(h_fb_unloaded),
          "for_each_ref() on PrimaryFont leaves unloaded fallback PPtr unloaded");

    // 4. End-to-end UnloadUnusedAssets() while PrimaryFont still has !refs_resolved_:
    //    its already-loaded material, texture, and fallback must survive while unreferenced assets unload.
    //    Verify survival via find_object(saved_id) before dereferencing any pointer so regressions fail cleanly.
    primary->hide_flags = 32;  // HideFlags.DontUnloadUnusedAsset
    auto* garbage_tex = new render::Texture2D();
    garbage_tex->persistent_asset = true;
    const int32_t garbage_id = garbage_tex->instance_id;

    player::unload_unused_assets("font-unresolved-refs-test");

    primary = fast_object_cast<Font>(find_object(primary_id));
    loaded_mat = fast_object_cast<render::Material>(find_object(loaded_mat_id));
    loaded_tex = fast_object_cast<render::Texture2D>(find_object(loaded_tex_id));
    loaded_fb = fast_object_cast<Font>(find_object(loaded_fb_id));

    check(primary && loaded_mat && loaded_tex && loaded_fb && !primary->is_destroyed() &&
              !loaded_mat->is_destroyed() && !loaded_tex->is_destroyed() && !loaded_fb->is_destroyed(),
          "UnloadUnusedAssets preserves already-loaded material, texture, and fallback of unresolved Font");
    check(find_object(garbage_id) == nullptr, "UnloadUnusedAssets still sweeps unrelated unreferenced assets");
    check(!assets::is_loaded(h_fb_unloaded),
          "UnloadUnusedAssets does not trigger disk loads for unresolved Font's unloaded fallback PPtr");
    if (!primary || !loaded_mat || !loaded_tex || !loaded_fb) return;

    // 5. After resolve_refs(): calling fallbacks() resolves all PPtrs (loading path 31); for_each_ref() emits
    //    resolved IDs, and set_material() updates the emitted material ID.
    const std::vector<Font*> fbs = primary->fallbacks();
    auto* now_loaded_fb = fast_object_cast<Font>(assets::find_loaded(sf, 0, 31));
    check(assets::is_loaded(h_fb_unloaded) && now_loaded_fb != nullptr && fbs.size() == 2,
          "resolve_refs() via fallbacks() loads the remaining fallback font (excluding self)");
    if (now_loaded_fb) {
        const std::vector<int32_t> expected_after = {
            loaded_mat_id,
            loaded_tex_id,
            loaded_fb_id,
            now_loaded_fb->instance_id,
        };
        check(collect_refs(*primary) == expected_after,
              "for_each_ref() after resolve_refs() emits all resolved IDs");

        auto* override_mat = new render::Material();
        primary->set_material(override_mat);
        const std::vector<int32_t> expected_override = {
            override_mat->instance_id,
            loaded_tex_id,
            loaded_fb_id,
            now_loaded_fb->instance_id,
        };
        check(collect_refs(*primary) == expected_override,
              "for_each_ref() after set_material() emits updated material_id_");

        primary->set_material(nullptr);
        const std::vector<int32_t> expected_cleared_mat = {
            loaded_tex_id,
            loaded_fb_id,
            now_loaded_fb->instance_id,
        };
        check(collect_refs(*primary) == expected_cleared_mat,
              "for_each_ref() omits null material_id_ after set_material(nullptr)");

        player::destroy_immediate(override_mat);
    }
}

}  // namespace

RADICAL_TEST_MAIN() {
    test_rect_of_binary_search();
    test_for_each_ref_and_loaded_font();
    return test::summary("font_rects_and_refs");
}
