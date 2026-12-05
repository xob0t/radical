// Shader parameter layout (render/shader.h): a vector's width is in `rows` however Unity wrote it, and constants are
// packed as HLSL packs them (array elements one register apart, only the declared components written, matrices
// row_major or column_major as the program's reflection data says).
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "render/dxbc_scan.h"
#include "render/shader.h"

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
    if (g_failures) std::printf("%d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
