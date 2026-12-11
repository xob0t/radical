// Shader variant selection (render::select_variant): exact matches; variants that carry a keyword no material enables,
// the first of a multi_compile set ("multi_compile DUMMY PIXELSNAP_ON"), which must not make every variant miss and the
// selection fall back to the first one (BlendModes' Overlay drew as Darken); local keywords only a material enables;
// the cache, which follows the global keywords; and select_exact_variant, which ignores them.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "render/properties.h"
#include "render/shader.h"
#include "serialize/io.h"
#include "serialize/typetree.h"
#include "serialize/value.h"

namespace {

using namespace radical::render;

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

std::string names(const ShaderData& sd, const ProgramVariant* v) {
    std::string out;
    if (!v) return "(none)";
    for (uint16_t k : v->keywords) out += (out.empty() ? "" : " ") + sd.keyword_names[k];
    return out.empty() ? "(no keywords)" : out;
}

const ProgramVariant* pick(const ShaderData& sd, const StageProgram& p, std::vector<std::string> kw) {
    return select_variant(sd, p, kw);
}

}  // namespace

int main() {
    // BlendModes' sprite grab shader: a blend mode keyword times "multi_compile DUMMY PIXELSNAP_ON".
    ShaderData bm;
    bm.keyword_names = {"BMDarken", "BMMultiply", "BMOverlay", "BMSoftLight", "DUMMY", "PIXELSNAP_ON"};
    StageProgram ps;
    for (uint16_t mode : {0, 1, 2, 3})
        for (uint16_t snap : {4, 5}) {
            ProgramVariant v;
            v.keywords = {mode, snap};
            ps.variants.push_back(v);
        }
    expect(names(bm, pick(bm, ps, {"BMOverlay"})) == "BMOverlay DUMMY", "Overlay picks Overlay, the set's default (DUMMY)");
    expect(names(bm, pick(bm, ps, {"BMSoftLight"})) == "BMSoftLight DUMMY", "SoftLight picks SoftLight");
    expect(names(bm, pick(bm, ps, {"BMOverlay", "PIXELSNAP_ON"})) == "BMOverlay PIXELSNAP_ON", "with PIXELSNAP_ON, that one");
    expect(names(bm, pick(bm, ps, {})) == "BMDarken DUMMY", "no keywords: the defaults (the first of each set)");

    // A shader with a no-keyword variant ("multi_compile _ FOO", "multi_compile _ BAR"): exact matches, as before.
    ShaderData plain;
    plain.keyword_names = {"FOO", "BAR"};
    StageProgram p2;
    for (std::vector<uint16_t> k : {std::vector<uint16_t>{}, {0}, {1}, {0, 1}}) {
        ProgramVariant v;
        v.keywords = k;
        p2.variants.push_back(v);
    }
    expect(names(plain, pick(plain, p2, {})) == "(no keywords)", "nothing enabled: the variant without keywords");
    expect(names(plain, pick(plain, p2, {"FOO"})) == "FOO", "FOO: exactly FOO");
    expect(names(plain, pick(plain, p2, {"BAR", "FOO"})) == "FOO BAR", "both: both");
    expect(names(plain, pick(plain, p2, {"OTHER"})) == "(no keywords)", "a keyword the shader doesn't have changes nothing");

    // select_exact_variant (the first-use list's warm of a recorded variant): exactly that keyword set, whatever the
    // global keywords are at the moment; nothing for a set or keyword the shader doesn't have.
    enable_global_keyword("FOO");
    expect(names(plain, pick(plain, p2, {})) == "FOO", "a global FOO: the material selector takes FOO");
    expect(names(plain, select_exact_variant(plain, p2, {})) == "(no keywords)",
           "exact: the recorded empty variant, not the global FOO's");
    expect(names(plain, select_exact_variant(plain, p2, {"BAR"})) == "BAR", "exact: BAR, not FOO BAR");
    expect(select_exact_variant(plain, p2, {"OTHER"}) == nullptr, "exact: a keyword the shader doesn't have: none");
    disable_global_keyword("FOO");
    expect(select_exact_variant(bm, ps, {"BMOverlay"}) == nullptr,
           "exact: no variant with only BMOverlay (each has a DUMMY or PIXELSNAP_ON): none, not the closest");

    // A local keyword (m_KeywordFlags bit 0) is enabled by the material only, not by a global keyword of that name; and
    // the cached choice follows the global keywords as they change.
    ShaderData loc;
    loc.keyword_names = {"LOCALK", "GLOBALK"};
    loc.keyword_flags = {1, 0};
    StageProgram p3;
    for (std::vector<uint16_t> k : {std::vector<uint16_t>{}, {0}, {1}}) {
        ProgramVariant v;
        v.keywords = k;
        p3.variants.push_back(v);
    }
    enable_global_keyword("LOCALK");
    expect(names(loc, pick(loc, p3, {})) == "(no keywords)", "a global keyword doesn't enable the local one of its name");
    expect(names(loc, pick(loc, p3, {"LOCALK"})) == "LOCALK", "the material enables the local keyword");
    disable_global_keyword("LOCALK");
    expect(names(loc, pick(loc, p3, {})) == "(no keywords)", "cached: the same choice again");
    enable_global_keyword("GLOBALK");
    expect(names(loc, pick(loc, p3, {})) == "GLOBALK", "a global keyword turned on after a cached choice changes it");
    disable_global_keyword("GLOBALK");
    expect(names(loc, pick(loc, p3, {})) == "(no keywords)", "and off again");

    // Walked Shader object (serialize::walk): m_KeywordFlags is vector<UInt8> (Value::Kind::Bytes) in Unity schemas,
    // and we also keep the Array fallback (e.g. vector<SInt32>).
    {
        auto push_i32 = [](std::vector<uint8_t>& buf, int32_t v) {
            uint8_t b[4];
            std::memcpy(b, &v, 4);
            buf.insert(buf.end(), b, b + 4);
        };
        auto align4 = [](std::vector<uint8_t>& buf) {
            while (buf.size() & 3u) buf.push_back(0);
        };
        auto push_str = [&](std::vector<uint8_t>& buf, const std::string& s) {
            push_i32(buf, int32_t(s.size()));
            buf.insert(buf.end(), s.begin(), s.end());
            align4(buf);
        };
        auto make_tree = [](const char* flag_elem_type, int32_t flag_elem_size) {
            radical::serialize::TypeTree t;
            t.add_node(0, "Shader", "Base", -1, 0, 1, 0);
            t.add_node(1, "SerializedShader", "m_ParsedForm", -1, 0, 1, 0);
            t.add_node(2, "string", "m_Name", -1, 0, 1, 0);
            t.add_node(3, "Array", "Array", -1, radical::serialize::kAlignFlag, 1, 1);
            t.add_node(4, "int", "size", 4, 0, 1, 0);
            t.add_node(4, "char", "data", 1, 0, 1, 0);
            t.add_node(2, "vector", "m_KeywordNames", -1, 0, 1, 0);
            t.add_node(3, "Array", "Array", -1, radical::serialize::kAlignFlag, 1, 1);
            t.add_node(4, "int", "size", 4, 0, 1, 0);
            t.add_node(4, "string", "data", -1, 0, 1, 0);
            t.add_node(5, "Array", "Array", -1, radical::serialize::kAlignFlag, 1, 1);
            t.add_node(6, "int", "size", 4, 0, 1, 0);
            t.add_node(6, "char", "data", 1, 0, 1, 0);
            t.add_node(2, "vector", "m_KeywordFlags", -1, 0, 1, 0);
            t.add_node(3, "Array", "Array", -1, radical::serialize::kAlignFlag, 1, 1);
            t.add_node(4, "int", "size", 4, 0, 1, 0);
            t.add_node(4, flag_elem_type, "data", flag_elem_size, 0, 1, 0);
            t.finish();
            return t;
        };

        // Bytes form (vector<UInt8>, Unity's real Shader layout).
        {
            radical::serialize::TypeTree t = make_tree("UInt8", 1);
            std::vector<uint8_t> bytes;
            push_str(bytes, "Test/WalkLocalKw");
            push_i32(bytes, 2);
            push_str(bytes, "WALK_LOCAL");
            push_str(bytes, "WALK_GLOBAL");
            push_i32(bytes, 2);
            bytes.push_back(1);
            bytes.push_back(0);
            align4(bytes);
            radical::serialize::ByteReader r(bytes.data(), bytes.size(), false);
            radical::serialize::Value val;
            auto wr = radical::serialize::walk(t, r, val);
            expect(wr.ok, "serialize::walk succeeds on vector<UInt8> m_KeywordFlags");
            const radical::serialize::Value* pf = val.field(t, "m_ParsedForm");
            const radical::serialize::Value* kf = pf ? pf->field(t, "m_KeywordFlags") : nullptr;
            expect(kf && kf->kind == radical::serialize::Value::Kind::Bytes,
                   "serialize::walk turns vector<UInt8> m_KeywordFlags into Value::Kind::Bytes");
            auto sd = load_shader_value(t, val);
            expect(sd && sd->keyword_flags.size() == 2 && sd->keyword_flags[0] == 1 && sd->keyword_flags[1] == 0,
                   "load_shader_value reads m_KeywordFlags from Bytes");
            StageProgram p;
            for (std::vector<uint16_t> k : {std::vector<uint16_t>{}, {0}, {1}}) {
                ProgramVariant v;
                v.keywords = k;
                p.variants.push_back(v);
            }
            enable_global_keyword("WALK_LOCAL");
            expect(names(*sd, pick(*sd, p, {})) == "(no keywords)",
                   "walked local keyword is not enabled by a global keyword of the same name");
            expect(names(*sd, pick(*sd, p, {"WALK_LOCAL"})) == "WALK_LOCAL",
                   "walked local keyword is enabled by the material");
            disable_global_keyword("WALK_LOCAL");
        }

        // Array fallback (vector<SInt32>).
        {
            radical::serialize::TypeTree t = make_tree("SInt32", 4);
            std::vector<uint8_t> bytes;
            push_str(bytes, "Test/WalkArrayKw");
            push_i32(bytes, 2);
            push_str(bytes, "ARR_LOCAL");
            push_str(bytes, "ARR_GLOBAL");
            push_i32(bytes, 2);
            push_i32(bytes, 1);
            push_i32(bytes, 0);
            radical::serialize::ByteReader r(bytes.data(), bytes.size(), false);
            radical::serialize::Value val;
            auto wr = radical::serialize::walk(t, r, val);
            expect(wr.ok, "serialize::walk succeeds on vector<SInt32> m_KeywordFlags");
            auto sd = load_shader_value(t, val);
            expect(sd && sd->keyword_flags.size() == 2 && sd->keyword_flags[0] == 1 && sd->keyword_flags[1] == 0,
                   "load_shader_value keeps Array fallback for m_KeywordFlags");
        }

        // Direct FieldTable deserialization (Unity 2019.3+/Unity 6 nested offsets layout) matches load_shader_value.
        {
            radical::serialize::TypeTree t;
            t.add_node(0, "Shader", "Base", -1, 0, 1, 0);
            t.add_node(1, "SerializedShader", "m_ParsedForm", -1, 0, 1, 0);
            t.add_node(2, "string", "m_Name", -1, 0, 1, 0);
            t.add_node(3, "Array", "Array", -1, radical::serialize::kAlignFlag, 1, 1);
            t.add_node(4, "int", "size", 4, 0, 1, 0);
            t.add_node(4, "char", "data", 1, 0, 1, 0);
            t.add_node(2, "string", "m_FallbackName", -1, 0, 1, 0);
            t.add_node(3, "Array", "Array", -1, radical::serialize::kAlignFlag, 1, 1);
            t.add_node(4, "int", "size", 4, 0, 1, 0);
            t.add_node(4, "char", "data", 1, 0, 1, 0);
            t.add_node(2, "vector", "m_KeywordNames", -1, 0, 1, 0);
            t.add_node(3, "Array", "Array", -1, radical::serialize::kAlignFlag, 1, 1);
            t.add_node(4, "int", "size", 4, 0, 1, 0);
            t.add_node(4, "string", "data", -1, 0, 1, 0);
            t.add_node(5, "Array", "Array", -1, radical::serialize::kAlignFlag, 1, 1);
            t.add_node(6, "int", "size", 4, 0, 1, 0);
            t.add_node(6, "char", "data", 1, 0, 1, 0);
            t.add_node(2, "vector", "m_KeywordFlags", -1, 0, 1, 0);
            t.add_node(3, "Array", "Array", -1, radical::serialize::kAlignFlag, 1, 1);
            t.add_node(4, "int", "size", 4, 0, 1, 0);
            t.add_node(4, "UInt8", "data", 1, 0, 1, 0);
            // Nested offsets/compressedLengths/decompressedLengths triggers the FieldTable path.
            for (const char* arr_name : {"offsets", "compressedLengths", "decompressedLengths"}) {
                t.add_node(1, "vector", arr_name, -1, 0, 1, 0);
                t.add_node(2, "Array", "Array", -1, radical::serialize::kAlignFlag, 1, 1);
                t.add_node(3, "int", "size", 4, 0, 1, 0);
                t.add_node(3, "vector", "data", -1, 0, 1, 0);
                t.add_node(4, "Array", "Array", -1, radical::serialize::kAlignFlag, 1, 1);
                t.add_node(5, "int", "size", 4, 0, 1, 0);
                t.add_node(5, "unsigned int", "data", 4, 0, 1, 0);
            }
            t.add_node(1, "vector", "platforms", -1, 0, 1, 0);
            t.add_node(2, "Array", "Array", -1, radical::serialize::kAlignFlag, 1, 1);
            t.add_node(3, "int", "size", 4, 0, 1, 0);
            t.add_node(3, "unsigned int", "data", 4, 0, 1, 0);
            t.add_node(1, "vector", "compressedBlob", -1, 0, 1, 0);
            t.add_node(2, "Array", "Array", -1, radical::serialize::kAlignFlag, 1, 1);
            t.add_node(3, "int", "size", 4, 0, 1, 0);
            t.add_node(3, "UInt8", "data", 1, 0, 1, 0);
            t.finish();

            std::vector<uint8_t> bytes;
            push_str(bytes, "Test/FieldTableShader");
            push_str(bytes, "Sprites/Default");
            push_i32(bytes, 2);
            push_str(bytes, "FT_LOCAL");
            push_str(bytes, "FT_GLOBAL");
            push_i32(bytes, 2);
            bytes.push_back(1);
            bytes.push_back(0);
            align4(bytes);
            // Empty offsets / compressedLengths / decompressedLengths / platforms / compressedBlob.
            for (int k = 0; k < 5; k++) push_i32(bytes, 0);

            radical::serialize::ByteReader r(bytes.data(), bytes.size(), false);
            radical::serialize::Value val;
            expect(radical::serialize::walk(t, r, val).ok, "walk succeeds on nested Shader TypeTree");
            auto sd_val = load_shader_value(t, val);
            auto sd_ft = load_shader_bytes(t, bytes.data(), bytes.size(), false);
            expect(sd_ft && sd_val && sd_ft->name == sd_val->name && sd_ft->name == "Test/FieldTableShader",
                   "load_shader_bytes reads shader name via FieldTable");
            expect(sd_ft && sd_val && sd_ft->fallback == sd_val->fallback && sd_ft->fallback == "Sprites/Default",
                   "load_shader_bytes reads fallback via FieldTable");
            expect(sd_ft && sd_val && sd_ft->keyword_names == sd_val->keyword_names &&
                       sd_ft->keyword_flags == sd_val->keyword_flags,
                   "load_shader_bytes matches load_shader_value keyword names and flags");
        }
    }

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
