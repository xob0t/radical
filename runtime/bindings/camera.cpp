// Camera icalls: enumeration, properties, pixel geometry, the current camera and the screen,
// viewport and world conversions. Rendering itself is in render/renderer.cpp.
#include <algorithm>
#include <cmath>

#include "bindings/direct.h"
#include "core/class_cache.h"
#include "core/object.h"
#include "render/camera.h"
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

Vector3 screen_to_world(Camera* c, const Vector3& p) { return render::camera_screen_to_world(c, p); }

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
    if (ret) *ret = c ? render::camera_world_to_camera(c).inverse() : Matrix4::identity();
}

RADICAL_ICALL("UnityEngine.Camera::get_worldToCameraMatrix_Injected(System.IntPtr,UnityEngine.Matrix4x4&)", void,
              camera_get_w2c, (intptr_t self, Matrix4* ret)) {
    Camera* c = object_cast<Camera>(self);
    if (ret) *ret = c ? render::camera_world_to_camera(c) : Matrix4::identity();
}

RADICAL_ICALL("UnityEngine.Camera::get_projectionMatrix_Injected(System.IntPtr,UnityEngine.Matrix4x4&)", void,
              camera_get_proj, (intptr_t self, Matrix4* ret)) {
    Camera* c = object_cast<Camera>(self);
    if (ret) *ret = c ? render::camera_projection(c) : Matrix4::identity();
}

RADICAL_ICALL("UnityEngine.Camera::get_scaledPixelWidth_Injected(System.IntPtr)", int32_t, camera_get_scaled_pw, (intptr_t self)) {
    Camera* c = object_cast<Camera>(self);
    return c ? int32_t(std::lround(render::camera_pixel_rect(c).width)) : 0;
}

RADICAL_ICALL("UnityEngine.Camera::get_scaledPixelHeight_Injected(System.IntPtr)", int32_t, camera_get_scaled_ph, (intptr_t self)) {
    Camera* c = object_cast<Camera>(self);
    return c ? int32_t(std::lround(render::camera_pixel_rect(c).height)) : 0;
}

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
    return -1;  // Camera.eventMask defaults to every layer
}

RADICAL_ICALL("UnityEngine.Camera::get_targetDisplay_Injected(System.IntPtr)", int32_t, camera_get_target_display,
              (intptr_t self)) {
    return 0;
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
