// Shader parameter layout (render/shader.h): a vector's width is in `rows` however Unity wrote it, and constants are
// packed as HLSL packs them (array elements one register apart, only the declared components written, matrices
// row_major or column_major as the program's reflection data says).
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include <lz4.h>

#include "assets/assets.h"
#include "common/host_common.h"
#include "render/dxbc_scan.h"
#include "render/material.h"
#include "render/objects.h"
#include "render/shader.h"
#include "serialize/asset_db.h"
#include "serialize/bundle.h"
#include "serialize/pooled_fs.h"
#include "serialize/typetree.h"
#include "serialize/value.h"

using namespace radical::render;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

float f_at(const uint8_t* b, size_t off) {
    float f;
    std::memcpy(&f, b + off, 4);
    return f;
}

bool untouched(const uint8_t* b, size_t from, size_t to) {
    for (size_t i = from; i < to; i++)
        if (b[i] != 0xAB) return false;
    return true;
}

// Unity's Matrix4x4, column-major: m[c * 4 + r] = 10 r + c, so each value names its row and column.
void matrix(float m[16]) {
    for (int c = 0; c < 4; c++)
        for (int r = 0; r < 4; r++) m[c * 4 + r] = float(10 * r + c);
}

// A DXBC container with one RDEF chunk (shader model 5 layout) holding one constant buffer.
struct Var {
    const char* name;
    uint32_t offset, size;
    uint16_t cls, rows, columns, elements;
};
std::vector<uint8_t> dxbc_with(const char* buffer, const std::vector<Var>& vars) {
    std::vector<uint8_t> d(60, 0);  // RDEF header (28) + RD11 block (32)
    auto put32 = [&](size_t at, uint32_t v) { std::memcpy(&d[at], &v, 4); };
    auto put16 = [&](size_t at, uint16_t v) { std::memcpy(&d[at], &v, 2); };
    auto add = [&](size_t n) {
        size_t at = d.size();
        d.resize(at + n, 0);
        return at;
    };
    auto add_str = [&](const char* s) {
        size_t at = add(std::strlen(s) + 1);
        std::memcpy(&d[at], s, std::strlen(s));
        return uint32_t(at);
    };
    d[16] = 0;  // minor
    d[17] = 5;  // major
    size_t cb = add(24);
    put32(0, 1);
    put32(4, uint32_t(cb));
    size_t var0 = add(40 * vars.size());
    put32(cb, add_str(buffer));
    put32(cb + 4, uint32_t(vars.size()));
    put32(cb + 8, uint32_t(var0));
    for (size_t i = 0; i < vars.size(); i++) {
        size_t v = var0 + 40 * i;
        size_t t = add(36);
        put16(t, vars[i].cls);
        put16(t + 4, vars[i].rows);
        put16(t + 6, vars[i].columns);
        put16(t + 8, vars[i].elements);
        put32(v, add_str(vars[i].name));
        put32(v + 4, vars[i].offset);
        put32(v + 8, vars[i].size);
        put32(v + 16, uint32_t(t));
    }
    std::vector<uint8_t> out(32 + 4, 0);
    std::memcpy(out.data(), "DXBC", 4);
    uint32_t one = 1, chunk_off = 36;
    std::memcpy(&out[20], &one, 4);
    std::memcpy(&out[28], &one, 4);
    std::memcpy(&out[32], &chunk_off, 4);
    out.insert(out.end(), {'R', 'D', 'E', 'F'});
    uint32_t n = uint32_t(d.size());
    out.insert(out.end(), reinterpret_cast<uint8_t*>(&n), reinterpret_cast<uint8_t*>(&n) + 4);
    out.insert(out.end(), d.begin(), d.end());
    uint32_t total = uint32_t(out.size());
    std::memcpy(&out[24], &total, 4);
    return out;
}

}  // namespace

int main() {
    // 1. Vector widths, however Unity wrote them.
    CBParam row_vec;  // a fragment program's float4 colour: rows 1, columns 4
    row_vec.rows = 1;
    row_vec.columns = 4;
    normalize_vector_param(row_vec);
    expect(row_vec.rows == 4 && row_vec.columns == 1, "rows 1 x columns 4: a float4");
    CBParam col_vec;  // the vertex program's form: rows 4, columns 1
    col_vec.rows = 4;
    col_vec.columns = 1;
    normalize_vector_param(col_vec);
    expect(col_vec.rows == 4 && col_vec.columns == 1, "rows 4 x columns 1: unchanged");
    CBParam scalar;
    normalize_vector_param(scalar);
    expect(scalar.rows == 1 && scalar.columns == 1, "a scalar stays one component");
    CBParam mat;
    mat.matrix = true;
    mat.rows = 4;
    mat.columns = 3;
    normalize_vector_param(mat);
    expect(mat.rows == 4 && mat.columns == 3, "a matrix keeps its rows and columns");

    // 2. float2 taps[2]; float gain; -- taps[1] at 16, gain at 24: writing taps leaves gain alone.
    {
        CBParam taps;
        taps.rows = 2;
        taps.array_size = 2;
        uint8_t buf[32];
        std::memset(buf, 0xAB, sizeof buf);
        const float values[8] = {1, 2, 3, 4, 5, 6, 7, 8};  // the property array: four floats per element
        pack_param(taps, values, 2, buf, sizeof buf);
        expect(f_at(buf, 0) == 1 && f_at(buf, 4) == 2 && f_at(buf, 16) == 5 && f_at(buf, 20) == 6,
               "float2 taps[2]: each element's x and y, one register apart");
        expect(untouched(buf, 8, 16) && untouched(buf, 24, 32), "float2 taps[2]: the padding and the next float (gain) untouched");
        expect(param_bytes(taps) == 24, "float2 taps[2] spans 24 bytes (gain packs at 24)");
        CBParam f3;
        f3.rows = 3;
        expect(param_bytes(f3) == 12, "a float3 spans 12 bytes");
    }

    // 3. Matrices: column_major registers are columns, row_major registers rows.
    float m[16];
    matrix(m);
    {
        CBParam cm;
        cm.matrix = true;
        cm.rows = cm.columns = 4;
        uint8_t buf[64];
        pack_param(cm, m, 1, buf, sizeof buf);
        expect(std::memcmp(buf, m, 64) == 0, "column_major float4x4: Unity's bytes as they are");
        CBParam rm = cm;
        rm.row_major = true;
        pack_param(rm, m, 1, buf, sizeof buf);
        bool ok = true;
        for (int r = 0; r < 4; r++)
            for (int c = 0; c < 4; c++) ok &= f_at(buf, size_t(r * 16 + c * 4)) == float(10 * r + c);
        expect(ok, "row_major float4x4: register r holds row r");
    }
    {
        CBParam rm;  // row_major float3x2: three registers of two
        rm.matrix = true;
        rm.row_major = true;
        rm.rows = 3;
        rm.columns = 2;
        uint8_t buf[48];
        std::memset(buf, 0xAB, sizeof buf);
        pack_param(rm, m, 1, buf, sizeof buf);
        bool ok = true;
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 2; c++) ok &= f_at(buf, size_t(r * 16 + c * 4)) == float(10 * r + c);
        expect(ok, "row_major float3x2: three registers, row r in register r");
        expect(untouched(buf, 8, 16) && untouched(buf, 24, 32) && untouched(buf, 40, 48),
               "row_major float3x2: only two components per register written");
        expect(param_bytes(rm) == 40, "row_major float3x2 spans 40 bytes");
        CBParam cm = rm;  // column_major float3x2: two registers of three
        cm.row_major = false;
        std::memset(buf, 0xAB, sizeof buf);
        pack_param(cm, m, 1, buf, sizeof buf);
        ok = true;
        for (int c = 0; c < 2; c++)
            for (int r = 0; r < 3; r++) ok &= f_at(buf, size_t(c * 16 + r * 4)) == float(10 * r + c);
        expect(ok && untouched(buf, 12, 16) && untouched(buf, 28, 48), "column_major float3x2: two registers of three, column c in register c");
        expect(param_bytes(cm) == 28, "column_major float3x2 spans 28 bytes");
    }
    {
        CBParam ints;  // int2: integer bits
        ints.rows = 2;
        ints.type = 1;
        const float v[4] = {3, -2, 0, 0};
        uint8_t buf[8];
        pack_param(ints, v, 1, buf, sizeof buf);
        int32_t a, b;
        std::memcpy(&a, buf, 4);
        std::memcpy(&b, buf + 4, 4);
        expect(a == 3 && b == -2, "int2: integer bits");
        uint8_t small[20];
        std::memset(small, 0xAB, sizeof small);
        CBParam cm;
        cm.matrix = true;
        cm.rows = cm.columns = 4;
        pack_param(cm, m, 1, small, 16);
        expect(f_at(small, 0) == 0 && untouched(small, 16, 20), "a matrix is cut off at the end of the buffer");
    }

    // 4. The program's reflection data: which matrices are row_major.
    {
        std::vector<uint8_t> blob = dxbc_with("$Globals", {{"_Row", 0, 64, 2, 4, 4, 0}, {"_Col", 64, 44, 3, 3, 3, 0},
                                                           {"taps", 112, 24, 1, 1, 2, 2}});
        std::vector<DxbcConstant> ks;
        bool ok = dxbc_constants(blob.data(), blob.size(), ks);
        expect(ok && ks.size() == 3, "RDEF: three constants read");
        if (ks.size() == 3) {
            expect(ks[0].buffer == "$Globals" && ks[0].name == "_Row" && ks[0].offset == 0 && ks[0].cls == 2 &&
                       ks[0].rows == 4 && ks[0].columns == 4,
                   "RDEF: a row_major float4x4");
            expect(ks[1].name == "_Col" && ks[1].offset == 64 && ks[1].cls == 3 && ks[1].rows == 3 && ks[1].columns == 3,
                   "RDEF: a column_major float3x3");
            expect(ks[2].name == "taps" && ks[2].cls == 1 && ks[2].columns == 2 && ks[2].elements == 2, "RDEF: float2 taps[2]");
        }
        std::vector<uint8_t> no_rdef(blob.begin(), blob.begin() + 36);
        std::memcpy(&no_rdef[28], "\0\0\0\0", 4);
        expect(!dxbc_constants(no_rdef.data(), no_rdef.size(), ks), "RDEF: none in a program without the chunk");
    }

    // 5. Compiled Shader FieldTable fast path & layout-drift fallbacks (#296 follow-up).
    {
        namespace ser = radical::serialize;
        struct TreeOpts {
            bool kw_flags_int32 = false;
            bool blob_u32 = false;
            bool has_player_subprograms = true;
            bool inline_params = false;
            bool omit_keyword_space = false;
            bool large_seg0 = false;
            bool both_subprog_lists = false;
            bool valid_dxbc_entry = false;
            bool two_segment_params = false;
            bool same_segment_params = false;
            bool incompressible_tail = false;
            std::string shader_name = "Custom/MiniTest";
        };
        auto build_nested_shader_tree = [](const TreeOpts& opts) {
            ser::TypeTree t;
            auto n = [&](uint8_t lvl, const char* type, const char* name, int32_t sz = -1, uint32_t flag = 0) {
                t.add_node(lvl, type, name, sz, flag, 1, 0);
            };
            auto vec_u32 = [&](uint8_t lvl, const char* name) {
                n(lvl, "vector", name);
                n(lvl + 1, "Array", "Array");
                n(lvl + 2, "int", "size", 4);
                n(lvl + 2, "unsigned int", "data", 4);
            };
            auto vec_vec_u32 = [&](uint8_t lvl, const char* name) {
                n(lvl, "vector", name);
                n(lvl + 1, "Array", "Array");
                n(lvl + 2, "int", "size", 4);
                vec_u32(lvl + 2, "data");
            };
            auto stage = [&](uint8_t lvl, const char* name) {
                n(lvl, "SerializedProgram", name);
                if (opts.inline_params) {
                    n(lvl + 1, "vector", "m_SubPrograms");
                    n(lvl + 2, "Array", "Array");
                    n(lvl + 3, "int", "size", 4);
                    n(lvl + 3, "SerializedSubProgram", "data");
                    n(lvl + 4, "UInt32", "m_BlobIndex", 4);
                    vec_u32(lvl + 4, "m_GlobalKeywordIndices");
                    vec_u32(lvl + 4, "m_LocalKeywordIndices");
                    n(lvl + 4, "SInt8", "m_GpuProgramType", 1, ser::kAlignFlag);
                } else if (opts.has_player_subprograms) {
                    n(lvl + 1, "vector", "m_PlayerSubPrograms");
                    n(lvl + 2, "Array", "Array");
                    n(lvl + 3, "int", "size", 4);
                    n(lvl + 3, "vector", "data");
                    n(lvl + 4, "Array", "Array");
                    n(lvl + 5, "int", "size", 4);
                    n(lvl + 5, "SerializedPlayerSubProgram", "data");
                    n(lvl + 6, "UInt32", "m_BlobIndex", 4);
                    n(lvl + 6, "vector", "m_KeywordIndices");
                    n(lvl + 7, "Array", "Array", -1, ser::kAlignFlag);
                    n(lvl + 8, "int", "size", 4);
                    n(lvl + 8, "UInt16", "data", 2);
                    n(lvl + 6, "SInt8", "m_GpuProgramType", 1, ser::kAlignFlag);
                    if (opts.two_segment_params || opts.same_segment_params) {
                        vec_vec_u32(lvl + 1, "m_ParameterBlobIndices");
                    }
                    if (opts.both_subprog_lists) {
                        n(lvl + 1, "vector", "m_SubPrograms");
                        n(lvl + 2, "Array", "Array");
                        n(lvl + 3, "int", "size", 4);
                        n(lvl + 3, "SerializedSubProgram", "data");
                        n(lvl + 4, "UInt32", "m_BlobIndex", 4);
                        n(lvl + 4, "SInt8", "m_GpuProgramType", 1, ser::kAlignFlag);
                    }
                }
            };
            n(0, "Shader", "Base");
            n(1, "SerializedShader", "m_ParsedForm");
            n(2, "string", "m_Name");
            n(3, "Array", "Array", -1, ser::kAlignFlag);
            n(4, "int", "size", 4);
            n(4, "char", "data", 1);
            n(2, "string", "m_FallbackName");
            n(3, "Array", "Array", -1, ser::kAlignFlag);
            n(4, "int", "size", 4);
            n(4, "char", "data", 1);
            n(2, "vector", "m_SubShaders");
            n(3, "Array", "Array");
            n(4, "int", "size", 4);
            n(4, "SerializedSubShader", "data");
            n(5, "vector", "m_Passes");
            n(6, "Array", "Array");
            n(7, "int", "size", 4);
            n(7, "SerializedPass", "data");
            n(8, "int", "m_Type", 4);
            n(8, "SerializedShaderState", "m_State");
            n(9, "string", "m_Name");
            n(10, "Array", "Array", -1, ser::kAlignFlag);
            n(11, "int", "size", 4);
            n(11, "char", "data", 1);
            if (opts.inline_params) {
                n(8, "map", "m_NameIndices");
                n(9, "Array", "Array");
                n(10, "int", "size", 4);
                n(10, "pair", "data");
                n(11, "string", "first");
                n(12, "Array", "Array", -1, ser::kAlignFlag);
                n(13, "int", "size", 4);
                n(13, "char", "data", 1);
                n(11, "int", "second", 4);
            }
            stage(8, "progVertex");
            stage(8, "progFragment");
            n(5, "int", "m_LOD", 4);
            if (!opts.omit_keyword_space) {
                n(2, "vector", "m_KeywordNames");
                n(3, "Array", "Array");
                n(4, "int", "size", 4);
                n(4, "string", "data");
                n(5, "Array", "Array", -1, ser::kAlignFlag);
                n(6, "int", "size", 4);
                n(6, "char", "data", 1);
                n(2, "vector", "m_KeywordFlags");
                n(3, "Array", "Array", -1, ser::kAlignFlag);
                n(4, "int", "size", 4);
                n(4, opts.kw_flags_int32 ? "SInt32" : "UInt8", "data", opts.kw_flags_int32 ? 4 : 1);
            }
            vec_u32(1, "platforms");
            vec_vec_u32(1, "offsets");
            vec_vec_u32(1, "compressedLengths");
            vec_vec_u32(1, "decompressedLengths");
            n(1, "vector", "compressedBlob");
            n(2, "Array", "Array", -1, ser::kAlignFlag);
            n(3, "int", "size", 4);
            n(3, opts.blob_u32 ? "unsigned int" : "UInt8", "data", opts.blob_u32 ? 4 : 1);
            t.finish();
            return t;
        };

        auto serialize_shader = [&](const TreeOpts& opts) {
            std::vector<uint8_t> out;
            auto put32 = [&](uint32_t v) {
                uint8_t b[4];
                std::memcpy(b, &v, 4);
                out.insert(out.end(), b, b + 4);
            };
            auto put16 = [&](uint16_t v) {
                uint8_t b[2];
                std::memcpy(b, &v, 2);
                out.insert(out.end(), b, b + 2);
            };
            auto align4 = [&]() {
                while (out.size() & 3u) out.push_back(0);
            };
            auto put_str = [&](const char* s) {
                uint32_t len = uint32_t(std::strlen(s));
                put32(len);
                out.insert(out.end(), reinterpret_cast<const uint8_t*>(s), reinterpret_cast<const uint8_t*>(s) + len);
                align4();
            };
            // Minimal decompressed segment 0 (and optional segment 1 for two_segment_params).
            std::vector<uint8_t> seg0(20, 0);
            std::vector<uint8_t> seg1;
            uint32_t entry_count = 1, entry_off = 16, entry_len = 4, entry_seg = 0;
            std::memcpy(&seg0[0], &entry_count, 4);
            std::memcpy(&seg0[4], &entry_off, 4);
            std::memcpy(&seg0[8], &entry_len, 4);
            std::memcpy(&seg0[12], &entry_seg, 4);
            seg0[16] = 'D'; seg0[17] = 'X'; seg0[18] = 'B'; seg0[19] = 'C';
            if (opts.same_segment_params) {
                // Entry 0 (DXBC program) and Entry 1 (standalone param blob with _SameSegParamTex) BOTH
                // in segment 0, separated by 4 KiB padding so a prefix sized only for Entry 0 would truncate Entry 1.
                for (int i = 0; i < 6; i++) put32(0);
                put32(0);  // single keyword list (empty)
                auto code = dxbc_with("Unused", {});
                put32(uint32_t(code.size()));
                out.insert(out.end(), code.begin(), code.end());
                align4();
                const std::vector<uint8_t> prog_entry = std::move(out);
                out.clear();

                put32(1);  // version
                put32(0);  // 0 CBs
                put32(1);  // 1 texture
                put_str("_SameSegParamTex");
                put32(0);
                put32(6);
                put32(6);
                put32(4);
                const std::vector<uint8_t> param_entry = std::move(out);
                out.clear();

                const uint32_t off0 = 28;
                const uint32_t len0 = uint32_t(prog_entry.size());
                const uint32_t off1 = off0 + len0 + 4096;
                const uint32_t len1 = uint32_t(param_entry.size());
                seg0.assign(off1 + len1, 0);
                uint32_t cnt = 2, s0 = 0;
                std::memcpy(&seg0[0], &cnt, 4);
                std::memcpy(&seg0[4], &off0, 4);
                std::memcpy(&seg0[8], &len0, 4);
                std::memcpy(&seg0[12], &s0, 4);
                std::memcpy(&seg0[16], &off1, 4);
                std::memcpy(&seg0[20], &len1, 4);
                std::memcpy(&seg0[24], &s0, 4);
                std::memcpy(&seg0[off0], prog_entry.data(), len0);
                std::memcpy(&seg0[off1], param_entry.data(), len1);
            } else if (opts.two_segment_params) {
                // Entry 0 (DXBC program) in segment 0; Entry 1 (standalone param blob with _ParamTex) in segment 1.
                for (int i = 0; i < 6; i++) put32(0);
                put32(0);  // single keyword list (empty)
                auto code = dxbc_with("Unused", {});
                put32(uint32_t(code.size()));
                out.insert(out.end(), code.begin(), code.end());
                align4();
                const std::vector<uint8_t> prog_entry = std::move(out);
                out.clear();

                // Parameter blob entry in segment 1: version=1, 0 CBs, 1 texture ("_ParamTex", slot=5, sampler=5, dim=4).
                put32(1);
                put32(0);
                put32(1);
                put_str("_ParamTex");
                put32(0);
                put32(5);
                put32(5);
                put32(4);
                seg1 = std::move(out);
                out.clear();

                seg0.resize(4 + 2 * 12, 0);
                uint32_t cnt = 2, off0 = 28, len0 = uint32_t(prog_entry.size()), s0 = 0;
                uint32_t off1 = 0, len1 = uint32_t(seg1.size()), s1 = 1;
                std::memcpy(&seg0[0], &cnt, 4);
                std::memcpy(&seg0[4], &off0, 4);
                std::memcpy(&seg0[8], &len0, 4);
                std::memcpy(&seg0[12], &s0, 4);
                std::memcpy(&seg0[16], &off1, 4);
                std::memcpy(&seg0[20], &len1, 4);
                std::memcpy(&seg0[24], &s1, 4);
                seg0.insert(seg0.end(), prog_entry.begin(), prog_entry.end());
            } else if (opts.inline_params) {
                // Synthetic 2020 entry with two keyword lists, a channel map and a texture binding.
                for (int i = 0; i < 6; i++) put32(0);
                put32(1); put_str("GLOBAL");
                put32(1); put_str("LOCAL");
                auto code = dxbc_with("Unused", {});
                put32(uint32_t(code.size()));
                out.insert(out.end(), code.begin(), code.end());
                align4();
                put32(1); put32(1); put32(0); put32(0);
                put32(0);  // no constant buffers
                put32(1); put_str("_Texture"); put32(0); put32(3); put32(2); put32(4);
                entry_len = uint32_t(out.size());
                std::memcpy(&seg0[8], &entry_len, 4);
                seg0.resize(16);
                seg0.insert(seg0.end(), out.begin(), out.end());
                out.clear();
            } else if (opts.valid_dxbc_entry) {
                // Synthetic 2021+ entry with single keyword list and valid DXBC container.
                for (int i = 0; i < 6; i++) put32(0);
                put32(0);  // single keyword list (empty)
                auto code = dxbc_with("Unused", {});
                put32(uint32_t(code.size()));
                out.insert(out.end(), code.begin(), code.end());
                align4();
                entry_len = uint32_t(out.size());
                std::memcpy(&seg0[8], &entry_len, 4);
                seg0.resize(16);
                seg0.insert(seg0.end(), out.begin(), out.end());
                out.clear();
            }
            if (opts.large_seg0) {
                // Append 64 KiB of trailing payload to exercise prefix-only entry-table decompression.
                const size_t base_sz = seg0.size();
                seg0.resize(base_sz + 65536, 0xA5);
                if (opts.incompressible_tail) {
                    uint32_t rng = 0x13579BDFu;
                    for (size_t i = base_sz; i < seg0.size(); ++i) {
                        rng = rng * 1664525u + 1013904223u;
                        seg0[i] = uint8_t(rng >> 24);
                    }
                }
                if (!seg1.empty()) seg1.resize(seg1.size() + 65536, 0x5A);
            }
            std::vector<uint8_t> lz4_buf(size_t(LZ4_compressBound(int(seg0.size()))));
            int clen = LZ4_compress_default(reinterpret_cast<const char*>(seg0.data()),
                                            reinterpret_cast<char*>(lz4_buf.data()), int(seg0.size()), int(lz4_buf.size()));
            lz4_buf.resize(size_t(clen > 0 ? clen : 0));
            std::vector<uint8_t> lz4_seg1;
            if (!seg1.empty()) {
                lz4_seg1.resize(size_t(LZ4_compressBound(int(seg1.size()))));
                int clen1 = LZ4_compress_default(reinterpret_cast<const char*>(seg1.data()),
                                                 reinterpret_cast<char*>(lz4_seg1.data()), int(seg1.size()),
                                                 int(lz4_seg1.size()));
                lz4_seg1.resize(size_t(clen1 > 0 ? clen1 : 0));
            }

            put_str(opts.shader_name.c_str());  // m_Name
            put_str("Hidden/Fallback");   // m_FallbackName
            put32(1);                     // m_SubShaders.size
            put32(1);                     // m_Passes.size
            put32(0);                     // m_Type = normal
            put_str("ForwardPass");       // m_State.m_Name
            if (opts.inline_params) {
                put32(2); put_str("GLOBAL"); put32(5); put_str("LOCAL"); put32(9);
                for (int type : {15, 17}) {
                    put32(1); put32(0);
                    put32(1); put32(5); put32(1); put32(9);
                    out.push_back(uint8_t(type)); align4();
                }
            } else if (opts.has_player_subprograms) {
                if (opts.both_subprog_lists) {
                    // Empty m_PlayerSubPrograms + non-empty legacy m_SubPrograms: must stay Unity 2021+ (not 2020).
                    put32(0);                               // progVertex m_PlayerSubPrograms = []
                    put32(1); put32(0); out.push_back(15); align4();  // progVertex m_SubPrograms = [1]
                    put32(0);                               // progFragment m_PlayerSubPrograms = []
                    put32(1); put32(0); out.push_back(17); align4();  // progFragment m_SubPrograms = [1]
                } else {
                    // progVertex: 1 tier, 1 subprogram (blob_index=0, keywords=[0], DX11VertexSM40=15)
                    put32(1); put32(1); put32(0); put32(1); put16(0); align4(); out.push_back(15); align4();
                    if (opts.two_segment_params || opts.same_segment_params) { put32(1); put32(1); put32(1); }  // m_ParameterBlobIndices = [[1]]
                    // progFragment: 1 tier, 1 subprogram (blob_index=0, keywords=[1], DX11PixelSM40=17)
                    put32(1); put32(1); put32(0); put32(1); put16(1); align4(); out.push_back(17); align4();
                    if (opts.two_segment_params || opts.same_segment_params) { put32(1); put32(1); put32(1); }  // m_ParameterBlobIndices = [[1]]
                }
            }
            put32(200);                   // m_LOD
            if (opts.omit_keyword_space) {
                // Real Unity 2020 schema has no m_KeywordNames / m_KeywordFlags fields.
            } else if (opts.inline_params) {
                put32(0); put32(0);  // no shader-wide keywords
            } else {
                put32(2); put_str("KW_GLOBAL"); put_str("KW_LOCAL");
                put32(2);
                if (opts.kw_flags_int32) {
                    put32(0); put32(1);
                } else {
                    out.push_back(0); out.push_back(1); align4();
                }
            }
            put32(1); put32(4);           // platforms = [4 (D3D11)]
            if (!seg1.empty()) {
                put32(1); put32(2); put32(0); put32(uint32_t(lz4_buf.size()));                  // offsets
                put32(1); put32(2); put32(uint32_t(lz4_buf.size())); put32(uint32_t(lz4_seg1.size()));  // compressedLengths
                put32(1); put32(2); put32(uint32_t(seg0.size())); put32(uint32_t(seg1.size())); // decompressedLengths
            } else {
                put32(1); put32(1); put32(0); // offsets = [[0]]
                put32(1); put32(1); put32(uint32_t(lz4_buf.size()));  // compressedLengths
                put32(1); put32(1); put32(uint32_t(seg0.size()));     // decompressedLengths
            }
            if (opts.blob_u32) {
                // Non-byte-like compressedBlob (vector<uint32>)
                put32(1); put32(0x12345678u);
            } else {
                put32(uint32_t(lz4_buf.size() + lz4_seg1.size()));
                out.insert(out.end(), lz4_buf.begin(), lz4_buf.end());
                out.insert(out.end(), lz4_seg1.begin(), lz4_seg1.end());
                align4();
            }
            return out;
        };

        // 5a. Standard Unity 2021+ nested tree uses compiled FieldTable and matches Value walker.
        {
            TreeOpts opts;
            ser::TypeTree tree = build_nested_shader_tree(opts);
            std::vector<uint8_t> bytes = serialize_shader(opts);
            expect(shader_uses_field_table(tree), "Shader FieldTable: accepts standard nested tree");
            auto fast = load_shader_bytes(tree, bytes.data(), bytes.size());
            ser::ByteReader vr(bytes.data(), bytes.size());
            ser::Value val;
            expect(ser::walk(tree, vr, val).ok, "Shader FieldTable: Value walker reads nested tree");
            auto slow = load_shader_value(tree, val);
            const bool meta_eq = fast && slow && fast->ok && slow->ok && fast->name == "Custom/MiniTest" &&
                                 fast->name == slow->name && fast->fallback == slow->fallback &&
                                 fast->keyword_names == slow->keyword_names &&
                                 fast->keyword_flags == slow->keyword_flags &&
                                 fast->keyword_flags == std::vector<uint8_t>({0, 1});
            const bool pass_eq =
                meta_eq && fast->subshaders.size() == 1 && slow->subshaders.size() == 1 &&
                fast->subshaders[0].lod == 200 && fast->subshaders[0].passes.size() == 1 &&
                slow->subshaders[0].passes.size() == 1 &&
                fast->subshaders[0].passes[0].name == "ForwardPass" &&
                fast->subshaders[0].passes[0].vs.variants.size() == 1 &&
                slow->subshaders[0].passes[0].vs.variants.size() == 1 &&
                fast->subshaders[0].passes[0].ps.variants.size() == 1 &&
                slow->subshaders[0].passes[0].ps.variants.size() == 1 &&
                fast->subshaders[0].passes[0].vs.variants[0].keywords == std::vector<uint16_t>({0}) &&
                fast->subshaders[0].passes[0].ps.variants[0].keywords == std::vector<uint16_t>({1});
            expect(pass_eq, "Shader FieldTable: nested tree (1 pass, 1 VS + 1 PS subprogram) matches Value walker");
        }
        // 5b. Drifted m_KeywordFlags (vector<SInt32>) falls back to Value walker and preserves keyword_flags.
        {
            TreeOpts opts;
            opts.kw_flags_int32 = true;
            ser::TypeTree tree = build_nested_shader_tree(opts);
            std::vector<uint8_t> bytes = serialize_shader(opts);
            expect(!shader_uses_field_table(tree), "Shader FieldTable: rejects vector<SInt32> m_KeywordFlags");
            auto loaded = load_shader_bytes(tree, bytes.data(), bytes.size());
            expect(loaded && loaded->ok && loaded->keyword_flags == std::vector<uint8_t>({0, 1}),
                   "Shader FieldTable: vector<SInt32> m_KeywordFlags falls back and preserves keyword_flags");
        }
        // 5c. Non-byte-like compressedBlob falls back to Value walker.
        {
            TreeOpts opts;
            opts.blob_u32 = true;
            ser::TypeTree tree = build_nested_shader_tree(opts);
            expect(!shader_uses_field_table(tree), "Shader FieldTable: rejects non-byte-like compressedBlob");
        }
        // 5d. Missing m_PlayerSubPrograms falls back to Value walker.
        {
            TreeOpts opts;
            opts.has_player_subprograms = false;
            ser::TypeTree tree = build_nested_shader_tree(opts);
            expect(!shader_uses_field_table(tree), "Shader FieldTable: rejects tree without m_PlayerSubPrograms");
        }
        {
            TreeOpts opts;
            opts.inline_params = true;
            opts.omit_keyword_space = true;
            opts.large_seg0 = true;
            ser::TypeTree tree = build_nested_shader_tree(opts);
            auto bytes = serialize_shader(opts);
            expect(shader_uses_field_table(tree),
                   "2020 shader (m_SubPrograms) uses compiled FieldTable + compact LazyTable");
            auto shader = load_shader_bytes(tree, bytes.data(), bytes.size());
            expect(shader && !shader->has_keyword_space && shader->active() &&
                       shader->keyword_names == std::vector<std::string>({"GLOBAL", "LOCAL"}) &&
                       shader->keyword_flags == std::vector<uint8_t>({0, 1}),
                   "2020 shader without m_KeywordNames preserves has_keyword_space=false and keyword scope");
            if (shader && shader->active()) {
                auto& ps = shader->active()->passes[0].ps;
                expect(ps.variants.empty() && !ps.empty(),
                       "2020 shader stays in compact LazyTable without eager variant allocation");
                auto* v = select_exact_variant(*shader, ps, {"LOCAL", "GLOBAL"});
                expect(v && v->textures.size() == 1 && v->textures[0].name == "_Texture" &&
                           v->textures[0].slot == 3 && v->textures[0].sampler_slot == 2,
                       "2020 shader reads inline bindings after the aligned program and channel map (large seg0 prefix)");
                expect(select_variant(*shader, ps, {"GLOBAL", "LOCAL"}) == v,
                       "2020 shader select_variant returns the same stable materialized variant");
                const std::vector<uint16_t> want_kws = v ? v->keywords : std::vector<uint16_t>{};
                expand_lazy_variants(*shader, ps);
                const ProgramVariant* ev = select_variant(*shader, ps, {"GLOBAL", "LOCAL"});
                expect(ps.variants.size() == 1 && ps.variants[0].keywords == want_kws && ev &&
                           ev->textures.size() == 1 && ev->textures[0].name == "_Texture" &&
                           ev->textures[0].slot == 3,
                       "2020 shader expand_lazy_variants preserves inline param decoding");
            }
        }
        // 5d2. Unity 2021.2+ schema with both m_PlayerSubPrograms (empty) and m_SubPrograms must NOT be misclassified as 2020.
        {
            TreeOpts opts;
            opts.both_subprog_lists = true;
            ser::TypeTree tree = build_nested_shader_tree(opts);
            auto bytes = serialize_shader(opts);
            auto shader = load_shader_bytes(tree, bytes.data(), bytes.size());
            expect(shader && shader->has_keyword_space && shader->subshaders.size() == 1 &&
                       shader->subshaders[0].passes.size() == 1 &&
                       shader->subshaders[0].passes[0].vs.empty() && shader->subshaders[0].passes[0].ps.empty(),
                   "2021+ shader with empty m_PlayerSubPrograms + non-empty m_SubPrograms is not misclassified as 2020");
        }
        // 5e. Lazy descriptor loading (Vita path): accepts layout, avoids eager variant vector population,
        // selects identical variants as eager path, and expands identically for probes.
        {
            TreeOpts opts;
            ser::TypeTree tree = build_nested_shader_tree(opts);
            std::vector<uint8_t> bytes = serialize_shader(opts);
            expect(shader_uses_lazy_descriptors(tree), "Shader lazy descriptors: accepts standard nested tree");
            auto eager = load_shader_bytes(tree, bytes.data(), bytes.size());
            auto lazy = load_shader_bytes_lazy(tree, bytes.data(), bytes.size());
            expect(lazy && lazy->ok && lazy->active() != nullptr,
                   "Shader lazy descriptors: loads active subshader without eager variant parsing");
            const ShaderPass& lp = lazy->subshaders[0].passes[0];
            expect(lp.vs.variants.empty() && lp.ps.variants.empty() && !lp.vs.empty() && !lp.ps.empty(),
                   "Shader lazy descriptors: StageProgram::variants stays empty while !empty() is true");
            const ProgramVariant* evs = select_variant(*eager, eager->subshaders[0].passes[0].vs, {"KW_GLOBAL"});
            const ProgramVariant* lvs = select_variant(*lazy, lp.vs, {"KW_GLOBAL"});
            const ProgramVariant* eps = select_variant(*eager, eager->subshaders[0].passes[0].ps, {"KW_LOCAL"});
            const ProgramVariant* lps = select_variant(*lazy, lp.ps, {"KW_LOCAL"});
            expect(evs && lvs && evs->keywords == lvs->keywords && evs->gpu_program_type == lvs->gpu_program_type,
                   "Shader lazy descriptors: VS select_variant matches eager path");
            expect(eps && lps && eps->keywords == lps->keywords && eps->gpu_program_type == lps->gpu_program_type,
                   "Shader lazy descriptors: PS select_variant matches eager path");
            // Repeated selection hits VariantCache and returns the exact same stable ProgramVariant pointer.
            expect(select_variant(*lazy, lp.vs, {"KW_GLOBAL"}) == lvs,
                   "Shader lazy descriptors: repeated select_variant returns stable pointer");
            // select_exact_variant (the first-use list's warm): the variant with exactly the recorded keywords, the same
            // one a draw selects; none for a set the shader has no variant of, or a keyword it doesn't know.
            expect(select_exact_variant(*lazy, lp.vs, {"KW_GLOBAL"}) == lvs,
                   "Shader lazy descriptors: select_exact_variant finds the drawn variant");
            expect(select_exact_variant(*lazy, lp.vs, {}) == nullptr && select_variant(*lazy, lp.vs, {}) != nullptr,
                   "Shader lazy descriptors: select_exact_variant takes no closest variant for a set it lacks");
            expect(select_exact_variant(*lazy, lp.ps, {"NOT_A_KEYWORD"}) == nullptr,
                   "Shader lazy descriptors: select_exact_variant skips a keyword the shader doesn't have");
            // expand_lazy_variants populates StageProgram::variants identically to eager path.
            expand_lazy_variants(*lazy, lp.vs);
            expand_lazy_variants(*lazy, lp.ps);
            expect(lp.vs.variants.size() == eager->subshaders[0].passes[0].vs.variants.size() &&
                       lp.ps.variants.size() == eager->subshaders[0].passes[0].ps.variants.size() &&
                       lp.vs.variants[0].keywords == eager->subshaders[0].passes[0].vs.variants[0].keywords &&
                       lp.ps.variants[0].keywords == eager->subshaders[0].passes[0].ps.variants[0].keywords,
                   "Shader lazy descriptors: expand_lazy_variants matches eager variant table");
        }
        // 5f. Partial LZ4 block decompression matches full decompression for arbitrary prefix lengths.
        {
            std::vector<uint8_t> src(65536);
            for (size_t i = 0; i < src.size(); i++) {
                // Mix repeated runs (matches) and varying bytes (literals).
                src[i] = uint8_t(((i / 64) % 3 == 0) ? (i & 15) : ((i * 73 + 19) & 255));
            }
            std::vector<uint8_t> comp(size_t(LZ4_compressBound(int(src.size()))));
            const int clen = LZ4_compress_default(reinterpret_cast<const char*>(src.data()),
                                                  reinterpret_cast<char*>(comp.data()), int(src.size()),
                                                  int(comp.size()));
            expect(clen > 0, "lz4_decompress_partial: compressed test block");
            comp.resize(size_t(clen));
            bool all_ok = true;
            for (size_t target : {size_t(0), size_t(1), size_t(17), size_t(52), size_t(4095), size_t(4096),
                                  size_t(25000), src.size()}) {
                std::vector<uint8_t> out(target, 0xCC);
                const long got = ser::lz4_decompress_partial(comp.data(), comp.size(), out.data(), target);
                if (got != long(target) || (target > 0 && std::memcmp(out.data(), src.data(), target) != 0)) {
                    all_ok = false;
                }
            }
            expect(all_ok, "lz4_decompress_partial: every prefix matches full block byte-for-byte");
        }
        // 5g. collect_shader_cg_jobs (used by --export-cg-jobs) expands lazy variant tables on demand so
        // Unity 2020 compact_entries shaders and Unity 2021+ lazy descriptor shaders export their VS/FS jobs.
        {
            TreeOpts opts;
            opts.inline_params = true;
            opts.omit_keyword_space = true;
            opts.shader_name = "Hidden/BlitCopy";
            ser::TypeTree tree = build_nested_shader_tree(opts);
            auto bytes = serialize_shader(opts);
            auto shader = load_shader_bytes(tree, bytes.data(), bytes.size());
            expect(shader && shader->ok && shader->subshaders.size() == 1 && shader->subshaders[0].passes.size() == 1 &&
                       shader->subshaders[0].passes[0].vs.variants.empty() &&
                       shader->subshaders[0].passes[0].ps.variants.empty() &&
                       !shader->subshaders[0].passes[0].vs.empty() && !shader->subshaders[0].passes[0].ps.empty(),
                   "collect_shader_cg_jobs (2020 compact): variants start empty in compact LazyTable");
            std::map<uint64_t, radical::gfx::gxm::CgCompileJob> jobs;
            bool any_legacy_prepass = false;
            const bool had_cg = radical::host::collect_shader_cg_jobs(*shader, jobs, any_legacy_prepass);
            bool has_vs = false, has_fs = false;
            for (const auto& [k, j] : jobs) {
                if (j.stage == radical::gfx::Stage::Vertex) has_vs = true;
                if (j.stage == radical::gfx::Stage::Fragment) has_fs = true;
            }
            expect(had_cg && jobs.size() == 2 && has_vs && has_fs,
                   "collect_shader_cg_jobs (2020 compact): expands lazy variants and emits VS + FS Cg jobs");
            // Idempotent when called again after lazy expansion.
            std::map<uint64_t, radical::gfx::gxm::CgCompileJob> jobs2;
            const bool had_cg2 = radical::host::collect_shader_cg_jobs(*shader, jobs2, any_legacy_prepass);
            bool same_keys = had_cg2 && jobs2.size() == jobs.size();
            for (const auto& [k, _] : jobs) same_keys = same_keys && jobs2.count(k) == 1;
            expect(same_keys, "collect_shader_cg_jobs (2020 compact): idempotent on already-expanded shader");
        }
        {
            TreeOpts opts;
            opts.valid_dxbc_entry = true;
            opts.shader_name = "Hidden/BlitCopy";
            ser::TypeTree tree = build_nested_shader_tree(opts);
            auto bytes = serialize_shader(opts);
            auto shader = load_shader_bytes_lazy(tree, bytes.data(), bytes.size());
            expect(shader && shader->ok && shader->subshaders.size() == 1 && shader->subshaders[0].passes.size() == 1 &&
                       shader->subshaders[0].passes[0].vs.variants.empty() &&
                       shader->subshaders[0].passes[0].ps.variants.empty(),
                   "collect_shader_cg_jobs (2021+ lazy): variants start empty in raw LazyTable");
            std::map<uint64_t, radical::gfx::gxm::CgCompileJob> jobs;
            bool any_legacy_prepass = false;
            const bool had_cg = radical::host::collect_shader_cg_jobs(*shader, jobs, any_legacy_prepass);
            bool has_vs = false, has_fs = false;
            for (const auto& [k, j] : jobs) {
                if (j.stage == radical::gfx::Stage::Vertex) has_vs = true;
                if (j.stage == radical::gfx::Stage::Fragment) has_fs = true;
            }
            expect(had_cg && jobs.size() == 2 && has_vs && has_fs,
                   "collect_shader_cg_jobs (2021+ lazy): expands lazy variants and emits VS + FS Cg jobs");
        }
        // 5h. collect_shader_cg_jobs emits a RADICAL_RIGID_VS companion job only for vertex Cg sources
        // guarded by RADICAL_RIGID_VS (never for fragment stages or non-skinned vertex shaders).
        {
            const std::filesystem::path td = std::filesystem::temp_directory_path() / "radical_rigid_vs_test";
            std::filesystem::create_directories(td);
            {
                std::ofstream(td / "cg-programs.txt")
                    << "radical-cg-programs 1\n"
                    << "program\tRigidSplitTest\t0\t-\tvert.cg\tfrag.cg\n";
                std::ofstream(td / "vert.cg")
                    << "#ifndef RADICAL_RIGID_VS\nuniform float4 u_SkinBonesScaled[177] : BUFFER[0];\n#endif\n"
                    << "void main(float3 p : POSITION, out float4 o : POSITION) { o = float4(p, 1); }\n";
                std::ofstream(td / "frag.cg")
                    << "half4 main() : COLOR { return half4(1,1,1,1); }\n";
            }
            std::string cg_err;
            const bool loaded = radical::render::load_cg_programs((td / "cg-programs.txt").string(), cg_err);
            expect(loaded, "RADICAL_RIGID_VS test manifest loads cleanly");
            TreeOpts opts;
            opts.inline_params = true;
            opts.omit_keyword_space = true;
            opts.shader_name = "RigidSplitTest";
            ser::TypeTree tree = build_nested_shader_tree(opts);
            auto bytes = serialize_shader(opts);
            auto shader = load_shader_bytes(tree, bytes.data(), bytes.size());
            std::map<uint64_t, radical::gfx::gxm::CgCompileJob> jobs;
            bool any_legacy = false;
            const bool had = radical::host::collect_shader_cg_jobs(*shader, jobs, any_legacy);
            int vs_skinned = 0, vs_rigid = 0, fs_cnt = 0;
            for (const auto& [k, j] : jobs) {
                const bool has_rigid =
                    std::find(j.defines.begin(), j.defines.end(), "RADICAL_RIGID_VS") != j.defines.end();
                if (j.stage == radical::gfx::Stage::Vertex) {
                    if (has_rigid) vs_rigid++;
                    else vs_skinned++;
                } else {
                    expect(!has_rigid, "collect_shader_cg_jobs: never adds RADICAL_RIGID_VS to fragment stage");
                    fs_cnt++;
                }
            }
            expect(had && vs_skinned == 1 && vs_rigid == 1 && fs_cnt == 1,
                   "collect_shader_cg_jobs: emits 1 skinned VS + 1 RADICAL_RIGID_VS + 1 FS job");
            radical::render::clear_game_cg_programs();
            std::error_code ec;
            std::filesystem::remove_all(td, ec);
        }
        // 5i. Frame-scoped shader segment cache: repeated unwarmed variants hit the same decompressed segment,
        //     LRU eviction obeys max_entries/max_bytes, release_frame_shader_cache() drops bytes to 0, and
        //     destroying a ShaderData mid-frame erases its ShaderBlob slot safely.
        {
            release_frame_shader_cache();
            set_frame_shader_cache_limits_for_test(4 * 1024 * 1024, 2);
            reset_frame_shader_cache_stats_for_test();

            TreeOpts opts;
            opts.inline_params = true;
            opts.omit_keyword_space = true;
            opts.shader_name = "FrameCacheTestA";
            ser::TypeTree tree = build_nested_shader_tree(opts);
            auto bytes_a = serialize_shader(opts);
            opts.shader_name = "FrameCacheTestB";
            auto bytes_b = serialize_shader(opts);
            opts.shader_name = "FrameCacheTestC";
            auto bytes_c = serialize_shader(opts);

            auto sa = load_shader_bytes(tree, bytes_a.data(), bytes_a.size());
            auto sb = load_shader_bytes(tree, bytes_b.data(), bytes_b.size());
            auto sc = load_shader_bytes(tree, bytes_c.data(), bytes_c.size());
            expect(sa && sa->ok && sb && sb->ok && sc && sc->ok,
                   "frame shader cache: loaded 3 synthetic lazy shaders");

            const std::vector<std::string> no_kw;
            // First variant (VS) of shader A misses and populates 1 frame-cache entry.
            const ProgramVariant* a_vs = select_variant(*sa, sa->subshaders[0].passes[0].vs, no_kw);
            auto st1 = frame_shader_cache_stats_for_test();
            expect(a_vs && a_vs->materialized && st1.misses == 1 && st1.hits == 0 && st1.entries == 1 &&
                       st1.cached_bytes > 0,
                   "frame shader cache: first unwarmed variant populates 1 cached segment");

            // Second variant (PS) of shader A shares the same segment and must hit the frame cache.
            const ProgramVariant* a_ps = select_variant(*sa, sa->subshaders[0].passes[0].ps, no_kw);
            auto st2 = frame_shader_cache_stats_for_test();
            expect(a_ps && a_ps->materialized && st2.hits == 1 && st2.misses == 1 && st2.entries == 1,
                   "frame shader cache: second variant in same segment hits without re-decompressing");

            // Materialize shader B (entries == 2) and shader C (exceeds max_entries=2 -> LRU evicts A).
            (void)select_variant(*sb, sb->subshaders[0].passes[0].vs, no_kw);
            (void)select_variant(*sc, sc->subshaders[0].passes[0].vs, no_kw);
            auto st3 = frame_shader_cache_stats_for_test();
            expect(st3.entries == 2 && st3.evictions == 1,
                   "frame shader cache: LRU eviction enforces max_entries=2");

            // Destroying shader B & C mid-frame removes their ShaderBlob slots cleanly.
            sb.reset();
            sc.reset();
            auto st4 = frame_shader_cache_stats_for_test();
            expect(st4.entries == 0 && st4.cached_bytes == 0,
                   "frame shader cache: ~ShaderBlob removes cached slots on destruction");

            // Re-materialize a fresh shader under byte-limit eviction and verify end-of-frame release clears to 0.
            auto sd1 = load_shader_bytes(tree, bytes_a.data(), bytes_a.size());
            auto sd2 = load_shader_bytes(tree, bytes_b.data(), bytes_b.size());
            (void)select_variant(*sd1, sd1->subshaders[0].passes[0].vs, no_kw);
            const size_t one_seg_bytes = frame_shader_cache_stats_for_test().cached_bytes;
            set_frame_shader_cache_limits_for_test(one_seg_bytes, 4);
            reset_frame_shader_cache_stats_for_test();
            (void)select_variant(*sd1, sd1->subshaders[0].passes[0].ps, no_kw);
            (void)select_variant(*sd2, sd2->subshaders[0].passes[0].vs, no_kw);
            auto st5 = frame_shader_cache_stats_for_test();
            expect(st5.entries == 1 && st5.evictions == 1 && st5.cached_bytes <= one_seg_bytes,
                   "frame shader cache: byte budget triggers LRU eviction");

            release_frame_shader_cache();
            auto st6 = frame_shader_cache_stats_for_test();
            expect(st6.entries == 0 && st6.cached_bytes == 0,
                   "frame shader cache: release_frame_shader_cache() clears all entries and bytes");

            // Nested eviction pinning: variant's program entry is in seg 0 (pinned in prog_pin), while its
            // parameter blob is in seg 1. With max_entries=1, loading seg 1 evicts seg 0 from the cache while
            // prog_pin keeps dxbc valid through parameter reading, matrix packing, and sha256.
            {
                TreeOpts nested_opts;
                nested_opts.two_segment_params = true;
                nested_opts.shader_name = "NestedPinTest";
                ser::TypeTree nested_tree = build_nested_shader_tree(nested_opts);
                auto nested_bytes = serialize_shader(nested_opts);
                auto sn = load_shader_bytes(nested_tree, nested_bytes.data(), nested_bytes.size());
                set_frame_shader_cache_limits_for_test(4 * 1024 * 1024, 1);
                reset_frame_shader_cache_stats_for_test();
                const ProgramVariant* nv = select_variant(*sn, sn->subshaders[0].passes[0].vs, {"KW_GLOBAL"});
                auto stn = frame_shader_cache_stats_for_test();
                expect(nv && nv->materialized && nv->textures.size() == 1 && nv->textures[0].name == "_ParamTex" &&
                           nv->textures[0].slot == 5 && stn.evictions == 1 && stn.entries == 1,
                       "frame shader cache: nested eviction while pinned keeps prog_pin/DXBC valid and decodes params");
            }

            // Vita C-heap reserve admission:
            //  - when free_heap cannot fit full_len + reserve, falls back to prefix decoding (prefix_fallbacks++),
            //  - pinned slots (use_count() > 1) are excluded from reclaimable headroom during nested lookups,
            //  - unpinned slots ARE counted as reclaimable headroom and evicted before allocating the new segment.
            {
                static int64_t g_fake_shader_heap = 0;
                constexpr size_t kReserve = 12 * 1024 * 1024;
                set_frame_shader_cache_c_heap_probe_for_test([]() -> int64_t { return g_fake_shader_heap; }, kReserve);

                TreeOpts reserve_opts;
                reserve_opts.two_segment_params = true;
                reserve_opts.large_seg0 = true;  // both seg0 and seg1 are ~64 KiB
                reserve_opts.shader_name = "ReserveProbeTestA";
                ser::TypeTree rtree = build_nested_shader_tree(reserve_opts);
                auto rbytes_a = serialize_shader(reserve_opts);
                reserve_opts.shader_name = "ReserveProbeTestB";
                auto rbytes_b = serialize_shader(reserve_opts);

                // Case 1: Only 4 KiB above 12 MiB reserve -> full 64 KiB segments rejected -> falls back to prefix!
                auto sr_a = load_shader_bytes(rtree, rbytes_a.data(), rbytes_a.size());
                set_frame_shader_cache_limits_for_test(4 * 1024 * 1024, 4);
                reset_frame_shader_cache_stats_for_test();
                g_fake_shader_heap = int64_t(kReserve + 4096);
                const ProgramVariant* rv_a = select_variant(*sr_a, sr_a->subshaders[0].passes[0].vs, {"KW_GLOBAL"});
                auto st_r1 = frame_shader_cache_stats_for_test();
                expect(rv_a && rv_a->materialized && rv_a->textures.size() == 1 &&
                           st_r1.prefix_fallbacks >= 2 && st_r1.cached_bytes < 4096,
                       "frame shader cache: tight Vita C-heap reserve falls back from full-segment promotion to prefix");

                // Case 2: Pinned seg0 (~64 KiB) cannot be counted as reclaimable during nested seg1 lookup.
                // Give 80 KiB headroom for seg0 (fits full 64 KiB seg0!), then seg0 stays pinned while seg1 loads.
                // Drop free_heap to kReserve + 4 KiB before the nested seg1 lookup? Simpler: load sr_b's seg0 at
                // kReserve + 70 KiB (so seg0 fits full ~64 KiB, leaving only ~6 KiB headroom if seg0 is pinned;
                // once pinned, seg1 at ~64 KiB must NOT count pinned seg0 as evictable and must prefix-fallback!).
                release_frame_shader_cache();
                reset_frame_shader_cache_stats_for_test();
                auto sr_b = load_shader_bytes(rtree, rbytes_b.data(), rbytes_b.size());
                // Probe returns kReserve + 70 KiB on first call (seg0 admission), then simulates seg0 allocation
                // having consumed 64 KiB so only kReserve + 6 KiB remains during nested seg1 lookup.
                static int g_probe_calls = 0;
                g_probe_calls = 0;
                set_frame_shader_cache_c_heap_probe_for_test(
                    []() -> int64_t {
                        ++g_probe_calls;
                        // Call 1: prepare(seg0); Call 2: insert(seg0) after seg0 allocated; Call 3+: prepare(seg1) while seg0 pinned
                        return g_probe_calls == 1 ? int64_t(kReserve + 70 * 1024) : int64_t(kReserve + 6 * 1024);
                    },
                    kReserve);
                const ProgramVariant* rv_b = select_variant(*sr_b, sr_b->subshaders[0].passes[0].vs, {"KW_GLOBAL"});
                auto st_r2 = frame_shader_cache_stats_for_test();
                expect(rv_b && rv_b->materialized && rv_b->textures.size() == 1 && st_r2.prefix_fallbacks == 1 &&
                           st_r2.cached_bytes > 64 * 1024 && st_r2.cached_bytes < 70 * 1024,
                       "frame shader cache: pinned seg0 is excluded from reclaimable headroom so nested seg1 falls back to prefix");

                // Case 3: Now seg0 (~64 KiB) is UNPINNED in the cache. With free_heap = kReserve + 6 KiB,
                // evicting unpinned seg0 reclaims ~64 KiB -> total 70 KiB >= 64 KiB -> full segment admitted & evicted upfront!
                reset_frame_shader_cache_stats_for_test();
                auto sr_c = load_shader_bytes(rtree, rbytes_a.data(), rbytes_a.size());
                TreeOpts one_seg_opts;
                one_seg_opts.inline_params = true;
                one_seg_opts.omit_keyword_space = true;
                one_seg_opts.large_seg0 = true;
                one_seg_opts.shader_name = "ReserveUnpinnedEvict";
                ser::TypeTree otree = build_nested_shader_tree(one_seg_opts);
                auto obytes = serialize_shader(one_seg_opts);
                auto sr_one = load_shader_bytes(otree, obytes.data(), obytes.size());
                g_fake_shader_heap = int64_t(kReserve + 6 * 1024);
                set_frame_shader_cache_c_heap_probe_for_test([]() -> int64_t { return g_fake_shader_heap; }, kReserve);
                const ProgramVariant* rv_one =
                    select_variant(*sr_one, sr_one->subshaders[0].passes[0].vs, {"GLOBAL", "LOCAL"});
                auto st_r3 = frame_shader_cache_stats_for_test();
                expect(rv_one && rv_one->materialized && st_r3.evictions >= 1 && st_r3.prefix_fallbacks == 0 &&
                           st_r3.cached_bytes > 64 * 1024,
                       "frame shader cache: unpinned slot is evicted before allocation to admit full segment under Vita reserve");
                (void)sr_c;

                // Case 4: Same-segment, separate param_blob_index under forced prefix fallback:
                // program is at offset 28, param blob is 4 KiB later in segment 0, followed by 64 KiB padding.
                // Headroom is 16 KiB (too small for full ~69 KiB segment, enough for prog + param prefix):
                // min_prefix covers BOTH entries so parameters are decoded cleanly instead of truncated.
                release_frame_shader_cache();
                reset_frame_shader_cache_stats_for_test();
                TreeOpts same_seg_opts;
                same_seg_opts.same_segment_params = true;
                same_seg_opts.large_seg0 = true;
                same_seg_opts.shader_name = "SameSegParamPrefixTest";
                ser::TypeTree sseg_tree = build_nested_shader_tree(same_seg_opts);
                auto sseg_bytes = serialize_shader(same_seg_opts);
                auto sr_sseg = load_shader_bytes(sseg_tree, sseg_bytes.data(), sseg_bytes.size());
                g_fake_shader_heap = int64_t(kReserve + 16 * 1024);
                set_frame_shader_cache_c_heap_probe_for_test([]() -> int64_t { return g_fake_shader_heap; }, kReserve);
                const ProgramVariant* rv_sseg =
                    select_variant(*sr_sseg, sr_sseg->subshaders[0].passes[0].vs, {"KW_GLOBAL"});
                auto st_r4 = frame_shader_cache_stats_for_test();
                expect(rv_sseg && rv_sseg->materialized && rv_sseg->textures.size() == 1 &&
                           rv_sseg->textures[0].name == "_SameSegParamTex" && rv_sseg->textures[0].slot == 6 &&
                           st_r4.prefix_fallbacks >= 1 && st_r4.cached_bytes > 4096 && st_r4.cached_bytes < 16 * 1024,
                       "frame shader cache: same-segment separate param_blob_index survives forced prefix fallback");

                // Case 5: File-backed shader compressed-scratch admission test:
                // An on-disk SerializedFile Shader has ~64 KiB incompressible compressed segment 0
                // (comp_scratch_bytes ~= 64 KiB, full_len ~= 65 KiB). When headroom is 80 KiB (fits
                // full_len=65 KiB alone, but NOT full_len + comp_scratch ~= 129 KiB), prepare() MUST
                // include comp_scratch_bytes and fall back to prefix decoding; when headroom is 160 KiB,
                // full-segment promotion succeeds with 0 prefix fallbacks.
                {
                    const std::filesystem::path ftd =
                        std::filesystem::temp_directory_path() / "radical_shader_file_scratch_test";
                    std::error_code fec;
                    std::filesystem::remove_all(ftd, fec);
                    std::filesystem::create_directories(ftd);

                    auto put_le32 = [](std::vector<uint8_t>& b, uint32_t v) {
                        for (int i = 0; i < 4; ++i) b.push_back(uint8_t(v >> (8 * i)));
                    };
                    auto put_le64 = [](std::vector<uint8_t>& b, uint64_t v) {
                        for (int i = 0; i < 8; ++i) b.push_back(uint8_t(v >> (8 * i)));
                    };
                    auto put_be32 = [](std::vector<uint8_t>& b, uint32_t v) {
                        for (int i = 3; i >= 0; --i) b.push_back(uint8_t(v >> (8 * i)));
                    };
                    auto put_rstr = [&](std::vector<uint8_t>& b, const std::string& s) {
                        put_le32(b, uint32_t(s.size()));
                        b.insert(b.end(), s.begin(), s.end());
                    };

                    TreeOpts fopts;
                    fopts.inline_params = true;
                    fopts.omit_keyword_space = true;
                    fopts.large_seg0 = true;
                    fopts.incompressible_tail = true;
                    fopts.shader_name = "FileBackedScratchA";
                    ser::TypeTree ftree = build_nested_shader_tree(fopts);
                    auto fbytes_a = serialize_shader(fopts);
                    fopts.shader_name = "FileBackedScratchB";
                    auto fbytes_b = serialize_shader(fopts);

                    // Emit RTTS schema containing our exact nested Shader TypeTree + minimal BuildSettings.
                    std::vector<std::string> fstrs = {""};
                    auto fsid = [&](const std::string& s) -> uint32_t {
                        for (uint32_t i = 0; i < fstrs.size(); ++i)
                            if (fstrs[i] == s) return i;
                        fstrs.push_back(s);
                        return uint32_t(fstrs.size() - 1);
                    };
                    for (uint32_t i = 0; i < uint32_t(ftree.nodes.size()); ++i) {
                        fsid(ftree.type(i));
                        fsid(ftree.name(i));
                    }
                    fsid("BuildSettings"); fsid("Base");
                    std::vector<uint8_t> frtts = {'R', 'T', 'T', 'S'};
                    put_le32(frtts, 1);
                    put_rstr(frtts, "2020.3.36f1");
                    put_rstr(frtts, "file scratch test");
                    put_le32(frtts, uint32_t(fstrs.size()));
                    for (const auto& s : fstrs) put_rstr(frtts, s);
                    put_le32(frtts, 0);
                    put_le32(frtts, 2);
                    // Class 48 (Shader)
                    put_le32(frtts, 48); put_le32(frtts, fsid("Shader")); put_le32(frtts, fsid(""));
                    put_le32(frtts, 0); put_le64(frtts, 0); put_le32(frtts, uint32_t(ftree.nodes.size()));
                    for (uint32_t i = 0; i < uint32_t(ftree.nodes.size()); ++i) {
                        const auto& nd = ftree.nodes[i];
                        frtts.push_back(nd.level); frtts.push_back(0); frtts.push_back(1); frtts.push_back(0);
                        put_le32(frtts, fsid(ftree.type(i))); put_le32(frtts, fsid(ftree.name(i)));
                        put_le32(frtts, uint32_t(nd.byte_size)); put_le32(frtts, nd.meta_flag);
                    }
                    // Class 141 (BuildSettings, minimal 1 node)
                    put_le32(frtts, 141); put_le32(frtts, fsid("BuildSettings")); put_le32(frtts, fsid(""));
                    put_le32(frtts, 0); put_le64(frtts, 0); put_le32(frtts, 1);
                    frtts.push_back(0); frtts.push_back(0); frtts.push_back(1); frtts.push_back(0);
                    put_le32(frtts, fsid("BuildSettings")); put_le32(frtts, fsid("Base"));
                    put_le32(frtts, 0); put_le32(frtts, 0);
                    std::ofstream(ftd / "2020.3.36f1.bin", std::ios::binary)
                        .write(reinterpret_cast<const char*>(frtts.data()), std::streamsize(frtts.size()));

                    auto build_fsf = [&](int32_t cid, const std::vector<std::pair<int64_t, std::vector<uint8_t>>>& objs) {
                        std::vector<uint8_t> meta;
                        const std::string ver = "2020.3.36f1";
                        meta.insert(meta.end(), ver.begin(), ver.end());
                        meta.push_back(0);
                        put_le32(meta, 19); meta.push_back(0);
                        put_le32(meta, 1); put_le32(meta, uint32_t(cid));
                        meta.push_back(0); meta.push_back(0xFF); meta.push_back(0xFF);
                        for (int i = 0; i < 16; ++i) meta.push_back(0);
                        put_le32(meta, uint32_t(objs.size()));
                        while (meta.size() % 4) meta.push_back(0);
                        std::vector<uint8_t> data;
                        for (const auto& [pid, payload] : objs) {
                            while (data.size() % 8) data.push_back(0);
                            put_le64(meta, uint64_t(pid));
                            put_le32(meta, uint32_t(data.size()));
                            put_le32(meta, uint32_t(payload.size()));
                            put_le32(meta, 0);
                            data.insert(data.end(), payload.begin(), payload.end());
                        }
                        put_le32(meta, 0); put_le32(meta, 0); meta.push_back(0);
                        const uint32_t data_off = uint32_t(20 + meta.size());
                        std::vector<uint8_t> file;
                        put_be32(file, uint32_t(meta.size()));
                        put_be32(file, uint32_t(data_off + data.size()));
                        put_be32(file, 17);
                        put_be32(file, data_off);
                        put_le32(file, 0);
                        file.insert(file.end(), meta.begin(), meta.end());
                        file.insert(file.end(), data.begin(), data.end());
                        return file;
                    };
                    auto fggm = build_fsf(141, {{1, {}}});
                    auto fres = build_fsf(48, {{100, fbytes_a}, {101, fbytes_b}});
                    std::ofstream(ftd / "globalgamemanagers", std::ios::binary)
                        .write(reinterpret_cast<const char*>(fggm.data()), std::streamsize(fggm.size()));
                    std::ofstream(ftd / "resources.assets", std::ios::binary)
                        .write(reinterpret_cast<const char*>(fres.data()), std::streamsize(fres.size()));

                    ser::AssetDatabase fdb(ser::default_file_system(), ftd.string(), ftd.string());
                    ser::SerializedFile* rsf = fdb.file("resources.assets");
                    expect(rsf != nullptr, "frame shader cache file-backed scratch: open local synthetic db");
                    auto fsa = load_shader(fdb, fdb.find(rsf, 100));
                    auto fsb = load_shader(fdb, fdb.find(rsf, 101));
                    expect(fsa && fsa->ok && fsb && fsb->ok,
                           "frame shader cache file-backed scratch: loaded on-disk shaders");

                    // Headroom = 80 KiB: fits full_len (~65 KiB) alone, but NOT full_len + comp_scratch (~129 KiB).
                    release_frame_shader_cache();
                    reset_frame_shader_cache_stats_for_test();
                    g_fake_shader_heap = int64_t(kReserve + 80 * 1024);
                    set_frame_shader_cache_c_heap_probe_for_test([]() -> int64_t { return g_fake_shader_heap; }, kReserve);
                    const ProgramVariant* fva =
                        select_variant(*fsa, fsa->subshaders[0].passes[0].vs, {"GLOBAL", "LOCAL"});
                    auto st_f1 = frame_shader_cache_stats_for_test();
                    expect(fva && fva->materialized && fva->textures.size() == 1 && st_f1.prefix_fallbacks == 1 &&
                               st_f1.cached_bytes < 8 * 1024,
                           "frame shader cache: file-backed comp_scratch_bytes counted in Vita reserve admission (prefix fallback)");

                    // Headroom = 160 KiB: fits full_len (~65 KiB) + comp_scratch (~64 KiB) -> promotes full segment.
                    release_frame_shader_cache();
                    reset_frame_shader_cache_stats_for_test();
                    g_fake_shader_heap = int64_t(kReserve + 160 * 1024);
                    const ProgramVariant* fvb =
                        select_variant(*fsb, fsb->subshaders[0].passes[0].vs, {"GLOBAL", "LOCAL"});
                    auto st_f2 = frame_shader_cache_stats_for_test();
                    expect(fvb && fvb->materialized && fvb->textures.size() == 1 && st_f2.prefix_fallbacks == 0 &&
                               st_f2.cached_bytes > 64 * 1024,
                           "frame shader cache: file-backed full segment admitted when headroom covers full_len + comp_scratch");

                    fsa.reset();
                    fsb.reset();
                    std::filesystem::remove_all(ftd, fec);
                }

                set_frame_shader_cache_c_heap_probe_for_test(nullptr, 0);
                release_frame_shader_cache();
            }

            // Restore default limits.
            set_frame_shader_cache_limits_for_test(16 * 1024 * 1024, 4);
            reset_frame_shader_cache_stats_for_test();
        }
        // 5j. find_shader() fast db.object_name(h) lookup: avoids skipping unrelated shader bodies on m_Name hits,
        //     matches tail-after-slash m_Name candidates, and falls back to m_ParsedForm.m_Name when m_Name differs.
        {
            const std::filesystem::path td = std::filesystem::temp_directory_path() / "radical_find_shader_fast_test";
            std::error_code ec;
            std::filesystem::remove_all(td, ec);
            std::filesystem::create_directories(td);

            auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
                for (int i = 0; i < 4; ++i) b.push_back(uint8_t(v >> (8 * i)));
            };
            auto push_u64 = [](std::vector<uint8_t>& b, uint64_t v) {
                for (int i = 0; i < 8; ++i) b.push_back(uint8_t(v >> (8 * i)));
            };
            auto push_be32 = [](std::vector<uint8_t>& b, uint32_t v) {
                for (int i = 3; i >= 0; --i) b.push_back(uint8_t(v >> (8 * i)));
            };
            auto push_rtts_str = [&](std::vector<uint8_t>& b, const std::string& s) {
                push_u32(b, uint32_t(s.size()));
                b.insert(b.end(), s.begin(), s.end());
            };
            auto push_unity_str = [&](std::vector<uint8_t>& b, const std::string& s) {
                push_u32(b, uint32_t(s.size()));
                b.insert(b.end(), s.begin(), s.end());
                while (b.size() % 4) b.push_back(0);
            };

            struct NSpec {
                uint8_t lvl;
                const char* ty;
                const char* nm;
                int32_t bsz;
                uint32_t mf;
            };
            constexpr uint32_t kAlign = 0x4000u;
            const std::vector<NSpec> shader_nodes = {
                {0, "Shader", "Base", -1, 0},
                {1, "string", "m_Name", -1, 0},
                {2, "Array", "Array", -1, kAlign},
                {3, "int", "size", 4, 0},
                {3, "char", "data", 1, 0},
                {1, "SerializedShader", "m_ParsedForm", -1, 0},
                {2, "vector", "m_SubShaders", -1, 0},
                {3, "Array", "Array", -1, kAlign},
                {4, "int", "size", 4, 0},
                {4, "UInt8", "data", 1, 0},
                {2, "string", "m_Name", -1, 0},
                {3, "Array", "Array", -1, kAlign},
                {4, "int", "size", 4, 0},
                {4, "char", "data", 1, 0},
            };
            const std::vector<NSpec> bs_nodes = {
                {0, "BuildSettings", "Base", -1, 0},
                {1, "vector", "scenes", -1, 0},
                {2, "Array", "Array", -1, 0},
                {3, "int", "size", 4, 0},
                {3, "string", "data", -1, 0},
                {4, "Array", "Array", -1, kAlign},
                {5, "int", "size", 4, 0},
                {5, "char", "data", 1, 0},
            };

            // Build RTTS schema.
            std::vector<std::string> strs = {""};
            auto sid = [&](const std::string& s) -> uint32_t {
                for (uint32_t i = 0; i < strs.size(); ++i)
                    if (strs[i] == s) return i;
                strs.push_back(s);
                return uint32_t(strs.size() - 1);
            };
            for (const auto& n : shader_nodes) { sid(n.ty); sid(n.nm); }
            for (const auto& n : bs_nodes) { sid(n.ty); sid(n.nm); }
            std::vector<uint8_t> rtts = {'R', 'T', 'T', 'S'};
            push_u32(rtts, 1);
            push_rtts_str(rtts, "2020.3.36f1");
            push_rtts_str(rtts, "find_shader test");
            push_u32(rtts, uint32_t(strs.size()));
            for (const auto& s : strs) push_rtts_str(rtts, s);
            push_u32(rtts, 0);
            push_u32(rtts, 2);
            auto emit_cls = [&](int32_t cid, const std::vector<NSpec>& ns) {
                push_u32(rtts, uint32_t(cid));
                push_u32(rtts, sid(ns[0].ty));
                push_u32(rtts, sid(""));
                push_u32(rtts, 0);
                push_u64(rtts, 0);
                push_u32(rtts, uint32_t(ns.size()));
                for (const auto& n : ns) {
                    rtts.push_back(n.lvl);
                    rtts.push_back(0);
                    rtts.push_back(1);
                    rtts.push_back(0);
                    push_u32(rtts, sid(n.ty));
                    push_u32(rtts, sid(n.nm));
                    push_u32(rtts, uint32_t(n.bsz));
                    push_u32(rtts, n.mf);
                }
            };
            emit_cls(48, shader_nodes);
            emit_cls(141, bs_nodes);
            std::ofstream(td / "2020.3.36f1.bin", std::ios::binary)
                .write(reinterpret_cast<const char*>(rtts.data()), std::streamsize(rtts.size()));

            auto make_sf = [&](int32_t cid, const std::vector<std::pair<int64_t, std::vector<uint8_t>>>& objs) {
                std::vector<uint8_t> meta;
                const std::string ver = "2020.3.36f1";
                meta.insert(meta.end(), ver.begin(), ver.end());
                meta.push_back(0);
                push_u32(meta, 19);
                meta.push_back(0);  // no embedded typetree
                push_u32(meta, 1);  // 1 type
                push_u32(meta, uint32_t(cid));
                meta.push_back(0);  // stripped
                meta.push_back(0xFF);
                meta.push_back(0xFF);  // script_type_index = -1
                for (int i = 0; i < 16; ++i) meta.push_back(0);  // old_type_hash
                push_u32(meta, uint32_t(objs.size()));
                while (meta.size() % 4) meta.push_back(0);
                std::vector<uint8_t> data;
                for (const auto& [pid, payload] : objs) {
                    while (data.size() % 8) data.push_back(0);
                    push_u64(meta, uint64_t(pid));
                    push_u32(meta, uint32_t(data.size()));
                    push_u32(meta, uint32_t(payload.size()));
                    push_u32(meta, 0);
                    data.insert(data.end(), payload.begin(), payload.end());
                }
                push_u32(meta, 0);  // scripts
                push_u32(meta, 0);  // externals
                meta.push_back(0);  // user_info
                const uint32_t data_off = uint32_t(20 + meta.size());
                std::vector<uint8_t> file;
                push_be32(file, uint32_t(meta.size()));
                push_be32(file, uint32_t(data_off + data.size()));
                push_be32(file, 17);
                push_be32(file, data_off);
                push_u32(file, 0);  // little-endian + reserved
                file.insert(file.end(), meta.begin(), meta.end());
                file.insert(file.end(), data.begin(), data.end());
                return file;
            };
            auto make_shader_payload = [&](const std::string& obj_name, const std::string& parsed_name,
                                           size_t dummy_subshader_bytes) {
                std::vector<uint8_t> b;
                push_unity_str(b, obj_name);
                push_u32(b, uint32_t(dummy_subshader_bytes));
                b.insert(b.end(), dummy_subshader_bytes, 0x5Au);
                while (b.size() % 4) b.push_back(0);
                push_unity_str(b, parsed_name);
                return b;
            };

            std::vector<uint8_t> bs_payload;
            push_u32(bs_payload, 1);
            push_unity_str(bs_payload, "Assets/Scene0.unity");
            auto ggm = make_sf(141, {{1, bs_payload}});
            std::ofstream(td / "globalgamemanagers", std::ios::binary)
                .write(reinterpret_cast<const char*>(ggm.data()), std::streamsize(ggm.size()));

            // In-file slash-header duplicate (path_id 10 before 11) is tested FIRST to prove earlier
            // unverified entries beat later exact headers even when m_Name contains '/', while the
            // unrelated 80 KiB shader placed AFTER the match (path_id 13) is never streamed.
            // Cross-file precedence cases: path_id 16 (stem) & 17 (slash-name) in resources.assets
            // must beat duplicate m_ParsedForm.m_Name entries in sharedassets0.assets (path_id 20 & 21).
            auto res = make_sf(48, {
                {10, make_shader_payload("OldGroup/InFileSlash", "Custom/InFileSlashDup", 16)},
                {11, make_shader_payload("Custom/InFileSlashDup", "Custom/InFileSlashDup", 16)},
                {12, make_shader_payload("Custom/FastHit", "Custom/FastHit", 16)},
                {13, make_shader_payload("Unrelated/BigShader", "Unrelated/BigShader", 80 * 1024)},
                {14, make_shader_payload("TailOnly", "Hidden/Sub/TailOnly", 16)},
                {15, make_shader_payload("RenamedAssetFile", "Hidden/MismatchedName", 16)},
                {16, make_shader_payload("RenamedDupAsset", "Custom/DuplicateOrder", 16)},
                {17, make_shader_payload("OldGroup/RenamedSlash", "Custom/CrossFileSlashDup", 16)},
            });
            std::ofstream(td / "resources.assets", std::ios::binary)
                .write(reinterpret_cast<const char*>(res.data()), std::streamsize(res.size()));

            auto shared0 = make_sf(48, {
                {20, make_shader_payload("Custom/DuplicateOrder", "Custom/DuplicateOrder", 16)},
                {21, make_shader_payload("Custom/CrossFileSlashDup", "Custom/CrossFileSlashDup", 16)},
                {22, make_shader_payload("SharedOnlyStem", "Custom/SharedOnly", 16)},
                {23, make_shader_payload("EarlierInFileStem", "Custom/InFileDup", 16)},
                {24, make_shader_payload("Custom/InFileDup", "Custom/InFileDup", 16)},
            });
            std::ofstream(td / "sharedassets0.assets", std::ios::binary)
                .write(reinterpret_cast<const char*>(shared0.data()), std::streamsize(shared0.size()));

            expect(radical::assets::open(td.string(), td.string()), "find_shader fast: open synthetic db");
            static uint64_t g_res_bytes_read = 0;
            g_res_bytes_read = 0;
            ser::set_read_observer([](const std::string& path, uint64_t, size_t len, uint64_t) {
                if (ser::base_name(path) == "resources.assets") g_res_bytes_read += len;
            });
            // FIRST lookup: in-file slash-header duplicate MUST pick path_id 10 over exact header path_id 11,
            // without reading the 80 KiB unrelated shader located later in resources.assets.
            Shader* s_infile_slash = find_shader("Custom/InFileSlashDup");
            Shader* s_fast = find_shader("Custom/FastHit");
            const uint64_t bytes_for_fast_hits = g_res_bytes_read;
            ser::set_read_observer(nullptr);
            ser::SerializedFile* res_sf = radical::assets::db().file("resources.assets");
            expect(s_infile_slash && s_infile_slash == radical::assets::load(radical::assets::db().find(res_sf, 10)),
                   "find_shader fast: first lookup picks earlier in-file slash-header duplicate over later exact header");
            expect(s_fast && s_fast->name == "Custom/FastHit" && bytes_for_fast_hits < 32 * 1024,
                   "find_shader fast: exact m_Name hit finds shader without reading later 80 KiB unrelated shader body");

            Shader* s_tail = find_shader("Hidden/Sub/TailOnly");
            expect(s_tail && s_tail->name == "Hidden/Sub/TailOnly",
                   "find_shader fast: tail-after-slash m_Name candidate finds full m_ParsedForm.m_Name");

            // Cross-file precedence: resources.assets shaders with differing header m_Name MUST beat
            // later sharedassets0.assets shaders whose header m_Name matches the lookup directly!
            Shader* s_dup_stem = find_shader("Custom/DuplicateOrder");
            expect(s_dup_stem && s_dup_stem == radical::assets::load(radical::assets::db().find(res_sf, 16)),
                   "find_shader fast: earlier resources.assets renamed stem beats later sharedassets0.assets exact header");

            Shader* s_dup_slash = find_shader("Custom/CrossFileSlashDup");
            expect(s_dup_slash && s_dup_slash == radical::assets::load(radical::assets::db().find(res_sf, 17)),
                   "find_shader fast: earlier resources.assets differing slash header beats later sharedassets0.assets exact header");

            Shader* s_mismatch = find_shader("Hidden/MismatchedName");
            expect(s_mismatch && s_mismatch->name == "Hidden/MismatchedName",
                   "find_shader fast: fallback finds shader whose m_ParsedForm.m_Name differs from m_Name");

            // After shared discovery: in-file earlier renamed stem (path_id 23) beats later exact header (path_id 24).
            Shader* s_shared_only = find_shader("Custom/SharedOnly");
            ser::SerializedFile* sh0_sf = radical::assets::db().file("sharedassets0.assets");
            expect(s_shared_only && s_shared_only == radical::assets::load(radical::assets::db().find(sh0_sf, 22)),
                   "find_shader fast: discovers sharedassets0.assets on miss");

            Shader* s_infile_dup = find_shader("Custom/InFileDup");
            expect(s_infile_dup && s_infile_dup == radical::assets::load(radical::assets::db().find(sh0_sf, 23)),
                   "find_shader fast: earlier in-file renamed stem beats later exact header in discovery order");

            expect(find_shader("NoSuch/Shader") == nullptr, "find_shader fast: missing shader returns nullptr");

            std::filesystem::remove_all(td, ec);
        }
    }
    if (g_failures) std::printf("%d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
