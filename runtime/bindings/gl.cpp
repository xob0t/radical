// Icalls of GL: immediate mode, matrices, clear.
#include "render/renderer.h"
#include "scripting/icalls.h"

using namespace radical;
using namespace radical::render;

RADICAL_ICALL("UnityEngine.GL::PushMatrix()", void, gl_push_matrix_icall, ()) { gl_push_matrix(); }
RADICAL_ICALL("UnityEngine.GL::PopMatrix()", void, gl_pop_matrix_icall, ()) { gl_pop_matrix(); }

RADICAL_ICALL("UnityEngine.GL::GLLoadPixelMatrixScript(System.Single,System.Single,System.Single,System.Single)", void,
              gl_load_pixel_matrix_icall, (float left, float right, float bottom, float top)) {
    gl_load_pixel_matrix(left, right, bottom, top);
}

RADICAL_ICALL("UnityEngine.GL::GLClear_Injected(System.Boolean,System.Boolean,UnityEngine.Color&,System.Single)", void,
              gl_clear_icall, (bool clear_depth, bool clear_color, const Color* color, float depth)) {
    gl_clear(clear_depth, clear_color, *color, depth);
}

RADICAL_ICALL("UnityEngine.GL::Begin(System.Int32)", void, gl_begin_icall, (int32_t mode)) { gl_begin(mode); }
RADICAL_ICALL("UnityEngine.GL::End()", void, gl_end_icall, ()) { gl_end(); }

RADICAL_ICALL("UnityEngine.GL::LoadOrtho()", void, gl_load_ortho_icall, ()) { gl_load_ortho(); }
RADICAL_ICALL("UnityEngine.GL::LoadIdentity()", void, gl_load_identity_icall, ()) { gl_load_identity(); }

RADICAL_ICALL("UnityEngine.GL::Vertex3(System.Single,System.Single,System.Single)", void, gl_vertex3_icall,
              (float x, float y, float z)) {
    gl_vertex(x, y, z);
}

RADICAL_ICALL("UnityEngine.GL::TexCoord3(System.Single,System.Single,System.Single)", void, gl_texcoord3_icall,
              (float x, float y, float z)) {
    gl_texcoord(x, y, z);
}

RADICAL_ICALL("UnityEngine.GL::ImmediateColor(System.Single,System.Single,System.Single,System.Single)", void,
              gl_immediate_color_icall, (float r, float g, float b, float a)) {
    gl_color({r, g, b, a});
}

RADICAL_ICALL("UnityEngine.GL::GetGPUProjectionMatrix_Injected(UnityEngine.Matrix4x4&,System.Boolean,UnityEngine.Matrix4x4&)",
              void, gl_get_gpu_projection_matrix_icall,
              (const Matrix4* proj, bool render_into_texture, Matrix4* ret)) {
    if (proj && ret) *ret = gpu_projection(*proj, render_into_texture);
}
