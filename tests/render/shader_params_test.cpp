// Shader parameter layout (render/shader.h): a vector's width is in `rows` however Unity wrote it, and constants are
// packed as HLSL packs them (array elements one register apart, only the declared components written, matrices
// row_major or column_major as the program's reflection data says).
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include <lz4.h>

#include "common/host_common.h"
#include "render/dxbc_scan.h"
#include "render/shader.h"
#include "serialize/bundle.h"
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
            // Minimal decompressed segment 0: 1 entry pointing to offset 16, len 4, segment 0 (4-byte dummy payload).
            std::vector<uint8_t> seg0(20, 0);
            uint32_t entry_count = 1, entry_off = 16, entry_len = 4, entry_seg = 0;
            std::memcpy(&seg0[0], &entry_count, 4);
            std::memcpy(&seg0[4], &entry_off, 4);
            std::memcpy(&seg0[8], &entry_len, 4);
            std::memcpy(&seg0[12], &entry_seg, 4);
            seg0[16] = 'D'; seg0[17] = 'X'; seg0[18] = 'B'; seg0[19] = 'C';
            if (opts.inline_params) {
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
                seg0.resize(seg0.size() + 65536, 0xA5);
            }
            std::vector<uint8_t> lz4_buf(size_t(LZ4_compressBound(int(seg0.size()))));
            int clen = LZ4_compress_default(reinterpret_cast<const char*>(seg0.data()),
                                            reinterpret_cast<char*>(lz4_buf.data()), int(seg0.size()), int(lz4_buf.size()));
            lz4_buf.resize(size_t(clen > 0 ? clen : 0));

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
                    // progFragment: 1 tier, 1 subprogram (blob_index=0, keywords=[1], DX11PixelSM40=17)
                    put32(1); put32(1); put32(0); put32(1); put16(1); align4(); out.push_back(17); align4();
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
            put32(1); put32(1); put32(0); // offsets = [[0]]
            put32(1); put32(1); put32(uint32_t(lz4_buf.size()));  // compressedLengths
            put32(1); put32(1); put32(uint32_t(seg0.size()));     // decompressedLengths
            if (opts.blob_u32) {
                // Non-byte-like compressedBlob (vector<uint32>)
                put32(1); put32(0x12345678u);
            } else {
                put32(uint32_t(lz4_buf.size()));
                out.insert(out.end(), lz4_buf.begin(), lz4_buf.end());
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
    }
    if (g_failures) std::printf("%d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
