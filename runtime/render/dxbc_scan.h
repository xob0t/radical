// What the renderer needs to know about a D3D11 vertex program beyond its reflection data.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace radical::render {

// True when a shader model 4 vertex program (DXBC) uses its POSITION input register v<pos_reg>
// and the four constant registers cb<cb_slot>[cb_reg .. cb_reg + 3] (a column-major 4x4 matrix
// such as unity_ObjectToWorld, glstate_matrix_mvp, or unity_MatrixMVP, one column each) only in
// mul(M, float4(position, 1)) as FXC compiles it:
//
//   mul rT, v.a, cb[reg + a]          (a, b, c: x, y and z in some order; operands either way)
//   mad rT, cb[reg + b], v.b, rT
//   mad rT, cb[reg + c], v.c, rT
//   add dst, rT, cb[reg + 3]          (or mad dst, cb[reg + 3], v.w, rT; dst is rT, a temp, or o#)
//
// with no modifiers or saturation, the same write mask on all four, the four consecutive (no
// instruction between them), no surviving partial sum read by any later instruction (requiring
// straight-line code whenever a partial-sum temp is not overwritten in place), and no other
// instruction reading the input or those constants (nor any relative indexing into that constant
// buffer).
bool canonical_object_transform(const uint8_t* dxbc, size_t size, int pos_reg, int cb_slot, int cb_reg,
                                uint8_t out_order[3] = nullptr);

// Same as canonical_object_transform, except the shader first scales position.xy by a 2+ component
// float/half vector constant `_Flip` at cb<flip_cb_slot>[flip_cb_reg].<flip_comp, flip_comp+1>
// (Unity's UnityFlipSprite(IN.vertex, _Flip) used by Sprites/Default and similar shaders) into a
// temporary register whose flipped lanes are read only by the four matrix instructions.
// Safe for CPU-transform batching whenever the draw binds _Flip = (1, 1) (e.g. plain SpriteRenderer
// draws, which apply flipX/flipY on the CPU).
bool canonical_object_transform_with_flip(const uint8_t* dxbc, size_t size, int pos_reg, int cb_slot, int cb_reg,
                                          int flip_cb_slot, int flip_cb_reg, int flip_comp,
                                          uint8_t out_order[3] = nullptr);

// Same contract as canonical_object_transform for a row-major 4x4 matrix compiled to four
// consecutive dp4 instructions (one per output lane x/y/z/w into a single temp or output register).
bool canonical_object_transform_row_major(const uint8_t* dxbc, size_t size, int pos_reg, int cb_slot, int cb_reg);

// The input register of a vertex program's attribute (semantic name, case-insensitive, and
// index) from its input signature; -1 if it has none.
int dxbc_input_register(const uint8_t* dxbc, size_t size, const char* semantic, int index);

// A constant-buffer variable from a program's reflection data (the RDEF chunk): where it is and how HLSL packed
// it. `cls` is D3D_SHADER_VARIABLE_CLASS: 0 scalar, 1 vector, 2 row_major matrix, 3 column_major matrix, 5 struct.
struct DxbcConstant {
    std::string buffer, name;
    uint32_t offset = 0, size = 0;
    uint16_t cls = 0, rows = 0, columns = 0, elements = 0;
};

// The constant-buffer variables of a program (top level, no struct members); false with no readable RDEF chunk.
bool dxbc_constants(const uint8_t* dxbc, size_t size, std::vector<DxbcConstant>& out);

}  // namespace radical::render
