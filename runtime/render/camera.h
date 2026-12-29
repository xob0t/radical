// The native Camera (UnityEngine.Camera): what the renderer draws a camera's view from (render/renderer.h).
#pragma once

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "core/math.h"
#include "core/object.h"
#include "render/matrix.h"

namespace radical {

class Camera final : public Behaviour {
public:
    struct CommandBufferRef {
        int32_t event = 0;
        intptr_t handle = 0;
        void* gc_handle = nullptr;
        Il2CppObject* fallback_obj = nullptr;
    };
    static inline void (*retire_command_buffers_hook)(Camera*) = nullptr;

    inline Camera();
    ~Camera() override {
        if (!retired_ && retire_command_buffers_hook && !command_buffers.empty()) retire_command_buffers_hook(this);
        command_buffers.clear();
        begin_destroy();
    }
    void on_retire() override {
        enable_order = 0;
        if (retire_command_buffers_hook && !command_buffers.empty()) retire_command_buffers_hook(this);
        command_buffers.clear();
        Behaviour::on_retire();
    }
    // Monotonic sequence stamped when this camera becomes active-and-enabled (or re-inserted via
    // Camera.depth), cleared to 0 when inactive, disabled, or retired. Matches Unity's
    // RenderManager::AddCamera order for equal-depth cameras (both rendering and Camera.allCameras).
    uint64_t enable_order = 0;
    float depth = 0;
    float field_of_view = 60.0f;
    float orthographic_size = 5;
    bool orthographic = false;
    float near_clip = 0.3f;
    float far_clip = 1000;
    int32_t clear_flags = 1;
    uint32_t culling_mask = 0xffffffffu;
    Color background{49.0f / 255.0f, 77.0f / 255.0f, 121.0f / 255.0f, 0.0f};
    Rect rect{0, 0, 1, 1};
    Object* target_texture = nullptr;
    float aspect = 0;  // Camera.aspect a script set; 0 = implicit (the pixel rect's), as after ResetAspect
    // Camera.allowHDR: with image effects, the camera draws into a half-float target where the device has them
    // (render::camera_effect_format).
    bool allow_hdr = true;
    static constexpr int32_t DeferredLighting = 2;
    int32_t rendering_path = -1;  // RenderingPath.UsePlayerSettings
    bool use_physical_properties = false;
    // Camera.depthTextureMode (DepthTextureMode flags: 1 Depth, 2 DepthNormals, 4 MotionVectors); never serialized.
    // Depth sets _CameraDepthTexture before the camera draws (render::camera_depth_texture).
    int32_t depth_texture_mode = 0;
    Vector2 lens_shift{0, 0};  // a physical perspective camera's, in sensor sizes
    bool allow_msaa = true;
    bool use_occlusion_culling = true;
    bool use_jittered_proj_for_transparent = true;
    int32_t camera_type = 1;       // CameraType.Game
    int32_t event_mask = -1;       // all layers
    int32_t target_display = 0;
    int32_t stereo_target_eye = 3; // StereoTargetEyeMask.Both
    static constexpr int32_t TransparencySortDefault = 0;
    static constexpr int32_t TransparencySortPerspective = 1;
    static constexpr int32_t TransparencySortOrthographic = 2;
    static constexpr int32_t TransparencySortCustomAxis = 3;
    int32_t transparency_sort_mode = TransparencySortDefault;
    Vector3 transparency_sort_axis{0.0f, 0.0f, 1.0f};
    bool has_custom_transparency_sort_mode = false;
    bool has_custom_transparency_sort_axis = false;
    void set_transparency_sort_mode(int32_t mode) {
        transparency_sort_mode = mode;
        has_custom_transparency_sort_mode = true;
    }
    void set_transparency_sort_axis(const Vector3& axis) {
        transparency_sort_axis = axis;
        has_custom_transparency_sort_axis = true;
    }
    void reset_transparency_sort_settings() {
        transparency_sort_mode = TransparencySortDefault;
        transparency_sort_axis = {0.0f, 0.0f, 1.0f};
        has_custom_transparency_sort_mode = false;
        has_custom_transparency_sort_axis = false;
    }
    bool has_custom_projection = false;
    render::Matrix4 custom_projection = render::Matrix4::identity();
    bool has_custom_world_to_camera = false;
    render::Matrix4 custom_world_to_camera = render::Matrix4::identity();
    bool has_non_jittered_projection = false;
    render::Matrix4 non_jittered_projection = render::Matrix4::identity();
    int32_t replacement_shader_id = 0;
    std::string replacement_tag;
    std::vector<CommandBufferRef> command_buffers;

    // Main-thread geometry cache for camera_world_to_local / camera_world_to_camera /
    // camera_pixel_rect / camera_aspect / camera_projection / camera_world_to_viewport /
    // camera_screen_to_world. Validated against live transform pose, projection settings,
    // rect, target texture dimensions, and screen size (avoids __emutls_get_address and
    // per-call tan()/inverse()/matmul recomputation).
    struct GeoCache {
        struct Pose {
            Vector3 position{0, 0, 0};
            Quaternion rotation{0, 0, 0, 1};
        };
        static_assert(sizeof(Pose) == 7 * sizeof(float), "Pose must have no padding");

        bool view_valid = false;
        Pose pose{};
        render::Matrix4 world_to_local = render::Matrix4::identity();
        render::Matrix4 world_to_camera = render::Matrix4::identity();

        bool proj_valid = false;
        int target_w = 0;
        int target_h = 0;
        Rect rect{0, 0, 1, 1};
        float aspect_setting = 0;
        float fov = 0;
        float ortho_size = 0;
        float near_clip = 0;
        float far_clip = 0;
        Vector2 lens_shift{0, 0};
        uint8_t proj_flags = 0;  // bit 0: orthographic, bit 1: use_physical_properties, bit 2: to_texture
        Rect pixel_rect{0, 0, 0, 0};
        float computed_aspect = 1.0f;
        render::Matrix4 projection = render::Matrix4::identity();
    };
    mutable GeoCache geo_cache;
};

RADICAL_OBJECT_CAST_CLASS_ID(Camera, ClassID::Camera);

// Resolved transparent-queue sort configuration for a camera pass (applies only to queue > 2500;
// opaque sorting always follows the camera's own projection).
struct ResolvedTransparencySort {
    bool use_axis = false;  // true for Orthographic / CustomAxis; false for Perspective (Euclidean distance)
    bool z_fwd = false;     // true when use_axis and axis == (0, 0, 1) -> fast path (wp.z - cam_pos.z)
    Vector3 axis{0.0f, 0.0f, 1.0f};
};

inline ResolvedTransparencySort resolve_transparency_sort(const Camera* cam, const Vector3& cam_fwd,
                                                          int32_t global_mode, const Vector3& global_axis) {
    int32_t mode = (cam && cam->has_custom_transparency_sort_mode) ? cam->transparency_sort_mode : global_mode;
    if (mode == Camera::TransparencySortDefault) {
        mode = (cam && cam->orthographic) ? Camera::TransparencySortOrthographic
                                          : Camera::TransparencySortPerspective;
    }
    ResolvedTransparencySort r;
    if (mode == Camera::TransparencySortOrthographic) {
        r.use_axis = true;
        r.axis = cam_fwd;
        r.z_fwd = (r.axis.x == 0.0f && r.axis.y == 0.0f && r.axis.z == 1.0f);
    } else if (mode == Camera::TransparencySortCustomAxis) {
        r.use_axis = true;
        Vector3 raw = (cam && cam->has_custom_transparency_sort_axis) ? cam->transparency_sort_axis : global_axis;
        const float len2 = raw.x * raw.x + raw.y * raw.y + raw.z * raw.z;
        if (len2 > 1e-12f && std::isfinite(len2)) {
            if (std::fabs(len2 - 1.0f) > 1e-6f) {
                const float inv = 1.0f / std::sqrt(len2);
                raw.x *= inv;
                raw.y *= inv;
                raw.z *= inv;
            }
            r.axis = raw;
        } else {
            r.axis = {0.0f, 0.0f, 0.0f};
        }
        r.z_fwd = (r.axis.x == 0.0f && r.axis.y == 0.0f && r.axis.z == 1.0f);
    } else {
        r.use_axis = false;
    }
    return r;
}

inline bool camera_is_active_and_enabled(const Camera* c) {
    return c && !c->is_destroyed() && !c->destroying && !c->persistent_asset && c->enabled && c->game_object &&
           !c->game_object->is_destroyed() && !c->game_object->destroying && !c->game_object->persistent_asset &&
           c->game_object->active_in_hierarchy();
}

inline void reset_camera_enable_order(Camera* c) {
    if (c) c->enable_order = 0;
}

inline bool sync_camera_enable_order(Camera* c) {
    if (!c) return false;
    if (camera_is_active_and_enabled(c)) {
        if (c->enable_order == 0) c->enable_order = next_camera_enable_seq();
        return true;
    }
    c->enable_order = 0;
    return false;
}

inline void restamp_camera_enable_order(Camera* c) {
    if (!c) return;
    if (camera_is_active_and_enabled(c)) {
        c->enable_order = next_camera_enable_seq();
    } else {
        c->enable_order = 0;
    }
}

// Unity's RenderManager::m_Cameras order: depth ascending, then enable_order (AddCamera order),
// with creation order as final deterministic tie-breaker.
inline bool camera_depth_order_less(const Camera* a, const Camera* b) {
    if (a->depth != b->depth) return a->depth < b->depth;
    if (a->enable_order != b->enable_order) return a->enable_order < b->enable_order;
    return a->creation < b->creation;
}

inline void on_camera_activity_changed(GameObject* go) {
    if (!go || !go->has_activity_observer(GameObject::kObserverCamera)) return;
    for (Component* c : go->components) {
        if (c && c->class_id == ClassID::Camera) sync_camera_enable_order(static_cast<Camera*>(c));
    }
}

inline void on_camera_attached_or_unlinked(Component* c) {
    if (!c || c->class_id != ClassID::Camera) return;
    sync_camera_enable_order(static_cast<Camera*>(c));
}

inline void ensure_camera_hooks() {
    static const bool installed = []() {
        add_game_object_activity_hook(on_camera_activity_changed);
        add_component_attach_hook(on_camera_attached_or_unlinked);
        for (Object* o : objects_of_class_raw(ClassID::Camera)) {
            if (o) sync_camera_enable_order(static_cast<Camera*>(o));
        }
        return true;
    }();
    (void)installed;
}

inline Camera::Camera() : Behaviour(ClassID::Camera, DeferRegister{}) {
    ensure_camera_hooks();
    register_object();
}

}  // namespace radical
