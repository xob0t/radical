// Camera icalls: enumeration, properties, pixel geometry, the current camera and the screen,
// viewport and world conversions. Rendering itself is in render/renderer.cpp.
#include <algorithm>
#include <cmath>

#include "assets/settings.h"
#include "bindings/direct.h"
#include "bindings/marshal.h"
#include "core/class_cache.h"
#include "core/log.h"
#include "core/object.h"
#include "render/camera.h"
#include "render/camera_blits.h"
#include "render/renderer.h"
#include "player/player.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

using namespace radical;
using radical::render::Matrix4;

namespace {

// Live cameras in creation order, cached until a Camera is created or destroyed.
ClassCache<Camera>& camera_cache() {
    static ClassCache<Camera> cache(ClassID::Camera);
    return cache;
}

const std::vector<Camera*>& cached_cameras_view() {
    return camera_cache().view([](const Camera* a, const Camera* b) { return a->creation < b->creation; });
}

bool is_enabled_camera(const Camera* c) {
    return c && !c->is_destroyed() && !c->destroying && !c->persistent_asset && c->enabled && c->game_object &&
           !c->game_object->is_destroyed() && !c->game_object->destroying && !c->game_object->persistent_asset &&
           c->game_object->active_in_hierarchy();
}

Camera* main_camera() {
    static const uint16_t main_tag = intern_tag("MainCamera");
    for (Camera* c : cached_cameras_view())
        if (is_enabled_camera(c) && c->game_object->tag_id() == main_tag) return c;
    return nullptr;
}

std::vector<Camera*> enabled_cameras() {
    // Camera.allCameras lists enabled cameras on active-in-hierarchy GameObjects in Unity's
    // RenderManager::m_Cameras order (depth ascending, then enable_order).
    std::vector<Camera*> out;
    for (Camera* c : cached_cameras_view()) {
        if (is_enabled_camera(c)) {
            if (c->enable_order == 0) sync_camera_enable_order(c);
            out.push_back(c);
        }
    }
    std::sort(out.begin(), out.end(), camera_depth_order_less);
    return out;
}

struct Ray {
    Vector3 origin, direction;
};

struct CameraRenderBuffer {
    int32_t instance_id;
    uintptr_t token;
};

Vector3 screen_to_world(Camera* c, const Vector3& p) { return render::camera_screen_to_world(c, p); }

Matrix4 camera_effective_w2c(const Camera* c) {
    if (!c) return Matrix4::identity();
    return c->has_custom_world_to_camera ? c->custom_world_to_camera : render::camera_world_to_camera(c);
}

Matrix4 camera_effective_proj(const Camera* c) {
    if (!c) return Matrix4::identity();
    return c->has_custom_projection ? c->custom_projection : render::camera_projection(c);
}

float sgn_zero(float x) {
    if (x > 0.0f) return 1.0f;
    if (x < 0.0f) return -1.0f;
    return 0.0f;
}

Matrix4 compute_oblique_matrix(const Matrix4& proj, const Vector4& clip_plane) {
    Matrix4 out = proj;
    const Matrix4 inv = proj.inverse();
    const float vx = sgn_zero(clip_plane.x);
    const float vy = sgn_zero(clip_plane.y);
    const float vz = 1.0f;
    const float vw = 1.0f;
    const float qx = inv.at(0, 0) * vx + inv.at(0, 1) * vy + inv.at(0, 2) * vz + inv.at(0, 3) * vw;
    const float qy = inv.at(1, 0) * vx + inv.at(1, 1) * vy + inv.at(1, 2) * vz + inv.at(1, 3) * vw;
    const float qz = inv.at(2, 0) * vx + inv.at(2, 1) * vy + inv.at(2, 2) * vz + inv.at(2, 3) * vw;
    const float qw = inv.at(3, 0) * vx + inv.at(3, 1) * vy + inv.at(3, 2) * vz + inv.at(3, 3) * vw;
    const float denom = clip_plane.x * qx + clip_plane.y * qy + clip_plane.z * qz + clip_plane.w * qw;
    if (std::fabs(denom) <= 1e-12f || !std::isfinite(denom)) return out;
    const float scale = 2.0f / denom;
    out.at(2, 0) = clip_plane.x * scale - proj.at(3, 0);
    out.at(2, 1) = clip_plane.y * scale - proj.at(3, 1);
    out.at(2, 2) = clip_plane.z * scale - proj.at(3, 2);
    out.at(2, 3) = clip_plane.w * scale - proj.at(3, 3);
    return out;
}

Vector3 unproject_ndc(const Matrix4& inv_proj, float nx, float ny, float nz) {
    const float x = inv_proj.at(0, 0) * nx + inv_proj.at(0, 1) * ny + inv_proj.at(0, 2) * nz + inv_proj.at(0, 3);
    const float y = inv_proj.at(1, 0) * nx + inv_proj.at(1, 1) * ny + inv_proj.at(1, 2) * nz + inv_proj.at(1, 3);
    const float z = inv_proj.at(2, 0) * nx + inv_proj.at(2, 1) * ny + inv_proj.at(2, 2) * nz + inv_proj.at(2, 3);
    const float w = inv_proj.at(3, 0) * nx + inv_proj.at(3, 1) * ny + inv_proj.at(3, 2) * nz + inv_proj.at(3, 3);
    if (std::fabs(w) > 1e-12f) return {x / w, y / w, z / w};
    return {x, y, z};
}

void compute_frustum_corners(const Camera* c, const Rect& viewport, float z, Vector3 out[4]) {
    const float xs[4] = {viewport.x, viewport.x, viewport.x + viewport.width, viewport.x + viewport.width};
    const float ys[4] = {viewport.y, viewport.y + viewport.height, viewport.y + viewport.height, viewport.y};
    if (!c) {
        for (int i = 0; i < 4; ++i) out[i] = {xs[i] * 2.0f - 1.0f, ys[i] * 2.0f - 1.0f, z};
        return;
    }
    if (!c->has_custom_projection && c->orthographic) {
        const float half_h = c->orthographic_size;
        const float half_w = half_h * render::camera_aspect(c);
        for (int i = 0; i < 4; ++i) {
            const float nx = xs[i] * 2.0f - 1.0f;
            const float ny = ys[i] * 2.0f - 1.0f;
            out[i] = {nx * half_w, ny * half_h, z};
        }
        return;
    }
    const Matrix4 inv = camera_effective_proj(c).inverse();
    for (int i = 0; i < 4; ++i) {
        const float nx = xs[i] * 2.0f - 1.0f;
        const float ny = ys[i] * 2.0f - 1.0f;
        const Vector3 p0 = unproject_ndc(inv, nx, ny, -1.0f);
        const Vector3 p1 = unproject_ndc(inv, nx, ny, 1.0f);
        const float dz = p1.z - p0.z;
        if (std::fabs(dz) > 1e-12f) {
            const float t = (-z - p0.z) / dz;
            out[i] = {p0.x + t * (p1.x - p0.x), p0.y + t * (p1.y - p0.y), z};
        } else {
            out[i] = {p0.x, p0.y, z};
        }
    }
}

void release_camera_command_buffers(Camera* c) {
    if (!c) return;
    for (auto& ref : c->command_buffers) {
        if (ref.handle) render::release_command_buffer(ref.handle);
        if (ref.gc_handle && il2cpp::il2cpp_gchandle_free) il2cpp::il2cpp_gchandle_free(ref.gc_handle);
        ref.handle = 0;
        ref.gc_handle = nullptr;
        ref.fallback_obj = nullptr;
    }
}

const bool g_camera_cmdbuf_hook_installed = (Camera::retire_command_buffers_hook = release_camera_command_buffers, true);

intptr_t command_buffer_ptr_of(Il2CppObject* obj) {
    intptr_t ptr = 0;
    if (obj) managed::instance_field(obj, "m_Ptr", &ptr);
    return ptr;
}

}  // namespace

RADICAL_ICALL("UnityEngine.Camera::GetAllCamerasCount()", int32_t, camera_get_all_count, ()) {
    int32_t n = 0;
    for (Camera* c : cached_cameras_view())
        if (is_enabled_camera(c)) n++;
    return n;
}

RADICAL_ICALL("UnityEngine.Camera::get_main_Injected()", intptr_t, camera_get_main, ()) {
    return managed::return_object(main_camera());
}

RADICAL_ICALL("UnityEngine.Camera::get_main()", Il2CppObject*, camera_get_main_direct, ()) {
    return managed::wrapper_of(main_camera());
}

RADICAL_ICALL("UnityEngine.Camera::GetAllCamerasImpl_Injected(UnityEngine.Camera[])", int32_t, camera_get_all,
              (Il2CppArray* cams)) {
    if (!cams) return 0;
    std::vector<Camera*> list = enabled_cameras();
    uint32_t n = il2cpp::il2cpp_array_length(cams);
    auto** slots = static_cast<Il2CppObject**>(managed::array_data(cams));
    uint32_t i = 0;
    for (; i < n && i < list.size(); i++)
        managed::store_ref(reinterpret_cast<Il2CppObject*>(cams), &slots[i], managed::wrapper_of(list[i]));
    return int32_t(i);
}

RADICAL_ICALL("UnityEngine.Camera::get_depth_Injected(System.IntPtr)", float, camera_get_depth, (intptr_t self)) {
    Camera* c = object_cast<Camera>(self);
    return c ? c->depth : 0;
}

RADICAL_ICALL("UnityEngine.Camera::set_depth_Injected(System.IntPtr,System.Single)", void, camera_set_depth,
              (intptr_t self, float v)) {
    if (Camera* c = object_cast<Camera>(self)) {
        c->depth = v;
        restamp_camera_enable_order(c);
    }
}

RADICAL_ICALL("UnityEngine.Camera::get_orthographicSize_Injected(System.IntPtr)", float, camera_get_ortho_size,
              (intptr_t self)) {
    Camera* c = object_cast<Camera>(self);
    return c ? c->orthographic_size : 0;
}

RADICAL_ICALL("UnityEngine.Camera::set_orthographicSize_Injected(System.IntPtr,System.Single)", void,
              camera_set_ortho_size, (intptr_t self, float v)) {
    if (Camera* c = object_cast<Camera>(self); c && c->orthographic_size != v) {
        c->orthographic_size = v;
        note_anim_target_write(c, AnimWriteDomain::FloatField);
        bump_canvas_drive_generation();
    }
}

RADICAL_ICALL("UnityEngine.Camera::get_nearClipPlane_Injected(System.IntPtr)", float, camera_get_near, (intptr_t self)) {
    Camera* c = object_cast<Camera>(self);
    return c ? c->near_clip : 0;
}

RADICAL_ICALL("UnityEngine.Camera::get_farClipPlane_Injected(System.IntPtr)", float, camera_get_far, (intptr_t self)) {
    Camera* c = object_cast<Camera>(self);
    return c ? c->far_clip : 0;
}

// The clip planes, which Cinemachine sets from its lens every frame.
RADICAL_ICALL("UnityEngine.Camera::set_nearClipPlane_Injected(System.IntPtr,System.Single)", void, camera_set_near,
              (intptr_t self, float v)) {
    if (Camera* c = object_cast<Camera>(self)) c->near_clip = v;
}

RADICAL_ICALL("UnityEngine.Camera::set_farClipPlane_Injected(System.IntPtr,System.Single)", void, camera_set_far,
              (intptr_t self, float v)) {
    if (Camera* c = object_cast<Camera>(self)) c->far_clip = v;
}

RADICAL_ICALL("UnityEngine.Camera::get_clearFlags_Injected(System.IntPtr)", int32_t, camera_get_clear_flags,
              (intptr_t self)) {
    Camera* c = object_cast<Camera>(self);
    return c ? c->clear_flags : 0;
}

RADICAL_ICALL("UnityEngine.Camera::set_clearFlags_Injected(System.IntPtr,UnityEngine.CameraClearFlags)", void,
              camera_set_clear_flags, (intptr_t self, int32_t v)) {
    if (Camera* c = object_cast<Camera>(self)) c->clear_flags = v;
}

RADICAL_ICALL("UnityEngine.Camera::get_backgroundColor_Injected(System.IntPtr,UnityEngine.Color&)", void,
              camera_get_bg_color, (intptr_t self, Color* ret)) {
    Camera* c = object_cast<Camera>(self);
    if (ret) *ret = c ? c->background : Color{0, 0, 0, 0};
}

RADICAL_ICALL("UnityEngine.Camera::set_backgroundColor_Injected(System.IntPtr,UnityEngine.Color&)", void,
              camera_set_bg_color, (intptr_t self, const Color* v)) {
    if (Camera* c = object_cast<Camera>(self); c && v) {
        if (c->background.r != v->r || c->background.g != v->g || c->background.b != v->b || c->background.a != v->a) {
            c->background = *v;
            note_anim_target_write(c, AnimWriteDomain::FloatField);
        }
    }
}

RADICAL_ICALL("UnityEngine.Camera::get_cullingMask_Injected(System.IntPtr)", int32_t, camera_get_culling_mask,
              (intptr_t self)) {
    Camera* c = object_cast<Camera>(self);
    return c ? int32_t(c->culling_mask) : 0;
}

RADICAL_ICALL("UnityEngine.Camera::set_cullingMask_Injected(System.IntPtr,System.Int32)", void, camera_set_culling_mask,
              (intptr_t self, int32_t v)) {
    if (Camera* c = object_cast<Camera>(self)) c->culling_mask = uint32_t(v);
}

RADICAL_ICALL("UnityEngine.Camera::get_orthographic_Injected(System.IntPtr)", bool, camera_get_orthographic, (intptr_t self)) {
    Camera* c = object_cast<Camera>(self);
    return c && c->orthographic;
}

RADICAL_ICALL("UnityEngine.Camera::set_orthographic_Injected(System.IntPtr,System.Boolean)", void, camera_set_orthographic,
              (intptr_t self, bool v)) {
    if (Camera* c = object_cast<Camera>(self); c && c->orthographic != v) {
        c->orthographic = v;
        bump_canvas_drive_generation();
    }
}

RADICAL_ICALL("UnityEngine.Camera::get_fieldOfView_Injected(System.IntPtr)", float, camera_get_fov, (intptr_t self)) {
    Camera* c = object_cast<Camera>(self);
    return c ? c->field_of_view : 60.0f;
}

RADICAL_ICALL("UnityEngine.Camera::set_fieldOfView_Injected(System.IntPtr,System.Single)", void, camera_set_fov,
              (intptr_t self, float v)) {
    if (Camera* c = object_cast<Camera>(self); c && c->field_of_view != v) {
        c->field_of_view = v;
        note_anim_target_write(c, AnimWriteDomain::FloatField);
        bump_canvas_drive_generation();
    }
}

RADICAL_ICALL("UnityEngine.Camera::get_aspect_Injected(System.IntPtr)", float, camera_get_aspect, (intptr_t self)) {
    return render::camera_aspect(object_cast<Camera>(self));
}

RADICAL_ICALL("UnityEngine.Camera::set_aspect_Injected(System.IntPtr,System.Single)", void, camera_set_aspect,
              (intptr_t self, float v)) {
    if (Camera* c = object_cast<Camera>(self)) {
        const float next = v > 0 ? v : 0;
        if (c->aspect != next) {
            c->aspect = next;
            bump_canvas_drive_generation();
        }
    }
}

RADICAL_ICALL("UnityEngine.Camera::ResetAspect_Injected(System.IntPtr)", void, camera_reset_aspect, (intptr_t self)) {
    if (Camera* c = object_cast<Camera>(self); c && c->aspect != 0) {
        c->aspect = 0;
        bump_canvas_drive_generation();
    }
}

// Physical camera properties: kept; the lens shift moves a physical perspective camera's projection
// (render::camera_projection). Sensor size and gate fit stay Unity's defaults.
RADICAL_ICALL("UnityEngine.Camera::get_usePhysicalProperties_Injected(System.IntPtr)", bool, camera_get_physical, (intptr_t self)) {
    Camera* c = object_cast<Camera>(self);
    return c && c->use_physical_properties;
}

RADICAL_ICALL("UnityEngine.Camera::set_usePhysicalProperties_Injected(System.IntPtr,System.Boolean)", void, camera_set_physical,
              (intptr_t self, bool v)) {
    if (Camera* c = object_cast<Camera>(self)) c->use_physical_properties = v;
}

RADICAL_ICALL("UnityEngine.Camera::get_lensShift_Injected(System.IntPtr,UnityEngine.Vector2&)", void, camera_get_lens_shift,
              (intptr_t self, Vector2* ret)) {
    Camera* c = object_cast<Camera>(self);
    if (ret) *ret = c ? c->lens_shift : Vector2{0, 0};
}

RADICAL_ICALL("UnityEngine.Camera::set_lensShift_Injected(System.IntPtr,UnityEngine.Vector2&)", void, camera_set_lens_shift,
              (intptr_t self, const Vector2* v)) {
    if (Camera* c = object_cast<Camera>(self); c && v) c->lens_shift = *v;
}

RADICAL_ICALL("UnityEngine.Camera::get_sensorSize_Injected(System.IntPtr,UnityEngine.Vector2&)", void, camera_get_sensor_size,
              (intptr_t self, Vector2* ret)) {
    if (ret) *ret = {36, 24};
}

RADICAL_ICALL("UnityEngine.Camera::get_gateFit_Injected(System.IntPtr)", int32_t, camera_get_gate_fit, (intptr_t self)) {
    return 2;  // Horizontal
}

RADICAL_ICALL("UnityEngine.Camera::get_focusDistance_Injected(System.IntPtr)", float, camera_get_focus_distance, (intptr_t self)) {
    return 10.0f;
}

RADICAL_ICALL("UnityEngine.Camera::get_cameraToWorldMatrix_Injected(System.IntPtr,UnityEngine.Matrix4x4&)", void,
              camera_get_c2w, (intptr_t self, Matrix4* ret)) {
    Camera* c = object_cast<Camera>(self);
    if (ret) *ret = c ? camera_effective_w2c(c).inverse() : Matrix4::identity();
}

RADICAL_ICALL("UnityEngine.Camera::get_worldToCameraMatrix_Injected(System.IntPtr,UnityEngine.Matrix4x4&)", void,
              camera_get_w2c, (intptr_t self, Matrix4* ret)) {
    Camera* c = object_cast<Camera>(self);
    if (ret) *ret = c ? camera_effective_w2c(c) : Matrix4::identity();
}

RADICAL_ICALL("UnityEngine.Camera::get_projectionMatrix_Injected(System.IntPtr,UnityEngine.Matrix4x4&)", void,
              camera_get_proj, (intptr_t self, Matrix4* ret)) {
    Camera* c = object_cast<Camera>(self);
    if (ret) *ret = c ? camera_effective_proj(c) : Matrix4::identity();
}

RADICAL_ICALL("UnityEngine.Camera::get_scaledPixelWidth_Injected(System.IntPtr)", int32_t, camera_get_scaled_pw, (intptr_t self)) {
    Camera* c = object_cast<Camera>(self);
    return c ? int32_t(std::lround(render::camera_pixel_rect(c).width)) : 0;
}

RADICAL_ICALL("UnityEngine.Camera::get_scaledPixelHeight_Injected(System.IntPtr)", int32_t, camera_get_scaled_ph, (intptr_t self)) {
    Camera* c = object_cast<Camera>(self);
    return c ? int32_t(std::lround(render::camera_pixel_rect(c).height)) : 0;
}
RADICAL_DIRECT_GET("UnityEngine.Camera::get_scaledPixelWidth()", int32_t, camera_get_scaled_pw_direct, camera_get_scaled_pw)
RADICAL_DIRECT_GET("UnityEngine.Camera::get_scaledPixelHeight()", int32_t, camera_get_scaled_ph_direct, camera_get_scaled_ph)

RADICAL_ICALL("UnityEngine.Camera::get_activeTexture_Injected(System.IntPtr)", intptr_t, camera_get_active_tex, (intptr_t self)) {
    Camera* c = object_cast<Camera>(self);
    return managed::return_object(c ? c->target_texture : nullptr);
}

RADICAL_ICALL("UnityEngine.Camera::get_renderingPath_Injected(System.IntPtr)", int32_t, camera_get_rendering_path,
              (intptr_t self)) {
    Camera* c = object_cast<Camera>(self);
    return c ? c->rendering_path : -1;
}

RADICAL_ICALL("UnityEngine.Camera::set_renderingPath_Injected(System.IntPtr,UnityEngine.RenderingPath)", void,
              camera_set_rendering_path, (intptr_t self, int32_t value)) {
    if (Camera* c = object_cast<Camera>(self)) c->rendering_path = value;
}

RADICAL_ICALL("UnityEngine.Camera::get_allowHDR_Injected(System.IntPtr)", bool, camera_get_allow_hdr, (intptr_t self)) {
    Camera* c = object_cast<Camera>(self);
    return c && c->allow_hdr;
}

RADICAL_ICALL("UnityEngine.Camera::set_allowHDR_Injected(System.IntPtr,System.Boolean)", void, camera_set_allow_hdr,
              (intptr_t self, bool value)) {
    if (Camera* c = object_cast<Camera>(self)) c->allow_hdr = value;
}

RADICAL_ICALL("UnityEngine.Camera::get_depthTextureMode_Injected(System.IntPtr)", int32_t, camera_get_depth_texture_mode,
              (intptr_t self)) {
    Camera* c = object_cast<Camera>(self);
    return c ? c->depth_texture_mode : 0;
}

RADICAL_ICALL("UnityEngine.Camera::set_depthTextureMode_Injected(System.IntPtr,UnityEngine.DepthTextureMode)", void,
              camera_set_depth_texture_mode, (intptr_t self, int32_t value)) {
    if (Camera* c = object_cast<Camera>(self)) c->depth_texture_mode = value;
}

RADICAL_ICALL("UnityEngine.Camera::ScreenPointToRay_Injected(System.IntPtr,UnityEngine.Vector2&,MonoOrStereoscopicEye,UnityEngine.Ray&)",
              void, camera_screen_point_to_ray_6000_3, (intptr_t self, const Vector2* pos, int32_t eye, Ray* ret)) {
    if (!pos || !ret) return;
    render::camera_screen_point_to_ray(object_cast<Camera>(self), pos->x, pos->y, ret->origin, ret->direction);
}

RADICAL_ICALL("UnityEngine.Camera::get_rect_Injected(System.IntPtr,UnityEngine.Rect&)", void, camera_get_rect,
              (intptr_t self, Rect* ret)) {
    Camera* c = object_cast<Camera>(self);
    if (ret) *ret = c ? c->rect : Rect{0, 0, 1, 1};
}

RADICAL_ICALL("UnityEngine.Camera::set_rect_Injected(System.IntPtr,UnityEngine.Rect&)", void, camera_set_rect,
              (intptr_t self, Rect* value)) {
    if (Camera* c = object_cast<Camera>(self); c && value) {
        if (c->rect.x != value->x || c->rect.y != value->y || c->rect.width != value->width ||
            c->rect.height != value->height) {
            c->rect = *value;
            bump_canvas_drive_generation();
        }
    }
}

RADICAL_ICALL("UnityEngine.Camera::get_targetTexture_Injected(System.IntPtr)", intptr_t, camera_get_target_texture,
              (intptr_t self)) {
    Camera* c = object_cast<Camera>(self);
    return managed::return_object(c ? c->target_texture : nullptr);
}

RADICAL_ICALL("UnityEngine.Camera::set_targetTexture_Injected(System.IntPtr,System.IntPtr)", void,
              camera_set_target_texture, (intptr_t self, intptr_t texture)) {
    if (Camera* c = object_cast<Camera>(self)) {
        Object* next = object_from_ptr(texture);
        if (c->target_texture != next) {
            c->target_texture = next;
            bump_canvas_drive_generation();
        }
    }
}

RADICAL_ICALL("UnityEngine.Camera::GetAllCamerasImpl(UnityEngine.Camera[])", int32_t, camera_get_all_direct,
              (Il2CppArray* cams)) {
    return camera_get_all(cams);
}

RADICAL_DIRECT_PROP("UnityEngine.Camera", depth, float, "System.Single", camera_get_depth, camera_set_depth)
RADICAL_DIRECT_PROP("UnityEngine.Camera", cullingMask, int32_t, "System.Int32", camera_get_culling_mask,
                    camera_set_culling_mask)
RADICAL_DIRECT_PROP("UnityEngine.Camera", clearFlags, int32_t, "UnityEngine.CameraClearFlags", camera_get_clear_flags,
                    camera_set_clear_flags)
RADICAL_DIRECT_PROP("UnityEngine.Camera", depthTextureMode, int32_t, "UnityEngine.DepthTextureMode",
                    camera_get_depth_texture_mode, camera_set_depth_texture_mode)
RADICAL_DIRECT_PROP("UnityEngine.Camera", orthographic, bool, "System.Boolean", camera_get_orthographic,
                    camera_set_orthographic)
RADICAL_DIRECT_PROP("UnityEngine.Camera", orthographicSize, float, "System.Single", camera_get_ortho_size,
                    camera_set_ortho_size)
RADICAL_DIRECT_VOID1("UnityEngine.Camera::get_rect_Injected(UnityEngine.Rect&)", camera_get_rect_direct,
                     camera_get_rect, Rect*)
RADICAL_DIRECT_VOID1("UnityEngine.Camera::set_rect_Injected(UnityEngine.Rect&)", camera_set_rect_direct,
                     camera_set_rect, Rect*)
RADICAL_DIRECT_VOID1("UnityEngine.Camera::get_cameraToWorldMatrix_Injected(UnityEngine.Matrix4x4&)",
                     camera_get_c2w_direct, camera_get_c2w, Matrix4*)
RADICAL_DIRECT_VOID1("UnityEngine.Camera::get_projectionMatrix_Injected(UnityEngine.Matrix4x4&)",
                     camera_get_proj_direct, camera_get_proj, Matrix4*)
RADICAL_DIRECT_VOID1("UnityEngine.Camera::get_worldToCameraMatrix_Injected(UnityEngine.Matrix4x4&)",
                     camera_get_w2c_direct, camera_get_w2c, Matrix4*)
RADICAL_DIRECT_PROP("UnityEngine.Camera", renderingPath, int32_t, "UnityEngine.RenderingPath",
                    camera_get_rendering_path, camera_set_rendering_path)
RADICAL_DIRECT_PROP("UnityEngine.Camera", allowHDR, bool, "System.Boolean", camera_get_allow_hdr,
                    camera_set_allow_hdr)
RADICAL_DIRECT_PROP("UnityEngine.Camera", fieldOfView, float, "System.Single", camera_get_fov, camera_set_fov)
RADICAL_DIRECT_PROP("UnityEngine.Camera", aspect, float, "System.Single", camera_get_aspect, camera_set_aspect)
RADICAL_DIRECT_VOID0("UnityEngine.Camera::ResetAspect()", camera_reset_aspect_direct, camera_reset_aspect)
RADICAL_DIRECT_PROP("UnityEngine.Camera", nearClipPlane, float, "System.Single", camera_get_near, camera_set_near)
RADICAL_DIRECT_PROP("UnityEngine.Camera", farClipPlane, float, "System.Single", camera_get_far, camera_set_far)

// Older Unity also uses the _Injected suffix for struct byrefs, with a managed instance receiver.
RADICAL_DIRECT_VOID1("UnityEngine.Camera::get_backgroundColor_Injected(UnityEngine.Color&)", camera_get_bg_color_direct,
                     camera_get_bg_color, Color*)
RADICAL_DIRECT_VOID1("UnityEngine.Camera::set_backgroundColor_Injected(UnityEngine.Color&)", camera_set_bg_color_direct,
                     camera_set_bg_color, const Color*)

RADICAL_ICALL("UnityEngine.Camera::get_targetTexture()", Il2CppObject*, camera_get_target_texture_direct,
              (Il2CppObject* self)) {
    auto* c = object_cast<Camera>(managed::cached_ptr(self));
    return managed::wrapper_of(c ? c->target_texture : nullptr);
}

RADICAL_DIRECT_SET_OBJ("UnityEngine.Camera::set_targetTexture(UnityEngine.RenderTexture)",
                       camera_set_target_texture_direct, camera_set_target_texture)

// Camera.Render: the camera draws now, into its targetTexture (the screen when none), enabled or not, as Unity's does.
// Its scripts' OnPreRender / OnPostRender and image effects aren't run for it.
RADICAL_ICALL("UnityEngine.Camera::Render_Injected(System.IntPtr)", void, camera_render, (intptr_t self)) {
    if (Camera* c = object_cast<Camera>(self)) render::render_camera_scene(c);
}

RADICAL_ICALL("UnityEngine.Camera::get_pixelWidth_Injected(System.IntPtr)", int32_t, camera_get_pixel_width, (intptr_t self)) {
    Camera* c = object_cast<Camera>(self);
    return c ? int32_t(std::lround(render::camera_pixel_rect(c).width)) : 0;
}

RADICAL_ICALL("UnityEngine.Camera::get_pixelHeight_Injected(System.IntPtr)", int32_t, camera_get_pixel_height,
              (intptr_t self)) {
    Camera* c = object_cast<Camera>(self);
    return c ? int32_t(std::lround(render::camera_pixel_rect(c).height)) : 0;
}

RADICAL_ICALL("UnityEngine.Camera::get_pixelRect_Injected(System.IntPtr,UnityEngine.Rect&)", void, camera_get_pixel_rect,
              (intptr_t self, Rect* ret)) {
    Camera* c = object_cast<Camera>(self);
    if (ret) *ret = c ? render::camera_pixel_rect(c) : Rect{0, 0, 0, 0};
}

RADICAL_ICALL("UnityEngine.Camera::get_current()", Il2CppObject*, camera_get_current_direct, ()) {
    return managed::wrapper_of(render::current_camera());
}

RADICAL_ICALL("UnityEngine.Camera::get_currentInternal_Injected()", intptr_t, camera_get_current, ()) {
    return managed::return_object(render::current_camera());
}

RADICAL_ICALL("UnityEngine.Camera::get_eventMask_Injected(System.IntPtr)", int32_t, camera_get_event_mask, (intptr_t self)) {
    Camera* c = object_cast<Camera>(self);
    return c ? c->event_mask : -1;
}

RADICAL_ICALL("UnityEngine.Camera::get_targetDisplay_Injected(System.IntPtr)", int32_t, camera_get_target_display,
              (intptr_t self)) {
    Camera* c = object_cast<Camera>(self);
    return c ? c->target_display : 0;
}

RADICAL_ICALL("UnityEngine.Camera::ScreenToWorldPoint_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Camera/MonoOrStereoscopicEye,UnityEngine.Vector3&)",
              void, camera_screen_to_world, (intptr_t self, const Vector3* pos, int32_t eye, Vector3* ret)) {
    if (!pos || !ret) return;
    Camera* c = object_cast<Camera>(self);
    *ret = c ? screen_to_world(c, *pos) : *pos;
}

RADICAL_ICALL("UnityEngine.Camera::ScreenToViewportPoint_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Vector3&)", void,
              camera_screen_to_viewport, (intptr_t self, const Vector3* pos, Vector3* ret)) {
    if (!pos || !ret) return;
    Camera* c = object_cast<Camera>(self);
    Rect pr = c ? render::camera_pixel_rect(c) : Rect{0, 0, 1, 1};
    *ret = {pr.width > 0 ? (pos->x - pr.x) / pr.width : 0, pr.height > 0 ? (pos->y - pr.y) / pr.height : 0, pos->z};
}

RADICAL_ICALL("UnityEngine.Camera::ViewportToWorldPoint_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Camera/MonoOrStereoscopicEye,UnityEngine.Vector3&)",
              void, camera_viewport_to_world, (intptr_t self, const Vector3* pos, int32_t eye, Vector3* ret)) {
    if (!pos || !ret) return;
    Camera* c = object_cast<Camera>(self);
    if (!c) {
        *ret = *pos;
        return;
    }
    Rect pr = render::camera_pixel_rect(c);
    *ret = screen_to_world(c, {pr.x + pos->x * pr.width, pr.y + pos->y * pr.height, pos->z});
}

RADICAL_ICALL("UnityEngine.Camera::ScreenPointToRay_Injected(System.IntPtr,UnityEngine.Vector2&,UnityEngine.Camera/MonoOrStereoscopicEye,UnityEngine.Ray&)",
              void, camera_screen_point_to_ray, (intptr_t self, const Vector2* pos, int32_t eye, Ray* ret)) {
    if (!pos || !ret) return;
    render::camera_screen_point_to_ray(object_cast<Camera>(self), pos->x, pos->y, ret->origin, ret->direction);
}

// No physics scene to raycast against: nothing is hit.
RADICAL_ICALL("UnityEngine.CameraRaycastHelper::RaycastTry_Injected(System.IntPtr,UnityEngine.Ray&,System.Single,System.Int32)",
              intptr_t, camera_raycast_try, (intptr_t cam, const Ray* ray, float distance, int32_t mask)) {
    return 0;
}

RADICAL_ICALL("UnityEngine.CameraRaycastHelper::RaycastTry2D_Injected(System.IntPtr,UnityEngine.Ray&,System.Single,System.Int32)",
              intptr_t, camera_raycast_try_2d, (intptr_t cam, const Ray* ray, float distance, int32_t mask)) {
    return 0;
}

// --- World to screen / viewport ---------------------------------------------------------------
// The inverses of the screen-to-world icalls (render::camera_world_to_viewport). Stereo eyes aren't modelled: every
// eye is the mono camera.

RADICAL_ICALL("UnityEngine.Camera::WorldToScreenPoint_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Camera/MonoOrStereoscopicEye,UnityEngine.Vector3&)",
              void, camera_world_to_screen, (intptr_t self, const Vector3* pos, int32_t eye, Vector3* ret)) {
    if (!pos || !ret) return;
    Camera* c = object_cast<Camera>(self);
    *ret = c ? render::camera_viewport_to_screen(c, render::camera_world_to_viewport(c, *pos)) : *pos;
}

RADICAL_DIRECT_VOID3(
    "UnityEngine.Camera::WorldToScreenPoint_Injected(UnityEngine.Vector3&,UnityEngine.Camera/MonoOrStereoscopicEye,UnityEngine.Vector3&)",
    camera_world_to_screen_direct, camera_world_to_screen, const Vector3*, int32_t, Vector3*)

RADICAL_ICALL("UnityEngine.Camera::WorldToViewportPoint_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Camera/MonoOrStereoscopicEye,UnityEngine.Vector3&)",
              void, camera_world_to_viewport, (intptr_t self, const Vector3* pos, int32_t eye, Vector3* ret)) {
    if (!pos || !ret) return;
    Camera* c = object_cast<Camera>(self);
    *ret = c ? render::camera_world_to_viewport(c, *pos) : *pos;
}

RADICAL_ICALL("UnityEngine.Camera::ViewportToScreenPoint_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Vector3&)", void,
              camera_viewport_to_screen, (intptr_t self, const Vector3* pos, Vector3* ret)) {
    if (!pos || !ret) return;
    Camera* c = object_cast<Camera>(self);
    *ret = c ? render::camera_viewport_to_screen(c, *pos) : *pos;
}

RADICAL_ICALL("UnityEngine.Camera::ViewportPointToRay_Injected(System.IntPtr,UnityEngine.Vector2&,UnityEngine.Camera/MonoOrStereoscopicEye,UnityEngine.Ray&)",
              void, camera_viewport_point_to_ray, (intptr_t self, const Vector2* pos, int32_t eye, Ray* ret)) {
    if (!pos || !ret) return;
    Camera* c = object_cast<Camera>(self);
    if (!c) {
        *ret = {{pos->x, pos->y, 0}, {0, 0, 1}};
        return;
    }
    Rect pr = render::camera_pixel_rect(c);
    Vector3 s{pr.x + pos->x * pr.width, pr.y + pos->y * pr.height, 0};
    Vector3 a = screen_to_world(c, {s.x, s.y, c->near_clip});
    Vector3 b = screen_to_world(c, {s.x, s.y, c->near_clip + 1});
    Vector3 d{b.x - a.x, b.y - a.y, b.z - a.z};
    float len = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
    if (len > 0) d = {d.x / len, d.y / len, d.z / len};
    *ret = {a, d};
}

RADICAL_DIRECT_VOID3(
    "UnityEngine.Camera::ViewportPointToRay_Injected(UnityEngine.Vector2&,UnityEngine.Camera/MonoOrStereoscopicEye,UnityEngine.Ray&)",
    camera_viewport_point_to_ray_direct, camera_viewport_point_to_ray, const Vector2*, int32_t, Ray*)
RADICAL_DIRECT_VOID0("UnityEngine.Camera::Render()", camera_render_direct, camera_render)
RADICAL_DIRECT_GET("UnityEngine.Camera::get_pixelWidth()", int32_t, camera_get_pixel_width_direct,
                   camera_get_pixel_width)
RADICAL_DIRECT_GET("UnityEngine.Camera::get_pixelHeight()", int32_t, camera_get_pixel_height_direct,
                   camera_get_pixel_height)
RADICAL_DIRECT_VOID1("UnityEngine.Camera::get_pixelRect_Injected(UnityEngine.Rect&)", camera_get_pixel_rect_direct,
                     camera_get_pixel_rect, Rect*)
RADICAL_DIRECT_GET("UnityEngine.Camera::get_targetDisplay()", int32_t, camera_get_target_display_direct,
                   camera_get_target_display)
RADICAL_DIRECT_VOID3(
    "UnityEngine.Camera::ScreenPointToRay_Injected(UnityEngine.Vector2&,UnityEngine.Camera/MonoOrStereoscopicEye,UnityEngine.Ray&)",
    camera_screen_point_to_ray_direct, camera_screen_point_to_ray, const Vector2*, int32_t, Ray*)
RADICAL_DIRECT_VOID2("UnityEngine.Camera::ScreenToViewportPoint_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&)",
                     camera_screen_to_viewport_direct, camera_screen_to_viewport, const Vector3*, Vector3*)
RADICAL_DIRECT_VOID3(
    "UnityEngine.Camera::ScreenToWorldPoint_Injected(UnityEngine.Vector3&,UnityEngine.Camera/MonoOrStereoscopicEye,UnityEngine.Vector3&)",
    camera_screen_to_world_direct, camera_screen_to_world, const Vector3*, int32_t, Vector3*)
RADICAL_DIRECT_VOID3(
    "UnityEngine.Camera::ViewportToWorldPoint_Injected(UnityEngine.Vector3&,UnityEngine.Camera/MonoOrStereoscopicEye,UnityEngine.Vector3&)",
    camera_viewport_to_world_direct, camera_viewport_to_world, const Vector3*, int32_t, Vector3*)
RADICAL_DIRECT_VOID3(
    "UnityEngine.Camera::WorldToViewportPoint_Injected(UnityEngine.Vector3&,UnityEngine.Camera/MonoOrStereoscopicEye,UnityEngine.Vector3&)",
    camera_world_to_viewport_direct, camera_world_to_viewport, const Vector3*, int32_t, Vector3*)

// --- Camera matrices, stereo, rendering path, CopyFrom, and CommandBuffers (Unity 6 + 2020) --

RADICAL_ICALL("UnityEngine.Camera::set_projectionMatrix_Injected(System.IntPtr,UnityEngine.Matrix4x4&)", void,
              camera_set_proj, (intptr_t self, const Matrix4* m)) {
    if (auto* c = object_cast<Camera>(self); c && m) {
        c->has_custom_projection = true;
        c->custom_projection = *m;
    }
}

RADICAL_ICALL("UnityEngine.Camera::ResetProjectionMatrix_Injected(System.IntPtr)", void, camera_reset_proj,
              (intptr_t self)) {
    if (auto* c = object_cast<Camera>(self)) {
        c->has_custom_projection = false;
        c->has_non_jittered_projection = false;
    }
}

RADICAL_ICALL("UnityEngine.Camera::set_nonJitteredProjectionMatrix_Injected(System.IntPtr,UnityEngine.Matrix4x4&)", void,
              camera_set_non_jittered_proj, (intptr_t self, const Matrix4* m)) {
    if (auto* c = object_cast<Camera>(self); c && m) {
        c->has_non_jittered_projection = true;
        c->non_jittered_projection = *m;
    }
}

RADICAL_ICALL(
    "UnityEngine.Camera::set_useJitteredProjectionMatrixForTransparentRendering_Injected(System.IntPtr,System.Boolean)",
    void, camera_set_use_jittered_transparent, (intptr_t self, bool v)) {
    if (auto* c = object_cast<Camera>(self)) c->use_jittered_proj_for_transparent = v;
}

RADICAL_ICALL("UnityEngine.Camera::set_worldToCameraMatrix_Injected(System.IntPtr,UnityEngine.Matrix4x4&)", void,
              camera_set_w2c, (intptr_t self, const Matrix4* m)) {
    if (auto* c = object_cast<Camera>(self); c && m) {
        c->has_custom_world_to_camera = true;
        c->custom_world_to_camera = *m;
    }
}

RADICAL_ICALL("UnityEngine.Camera::ResetWorldToCameraMatrix_Injected(System.IntPtr)", void, camera_reset_w2c,
              (intptr_t self)) {
    if (auto* c = object_cast<Camera>(self)) c->has_custom_world_to_camera = false;
}

RADICAL_ICALL("UnityEngine.Camera::get_transparencySortMode_Injected(System.IntPtr)", int32_t,
              camera_get_transparency_sort_mode, (intptr_t self)) {
    Camera* c = object_cast<Camera>(self);
    if (!c) return 0;
    return c->has_custom_transparency_sort_mode ? c->transparency_sort_mode
                                                : assets::settings().transparency_sort_mode;
}

RADICAL_ICALL("UnityEngine.Camera::set_transparencySortMode_Injected(System.IntPtr,UnityEngine.TransparencySortMode)",
              void, camera_set_transparency_sort_mode, (intptr_t self, int32_t mode)) {
    if (Camera* c = object_cast<Camera>(self)) c->set_transparency_sort_mode(mode);
}

RADICAL_ICALL("UnityEngine.Camera::get_transparencySortAxis_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              camera_get_transparency_sort_axis, (intptr_t self, Vector3* ret)) {
    Camera* c = object_cast<Camera>(self);
    if (!ret) return;
    if (!c) {
        *ret = {0.0f, 0.0f, 1.0f};
        return;
    }
    *ret = c->has_custom_transparency_sort_axis ? c->transparency_sort_axis
                                                : assets::settings().transparency_sort_axis;
}

RADICAL_ICALL("UnityEngine.Camera::set_transparencySortAxis_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              camera_set_transparency_sort_axis, (intptr_t self, const Vector3* axis)) {
    if (Camera* c = object_cast<Camera>(self); c && axis) c->set_transparency_sort_axis(*axis);
}

RADICAL_ICALL("UnityEngine.Camera::ResetTransparencySortSettings_Injected(System.IntPtr)", void,
              camera_reset_transparency_sort_settings, (intptr_t self)) {
    if (Camera* c = object_cast<Camera>(self)) c->reset_transparency_sort_settings();
}

RADICAL_ICALL(
    "UnityEngine.Camera::CalculateObliqueMatrix_Injected(System.IntPtr,UnityEngine.Vector4&,UnityEngine.Matrix4x4&)",
    void, camera_calculate_oblique_matrix, (intptr_t self, const Vector4* clip_plane, Matrix4* ret)) {
    if (!ret) return;
    Camera* c = object_cast<Camera>(self);
    const Matrix4 proj = camera_effective_proj(c);
    *ret = clip_plane ? compute_oblique_matrix(proj, *clip_plane) : proj;
}

RADICAL_ICALL(
    "UnityEngine.Camera::CalculateFrustumCornersInternal_Injected(System.IntPtr,UnityEngine.Rect&,System.Single,UnityEngine.Camera/MonoOrStereoscopicEye,UnityEngine.Bindings.BlittableArrayWrapper&)",
    void, camera_calculate_frustum_corners,
    (intptr_t self, const Rect* viewport, float z, int32_t eye, managed::BlittableArrayWrapper* out_corners)) {
    (void)eye;
    if (!viewport || !out_corners) return;
    Camera* c = object_cast<Camera>(self);
    if (out_corners->data && out_corners->size >= 4) {
        compute_frustum_corners(c, *viewport, z, static_cast<Vector3*>(out_corners->data));
    } else {
        Vector3 tmp[4];
        compute_frustum_corners(c, *viewport, z, tmp);
        bindings::fill_blittable_array(out_corners, tmp, 4, sizeof(Vector3));
    }
}

RADICAL_ICALL("UnityEngine.Camera::CopyFrom_Injected(System.IntPtr,System.IntPtr)", void, camera_copy_from,
              (intptr_t self, intptr_t other)) {
    Camera* dst = object_cast<Camera>(self);
    Camera* src = object_cast<Camera>(other);
    if (!dst || !src || dst == src) return;
    dst->depth = src->depth;
    dst->field_of_view = src->field_of_view;
    dst->orthographic_size = src->orthographic_size;
    dst->orthographic = src->orthographic;
    dst->near_clip = src->near_clip;
    dst->far_clip = src->far_clip;
    dst->clear_flags = src->clear_flags;
    dst->culling_mask = src->culling_mask;
    dst->background = src->background;
    dst->rect = src->rect;
    dst->target_texture = src->target_texture;
    dst->aspect = src->aspect;
    dst->allow_hdr = src->allow_hdr;
    dst->rendering_path = src->rendering_path;
    dst->use_physical_properties = src->use_physical_properties;
    dst->depth_texture_mode = src->depth_texture_mode;
    dst->lens_shift = src->lens_shift;
    dst->allow_msaa = src->allow_msaa;
    dst->use_occlusion_culling = src->use_occlusion_culling;
    dst->use_jittered_proj_for_transparent = src->use_jittered_proj_for_transparent;
    dst->camera_type = src->camera_type;
    dst->event_mask = src->event_mask;
    dst->target_display = src->target_display;
    dst->stereo_target_eye = src->stereo_target_eye;
    dst->transparency_sort_mode = src->transparency_sort_mode;
    dst->transparency_sort_axis = src->transparency_sort_axis;
    dst->has_custom_transparency_sort_mode = src->has_custom_transparency_sort_mode;
    dst->has_custom_transparency_sort_axis = src->has_custom_transparency_sort_axis;
    dst->has_custom_projection = src->has_custom_projection;
    dst->custom_projection = src->custom_projection;
    dst->has_custom_world_to_camera = src->has_custom_world_to_camera;
    dst->custom_world_to_camera = src->custom_world_to_camera;
    dst->has_non_jittered_projection = src->has_non_jittered_projection;
    dst->non_jittered_projection = src->non_jittered_projection;
    dst->replacement_shader_id = src->replacement_shader_id;
    dst->replacement_tag = src->replacement_tag;
    dst->geo_cache.view_valid = false;
    dst->geo_cache.proj_valid = false;
    if (dst->game_object && src->game_object) {
        if (dst->game_object->layer != src->game_object->layer) {
            dst->game_object->layer = src->game_object->layer;
            bump_layer_generation_for(dst->game_object);
        }
        Transform* dt = dst->game_object->transform();
        Transform* st = src->game_object->transform();
        if (dt && st) {
            dt->set_position(st->position());
            dt->set_rotation(st->rotation());
        }
    }
    restamp_camera_enable_order(dst);
    bump_canvas_drive_generation();
}

RADICAL_ICALL("UnityEngine.Camera::get_actualRenderingPath_Injected(System.IntPtr)", int32_t,
              camera_get_actual_rendering_path, (intptr_t self)) {
    Camera* c = object_cast<Camera>(self);
    if (!c) return 1;  // RenderingPath.Forward
    // RenderingPath: -1 UsePlayerSettings, 0 VertexLit, 1 Forward, 2 DeferredLighting, 3 DeferredShading.
    // G-buffer DeferredShading (3) is unsupported and falls back to Forward (1).
    if (c->rendering_path < 0 || c->rendering_path == 3) return 1;
    return c->rendering_path;
}

RADICAL_ICALL("UnityEngine.Camera::get_cameraType_Injected(System.IntPtr)", int32_t, camera_get_camera_type,
              (intptr_t self)) {
    Camera* c = object_cast<Camera>(self);
    return c ? c->camera_type : 1;  // CameraType.Game
}

RADICAL_ICALL("UnityEngine.Camera::get_stereoEnabled_Injected(System.IntPtr)", bool, camera_get_stereo_enabled,
              (intptr_t self)) {
    (void)self;
    return false;
}

RADICAL_ICALL("UnityEngine.Camera::get_stereoActiveEye_Injected(System.IntPtr)", int32_t, camera_get_stereo_active_eye,
              (intptr_t self)) {
    (void)self;
    return 2;  // MonoOrStereoscopicEye.Mono
}

RADICAL_ICALL(
    "UnityEngine.Camera::GetStereoProjectionMatrix_Injected(System.IntPtr,UnityEngine.Camera/StereoscopicEye,UnityEngine.Matrix4x4&)",
    void, camera_get_stereo_proj, (intptr_t self, int32_t eye, Matrix4* ret)) {
    (void)eye;
    camera_get_proj(self, ret);
}

RADICAL_ICALL(
    "UnityEngine.Camera::GetStereoViewMatrix_Injected(System.IntPtr,UnityEngine.Camera/StereoscopicEye,UnityEngine.Matrix4x4&)",
    void, camera_get_stereo_view, (intptr_t self, int32_t eye, Matrix4* ret)) {
    (void)eye;
    camera_get_w2c(self, ret);
}

RADICAL_ICALL("UnityEngine.Camera::set_allowMSAA_Injected(System.IntPtr,System.Boolean)", void, camera_set_allow_msaa,
              (intptr_t self, bool v)) {
    if (auto* c = object_cast<Camera>(self)) c->allow_msaa = v;
}

RADICAL_ICALL("UnityEngine.Camera::set_useOcclusionCulling_Injected(System.IntPtr,System.Boolean)", void,
              camera_set_use_occlusion_culling, (intptr_t self, bool v)) {
    if (auto* c = object_cast<Camera>(self)) c->use_occlusion_culling = v;
}

RADICAL_ICALL("UnityEngine.Camera::set_eventMask_Injected(System.IntPtr,System.Int32)", void, camera_set_event_mask,
              (intptr_t self, int32_t mask)) {
    if (auto* c = object_cast<Camera>(self)) c->event_mask = mask;
}

RADICAL_ICALL("UnityEngine.Camera::set_targetDisplay_Injected(System.IntPtr,System.Int32)", void,
              camera_set_target_display, (intptr_t self, int32_t display)) {
    if (auto* c = object_cast<Camera>(self)) c->target_display = display;
}

RADICAL_ICALL(
    "UnityEngine.Camera::SetReplacementShader_Injected(System.IntPtr,System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
    void, camera_set_replacement_shader,
    (intptr_t self, intptr_t shader, const managed::ManagedSpanWrapper* replacement_tag)) {
    if (auto* c = object_cast<Camera>(self)) {
        Object* s = object_from_ptr(shader);
        c->replacement_shader_id = s ? s->instance_id : 0;
        c->replacement_tag = managed::to_utf8(replacement_tag);
    }
}

RADICAL_ICALL(
    "UnityEngine.Camera::RenderWithShader_Injected(System.IntPtr,System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
    void, camera_render_with_shader,
    (intptr_t self, intptr_t shader, const managed::ManagedSpanWrapper* replacement_tag)) {
    Camera* c = object_cast<Camera>(self);
    if (!c) return;
    Object* s = object_from_ptr(shader);
    if (s) RLOG_ONCE("camera", "Camera.RenderWithShader: shader replacement is not applied; rendering with original materials");
    const int32_t prev_id = c->replacement_shader_id;
    std::string prev_tag = c->replacement_tag;
    c->replacement_shader_id = s ? s->instance_id : 0;
    c->replacement_tag = managed::to_utf8(replacement_tag);
    render::render_camera_scene(c);
    c->replacement_shader_id = prev_id;
    c->replacement_tag = std::move(prev_tag);
}

static void camera_set_target_buffers_mrt_impl(Camera* c, const CameraRenderBuffer* bufs, uint32_t count) {
    if (!c) return;
    Object* next = nullptr;
    if (bufs && count > 0 && bufs[0].instance_id != 0) {
        auto* rt = fast_object_cast<render::RenderTexture>(find_object(bufs[0].instance_id));
        if (rt && !rt->is_destroyed() && bufs[0].token == rt->buffer_token) next = rt;
    }
    if (c->target_texture != next) {
        c->target_texture = next;
        bump_canvas_drive_generation();
    }
}

RADICAL_ICALL(
    "UnityEngine.Camera::SetTargetBuffersMRTImpl_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.RenderBuffer&)",
    void, camera_set_target_buffers_mrt,
    (intptr_t self, const managed::ManagedSpanWrapper* color_buffers, const CameraRenderBuffer* depth_buffer)) {
    (void)depth_buffer;
    const auto* bufs =
        (color_buffers && color_buffers->begin && color_buffers->length > 0)
            ? static_cast<const CameraRenderBuffer*>(color_buffers->begin)
            : nullptr;
    const uint32_t count = bufs ? uint32_t(color_buffers->length) : 0u;
    camera_set_target_buffers_mrt_impl(object_cast<Camera>(self), bufs, count);
}

RADICAL_ICALL("UnityEngine.Camera::AddCommandBufferImpl_Injected(System.IntPtr,UnityEngine.Rendering.CameraEvent,System.IntPtr)",
              void, camera_add_command_buffer, (intptr_t self, int32_t evt, intptr_t buffer_handle)) {
    (void)g_camera_cmdbuf_hook_installed;
    Camera* c = object_cast<Camera>(self);
    if (!c || !buffer_handle || !render::retain_command_buffer(buffer_handle)) return;
    Camera::CommandBufferRef ref{};
    ref.event = evt;
    ref.handle = buffer_handle;
    c->command_buffers.push_back(ref);
}

RADICAL_ICALL(
    "UnityEngine.Camera::RemoveCommandBufferImpl_Injected(System.IntPtr,UnityEngine.Rendering.CameraEvent,System.IntPtr)",
    void, camera_remove_command_buffer, (intptr_t self, int32_t evt, intptr_t buffer_handle)) {
    Camera* c = object_cast<Camera>(self);
    if (!c || !buffer_handle) return;
    auto& list = c->command_buffers;
    auto it = list.begin();
    while (it != list.end()) {
        if (it->event == evt && it->handle == buffer_handle) {
            render::release_command_buffer(it->handle);
            if (it->gc_handle && il2cpp::il2cpp_gchandle_free) il2cpp::il2cpp_gchandle_free(it->gc_handle);
            it = list.erase(it);
        } else {
            ++it;
        }
    }
}

RADICAL_DIRECT_VOID1("UnityEngine.Camera::set_projectionMatrix_Injected(UnityEngine.Matrix4x4&)",
                     camera_set_proj_direct, camera_set_proj, const Matrix4*)
RADICAL_DIRECT_VOID0("UnityEngine.Camera::ResetProjectionMatrix()", camera_reset_proj_direct, camera_reset_proj)
RADICAL_DIRECT_VOID1("UnityEngine.Camera::set_nonJitteredProjectionMatrix_Injected(UnityEngine.Matrix4x4&)",
                     camera_set_non_jittered_proj_direct, camera_set_non_jittered_proj, const Matrix4*)
RADICAL_DIRECT_SET("UnityEngine.Camera::set_useJitteredProjectionMatrixForTransparentRendering(System.Boolean)",
                   camera_set_use_jittered_transparent_direct, camera_set_use_jittered_transparent, bool)
RADICAL_DIRECT_VOID1("UnityEngine.Camera::set_worldToCameraMatrix_Injected(UnityEngine.Matrix4x4&)",
                     camera_set_w2c_direct, camera_set_w2c, const Matrix4*)
RADICAL_DIRECT_VOID0("UnityEngine.Camera::ResetWorldToCameraMatrix()", camera_reset_w2c_direct, camera_reset_w2c)
RADICAL_DIRECT_PROP("UnityEngine.Camera", transparencySortMode, int32_t, "UnityEngine.TransparencySortMode",
                    camera_get_transparency_sort_mode, camera_set_transparency_sort_mode)
RADICAL_DIRECT_VOID1("UnityEngine.Camera::get_transparencySortAxis_Injected(UnityEngine.Vector3&)",
                     camera_get_transparency_sort_axis_direct, camera_get_transparency_sort_axis, Vector3*)
RADICAL_DIRECT_VOID1("UnityEngine.Camera::set_transparencySortAxis_Injected(UnityEngine.Vector3&)",
                     camera_set_transparency_sort_axis_direct, camera_set_transparency_sort_axis, const Vector3*)
RADICAL_DIRECT_VOID0("UnityEngine.Camera::ResetTransparencySortSettings()",
                     camera_reset_transparency_sort_settings_direct, camera_reset_transparency_sort_settings)
RADICAL_DIRECT_VOID2("UnityEngine.Camera::CalculateObliqueMatrix_Injected(UnityEngine.Vector4&,UnityEngine.Matrix4x4&)",
                     camera_calculate_oblique_matrix_direct, camera_calculate_oblique_matrix, const Vector4*, Matrix4*)

RADICAL_ICALL("UnityEngine.Camera::CalculateFrustumCornersInternal_Injected(UnityEngine.Rect&,System.Single,UnityEngine.Camera/MonoOrStereoscopicEye,UnityEngine.Vector3[])",
              void, camera_calculate_frustum_corners_direct,
              (Il2CppObject* self, const Rect* viewport, float z, int32_t eye, Il2CppArray* out_corners)) {
    (void)eye;
    if (!viewport || !out_corners || il2cpp::il2cpp_array_length(out_corners) < 4) return;
    Camera* c = object_cast<Camera>(managed::cached_ptr(self));
    auto* dst = static_cast<Vector3*>(managed::array_data(out_corners));
    compute_frustum_corners(c, *viewport, z, dst);
}

RADICAL_DIRECT_SET_OBJ("UnityEngine.Camera::CopyFrom(UnityEngine.Camera)", camera_copy_from_direct, camera_copy_from)
RADICAL_DIRECT_GET("UnityEngine.Camera::get_actualRenderingPath()", int32_t, camera_get_actual_rendering_path_direct,
                   camera_get_actual_rendering_path)
RADICAL_DIRECT_GET("UnityEngine.Camera::get_cameraType()", int32_t, camera_get_camera_type_direct,
                   camera_get_camera_type)
RADICAL_DIRECT_GET("UnityEngine.Camera::get_stereoEnabled()", bool, camera_get_stereo_enabled_direct,
                   camera_get_stereo_enabled)
RADICAL_DIRECT_GET("UnityEngine.Camera::get_stereoActiveEye()", int32_t, camera_get_stereo_active_eye_direct,
                   camera_get_stereo_active_eye)
RADICAL_DIRECT_VOID2(
    "UnityEngine.Camera::GetStereoProjectionMatrix_Injected(UnityEngine.Camera/StereoscopicEye,UnityEngine.Matrix4x4&)",
    camera_get_stereo_proj_direct, camera_get_stereo_proj, int32_t, Matrix4*)
RADICAL_DIRECT_VOID2(
    "UnityEngine.Camera::GetStereoViewMatrix_Injected(UnityEngine.Camera/StereoscopicEye,UnityEngine.Matrix4x4&)",
    camera_get_stereo_view_direct, camera_get_stereo_view, int32_t, Matrix4*)

RADICAL_ICALL("UnityEngine.Camera::set_stereoTargetEye(UnityEngine.StereoTargetEyeMask)", void,
              camera_set_stereo_target_eye_direct, (Il2CppObject* self, int32_t mask)) {
    if (auto* c = object_cast<Camera>(managed::cached_ptr(self))) c->stereo_target_eye = mask;
}

RADICAL_DIRECT_SET("UnityEngine.Camera::set_allowMSAA(System.Boolean)", camera_set_allow_msaa_direct,
                   camera_set_allow_msaa, bool)
RADICAL_DIRECT_SET("UnityEngine.Camera::set_useOcclusionCulling(System.Boolean)",
                   camera_set_use_occlusion_culling_direct, camera_set_use_occlusion_culling, bool)
RADICAL_DIRECT_SET("UnityEngine.Camera::set_eventMask(System.Int32)", camera_set_event_mask_direct,
                   camera_set_event_mask, int32_t)
RADICAL_DIRECT_SET("UnityEngine.Camera::set_targetDisplay(System.Int32)", camera_set_target_display_direct,
                   camera_set_target_display, int32_t)

RADICAL_ICALL("UnityEngine.Camera::SetReplacementShader(UnityEngine.Shader,System.String)", void,
              camera_set_replacement_shader_direct,
              (Il2CppObject* self, Il2CppObject* shader, Il2CppString* replacement_tag)) {
    if (auto* c = object_cast<Camera>(managed::cached_ptr(self))) {
        Object* s = object_from_ptr(managed::cached_ptr(shader));
        c->replacement_shader_id = s ? s->instance_id : 0;
        c->replacement_tag = managed::to_utf8(replacement_tag);
    }
}

RADICAL_ICALL("UnityEngine.Camera::RenderWithShader(UnityEngine.Shader,System.String)", void,
              camera_render_with_shader_direct,
              (Il2CppObject* self, Il2CppObject* shader, Il2CppString* replacement_tag)) {
    Camera* c = object_cast<Camera>(managed::cached_ptr(self));
    if (!c) return;
    Object* s = object_from_ptr(managed::cached_ptr(shader));
    if (s) RLOG_ONCE("camera", "Camera.RenderWithShader: shader replacement is not applied; rendering with original materials");
    const int32_t prev_id = c->replacement_shader_id;
    std::string prev_tag = c->replacement_tag;
    c->replacement_shader_id = s ? s->instance_id : 0;
    c->replacement_tag = managed::to_utf8(replacement_tag);
    render::render_camera_scene(c);
    c->replacement_shader_id = prev_id;
    c->replacement_tag = std::move(prev_tag);
}

RADICAL_ICALL("UnityEngine.Camera::SetTargetBuffersMRTImpl_Injected(UnityEngine.RenderBuffer[],UnityEngine.RenderBuffer&)",
              void, camera_set_target_buffers_mrt_direct,
              (Il2CppObject* self, Il2CppArray* color_buffers, const CameraRenderBuffer* depth_buffer)) {
    (void)depth_buffer;
    const auto* bufs =
        color_buffers ? static_cast<const CameraRenderBuffer*>(managed::array_data(color_buffers)) : nullptr;
    const uint32_t count = color_buffers ? il2cpp::il2cpp_array_length(color_buffers) : 0u;
    camera_set_target_buffers_mrt_impl(object_cast<Camera>(managed::cached_ptr(self)), bufs, count);
}

RADICAL_ICALL("UnityEngine.Camera::AddCommandBufferImpl(UnityEngine.Rendering.CameraEvent,UnityEngine.Rendering.CommandBuffer)",
              void, camera_add_command_buffer_direct, (Il2CppObject* self, int32_t evt, Il2CppObject* buffer)) {
    (void)g_camera_cmdbuf_hook_installed;
    Camera* c = object_cast<Camera>(managed::cached_ptr(self));
    if (!c || !buffer) return;
    const intptr_t handle = command_buffer_ptr_of(buffer);
    Camera::CommandBufferRef ref{};
    ref.event = evt;
    if (handle != 0 && render::retain_command_buffer(handle)) ref.handle = handle;
    if (il2cpp::il2cpp_gchandle_new) ref.gc_handle = il2cpp::il2cpp_gchandle_new(buffer, false);
    else ref.fallback_obj = buffer;
    c->command_buffers.push_back(ref);
}

RADICAL_ICALL("UnityEngine.Camera::RemoveCommandBufferImpl(UnityEngine.Rendering.CameraEvent,UnityEngine.Rendering.CommandBuffer)",
              void, camera_remove_command_buffer_direct, (Il2CppObject* self, int32_t evt, Il2CppObject* buffer)) {
    Camera* c = object_cast<Camera>(managed::cached_ptr(self));
    if (!c || !buffer) return;
    const intptr_t handle = command_buffer_ptr_of(buffer);
    auto& list = c->command_buffers;
    auto it = list.begin();
    while (it != list.end()) {
        const bool same_event = it->event == evt;
        bool same_buf = false;
        if (handle != 0 && it->handle != 0) {
            same_buf = (it->handle == handle);
        } else {
            Il2CppObject* existing = (it->gc_handle && il2cpp::il2cpp_gchandle_get_target)
                                         ? il2cpp::il2cpp_gchandle_get_target(it->gc_handle)
                                         : it->fallback_obj;
            same_buf = (existing == buffer);
        }
        if (same_event && same_buf) {
            if (it->handle) render::release_command_buffer(it->handle);
            if (it->gc_handle && il2cpp::il2cpp_gchandle_free) il2cpp::il2cpp_gchandle_free(it->gc_handle);
            it = list.erase(it);
        } else {
            ++it;
        }
    }
}

RADICAL_ICALL("UnityEngine.Camera::GetCommandBuffers(UnityEngine.Rendering.CameraEvent)", Il2CppArray*,
              camera_get_command_buffers_direct, (Il2CppObject* self, int32_t evt)) {
    static Il2CppClass* cmdbuf_class = managed::find_class("UnityEngine.Rendering", "CommandBuffer");
    Il2CppClass* elem_class = cmdbuf_class ? cmdbuf_class : managed::classes.object;
    Camera* c = object_cast<Camera>(managed::cached_ptr(self));
    std::vector<Il2CppObject*> matches;
    if (c) {
        for (const auto& ref : c->command_buffers) {
            if (ref.event != evt) continue;
            Il2CppObject* obj = (ref.gc_handle && il2cpp::il2cpp_gchandle_get_target)
                                    ? il2cpp::il2cpp_gchandle_get_target(ref.gc_handle)
                                    : ref.fallback_obj;
            if (obj) matches.push_back(obj);
        }
    }
    if (!elem_class) return nullptr;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(elem_class, matches.size());
    if (!arr) return nullptr;
    auto** slots = static_cast<Il2CppObject**>(managed::array_data(arr));
    for (size_t i = 0; i < matches.size(); ++i)
        managed::store_ref(reinterpret_cast<Il2CppObject*>(arr), &slots[i], matches[i]);
    return arr;
}
