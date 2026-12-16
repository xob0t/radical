// The native Camera (UnityEngine.Camera): what the renderer draws a camera's view from (render/renderer.h).
#pragma once

#include <cstdint>

#include "core/math.h"
#include "core/object.h"
#include "render/matrix.h"

namespace radical {

class Camera final : public Behaviour {
public:
    Camera() : Behaviour(ClassID::Camera, DeferRegister{}) { register_object(); }
    ~Camera() override { begin_destroy(); }
    float depth = 0;
    float field_of_view = 60.0f;
    float orthographic_size = 5;
    bool orthographic = true;
    float near_clip = 0.3f;
    float far_clip = 1000;
    int32_t clear_flags = 1;
    uint32_t culling_mask = 0xffffffffu;
    Color background{0, 0, 0, 0};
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

}  // namespace radical
