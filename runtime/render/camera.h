// The native Camera (UnityEngine.Camera): what the renderer draws a camera's view from (render/renderer.h).
#pragma once

#include <cstdint>

#include "core/math.h"
#include "core/object.h"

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
    bool use_physical_properties = false;
    // Camera.depthTextureMode (DepthTextureMode flags: 1 Depth, 2 DepthNormals, 4 MotionVectors); never serialized.
    // Depth sets _CameraDepthTexture before the camera draws (render::camera_depth_texture).
    int32_t depth_texture_mode = 0;
    Vector2 lens_shift{0, 0};  // a physical perspective camera's, in sensor sizes
};

RADICAL_OBJECT_CAST_CLASS_ID(Camera, ClassID::Camera);

}  // namespace radical
