// Reloadable dynamic Font::face_ idle/transition eviction, cached metrics/kerning fast paths,
// on-demand reload after release_object_table(), FontFace/Font memory accounting, and
// is_file_closing() safety guard.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "assets/assets.h"
#include "core/object.h"
#include "player/player.h"
#include "render/objects.h"
#include "serialize/asset_db.h"
#include "serialize/bundle.h"
#include "test_assert.h"
#include "test_fonts.h"
#include "test_runner.h"
#include "text/font.h"
#include "text/layout.h"
#include "text/sfnt.h"

namespace {

using namespace radical;
using namespace radical::text;
using radical::test::check;
namespace fs = std::filesystem;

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
void push_be16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(uint8_t(v >> 8));
    b.push_back(uint8_t(v));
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
void push_cstr(std::vector<uint8_t>& b, const std::string& s) {
    b.insert(b.end(), s.begin(), s.end());
    b.push_back(0);
}

// Builds a TrueType font with optional 'kern' table, custom hhea metrics, and optional padding table to hit a target size.
std::vector<uint8_t> make_custom_ttf(bool with_kern, int ascender = 800, int descender = -200, int line_gap = 100,
                                     size_t pad_bytes = 0) {
    using namespace test_fonts;
    std::vector<std::vector<uint8_t>> glyphs(5);
    const std::vector<P> cw = {{0, 0}, {0, 700}, {500, 700}, {500, 0}};
    const std::vector<P> ccw = {{0, 0}, {500, 0}, {500, 700}, {0, 700}};
    glyphs[1] = simple_glyph({cw});
    glyphs[2] = simple_glyph({ccw});
    glyphs[3] = simple_glyph({cw, {{100, 100}, {400, 100}, {400, 600}, {100, 600}}});
    glyphs[4] = simple_glyph({{{0, 0}, {250, 700}, {500, 0}}});
    Buf glyf, loca;
    for (auto& g : glyphs) {
        loca.u32(uint32_t(glyf.b.size()));
        glyf.bytes(g);
        glyf.pad4();
    }
    loca.u32(uint32_t(glyf.b.size()));
    std::vector<Table> tables = {
        {"cmap", common_cmap({{'A', 1}, {'B', 2}, {'C', 3}, {'D', 4}})},
        {"glyf", glyf.b},
        {"head", common_head(true)},
        {"hhea", common_hhea(5, ascender, descender, line_gap)},
        {"hmtx", common_hmtx(5, -1)},
        {"loca", loca.b},
        {"maxp", common_maxp(5, false)},
    };
    if (with_kern) tables.push_back({"kern", common_kern()});
    if (pad_bytes > 0) tables.push_back({"PAD ", std::vector<uint8_t>(pad_bytes, 0x5Au)});
    return sfnt(0x00010000, std::move(tables));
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
    const std::vector<NodeSpec> font_nodes = {
        {0, "Font", "Base", -1, 0},
        {1, "string", "m_Name", -1, 0},
        {2, "Array", "Array", -1, kAlign},
        {3, "int", "size", 4, 0},
        {3, "char", "data", 1, 0},
        {1, "float", "m_LineSpacing", 4, 0},
        {1, "float", "m_FontSize", 4, 0},
        {1, "float", "m_Ascent", 4, 0},
        {1, "float", "m_Descent", 4, 0},
        {1, "vector", "m_FontData", -1, 0},
        {2, "Array", "Array", -1, kAlign},
        {3, "int", "size", 4, 0},
        {3, "char", "data", 1, 0},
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
    push_rtts_str(out, "synthetic font_face_eviction schema");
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

std::vector<uint8_t> build_uncompressed_bundle(const std::string& entry_name, const std::vector<uint8_t>& entry_data) {
    std::vector<uint8_t> info;
    info.resize(16, 0);  // hash
    push_be32(info, 1);  // 1 block
    push_be32(info, uint32_t(entry_data.size()));
    push_be32(info, uint32_t(entry_data.size()));
    push_be16(info, 0);  // uncompressed
    push_be32(info, 1);  // 1 entry
    push_be64(info, 0);
    push_be64(info, uint64_t(entry_data.size()));
    push_be32(info, 4);  // SerializedFile flag
    push_cstr(info, entry_name);

    std::vector<uint8_t> out;
    push_cstr(out, "UnityFS");
    push_be32(out, 7);
    push_cstr(out, "5.x.x");
    push_cstr(out, "6000.3.23f1");
    const size_t total_pos = out.size();
    push_be64(out, 0);
    push_be32(out, uint32_t(info.size()));
    push_be32(out, uint32_t(info.size()));
    push_be32(out, 0x40u | 0x200u);  // blocks-info at start, 16-byte aligned, uncompressed
    while (out.size() % 16) out.push_back(0);
    out.insert(out.end(), info.begin(), info.end());
    while (out.size() % 16) out.push_back(0);
    out.insert(out.end(), entry_data.begin(), entry_data.end());

    const uint64_t total = out.size();
    for (int i = 0; i < 8; i++) out[total_pos + size_t(i)] = uint8_t(total >> (56 - i * 8));
    return out;
}

std::vector<uint8_t> make_dynamic_font_payload(const std::string& name, float line_spacing, float font_size,
                                               float ascent, float descent, const std::vector<uint8_t>& font_bytes) {
    std::vector<uint8_t> p;
    push_unity_str(p, name);
    push_f32(p, line_spacing);
    push_f32(p, font_size);
    push_f32(p, ascent);
    push_f32(p, descent);
    push_le32(p, uint32_t(font_bytes.size()));
    p.insert(p.end(), font_bytes.begin(), font_bytes.end());
    while (p.size() % 4) p.push_back(0);
    return p;
}

void write_bytes(const fs::path& p, const std::vector<uint8_t>& bytes) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
}

void test_font_face_introspection() {
    const std::vector<uint8_t> ttf_kern = test_fonts::make_ttf();
    auto face_kern = FontFace::parse(ttf_kern);
    check(face_kern != nullptr, "FontFace::parse succeeds on TTF with kern");
    if (face_kern) {
        check(face_kern->has_kerning(), "TTF with kern table reports has_kerning() == true");
        check(face_kern->raw_bytes() == ttf_kern.size(), "raw_bytes() matches TTF size (%llu)",
              (unsigned long long)face_kern->raw_bytes());
        const HeapBytes mb = face_kern->memory_bytes();
        check(mb.requested >= sizeof(FontFace) + ttf_kern.size() && mb.blocks >= 2 && mb.cost >= mb.requested,
              "FontFace::memory_bytes() accounts for FontFace and raw buffer");
    }

    const std::vector<uint8_t> ttf_nokern = make_custom_ttf(false);
    auto face_nokern = FontFace::parse(ttf_nokern);
    check(face_nokern != nullptr && !face_nokern->has_kerning(), "TTF without kern reports has_kerning() == false");

    const std::vector<uint8_t> otf = test_fonts::make_otf();
    auto face_otf = FontFace::parse(otf);
    check(face_otf != nullptr && face_otf->is_cff() && !face_otf->has_kerning(),
          "OTF CFF parses cleanly with has_kerning() == false");
    if (face_otf) {
        const HeapBytes mb = face_otf->memory_bytes();
        check(mb.requested > sizeof(FontFace) + otf.size() && mb.blocks >= 3,
              "CFF FontFace::memory_bytes() also counts cff_privates_");
    }
}

void test_reloadable_eviction_and_accounting() {
    auto near = [](float a, float b) { return std::fabs(a - b) < 1e-3f; };

    const std::vector<uint8_t> big_nokern_ttf = make_custom_ttf(false, 800, -200, 100, 300u << 10);
    const std::vector<uint8_t> zero_desc_ttf = make_custom_ttf(false, 800, 0, 200, 280u << 10);
    const std::vector<uint8_t> small_nokern_ttf = make_custom_ttf(false, 800, -200, 0, 0);
    const std::vector<uint8_t> kern_ttf = make_custom_ttf(true, 800, -200, 0, 270u << 10);
    const std::vector<uint8_t> bundle_ttf = make_custom_ttf(false, 800, -200, 0, 270u << 10);

    radical::test::TempDir tmp("radical_font_face_eviction_test_");
    const fs::path data_dir = tmp.path() / "data";
    const fs::path schema_dir = tmp.path() / "schemas";

    std::vector<uint8_t> bs_payload;
    push_le32(bs_payload, 1);
    push_unity_str(bs_payload, "Assets/Scene0.unity");

    write_bytes(schema_dir / "6000.3.23f1.bin", build_schema());
    write_bytes(data_dir / "globalgamemanagers", build_serialized_file({{1, 141, bs_payload}}));
    write_bytes(data_dir / "sharedassets0.assets",
                build_serialized_file({
                    {10, 128, make_dynamic_font_payload("BigNoKern", 0.0f, 16.0f, 0.0f, 0.0f, big_nokern_ttf)},
                    {11, 128, make_dynamic_font_payload("ZeroDesc", 16.0f, 16.0f, 12.8f, 0.0f, zero_desc_ttf)},
                    {12, 128, make_dynamic_font_payload("SmallNoKern", 0.0f, 16.0f, 0.0f, 0.0f, small_nokern_ttf)},
                    {13, 128, make_dynamic_font_payload("BigWithKern", 0.0f, 16.0f, 0.0f, 0.0f, kern_ttf)},
                }));

    check(assets::open(data_dir.string(), schema_dir.string()), "assets::open succeeds for eviction test");
    serialize::SerializedFile* sf = assets::db().file("sharedassets0.assets");
    check(sf != nullptr, "sharedassets0.assets opens");
    if (!sf) return;

    auto* font_a = fast_object_cast<Font>(assets::load(assets::db().find(sf, 10)));
    auto* font_b = fast_object_cast<Font>(assets::load(assets::db().find(sf, 11)));
    auto* font_c = fast_object_cast<Font>(assets::load(assets::db().find(sf, 12)));
    auto* font_d = fast_object_cast<Font>(assets::load(assets::db().find(sf, 13)));
    check(font_a && font_b && font_c && font_d, "all four SerializedFile-backed fonts load");
    if (!font_a || !font_b || !font_c || !font_d) return;

    // 1. Before first use: face_ is lazy, reloadable counter is 0, native_bytes() does not contain font blob.
    check(!font_a->has_loaded_face_for_test() && !font_a->is_face_reloadable(),
          "SerializedFile-backed font starts with no loaded FontFace");
    check(Font::reloadable_face_count_for_test() == 0, "reloadable face counter starts at 0");
    const size_t native_before = font_a->native_bytes().requested;
    check(native_before >= sizeof(Font) && native_before < big_nokern_ttf.size(),
          "native_bytes() before face parse excludes raw font blob (%llu)", (unsigned long long)native_before);

    // Render 'A' and 'B' on frame 10.
    player::state.frame_count = 10;
    GlyphQuad qa1, qb1;
    check(font_a->glyph('A', 21, 0, qa1) && qa1.found && !qa1.empty(), "font_a renders 'A'");
    check(font_a->glyph('B', 21, 0, qb1) && qb1.found && !qb1.empty(), "font_a renders 'B'");
    check(font_a->has_loaded_face_for_test() && font_a->is_face_reloadable(),
          "font_a face is loaded and marked reloadable after first glyph");
    check(Font::reloadable_face_count_for_test() == 1, "reloadable face counter increments to 1");

    const size_t native_loaded = font_a->native_bytes().requested;
    check(native_loaded >= native_before + big_nokern_ttf.size(),
          "native_bytes() includes loaded FontFace (%llu -> %llu, raw %llu)", (unsigned long long)native_before,
          (unsigned long long)native_loaded, (unsigned long long)big_nokern_ttf.size());

    float asc1 = 0, desc1 = 0, lh1 = 0, la1 = 0;
    font_a->line_metrics(20, asc1, desc1, lh1, la1);
    check(near(asc1, 16.0f) && near(desc1, -4.0f) && near(lh1, 20.0f) && near(la1, 22.0f),
          "font_a line_metrics before eviction: asc=%g desc=%g lh=%g la=%g", asc1, desc1, lh1, la1);
    check(font_a->kerning('A', 'B', 21) == 0.0f, "font_a kerning is 0 before eviction");

    // 2. Idle threshold boundary: frame 69 (59 idle frames) does not evict; frame 70 (60 idle frames) evicts.
    check(Font::evict_idle_faces(69, 60, 256u << 10) == 0 && font_a->has_loaded_face_for_test(),
          "evict_idle_faces does not evict before idle_frames threshold (59 < 60)");
    const size_t freed_a = Font::evict_idle_faces(70, 60, 256u << 10);
    check(freed_a == big_nokern_ttf.size(), "evict_idle_faces frees exact raw font bytes (%llu == %llu)",
          (unsigned long long)freed_a, (unsigned long long)big_nokern_ttf.size());
    check(!font_a->has_loaded_face_for_test() && Font::reloadable_face_count_for_test() == 0,
          "font_a face is evicted and reloadable counter returns to 0");
    const size_t native_evicted = font_a->native_bytes().requested;
    check(native_loaded - native_evicted >= big_nokern_ttf.size(),
          "native_bytes() drops by at least raw font size after eviction (%llu -> %llu)",
          (unsigned long long)native_loaded, (unsigned long long)native_evicted);

    // 3. Steady-state glyph(), measure(), line_metrics(), kerning(), request(), and layout_text() do NOT reload face_.
    player::state.frame_count = 75;
    GlyphQuad qa2, qb2, qm;
    check(font_a->glyph('A', 21, 0, qa2) && qa2.found && qa2.advance == qa1.advance && qa2.u[0] == qa1.u[0] &&
              qa2.v[0] == qa1.v[0] && !font_a->has_loaded_face_for_test(),
          "steady-state glyph('A') reuses cached atlas entry without reloading face_");
    check(font_a->glyph('B', 21, 0, qb2) && qb2.found && qb2.advance == qb1.advance &&
              !font_a->has_loaded_face_for_test(),
          "steady-state glyph('B') reuses cached atlas entry without reloading face_");
    check(font_a->measure('A', 21, 0, qm) && qm.found && qm.advance == qa1.advance && qm.x1 == qa1.x1 &&
              qm.y1 == qa1.y1 && !font_a->has_loaded_face_for_test(),
          "steady-state measure('A') does not reload face_");
    float asc2 = 0, desc2 = 0, lh2 = 0, la2 = 0;
    font_a->line_metrics(20, asc2, desc2, lh2, la2);
    check(near(asc2, asc1) && near(desc2, desc1) && near(lh2, lh1) && near(la2, la1) &&
              !font_a->has_loaded_face_for_test(),
          "steady-state line_metrics() uses cached FaceMetrics without reloading face_");
    check(font_a->kerning('A', 'B', 21) == 0.0f && !font_a->has_loaded_face_for_test(),
          "steady-state kerning() for font without kern table returns 0 without reloading face_");
    font_a->request(u"AB", 21, 0);
    check(!font_a->has_loaded_face_for_test(), "steady-state request() for cached chars does not reload face_");
    {
        TextSettings ts;
        ts.font_size = 21;
        ts.extents_x = 400;
        ts.extents_y = 100;
        ts.horizontal_overflow = 1;
        ts.vertical_overflow = 1;
        TextLayout lay;
        layout_text(*font_a, u"AB", ts, lay);
        check(lay.verts.size() == 8 && !font_a->has_loaded_face_for_test(),
              "steady-state layout_text() for cached glyphs does not reload face_");
    }

    // Also test line_metrics() branch where line_spacing > 0 && descent == 0 && hhea.descender == 0.
    player::state.frame_count = 80;
    float zb_a = 0, zb_d = 0, zb_h = 0, zb_adv = 0;
    font_b->line_metrics(40, zb_a, zb_d, zb_h, zb_adv);
    check(near(zb_a, 32.0f) && zb_d == 0.0f && near(zb_h, 32.0f) && near(zb_adv, 40.0f) &&
              font_b->has_loaded_face_for_test(),
          "font_b initial line_metrics loads face_ and confirms zero descender");
    check(Font::evict_idle_faces(140, 60, 256u << 10) == zero_desc_ttf.size() && !font_b->has_loaded_face_for_test(),
          "font_b evicts after 60 idle frames");
    zb_a = zb_d = zb_h = zb_adv = 0;
    font_b->line_metrics(40, zb_a, zb_d, zb_h, zb_adv);
    check(near(zb_a, 32.0f) && zb_d == 0.0f && near(zb_h, 32.0f) && near(zb_adv, 40.0f) &&
              !font_b->has_loaded_face_for_test(),
          "font_b steady-state line_metrics (line_spacing>0, descent==0) uses cached descender without reloading");

    // 4. Seamless reload after eviction AND after SerializedFile::release_object_table().
    assets::db().release_object_table(sf);
    check(sf->object_table_released(), "sharedassets0.assets object table released");

    player::state.frame_count = 150;
    GlyphQuad qc_reloaded;
    check(font_a->glyph('C', 21, 0, qc_reloaded) && qc_reloaded.found && !qc_reloaded.empty(),
          "requesting uncached 'C' after eviction + release_object_table() reloads face_ and renders glyph");
    check(font_a->has_loaded_face_for_test() && Font::reloadable_face_count_for_test() == 1,
          "font_a face is live again and counter is 1");

    // Compare metrics and rendered coverage against a never-evicted reference font with identical TTF bytes.
    auto* ref_font = new Font();
    ref_font->name = "RefNoKern";
    ref_font->data_bytes = big_nokern_ttf;
    GlyphQuad qc_ref;
    check(ref_font->glyph('C', 21, 0, qc_ref) && qc_ref.found && qc_ref.advance == qc_reloaded.advance &&
              qc_ref.x0 == qc_reloaded.x0 && qc_ref.x1 == qc_reloaded.x1 && qc_ref.y0 == qc_reloaded.y0 &&
              qc_ref.y1 == qc_reloaded.y1,
          "reloaded 'C' metrics match never-evicted reference font exactly");
    {
        render::Texture2D* ta = font_a->texture();
        render::Texture2D* tr = ref_font->texture();
        check(ta && tr, "both fonts have atlas textures");
        if (ta && tr) {
            int wa = 0, ha = 0, wr = 0, hr = 0;
            font_a->atlas_size_for_test(wa, ha);
            ref_font->atlas_size_for_test(wr, hr);
            const int x_a = int(std::lround(qc_reloaded.u[0] * wa));
            const int y_a = int(std::lround(qc_reloaded.v[2] * ha));
            const int x_r = int(std::lround(qc_ref.u[0] * wr));
            const int y_r = int(std::lround(qc_ref.v[2] * hr));
            const int gw = int(std::lround(qc_ref.x1 - qc_ref.x0));
            const int gh = int(std::lround(qc_ref.y1 - qc_ref.y0));
            bool px_match = gw > 0 && gh > 0;
            for (int r = 0; px_match && r < gh; r++) {
                for (int c = 0; c < gw; c++) {
                    if (ta->pixels[size_t(y_a + r) * size_t(wa) + size_t(x_a + c)] !=
                        tr->pixels[size_t(y_r + r) * size_t(wr) + size_t(x_r + c)]) {
                        px_match = false;
                        break;
                    }
                }
            }
            check(px_match, "reloaded 'C' rendered atlas bitmap matches reference pixel-for-pixel");
        }
    }

    // 5. Runtime data_bytes-backed Font (ref_font) is NEVER evicted by evict_idle_faces or evict_all_reloadable_faces.
    check(ref_font->has_loaded_face_for_test() && !ref_font->is_face_reloadable(),
          "runtime data_bytes font is not reloadable");
    check(ref_font->release_face() == 0 && ref_font->has_loaded_face_for_test(),
          "release_face() refuses runtime data_bytes font");
    check(Font::evict_all_reloadable_faces() == big_nokern_ttf.size(),
          "evict_all_reloadable_faces evicts font_a only, not ref_font");
    check(!font_a->has_loaded_face_for_test() && ref_font->has_loaded_face_for_test() &&
              Font::reloadable_face_count_for_test() == 0,
          "runtime data_bytes font survives evict_all_reloadable_faces()");
    check(Font::evict_idle_faces(100000, 0, 0) == 0 && ref_font->has_loaded_face_for_test(),
          "runtime data_bytes font survives evict_idle_faces(min_bytes=0, idle=0)");
    if (render::Texture2D* t = ref_font->texture()) player::destroy_immediate(t);
    player::destroy_immediate(ref_font);
    flush_graveyard();
    ref_font = nullptr;

    // 6. Font WITH 'kern' table reloads on demand when kerning() is called after eviction.
    player::state.frame_count = 200;
    GlyphQuad qd;
    check(font_d->glyph('A', 20, 0, qd) && qd.found && font_d->has_loaded_face_for_test(), "font_d loads face_");
    check(font_d->kerning('A', 'B', 20) == -1.0f, "font_d kerning('A','B',20) == -1 before eviction");
    check(Font::evict_all_reloadable_faces() == kern_ttf.size() && !font_d->has_loaded_face_for_test(),
          "font_d evicts cleanly");
    check(font_d->kerning('A', 'B', 20) == -1.0f && font_d->has_loaded_face_for_test(),
          "font_d kerning() reloads face_ on demand when font has a kern table");
    check(Font::evict_all_reloadable_faces() == kern_ttf.size() && Font::reloadable_face_count_for_test() == 0,
          "font_d evicts again cleanly");

    // 7. min_bytes threshold & UnloadUnusedAssets() integration.
    player::state.frame_count = 300;
    GlyphQuad qc_small;
    check(font_c->glyph('A', 20, 0, qc_small) && qc_small.found && font_c->has_loaded_face_for_test(),
          "small reloadable font_c loads face_");
    check(Font::reloadable_face_count_for_test() == 1, "counter == 1 for font_c");
    check(Font::evict_idle_faces(500, 60, 256u << 10) == 0 && font_c->has_loaded_face_for_test(),
          "min_bytes threshold keeps small font_c below 256 KiB");
    check(Font::evict_idle_faces(500, 60, 512) == small_nokern_ttf.size() && !font_c->has_loaded_face_for_test(),
          "lower min_bytes threshold evicts small font_c");

    // Reload font_c and verify UnloadUnusedAssets() evicts its reloadable face even when the Font asset itself is kept.
    player::state.frame_count = 510;
    check(font_c->glyph('B', 20, 0, qc_small) && font_c->has_loaded_face_for_test() &&
              Font::reloadable_face_count_for_test() == 1,
          "font_c reloads on new glyph 'B'");
    font_a->hide_flags = 32;
    font_b->hide_flags = 32;
    font_c->hide_flags = 32;
    font_d->hide_flags = 32;
    const int32_t font_c_id = font_c->instance_id;
    player::unload_unused_assets("font-face-eviction-test");
    font_c = fast_object_cast<Font>(find_object(font_c_id));
    check(font_c != nullptr && !font_c->is_destroyed() && !font_c->has_loaded_face_for_test() &&
              Font::reloadable_face_count_for_test() == 0,
          "UnloadUnusedAssets() evicts reloadable font face while keeping rooted Font object");

    // 8. Retiring / destroying a Font with a loaded reloadable face cleanly decrements counter with no underflow.
    player::state.frame_count = 600;
    check(font_a->glyph('D', 21, 0, qd) && font_a->has_loaded_face_for_test() &&
              Font::reloadable_face_count_for_test() == 1,
          "font_a reloads on 'D' (counter == 1)");
    if (render::Texture2D* t = font_a->texture()) player::destroy_immediate(t);
    font_a->hide_flags = 0;
    retire_object(font_a);
    check(Font::reloadable_face_count_for_test() == 0,
          "retire_object() on Font with loaded reloadable face decrements counter to 0");
    flush_graveyard();
    check(Font::reloadable_face_count_for_test() == 0,
          "flush_graveyard() (~Font after on_retire) does not underflow reloadable face counter");

    // Direct delete without retire_object() on a Font with loaded reloadable face also decrements cleanly.
    {
        auto* direct_del = new Font();
        direct_del->name = "DirectDeleteReloadable";
        direct_del->data_file = sf;
        direct_del->data_blob = font_c->data_blob;
        GlyphQuad dq;
        check(direct_del->glyph('A', 20, 0, dq) && direct_del->has_loaded_face_for_test() &&
                  Font::reloadable_face_count_for_test() == 1,
              "direct-delete reloadable font increments counter to 1");
        if (render::Texture2D* t = direct_del->texture()) player::destroy_immediate(t);
        delete direct_del;
        flush_graveyard();
        check(Font::reloadable_face_count_for_test() == 0,
              "~Font() without on_retire() decrements reloadable face counter to 0");
    }

    // 9. is_file_closing(data_file) guard prevents evicting a face while its backing bundle file is closing.
    {
        const std::vector<uint8_t> bundle_sf_bytes = build_serialized_file({
            {99, 128, make_dynamic_font_payload("BundleFont", 0.0f, 16.0f, 0.0f, 0.0f, bundle_ttf)},
        });
        const std::vector<uint8_t> bundle_bytes = build_uncompressed_bundle("CAB-font-closing", bundle_sf_bytes);
        std::string err;
        auto bundle = serialize::Bundle::open(std::make_shared<serialize::MemoryFile>(bundle_bytes), &err);
        check(bundle != nullptr, "synthetic UnityFS bundle opens (%s)", err.c_str());
        if (bundle) {
            check(assets::db().mount_bundle(bundle), "synthetic bundle mounts in AssetDatabase");
            serialize::SerializedFile* bsf = assets::db().file_in_bundle(bundle.get(), "CAB-font-closing");
            check(bsf != nullptr, "CAB-font-closing opens from bundle");
            if (bsf) {
                auto* bfont = fast_object_cast<Font>(assets::load(assets::db().find(bsf, 99)));
                check(bfont != nullptr, "BundleFont loads from mounted bundle");
                if (bfont) {
                    player::state.frame_count = 700;
                    GlyphQuad bq;
                    check(bfont->glyph('A', 20, 0, bq) && bq.found && bfont->has_loaded_face_for_test() &&
                              bfont->is_face_reloadable(),
                          "BundleFont loads reloadable face_");
                    check(Font::reloadable_face_count_for_test() == 1, "counter == 1 for BundleFont");

                    // Pin bsf and unmount with close_files=true -> bsf enters is_file_closing() state.
                    assets::db().pin_file(bsf);
                    assets::db().unmount_bundle(bundle, /*close_files=*/true);
                    check(assets::db().is_file_closing(bsf), "pinned unmounted bundle file reports is_file_closing()");
                    check(!bfont->is_face_reloadable(),
                          "is_face_reloadable() returns false when backing file is closing");
                    check(bfont->release_face() == 0 && bfont->has_loaded_face_for_test(),
                          "release_face() refuses to evict face when backing file is closing");
                    check(Font::evict_idle_faces(100000, 0, 0) == 0 && bfont->has_loaded_face_for_test(),
                          "evict_idle_faces() skips face when backing file is closing");
                    check(Font::evict_all_reloadable_faces() == 0 && bfont->has_loaded_face_for_test(),
                          "evict_all_reloadable_faces() skips face when backing file is closing");

                    if (render::Texture2D* t = bfont->texture()) player::destroy_immediate(t);
                    assets::forget_object(bfont);
                    retire_object(bfont);
                    flush_graveyard();
                    check(Font::reloadable_face_count_for_test() == 0,
                          "retiring BundleFont cleanly decrements counter to 0");
                }
                assets::db().unpin_file(bsf);
                std::unordered_set<const serialize::SerializedFile*> empty_refs;
                assets::db().reclaim_retired_bundles(empty_refs);
            }
        }
    }

    // Final cleanup.
    font_b->hide_flags = 0;
    font_c->hide_flags = 0;
    font_d->hide_flags = 0;
    if (render::Texture2D* t = font_b->texture()) player::destroy_immediate(t);
    if (render::Texture2D* t = font_c->texture()) player::destroy_immediate(t);
    if (render::Texture2D* t = font_d->texture()) player::destroy_immediate(t);
    player::unload_unused_assets("font-face-eviction-cleanup");
    flush_graveyard();
    check(Font::reloadable_face_count_for_test() == 0, "final reloadable face counter is 0");
}

void test_oom_font_face_eviction() {
    const std::vector<uint8_t> reloadable_ttf = make_custom_ttf(false, 800, -200, 100, 64u << 10);
    const std::vector<uint8_t> runtime_ttf = make_custom_ttf(false, 800, -200, 100, 48u << 10);
    const std::vector<uint8_t> closing_ttf = make_custom_ttf(false, 800, -200, 0, 32u << 10);

    // 20 reloadable fonts (>16 stack batch size in try_evict_reloadable_for_oom) in a mounted bundle.
    constexpr int kNumFonts = 20;
    std::vector<ObjSpec> objs;
    for (int i = 0; i < kNumFonts; i++) {
        objs.push_back(
            {100 + i, 128, make_dynamic_font_payload("OomFont" + std::to_string(i), 0.0f, 16.0f, 0.0f, 0.0f, reloadable_ttf)});
    }
    const std::vector<uint8_t> oom_sf_bytes = build_serialized_file(objs);
    const std::vector<uint8_t> oom_bundle_bytes = build_uncompressed_bundle("CAB-oom-fonts", oom_sf_bytes);
    auto oom_bundle = serialize::Bundle::open(std::make_shared<serialize::MemoryFile>(oom_bundle_bytes), nullptr);
    check(oom_bundle != nullptr && assets::db().mount_bundle(oom_bundle), "OOM font test: reloadable bundle mounts");
    serialize::SerializedFile* sf =
        oom_bundle ? assets::db().file_in_bundle(oom_bundle.get(), "CAB-oom-fonts") : nullptr;
    check(sf != nullptr, "OOM font test: CAB-oom-fonts opens");
    if (!sf) return;

    std::vector<Font*> reloadable_fonts;
    for (int i = 0; i < kNumFonts; i++) {
        auto* f = fast_object_cast<Font>(assets::load(assets::db().find(sf, 100 + i)));
        check(f != nullptr, "OOM font test: reloadable font %d loads", i);
        if (!f) return;
        f->hide_flags = 32;
        GlyphQuad q;
        check(f->glyph('A', 20, 0, q) && q.found && f->has_loaded_face_for_test() && f->is_face_reloadable(),
              "OOM font test: reloadable font %d loads face_", i);
        reloadable_fonts.push_back(f);
    }

    // Non-reloadable runtime data_bytes font must be skipped by try_evict_reloadable_for_oom().
    auto* runtime_font = new Font();
    runtime_font->name = "OomRuntimeFont";
    runtime_font->data_bytes = runtime_ttf;
    GlyphQuad rq;
    check(runtime_font->glyph('A', 20, 0, rq) && rq.found && runtime_font->has_loaded_face_for_test() &&
              !runtime_font->is_face_reloadable(),
          "OOM font test: runtime data_bytes font loads face_");

    // Closing bundle font must also be skipped by try_evict_reloadable_for_oom().
    const std::vector<uint8_t> bundle_sf_bytes = build_serialized_file({
        {77, 128, make_dynamic_font_payload("OomClosingBundleFont", 0.0f, 16.0f, 0.0f, 0.0f, closing_ttf)},
    });
    const std::vector<uint8_t> bundle_bytes = build_uncompressed_bundle("CAB-oom-closing", bundle_sf_bytes);
    auto bundle = serialize::Bundle::open(std::make_shared<serialize::MemoryFile>(bundle_bytes), nullptr);
    check(bundle != nullptr && assets::db().mount_bundle(bundle), "OOM font test: closing bundle mounts");
    serialize::SerializedFile* bsf = bundle ? assets::db().file_in_bundle(bundle.get(), "CAB-oom-closing") : nullptr;
    Font* closing_font = bsf ? fast_object_cast<Font>(assets::load(assets::db().find(bsf, 77))) : nullptr;
    check(closing_font != nullptr, "OOM font test: closing bundle font loads");
    if (closing_font) {
        GlyphQuad bq;
        check(closing_font->glyph('A', 20, 0, bq) && bq.found && closing_font->has_loaded_face_for_test(),
              "OOM font test: closing bundle font loads face_");
        assets::db().pin_file(bsf);
        assets::db().unmount_bundle(bundle, /*close_files=*/true);
        check(bsf->is_closing() && !closing_font->is_face_reloadable(),
              "OOM font test: unmounted pinned bundle marks SerializedFile closing");
    }

    const size_t expected_before = size_t(kNumFonts) + (closing_font ? 1u : 0u);
    check(Font::reloadable_face_count_for_test() == expected_before,
          "OOM font test: reloadable face count == %llu before OOM eviction", (unsigned long long)expected_before);

    // Invoke non-blocking, zero-allocation OOM eviction.
    const size_t freed = Font::try_evict_reloadable_for_oom();
    const size_t expected_freed = size_t(kNumFonts) * reloadable_ttf.size();
    check(freed == expected_freed,
          "try_evict_reloadable_for_oom frees exact bytes for all %d reloadable fonts (%llu == %llu)", kNumFonts,
          (unsigned long long)freed, (unsigned long long)expected_freed);
    for (int i = 0; i < kNumFonts; i++) {
        check(!reloadable_fonts[size_t(i)]->has_loaded_face_for_test(),
              "OOM font test: reloadable font %d face_ is evicted", i);
    }
    check(runtime_font->has_loaded_face_for_test(),
          "OOM font test: runtime data_bytes font survives try_evict_reloadable_for_oom()");
    if (closing_font) {
        check(closing_font->has_loaded_face_for_test(),
              "OOM font test: closing bundle font survives try_evict_reloadable_for_oom()");
    }
    check(Font::reloadable_face_count_for_test() == (closing_font ? 1u : 0u),
          "OOM font test: reloadable face counter decremented accurately");
    check(Font::try_evict_reloadable_for_oom() == 0,
          "try_evict_reloadable_for_oom returns 0 cleanly when nothing evictable remains");

    // Steady-state cached glyph works without reloading face_; uncached glyph transparently reloads face_.
    GlyphQuad qa_cached, qb_reload;
    check(reloadable_fonts[0]->glyph('A', 20, 0, qa_cached) && qa_cached.found &&
              !reloadable_fonts[0]->has_loaded_face_for_test(),
          "OOM font test: cached glyph 'A' works without reloading face_");
    check(reloadable_fonts[0]->glyph('B', 20, 0, qb_reload) && qb_reload.found && !qb_reload.empty() &&
              reloadable_fonts[0]->has_loaded_face_for_test(),
          "OOM font test: uncached glyph 'B' transparently reloads face_ after OOM eviction");
    check(Font::try_evict_reloadable_for_oom() == reloadable_ttf.size() &&
              !reloadable_fonts[0]->has_loaded_face_for_test(),
          "OOM font test: reloaded font can be evicted by OOM again");

    // Cleanup.
    if (closing_font) {
        if (render::Texture2D* t = closing_font->texture()) player::destroy_immediate(t);
        assets::forget_object(closing_font);
        retire_object(closing_font);
        flush_graveyard();
        assets::db().unpin_file(bsf);
        std::unordered_set<const serialize::SerializedFile*> empty_refs;
        assets::db().reclaim_retired_bundles(empty_refs);
    }
    if (render::Texture2D* t = runtime_font->texture()) player::destroy_immediate(t);
    player::destroy_immediate(runtime_font);
    for (Font* f : reloadable_fonts) {
        f->hide_flags = 0;
        if (render::Texture2D* t = f->texture()) player::destroy_immediate(t);
    }
    player::unload_unused_assets("font-oom-eviction-cleanup");
    flush_graveyard();
    assets::db().unmount_bundle(oom_bundle, /*close_files=*/true);
    check(Font::reloadable_face_count_for_test() == 0, "OOM font test: final reloadable face counter is 0");
}

}  // namespace

RADICAL_TEST_MAIN() {
    test_font_face_introspection();
    test_reloadable_eviction_and_accounting();
    test_oom_font_face_eviction();
    return test::summary("font_face_eviction");
}
