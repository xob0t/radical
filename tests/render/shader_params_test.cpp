// Shader parameter layout (render/shader.h): a vector's width is in `rows` however Unity wrote it.
#include <cstdio>

#include "render/shader.h"

using namespace radical::render;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

}  // namespace

int main() {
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
    if (g_failures) std::printf("%d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
