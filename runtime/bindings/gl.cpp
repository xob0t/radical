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

// GL.Vertex3, TexCoord3, Color, LoadOrtho and LoadIdentity are not in T2D's build (UnityLinker
// stripped them); render/renderer.h has them for games that keep them.
