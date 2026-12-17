// Light, RenderSettings and QualitySettings.pixelLightCount icalls (render/lighting.h).
#include "core/object.h"
#include "render/lighting.h"
#include "render/objects.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

using namespace radical;
using render::Light;
using render::LightBakingOutput;
using render::RenderSettings;

namespace {

Light* light(intptr_t self) { return object_cast<Light>(self); }

// A setter that changes what the frame's lights are.
template <class T, class V>
void set_light(intptr_t self, T Light::*field, V value) {
    if (Light* l = light(self)) {
        l->*field = T(value);
        render::note_light_changed();
    }
}

RenderSettings& rs() { return render::active_render_settings(); }

}  // namespace

// --- Light ---------------------------------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Light::get_bakingOutput_Injected(System.IntPtr,UnityEngine.LightBakingOutput&)", void,
              light_get_baking, (intptr_t self, LightBakingOutput* value)) {
    Light* l = light(self);
    if (value) *value = l ? l->baking : LightBakingOutput{};
}
RADICAL_ICALL("UnityEngine.Light::set_bakingOutput_Injected(System.IntPtr,UnityEngine.LightBakingOutput&)", void,
              light_set_baking, (intptr_t self, const LightBakingOutput* value)) {
    if (value) set_light(self, &Light::baking, *value);
}
RADICAL_ICALL("UnityEngine.Light::get_bakingOutput_Injected(UnityEngine.LightBakingOutput&)", void,
              light_get_baking_direct, (Il2CppObject* self, LightBakingOutput* value)) {
    light_get_baking(managed::cached_ptr(self), value);
}
RADICAL_ICALL("UnityEngine.Light::set_bakingOutput_Injected(UnityEngine.LightBakingOutput&)", void,
              light_set_baking_direct, (Il2CppObject* self, const LightBakingOutput* value)) {
    light_set_baking(managed::cached_ptr(self), value);
}

RADICAL_ICALL("UnityEngine.Light::get_type_Injected(System.IntPtr)", int32_t, light_get_type, (intptr_t self)) {
    Light* l = light(self);
    return l ? l->type : int32_t(Light::Point);
}
RADICAL_ICALL("UnityEngine.Light::set_type_Injected(System.IntPtr,UnityEngine.LightType)", void, light_set_type,
              (intptr_t self, int32_t v)) {
    set_light(self, &Light::type, v);
}

RADICAL_ICALL("UnityEngine.Light::get_color_Injected(System.IntPtr,UnityEngine.Color&)", void, light_get_color,
              (intptr_t self, Color* ret)) {
    Light* l = light(self);
    if (ret) *ret = l ? l->color : Color{1, 1, 1, 1};
}
RADICAL_ICALL("UnityEngine.Light::set_color_Injected(System.IntPtr,UnityEngine.Color&)", void, light_set_color,
              (intptr_t self, const Color* v)) {
    if (v) set_light(self, &Light::color, *v);
}

RADICAL_ICALL("UnityEngine.Light::get_intensity_Injected(System.IntPtr)", float, light_get_intensity, (intptr_t self)) {
    Light* l = light(self);
    return l ? l->intensity : 0.0f;
}
RADICAL_ICALL("UnityEngine.Light::set_intensity_Injected(System.IntPtr,System.Single)", void, light_set_intensity,
              (intptr_t self, float v)) {
    set_light(self, &Light::intensity, v < 0.0f ? 0.0f : v);
}

RADICAL_ICALL("UnityEngine.Light::get_range_Injected(System.IntPtr)", float, light_get_range, (intptr_t self)) {
    Light* l = light(self);
    return l ? l->range : 0.0f;
}
RADICAL_ICALL("UnityEngine.Light::set_range_Injected(System.IntPtr,System.Single)", void, light_set_range,
              (intptr_t self, float v)) {
    set_light(self, &Light::range, v);
}

RADICAL_ICALL("UnityEngine.Light::get_spotAngle_Injected(System.IntPtr)", float, light_get_spot_angle, (intptr_t self)) {
    Light* l = light(self);
    return l ? l->spot_angle : 30.0f;
}
RADICAL_ICALL("UnityEngine.Light::set_spotAngle_Injected(System.IntPtr,System.Single)", void, light_set_spot_angle,
              (intptr_t self, float v)) {
    set_light(self, &Light::spot_angle, v);
}

RADICAL_ICALL("UnityEngine.Light::get_innerSpotAngle_Injected(System.IntPtr)", float, light_get_inner_spot_angle,
              (intptr_t self)) {
    Light* l = light(self);
    return l ? l->inner_spot_angle : 21.80208f;
}
RADICAL_ICALL("UnityEngine.Light::set_innerSpotAngle_Injected(System.IntPtr,System.Single)", void,
              light_set_inner_spot_angle, (intptr_t self, float v)) {
    set_light(self, &Light::inner_spot_angle, v);
}

RADICAL_ICALL("UnityEngine.Light::get_cullingMask_Injected(System.IntPtr)", int32_t, light_get_culling_mask,
              (intptr_t self)) {
    Light* l = light(self);
    return l ? int32_t(l->culling_mask) : -1;
}
RADICAL_ICALL("UnityEngine.Light::set_cullingMask_Injected(System.IntPtr,System.Int32)", void, light_set_culling_mask,
              (intptr_t self, int32_t v)) {
    set_light(self, &Light::culling_mask, uint32_t(v));
}

RADICAL_ICALL("UnityEngine.Light::get_renderingLayerMask_Injected(System.IntPtr)", int32_t,
              light_get_rendering_layer_mask, (intptr_t self)) {
    Light* l = light(self);
    return l ? int32_t(l->rendering_layer_mask) : 1;
}
RADICAL_ICALL("UnityEngine.Light::set_renderingLayerMask_Injected(System.IntPtr,System.Int32)", void,
              light_set_rendering_layer_mask, (intptr_t self, int32_t v)) {
    set_light(self, &Light::rendering_layer_mask, uint32_t(v));
}

RADICAL_ICALL("UnityEngine.Light::get_renderMode_Injected(System.IntPtr)", int32_t, light_get_render_mode,
              (intptr_t self)) {
    Light* l = light(self);
    return l ? l->render_mode : int32_t(Light::Auto);
}
RADICAL_ICALL("UnityEngine.Light::set_renderMode_Injected(System.IntPtr,UnityEngine.LightRenderMode)", void,
              light_set_render_mode, (intptr_t self, int32_t v)) {
    set_light(self, &Light::render_mode, v);
}

RADICAL_ICALL("UnityEngine.Light::get_bounceIntensity_Injected(System.IntPtr)", float, light_get_bounce_intensity,
              (intptr_t self)) {
    Light* l = light(self);
    return l ? l->bounce_intensity : 1.0f;
}
RADICAL_ICALL("UnityEngine.Light::set_bounceIntensity_Injected(System.IntPtr,System.Single)", void,
              light_set_bounce_intensity, (intptr_t self, float v)) {
    set_light(self, &Light::bounce_intensity, v);
}

RADICAL_ICALL("UnityEngine.Light::get_colorTemperature_Injected(System.IntPtr)", float, light_get_color_temperature,
              (intptr_t self)) {
    Light* l = light(self);
    return l ? l->color_temperature : 6570.0f;
}
RADICAL_ICALL("UnityEngine.Light::set_colorTemperature_Injected(System.IntPtr,System.Single)", void,
              light_set_color_temperature, (intptr_t self, float v)) {
    set_light(self, &Light::color_temperature, v);
}
RADICAL_ICALL("UnityEngine.Light::get_useColorTemperature_Injected(System.IntPtr)", bool,
              light_get_use_color_temperature, (intptr_t self)) {
    Light* l = light(self);
    return l && l->use_color_temperature;
}
RADICAL_ICALL("UnityEngine.Light::set_useColorTemperature_Injected(System.IntPtr,System.Boolean)", void,
              light_set_use_color_temperature, (intptr_t self, bool v)) {
    set_light(self, &Light::use_color_temperature, v);
}

// Legacy deferred lighting on PC supports one directional shadow map.
RADICAL_ICALL("UnityEngine.Light::get_shadows_Injected(System.IntPtr)", int32_t, light_get_shadows, (intptr_t self)) {
    Light* l = light(self);
    return l ? l->shadows : 0;
}
RADICAL_ICALL("UnityEngine.Light::set_shadows_Injected(System.IntPtr,UnityEngine.LightShadows)", void,
              light_set_shadows, (intptr_t self, int32_t v)) {
    if (Light* l = light(self)) l->shadows = v;
}
RADICAL_ICALL("UnityEngine.Light::get_shadowResolution_Injected(System.IntPtr)", int32_t, light_get_shadow_resolution,
              (intptr_t self)) {
    Light* l = light(self);
    return l ? l->shadow_resolution : -1;
}
RADICAL_ICALL("UnityEngine.Light::set_shadowResolution_Injected(System.IntPtr,UnityEngine.Rendering.LightShadowResolution)",
              void, light_set_shadow_resolution, (intptr_t self, int32_t v)) {
    if (Light* l = light(self)) l->shadow_resolution = v;
}
RADICAL_ICALL("UnityEngine.Light::get_shadowCustomResolution_Injected(System.IntPtr)", int32_t,
              light_get_shadow_custom_resolution, (intptr_t self)) {
    Light* l = light(self);
    return l ? l->shadow_custom_resolution : -1;
}
RADICAL_ICALL("UnityEngine.Light::set_shadowCustomResolution_Injected(System.IntPtr,System.Int32)", void,
              light_set_shadow_custom_resolution, (intptr_t self, int32_t v)) {
    if (Light* l = light(self)) l->shadow_custom_resolution = v;
}
RADICAL_ICALL("UnityEngine.Light::get_shadowStrength_Injected(System.IntPtr)", float, light_get_shadow_strength,
              (intptr_t self)) {
    Light* l = light(self);
    return l ? l->shadow_strength : 1.0f;
}
RADICAL_ICALL("UnityEngine.Light::set_shadowStrength_Injected(System.IntPtr,System.Single)", void,
              light_set_shadow_strength, (intptr_t self, float v)) {
    if (Light* l = light(self)) l->shadow_strength = v;
}
RADICAL_ICALL("UnityEngine.Light::get_shadowBias_Injected(System.IntPtr)", float, light_get_shadow_bias,
              (intptr_t self)) {
    Light* l = light(self);
    return l ? l->shadow_bias : 0.05f;
}
RADICAL_ICALL("UnityEngine.Light::set_shadowBias_Injected(System.IntPtr,System.Single)", void, light_set_shadow_bias,
              (intptr_t self, float v)) {
    if (Light* l = light(self)) l->shadow_bias = v;
}
RADICAL_ICALL("UnityEngine.Light::get_shadowNormalBias_Injected(System.IntPtr)", float, light_get_shadow_normal_bias,
              (intptr_t self)) {
    Light* l = light(self);
    return l ? l->shadow_normal_bias : 0.4f;
}
RADICAL_ICALL("UnityEngine.Light::set_shadowNormalBias_Injected(System.IntPtr,System.Single)", void,
              light_set_shadow_normal_bias, (intptr_t self, float v)) {
    if (Light* l = light(self)) l->shadow_normal_bias = v;
}
RADICAL_ICALL("UnityEngine.Light::get_shadowNearPlane_Injected(System.IntPtr)", float, light_get_shadow_near_plane,
              (intptr_t self)) {
    Light* l = light(self);
    return l ? l->shadow_near_plane : 0.2f;
}
RADICAL_ICALL("UnityEngine.Light::set_shadowNearPlane_Injected(System.IntPtr,System.Single)", void,
              light_set_shadow_near_plane, (intptr_t self, float v)) {
    if (Light* l = light(self)) l->shadow_near_plane = v;
}

RADICAL_ICALL("UnityEngine.Light::get_cookie_Injected(System.IntPtr)", intptr_t, light_get_cookie, (intptr_t self)) {
    Light* l = light(self);
    return managed::return_object(l ? l->cookie() : nullptr);
}
RADICAL_ICALL("UnityEngine.Light::set_cookie_Injected(System.IntPtr,System.IntPtr)", void, light_set_cookie,
              (intptr_t self, intptr_t cookie)) {
    Object* c = object_from_ptr(cookie);
    set_light(self, &Light::cookie_id, c ? c->instance_id : 0);
}

RADICAL_ICALL("UnityEngine.Light::get_cookieSize2D_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              light_get_cookie_size_2d, (intptr_t self, Vector2* ret)) {
    Light* l = light(self);
    const float s = l ? l->cookie_size : 10.0f;
    if (ret) *ret = {s, s};
}
RADICAL_ICALL("UnityEngine.Light::set_cookieSize2D_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              light_set_cookie_size_2d, (intptr_t self, const Vector2* v)) {
    if (v) set_light(self, &Light::cookie_size, v->x);
}

#ifndef __vita__
// Unity 2020 passes a managed receiver, even for the injected Color accessors.
// Forward to the native bindings so both paths invalidate the same lighting caches.
#define DIRECT_LIGHT_PROPERTY(name, type, managed_type, field)                                                     \
    RADICAL_ICALL("UnityEngine.Light::get_" #name "()", type, light_get_##field##_direct, (Il2CppObject* self)) { \
        return light_get_##field(managed::cached_ptr(self));                                                      \
    }                                                                                                             \
    RADICAL_ICALL("UnityEngine.Light::set_" #name "(" managed_type ")", void, light_set_##field##_direct,          \
                  (Il2CppObject* self, type value)) {                                                             \
        light_set_##field(managed::cached_ptr(self), value);                                                      \
    }

DIRECT_LIGHT_PROPERTY(type, int32_t, "UnityEngine.LightType", type)
DIRECT_LIGHT_PROPERTY(intensity, float, "System.Single", intensity)
DIRECT_LIGHT_PROPERTY(range, float, "System.Single", range)
DIRECT_LIGHT_PROPERTY(spotAngle, float, "System.Single", spot_angle)
DIRECT_LIGHT_PROPERTY(shadows, int32_t, "UnityEngine.LightShadows", shadows)
DIRECT_LIGHT_PROPERTY(shadowResolution, int32_t, "UnityEngine.Rendering.LightShadowResolution", shadow_resolution)
DIRECT_LIGHT_PROPERTY(shadowCustomResolution, int32_t, "System.Int32", shadow_custom_resolution)
DIRECT_LIGHT_PROPERTY(shadowStrength, float, "System.Single", shadow_strength)
DIRECT_LIGHT_PROPERTY(shadowBias, float, "System.Single", shadow_bias)
DIRECT_LIGHT_PROPERTY(shadowNormalBias, float, "System.Single", shadow_normal_bias)
DIRECT_LIGHT_PROPERTY(shadowNearPlane, float, "System.Single", shadow_near_plane)
#undef DIRECT_LIGHT_PROPERTY

RADICAL_ICALL("UnityEngine.Light::get_color_Injected(UnityEngine.Color&)", void, light_get_color_direct,
              (Il2CppObject* self, Color* ret)) {
    light_get_color(managed::cached_ptr(self), ret);
}
RADICAL_ICALL("UnityEngine.Light::set_color_Injected(UnityEngine.Color&)", void, light_set_color_direct,
              (Il2CppObject* self, const Color* value)) {
    light_set_color(managed::cached_ptr(self), value);
}
#endif

// --- RenderSettings (the active scene's) ---------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.RenderSettings::get_skybox_Injected()", intptr_t, render_settings_get_skybox, ()) {
    return managed::return_object(rs().skybox());
}
RADICAL_ICALL("UnityEngine.RenderSettings::set_skybox_Injected(System.IntPtr)", void, render_settings_set_skybox,
              (intptr_t value)) {
    auto* m = object_cast<render::Material>(value);
    rs().skybox_id = m ? m->instance_id : 0;
}
RADICAL_ICALL("UnityEngine.RenderSettings::get_skybox()", Il2CppObject*, render_settings_get_skybox_direct, ()) {
    return managed::wrapper_of(rs().skybox());
}
RADICAL_ICALL("UnityEngine.RenderSettings::set_skybox(UnityEngine.Material)", void, render_settings_set_skybox_direct,
              (Il2CppObject* value)) {
    render_settings_set_skybox(managed::cached_ptr(value));
}

RADICAL_ICALL("UnityEngine.RenderSettings::get_ambientMode()", int32_t, render_settings_get_ambient_mode, ()) {
    return rs().ambient_mode;
}
RADICAL_ICALL("UnityEngine.RenderSettings::set_ambientMode(UnityEngine.Rendering.AmbientMode)", void,
              render_settings_set_ambient_mode, (int32_t v)) {
    rs().ambient_mode = v;
    rs().changed();
}

// RenderSettings.ambientLight is the flat ambient: the sky colour.
RADICAL_ICALL("UnityEngine.RenderSettings::get_ambientLight_Injected(UnityEngine.Color&)", void,
              render_settings_get_ambient_light, (Color* ret)) {
    if (ret) *ret = rs().ambient_sky;
}
RADICAL_ICALL("UnityEngine.RenderSettings::set_ambientLight_Injected(UnityEngine.Color&)", void,
              render_settings_set_ambient_light, (const Color* v)) {
    if (!v) return;
    rs().ambient_sky = *v;
    rs().changed();
}
RADICAL_ICALL("UnityEngine.RenderSettings::get_ambientSkyColor_Injected(UnityEngine.Color&)", void,
              render_settings_get_ambient_sky, (Color* ret)) {
    if (ret) *ret = rs().ambient_sky;
}
RADICAL_ICALL("UnityEngine.RenderSettings::set_ambientSkyColor_Injected(UnityEngine.Color&)", void,
              render_settings_set_ambient_sky, (const Color* v)) {
    if (!v) return;
    rs().ambient_sky = *v;
    rs().changed();
}
RADICAL_ICALL("UnityEngine.RenderSettings::get_ambientEquatorColor_Injected(UnityEngine.Color&)", void,
              render_settings_get_ambient_equator, (Color* ret)) {
    if (ret) *ret = rs().ambient_equator;
}
RADICAL_ICALL("UnityEngine.RenderSettings::set_ambientEquatorColor_Injected(UnityEngine.Color&)", void,
              render_settings_set_ambient_equator, (const Color* v)) {
    if (!v) return;
    rs().ambient_equator = *v;
    rs().changed();
}
RADICAL_ICALL("UnityEngine.RenderSettings::get_ambientGroundColor_Injected(UnityEngine.Color&)", void,
              render_settings_get_ambient_ground, (Color* ret)) {
    if (ret) *ret = rs().ambient_ground;
}
RADICAL_ICALL("UnityEngine.RenderSettings::set_ambientGroundColor_Injected(UnityEngine.Color&)", void,
              render_settings_set_ambient_ground, (const Color* v)) {
    if (!v) return;
    rs().ambient_ground = *v;
    rs().changed();
}
RADICAL_ICALL("UnityEngine.RenderSettings::get_ambientIntensity()", float, render_settings_get_ambient_intensity, ()) {
    return rs().ambient_intensity;
}
RADICAL_ICALL("UnityEngine.RenderSettings::set_ambientIntensity(System.Single)", void,
              render_settings_set_ambient_intensity, (float v)) {
    rs().ambient_intensity = v;
    rs().changed();
}

RADICAL_ICALL("UnityEngine.RenderSettings::get_fog()", bool, render_settings_get_fog, ()) { return rs().fog; }
RADICAL_ICALL("UnityEngine.RenderSettings::set_fog(System.Boolean)", void, render_settings_set_fog, (bool v)) {
    rs().fog = v;
}
RADICAL_ICALL("UnityEngine.RenderSettings::get_fogMode()", int32_t, render_settings_get_fog_mode, ()) {
    return rs().fog_mode;
}
RADICAL_ICALL("UnityEngine.RenderSettings::set_fogMode(UnityEngine.FogMode)", void, render_settings_set_fog_mode,
              (int32_t v)) {
    rs().fog_mode = v;
}
RADICAL_ICALL("UnityEngine.RenderSettings::get_fogColor_Injected(UnityEngine.Color&)", void,
              render_settings_get_fog_color, (Color* ret)) {
    if (ret) *ret = rs().fog_color;
}
RADICAL_ICALL("UnityEngine.RenderSettings::set_fogColor_Injected(UnityEngine.Color&)", void,
              render_settings_set_fog_color, (const Color* v)) {
    if (v) rs().fog_color = *v;
}
RADICAL_ICALL("UnityEngine.RenderSettings::get_fogDensity()", float, render_settings_get_fog_density, ()) {
    return rs().fog_density;
}
RADICAL_ICALL("UnityEngine.RenderSettings::set_fogDensity(System.Single)", void, render_settings_set_fog_density,
              (float v)) {
    rs().fog_density = v;
}
RADICAL_ICALL("UnityEngine.RenderSettings::get_fogStartDistance()", float, render_settings_get_fog_start, ()) {
    return rs().fog_start;
}
RADICAL_ICALL("UnityEngine.RenderSettings::set_fogStartDistance(System.Single)", void, render_settings_set_fog_start,
              (float v)) {
    rs().fog_start = v;
}
RADICAL_ICALL("UnityEngine.RenderSettings::get_fogEndDistance()", float, render_settings_get_fog_end, ()) {
    return rs().fog_end;
}
RADICAL_ICALL("UnityEngine.RenderSettings::set_fogEndDistance(System.Single)", void, render_settings_set_fog_end,
              (float v)) {
    rs().fog_end = v;
}

// --- QualitySettings -----------------------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.QualitySettings::get_pixelLightCount()", int32_t, quality_get_pixel_light_count, ()) {
    return render::pixel_light_count();
}
RADICAL_ICALL("UnityEngine.QualitySettings::set_pixelLightCount(System.Int32)", void, quality_set_pixel_light_count,
              (int32_t v)) {
    render::set_pixel_light_count(v);
}
