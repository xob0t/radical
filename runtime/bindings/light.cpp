// Light, RenderSettings, Skybox and QualitySettings.pixelLightCount icalls (render/lighting.h).
#include <unordered_map>
#include <vector>

#include "bindings/direct.h"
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
        render::note_light_changed(l);
    }
}

RenderSettings& rs() { return render::active_render_settings(); }

render::Texture* light_cookie(intptr_t self) {
    Light* l = light(self);
    return l ? l->cookie() : nullptr;
}

// Per-Light attached CommandBuffers keyed by Light::instance_id. Entries hold GC handles when the
// managed GC handle API is active, and stale entries for destroyed Lights are pruned lazily.
struct LightCommandBufferEntry {
    int32_t light_event = 0;
    int32_t shadow_pass = 0;
    Il2CppGCHandle gc_handle = nullptr;
    Il2CppObject* raw_obj = nullptr;
};

std::unordered_map<int32_t, std::vector<LightCommandBufferEntry>>& light_command_buffers() {
    static std::unordered_map<int32_t, std::vector<LightCommandBufferEntry>> map;
    return map;
}

void release_light_cb_entry(LightCommandBufferEntry& e) {
    if (e.gc_handle && il2cpp::il2cpp_gchandle_free) il2cpp::il2cpp_gchandle_free(e.gc_handle);
    e.gc_handle = nullptr;
    e.raw_obj = nullptr;
}

void prune_destroyed_light_cbs() {
    auto& map = light_command_buffers();
    for (auto it = map.begin(); it != map.end();) {
        Object* obj = find_object(it->first);
        if (!obj || obj->is_destroyed() || obj->class_id != ClassID::Light) {
            for (auto& e : it->second) release_light_cb_entry(e);
            it = map.erase(it);
        } else {
            ++it;
        }
    }
}

Il2CppClass* command_buffer_class() {
    static Il2CppClass* k = managed::find_class("UnityEngine.Rendering", "CommandBuffer");
    return k;
}

// Per-Skybox component material override keyed by native Object::instance_id (Skybox components
// are currently represented as Placeholder objects).
std::unordered_map<int32_t, int32_t>& skybox_materials() {
    static std::unordered_map<int32_t, int32_t> map;
    return map;
}

void prune_destroyed_skyboxes() {
    auto& map = skybox_materials();
    for (auto it = map.begin(); it != map.end();) {
        Object* obj = find_object(it->first);
        if (!obj || obj->is_destroyed()) it = map.erase(it);
        else ++it;
    }
}

Light* find_default_sun_light() {
    ObjectSnapshot lights = objects_of_class_raw(ClassID::Light);
    Light* best = nullptr;
    float best_intensity = -1.0f;
    for (Object* o : lights) {
        if (!o || o->is_destroyed()) continue;
        auto* l = static_cast<Light*>(o);
        if (l->type != Light::Directional || !l->enabled) continue;
        if (l->game_object && !l->game_object->active_in_hierarchy()) continue;
        if (!best || l->intensity > best_intensity) {
            best = l;
            best_intensity = l->intensity;
        }
    }
    return best;
}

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
RADICAL_DIRECT_VOID1("UnityEngine.Light::get_bakingOutput_Injected(UnityEngine.LightBakingOutput&)",
                     light_get_baking_direct, light_get_baking, LightBakingOutput*)
RADICAL_DIRECT_VOID1("UnityEngine.Light::set_bakingOutput_Injected(UnityEngine.LightBakingOutput&)",
                     light_set_baking_direct, light_set_baking, const LightBakingOutput*)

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

RADICAL_ICALL("UnityEngine.Light::get_cookieSize_Injected(System.IntPtr)", float, light_get_cookie_size,
              (intptr_t self)) {
    Light* l = light(self);
    return l ? l->cookie_size : 10.0f;
}
RADICAL_ICALL("UnityEngine.Light::set_cookieSize_Injected(System.IntPtr,System.Single)", void, light_set_cookie_size,
              (intptr_t self, float v)) {
    if (Light* l = light(self)) {
        l->cookie_size = v;
        l->cookie_size_y = 0.0f;
        render::note_light_changed(l);
    }
}

RADICAL_ICALL("UnityEngine.Light::get_cookieSize2D_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              light_get_cookie_size_2d, (intptr_t self, Vector2* ret)) {
    Light* l = light(self);
    if (ret) *ret = l ? Vector2{l->cookie_size, l->effective_cookie_size_y()} : Vector2{10.0f, 10.0f};
}
RADICAL_ICALL("UnityEngine.Light::set_cookieSize2D_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              light_set_cookie_size_2d, (intptr_t self, const Vector2* v)) {
    if (v) {
        if (Light* l = light(self)) {
            l->cookie_size = v->x;
            l->cookie_size_y = v->y > 0.0f ? v->y : 0.0f;
            render::note_light_changed(l);
        }
    }
}

// Unity 2020 passes a managed receiver, even for the injected Color accessors.
// Forward to the native bindings so both paths invalidate the same lighting caches.
RADICAL_DIRECT_PROP("UnityEngine.Light", type, int32_t, "UnityEngine.LightType", light_get_type, light_set_type)
RADICAL_DIRECT_PROP("UnityEngine.Light", intensity, float, "System.Single", light_get_intensity, light_set_intensity)
RADICAL_DIRECT_PROP("UnityEngine.Light", range, float, "System.Single", light_get_range, light_set_range)
RADICAL_DIRECT_PROP("UnityEngine.Light", spotAngle, float, "System.Single", light_get_spot_angle, light_set_spot_angle)
RADICAL_DIRECT_PROP("UnityEngine.Light", shadows, int32_t, "UnityEngine.LightShadows", light_get_shadows, light_set_shadows)
RADICAL_DIRECT_PROP("UnityEngine.Light", shadowResolution, int32_t, "UnityEngine.Rendering.LightShadowResolution",
                    light_get_shadow_resolution, light_set_shadow_resolution)
RADICAL_DIRECT_PROP("UnityEngine.Light", shadowCustomResolution, int32_t, "System.Int32",
                    light_get_shadow_custom_resolution, light_set_shadow_custom_resolution)
RADICAL_DIRECT_PROP("UnityEngine.Light", shadowStrength, float, "System.Single", light_get_shadow_strength,
                    light_set_shadow_strength)
RADICAL_DIRECT_PROP("UnityEngine.Light", shadowBias, float, "System.Single", light_get_shadow_bias, light_set_shadow_bias)
RADICAL_DIRECT_PROP("UnityEngine.Light", shadowNormalBias, float, "System.Single", light_get_shadow_normal_bias,
                    light_set_shadow_normal_bias)
RADICAL_DIRECT_PROP("UnityEngine.Light", shadowNearPlane, float, "System.Single", light_get_shadow_near_plane,
                    light_set_shadow_near_plane)

RADICAL_DIRECT_VOID1("UnityEngine.Light::get_color_Injected(UnityEngine.Color&)", light_get_color_direct,
                     light_get_color, Color*)
RADICAL_DIRECT_VOID1("UnityEngine.Light::set_color_Injected(UnityEngine.Color&)", light_set_color_direct,
                     light_set_color, const Color*)
RADICAL_DIRECT_GET("UnityEngine.Light::get_bounceIntensity()", float, light_get_bounce_intensity_direct,
                   light_get_bounce_intensity)
RADICAL_DIRECT_GET_OBJ("UnityEngine.Light::get_cookie()", light_get_cookie_direct, light_cookie)
RADICAL_DIRECT_SET_OBJ("UnityEngine.Light::set_cookie(UnityEngine.Texture)", light_set_cookie_direct, light_set_cookie)
RADICAL_DIRECT_PROP("UnityEngine.Light", cullingMask, int32_t, "System.Int32", light_get_culling_mask,
                    light_set_culling_mask)
RADICAL_DIRECT_PROP("UnityEngine.Light", cookieSize, float, "System.Single", light_get_cookie_size,
                    light_set_cookie_size)

RADICAL_ICALL("UnityEngine.Light::AddCommandBuffer(UnityEngine.Rendering.LightEvent,UnityEngine.Rendering.CommandBuffer,UnityEngine.Rendering.ShadowMapPass)",
              void, light_add_command_buffer,
              (Il2CppObject* self, int32_t evt, Il2CppObject* buffer, int32_t shadow_pass_mask)) {
    Light* l = light(managed::cached_ptr(self));
    if (!l || !buffer) return;
    prune_destroyed_light_cbs();
    LightCommandBufferEntry entry{};
    entry.light_event = evt;
    entry.shadow_pass = shadow_pass_mask;
    if (il2cpp::il2cpp_gchandle_new) entry.gc_handle = il2cpp::il2cpp_gchandle_new(buffer, false);
    else entry.raw_obj = buffer;
    light_command_buffers()[l->instance_id].push_back(entry);
}

RADICAL_ICALL("UnityEngine.Light::GetCommandBuffers(UnityEngine.Rendering.LightEvent)", Il2CppArray*,
              light_get_command_buffers, (Il2CppObject* self, int32_t evt)) {
    Il2CppClass* cls = command_buffer_class();
    if (!cls) return nullptr;
    Light* l = light(managed::cached_ptr(self));
    std::vector<Il2CppObject*> matched;
    if (l) {
        auto& map = light_command_buffers();
        auto it = map.find(l->instance_id);
        if (it != map.end()) {
            for (const auto& e : it->second) {
                if (e.light_event != evt) continue;
                Il2CppObject* obj = (e.gc_handle && il2cpp::il2cpp_gchandle_get_target)
                                        ? il2cpp::il2cpp_gchandle_get_target(e.gc_handle)
                                        : e.raw_obj;
                if (obj) matched.push_back(obj);
            }
        }
    }
    Il2CppArray* arr = il2cpp::il2cpp_array_new(cls, matched.size());
    if (arr && !matched.empty()) {
        auto** slots = static_cast<Il2CppObject**>(managed::array_data(arr));
        for (size_t i = 0; i < matched.size(); ++i)
            managed::store_ref(reinterpret_cast<Il2CppObject*>(arr), &slots[i], matched[i]);
    }
    return arr;
}

RADICAL_ICALL("UnityEngine.Light::RemoveAllCommandBuffers()", void, light_remove_all_command_buffers,
              (Il2CppObject* self)) {
    Light* l = light(managed::cached_ptr(self));
    if (!l) return;
    auto& map = light_command_buffers();
    auto it = map.find(l->instance_id);
    if (it != map.end()) {
        for (auto& e : it->second) release_light_cb_entry(e);
        map.erase(it);
    }
}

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
RADICAL_DIRECT_VOID0("UnityEngine.RenderSettings::set_skybox(UnityEngine.Material)",
                     render_settings_set_skybox_direct, render_settings_set_skybox)

RADICAL_ICALL("UnityEngine.RenderSettings::get_sun()", Il2CppObject*, render_settings_get_sun_direct, ()) {
    return managed::wrapper_of(find_default_sun_light());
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

// --- Skybox --------------------------------------------------------------------------------------------------------

static render::Material* skybox_material_of(intptr_t self) {
    Object* sb = object_from_ptr(self);
    if (!sb) return nullptr;
    auto& map = skybox_materials();
    auto it = map.find(sb->instance_id);
    if (it == map.end() || !it->second) return nullptr;
    auto* mat = fast_object_cast<render::Material>(find_object(it->second));
    return (mat && !mat->is_destroyed()) ? mat : nullptr;
}

RADICAL_ICALL("UnityEngine.Skybox::get_material_Injected(System.IntPtr)", intptr_t, skybox_get_material,
              (intptr_t self)) {
    return managed::return_object(skybox_material_of(self));
}

RADICAL_ICALL("UnityEngine.Skybox::set_material_Injected(System.IntPtr,System.IntPtr)", void, skybox_set_material,
              (intptr_t self, intptr_t value)) {
    Object* sb = object_from_ptr(self);
    if (!sb) return;
    prune_destroyed_skyboxes();
    auto* mat = object_cast<render::Material>(value);
    if (mat && !mat->is_destroyed()) skybox_materials()[sb->instance_id] = mat->instance_id;
    else skybox_materials().erase(sb->instance_id);
}

RADICAL_DIRECT_GET_OBJ("UnityEngine.Skybox::get_material()", skybox_get_material_direct, skybox_material_of)
RADICAL_DIRECT_SET_OBJ("UnityEngine.Skybox::set_material(UnityEngine.Material)", skybox_set_material_direct,
                       skybox_set_material)

// --- QualitySettings -----------------------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.QualitySettings::get_pixelLightCount()", int32_t, quality_get_pixel_light_count, ()) {
    return render::pixel_light_count();
}
RADICAL_ICALL("UnityEngine.QualitySettings::set_pixelLightCount(System.Int32)", void, quality_set_pixel_light_count,
              (int32_t v)) {
    render::set_pixel_light_count(v);
}
