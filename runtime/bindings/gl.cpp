// Icalls of GL: immediate mode, matrices, clear, viewport, culling state.
#include <algorithm>
#include <cmath>

#include "gfx/winding.h"
#include "render/camera.h"
#include "render/renderer.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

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

RADICAL_ICALL("UnityEngine.GL::ClearWithSkybox_Injected(System.Boolean,System.IntPtr)", void,
              gl_clear_with_skybox_injected, (bool clear_depth, intptr_t camera)) {
    Camera* c = object_cast<Camera>(camera);
    const Color bg = c ? c->background : Color{0.0f, 0.0f, 0.0f, 1.0f};
    gl_clear(clear_depth, true, bg, 1.0f);
}

RADICAL_ICALL("UnityEngine.GL::ClearWithSkybox(System.Boolean,UnityEngine.Camera)", void, gl_clear_with_skybox_icall,
              (bool clear_depth, Il2CppObject* camera)) {
    gl_clear_with_skybox_injected(clear_depth, managed::cached_ptr(camera));
}

RADICAL_ICALL("UnityEngine.GL::Begin(System.Int32)", void, gl_begin_icall, (int32_t mode)) { gl_begin(mode); }
RADICAL_ICALL("UnityEngine.GL::End()", void, gl_end_icall, ()) { gl_end(); }

RADICAL_ICALL("UnityEngine.GL::LoadOrtho()", void, gl_load_ortho_icall, ()) { gl_load_ortho(); }
RADICAL_ICALL("UnityEngine.GL::LoadIdentity()", void, gl_load_identity_icall, ()) { gl_load_identity(); }

RADICAL_ICALL("UnityEngine.GL::LoadProjectionMatrix_Injected(UnityEngine.Matrix4x4&)", void,
              gl_load_projection_matrix_icall, (const Matrix4* mat)) {
    if (!mat) return;
    Matrix4 view, proj, world;
    get_render_matrices(view, proj, world);
    set_render_matrices(view, *mat, world);
}

RADICAL_ICALL("UnityEngine.GL::Viewport_Injected(UnityEngine.Rect&)", void, gl_viewport_icall, (const Rect* pixel_rect)) {
    if (!pixel_rect) return;
    gl_viewport(*pixel_rect);
}

RADICAL_ICALL("UnityEngine.GL::get_invertCulling()", bool, gl_get_invert_culling_icall, ()) { return gfx::invert_culling; }

RADICAL_ICALL("UnityEngine.GL::set_invertCulling(System.Boolean)", void, gl_set_invert_culling_icall, (bool value)) {
    gfx::invert_culling = value;
}

RADICAL_ICALL("UnityEngine.GL::Vertex3(System.Single,System.Single,System.Single)", void, gl_vertex3_icall,
              (float x, float y, float z)) {
    gl_vertex(x, y, z);
}

RADICAL_ICALL("UnityEngine.GL::TexCoord3(System.Single,System.Single,System.Single)", void, gl_texcoord3_icall,
              (float x, float y, float z)) {
    gl_texcoord(x, y, z);
}

RADICAL_ICALL("UnityEngine.GL::MultiTexCoord3(System.Int32,System.Single,System.Single,System.Single)", void,
              gl_multi_texcoord3_icall, (int32_t unit, float x, float y, float z)) {
    gl_multi_texcoord(unit, x, y, z);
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
