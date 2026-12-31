// The engine components' float properties an Animator can drive, by their serialized names (the bindings'
// attributes are CRC-32s of these). Transforms, GameObject.m_IsActive, m_Enabled, sprites, materials and script
// fields are bound in animator_binding.cpp; other modules register theirs with anim::register_float_property.
#include <algorithm>
#include <cmath>
#include <string>

#include "animation/animation.h"
#include "audio/audio.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/lighting.h"
#include "render/line.h"
#include "render/objects.h"
#include "render/sprite.h"
#include "render/tilemap.h"
#include "render/ui.h"

namespace radical::anim {

namespace {

using audio::AudioSourceComponent;
using render::CanvasGroup;
using render::Light;
using render::Renderer;
using render::SpriteMask;
using render::SpriteRenderer;
using render::Tilemap;

#define AS(c) static_cast<AudioSourceComponent*>(c)
#define LT(c) static_cast<Light*>(c)
#define SR(c) static_cast<SpriteRenderer*>(c)
#define R(c) static_cast<Renderer*>(c)
#define CG(c) static_cast<CanvasGroup*>(c)
#define RT(c) static_cast<RectTransform*>(c)
#define CAM(c) static_cast<Camera*>(c)
#define TM(c) static_cast<Tilemap*>(c)

void notify_audio_source(AudioSourceComponent* s) {
    if (audio::started()) {
        if (audio::Mixer* m = audio::mixer()) m->update_params(s->source);
    }
}

void set_audio_spatial_blend(Component* c, float v) {
    auto* s = AS(c);
    const float nv = std::isnan(v) ? 0.0f : std::clamp(v, 0.0f, 1.0f);
    if (s->spatial.blend == nv && !s->spatial.blend_curve) return;
    s->spatial.blend = nv;
    s->spatial.blend_curve.reset();
}

void set_audio_spread_turns(Component* c, float v) {
    auto* s = AS(c);
    const float nv = std::isnan(v) ? 0.0f : 360.0f * std::clamp(v, 0.0f, 1.0f);
    if (s->spatial.spread == nv && !s->spatial.spread_curve) return;
    s->spatial.spread = nv;
    s->spatial.spread_curve.reset();
}

void set_audio_spread_degrees(Component* c, float v) {
    auto* s = AS(c);
    const float nv = std::isnan(v) ? 0.0f : std::clamp(v, 0.0f, 360.0f);
    if (s->spatial.spread == nv && !s->spatial.spread_curve) return;
    s->spatial.spread = nv;
    s->spatial.spread_curve.reset();
}

void set_audio_reverb_zone_mix(Component* c, float v) {
    auto* s = AS(c);
    const float nv = std::isfinite(v) ? std::clamp(v, 0.0f, 1.1f) : 0.0f;
    if (s->spatial.zone_mix == nv && !s->spatial.zone_curve) return;
    s->spatial.zone_mix = nv;
    s->spatial.zone_curve.reset();
    audio::route_source(s);
}

void register_audio_source_properties() {
    constexpr int32_t kAudioSource = int32_t(ClassID::AudioSource);
    register_float_property(
        kAudioSource, "m_Volume", [](Component* c) -> float { return AS(c)->source.volume; },
        [](Component* c, float v) {
            auto* s = AS(c);
            const float nv = std::isnan(v) ? 0.0f : std::clamp(v, 0.0f, 1.0f);
            if (s->source.volume == nv) return;
            s->source.volume = nv;
            if (!s->source.mute && s->source.volume > 0.0f && s->spatial_deferred) audio::sync_source_spatial(s);
            notify_audio_source(s);
        },
        true);
    register_float_property(
        kAudioSource, "m_Pitch", [](Component* c) -> float { return AS(c)->source.pitch; },
        [](Component* c, float v) {
            auto* s = AS(c);
            if (!std::isfinite(v)) return;
            const float nv = std::clamp(v, -3.0f, 3.0f);
            if (s->source.pitch == nv) return;
            s->source.pitch = nv;
            notify_audio_source(s);
        },
        true);
    register_float_property(
        kAudioSource, "Priority", [](Component* c) -> float { return float(AS(c)->source.priority); },
        [](Component* c, float v) {
            auto* s = AS(c);
            if (!std::isfinite(v)) return;
            const int32_t nv = int32_t(std::clamp(v, 0.0f, 256.0f) + 0.5f);
            if (s->source.priority == nv) return;
            s->source.priority = nv;
            notify_audio_source(s);
        },
        true);
    register_float_property(
        kAudioSource, "Pan2D", [](Component* c) -> float { return AS(c)->source.pan; },
        [](Component* c, float v) {
            auto* s = AS(c);
            const float nv = std::isnan(v) ? 0.0f : std::clamp(v, -1.0f, 1.0f);
            if (s->source.pan == nv) return;
            s->source.pan = nv;
            notify_audio_source(s);
        },
        true);
    register_float_property(
        kAudioSource, "DopplerLevel", [](Component* c) -> float { return AS(c)->spatial.doppler_level; },
        [](Component* c, float v) {
            auto* s = AS(c);
            const float nv = std::isnan(v) ? 1.0f : std::clamp(v, 0.0f, 5.0f);
            if (s->spatial.doppler_level == nv) return;
            s->spatial.doppler_level = nv;
        },
        true);
    register_float_property(
        kAudioSource, "MinDistance", [](Component* c) -> float { return AS(c)->spatial.min_distance; },
        [](Component* c, float v) {
            auto* s = AS(c);
            if (!std::isfinite(v)) return;
            const float nv = std::clamp(v, 0.0f, s->spatial.max_distance);
            if (s->spatial.min_distance == nv) return;
            s->spatial.min_distance = nv;
        },
        true);
    register_float_property(
        kAudioSource, "MaxDistance", [](Component* c) -> float { return AS(c)->spatial.max_distance; },
        [](Component* c, float v) {
            auto* s = AS(c);
            if (!std::isfinite(v)) return;
            const float nv = std::max(v, s->spatial.min_distance);
            if (s->spatial.max_distance == nv) return;
            s->spatial.max_distance = nv;
        },
        true);
    register_float_property(
        kAudioSource, "Loop", [](Component* c) -> float { return AS(c)->source.loop ? 1.0f : 0.0f; },
        [](Component* c, float v) {
            auto* s = AS(c);
            const bool on = float_to_bool(v);
            if (s->source.loop == on) return;
            if (audio::started()) {
                if (audio::Mixer* m = audio::mixer()) m->set_loop(s->source, on);
            } else {
                s->source.loop = on;
            }
        },
        true);
    register_float_property(
        kAudioSource, "Mute", [](Component* c) -> float { return AS(c)->source.mute ? 1.0f : 0.0f; },
        [](Component* c, float v) {
            auto* s = AS(c);
            const bool on = float_to_bool(v);
            if (s->source.mute == on) return;
            s->source.mute = on;
            if (!on && s->source.volume > 0.0f && s->spatial_deferred) audio::sync_source_spatial(s);
            notify_audio_source(s);
        },
        true);
    register_float_property(
        kAudioSource, "BypassEffects", [](Component* c) -> float { return AS(c)->bypass_effects ? 1.0f : 0.0f; },
        [](Component* c, float v) {
            auto* s = AS(c);
            const bool on = float_to_bool(v);
            if (s->bypass_effects == on) return;
            s->bypass_effects = on;
            audio::refresh_filters(s->game_object);
        },
        true);
    register_float_property(
        kAudioSource, "BypassListenerEffects",
        [](Component* c) -> float { return AS(c)->bypass_listener_effects ? 1.0f : 0.0f; },
        [](Component* c, float v) { AS(c)->bypass_listener_effects = float_to_bool(v); }, true);
    register_float_property(
        kAudioSource, "BypassReverbZones",
        [](Component* c) -> float { return AS(c)->bypass_reverb_zones ? 1.0f : 0.0f; },
        [](Component* c, float v) {
            auto* s = AS(c);
            const bool on = float_to_bool(v);
            if (s->bypass_reverb_zones == on) return;
            s->bypass_reverb_zones = on;
            audio::route_source(s);
        },
        true);
    register_float_property(
        kAudioSource, "m_PlayOnAwake", [](Component* c) -> float { return AS(c)->play_on_awake ? 1.0f : 0.0f; },
        [](Component* c, float v) { AS(c)->play_on_awake = float_to_bool(v); }, true);
    register_float_property(
        kAudioSource, "rolloffMode", [](Component* c) -> float { return float(AS(c)->spatial.rolloff); },
        [](Component* c, float v) {
            if (!std::isfinite(v)) return;
            AS(c)->spatial.rolloff = int32_t(std::clamp(v, 0.0f, 2.0f) + 0.5f);
        },
        true);
    // Serialized curve-value paths (Unity Animation window) and C# property aliases for custom curves.
    // Spread custom-curve keys are stored in turns [0, 1] (0..360 deg); AudioSource.spread is in degrees.
    auto get_blend = [](Component* c) -> float { return AS(c)->spatial.blend; };
    for (const char* name : {"panLevelCustomCurve.m_Curve.Array.data[0].value", "panLevelCustomCurve.m_Curve[0].value",
                             "spatialBlend"}) {
        register_float_property(kAudioSource, name, get_blend, set_audio_spatial_blend, true);
    }
    auto get_spread_turns = [](Component* c) -> float { return AS(c)->spatial.spread / 360.0f; };
    for (const char* name : {"spreadCustomCurve.m_Curve.Array.data[0].value", "spreadCustomCurve.m_Curve[0].value"}) {
        register_float_property(kAudioSource, name, get_spread_turns, set_audio_spread_turns, true);
    }
    register_float_property(
        kAudioSource, "spread", [](Component* c) -> float { return AS(c)->spatial.spread; }, set_audio_spread_degrees,
        true);
    auto get_zone_mix = [](Component* c) -> float { return AS(c)->spatial.zone_mix; };
    for (const char* name : {"reverbZoneMixCustomCurve.m_Curve.Array.data[0].value",
                             "reverbZoneMixCustomCurve.m_Curve[0].value", "reverbZoneMix"}) {
        register_float_property(kAudioSource, name, get_zone_mix, set_audio_reverb_zone_mix, true);
    }
}

void register_light_properties() {
    constexpr int32_t kLight = int32_t(ClassID::Light);
#define LIGHT_FLOAT(name, field)                                                               \
    register_float_property(                                                                   \
        kLight, name, [](Component* c) -> float { return LT(c)->field; },                      \
        [](Component* c, float v) {                                                            \
            if (!std::isfinite(v)) return;                                                     \
            auto* l = LT(c);                                                                   \
            if (l->field == v) return;                                                         \
            l->field = v;                                                                      \
            render::note_light_changed(l);                                                     \
        },                                                                                     \
        true)
    LIGHT_FLOAT("m_Color.r", color.r);
    LIGHT_FLOAT("m_Color.g", color.g);
    LIGHT_FLOAT("m_Color.b", color.b);
    LIGHT_FLOAT("m_Color.a", color.a);
    register_float_property(
        kLight, "m_Intensity", [](Component* c) -> float { return LT(c)->intensity; },
        [](Component* c, float v) {
            if (!std::isfinite(v)) return;
            auto* l = LT(c);
            const float nv = v < 0.0f ? 0.0f : v;
            if (l->intensity == nv) return;
            l->intensity = nv;
            render::note_light_changed(l);
        },
        true);
    LIGHT_FLOAT("m_Range", range);
    LIGHT_FLOAT("m_SpotAngle", spot_angle);
    LIGHT_FLOAT("m_InnerSpotAngle", inner_spot_angle);
    LIGHT_FLOAT("m_CookieSize", cookie_size);
    LIGHT_FLOAT("m_CookieSize2D.x", cookie_size);
    register_float_property(
        kLight, "m_CookieSize2D.y", [](Component* c) -> float { return LT(c)->effective_cookie_size_y(); },
        [](Component* c, float v) {
            if (!std::isfinite(v)) return;
            auto* l = LT(c);
            const float nv = v > 0.0f ? v : 0.0f;
            if (l->cookie_size_y == nv) return;
            l->cookie_size_y = nv;
            render::note_light_changed(l);
        },
        true);
    LIGHT_FLOAT("m_BounceIntensity", bounce_intensity);
    LIGHT_FLOAT("m_ColorTemperature", color_temperature);
    register_float_property(
        kLight, "m_UseColorTemperature",
        [](Component* c) -> float { return LT(c)->use_color_temperature ? 1.0f : 0.0f; },
        [](Component* c, float v) {
            auto* l = LT(c);
            const bool on = float_to_bool(v);
            if (l->use_color_temperature == on) return;
            l->use_color_temperature = on;
            render::note_light_changed(l);
        },
        true);
    LIGHT_FLOAT("m_Shadows.m_Strength", shadow_strength);
    LIGHT_FLOAT("m_Shadows.m_Bias", shadow_bias);
    LIGHT_FLOAT("m_Shadows.m_NormalBias", shadow_normal_bias);
    LIGHT_FLOAT("m_Shadows.m_NearPlane", shadow_near_plane);
    register_float_property(
        kLight, "m_Shadows.m_Type", [](Component* c) -> float { return float(LT(c)->shadows); },
        [](Component* c, float v) {
            if (!std::isfinite(v)) return;
            auto* l = LT(c);
            const int32_t nv = int32_t(std::clamp(v, 0.0f, 2.0f) + 0.5f);
            if (l->shadows == nv) return;
            l->shadows = nv;
            render::note_light_changed(l);
        },
        true);
    register_float_property(
        kLight, "m_Type", [](Component* c) -> float { return float(LT(c)->type); },
        [](Component* c, float v) {
            if (!std::isfinite(v)) return;
            auto* l = LT(c);
            const int32_t nv = int32_t(std::clamp(v, 0.0f, 4.0f) + 0.5f);
            if (l->type == nv) return;
            l->type = nv;
            render::note_light_changed(l);
        },
        true);
    register_float_property(
        kLight, "m_RenderMode", [](Component* c) -> float { return float(LT(c)->render_mode); },
        [](Component* c, float v) {
            if (!std::isfinite(v)) return;
            auto* l = LT(c);
            const int32_t nv = int32_t(std::clamp(v, 0.0f, 2.0f) + 0.5f);
            if (l->render_mode == nv) return;
            l->render_mode = nv;
            render::note_light_changed(l);
        },
        true);
#undef LIGHT_FLOAT
}

void notify_canvas_group(CanvasGroup* cg) {
    if (cg->enabled && cg->game_object && !cg->persistent_asset)
        player::send_hierarchy_message(cg->game_object, "OnCanvasGroupChanged");
}
// A size or anchor write: OnRectTransformDimensionsChange follows after the animation pass (render/ui.h).
#define RESIZE(c, stmt)                       \
    do {                                      \
        render::rect_transform_animated(RT(c)); \
        stmt;                                 \
    } while (0)
#define PROP(cls, name, get_expr, set_stmt)                                          \
    register_float_property(cls, name, [](Component* c) -> float { return get_expr; }, \
                            [](Component* c, float v) { set_stmt; }, true)
#define PROP_RPROP(cls, name, get_expr, set_stmt)                                                            \
    register_float_property(                                                                                 \
        cls, name, [](Component* c) -> float { return get_expr; },                                           \
        [](Component* c, float v) {                                                                          \
            set_stmt;                                                                                        \
            note_anim_target_write(c, AnimWriteDomain::RenderProp, in_controller_write());                   \
        },                                                                                                   \
        true, uint8_t(AnimWriteDomain::RenderProp))
// Byte offset of a float member relative to Object* (accounts for base-class subobject offsets; used for direct
// Kind::FloatField access in animator_binding.cpp).
#define FIELD_OFF(Type, expr)                                                                             \
    uint32_t(reinterpret_cast<const uint8_t*>(&static_cast<const Type*>(reinterpret_cast<const Object*>(  \
                                                  uintptr_t(0x10000)))                                    \
                                                   ->expr) -                                              \
             reinterpret_cast<const uint8_t*>(reinterpret_cast<const Object*>(uintptr_t(0x10000))))
#define FIELD(cls, name, Type, expr) register_float_field(cls, name, FIELD_OFF(Type, expr))

// Gradient key i, channel ch (0-2 the colour key's r, g, b; 3 the alpha key), of a LineRenderer or TrailRenderer.
template <int I, int CH>
float* gradient_key(Component* c) {
    render::LineParameters* lp = c->class_id == ClassID::TrailRenderer
                                     ? static_cast<render::LineParameters*>(static_cast<render::TrailRenderer*>(c))
                                     : static_cast<render::LineParameters*>(static_cast<render::LineRenderer*>(c));
    particles::Gradient& g = lp->color_gradient;
    if (CH == 3) return &g.alphas[I];
    return CH == 0 ? &g.colors[I].r : CH == 1 ? &g.colors[I].g : &g.colors[I].b;
}

template <int I, int CH>
void register_gradient_key() {
    static const char* const kChannels = "rgba";
    const std::string name =
        std::string("m_Parameters.colorGradient.key") + char('0' + I) + "." + kChannels[CH];
    for (int32_t cls : {120, 96})
        register_float_property(cls, name.c_str(), [](Component* c) { return *gradient_key<I, CH>(c); },
                                [](Component* c, float v) { *gradient_key<I, CH>(c) = v; }, true);
}

template <int I>
void register_gradient_key_channels() {
    register_gradient_key<I, 0>();
    register_gradient_key<I, 1>();
    register_gradient_key<I, 2>();
    register_gradient_key<I, 3>();
}

void register_gradient_keys() {
    register_gradient_key_channels<0>();
    register_gradient_key_channels<1>();
    register_gradient_key_channels<2>();
    register_gradient_key_channels<3>();
    register_gradient_key_channels<4>();
    register_gradient_key_channels<5>();
    register_gradient_key_channels<6>();
    register_gradient_key_channels<7>();
}

const bool g_registered = [] {
    // SpriteRenderer (212).
    FIELD(212, "m_Color.r", SpriteRenderer, color.r);
    FIELD(212, "m_Color.g", SpriteRenderer, color.g);
    FIELD(212, "m_Color.b", SpriteRenderer, color.b);
    FIELD(212, "m_Color.a", SpriteRenderer, color.a);
    // SpriteShapeRenderer (1971053207).
    FIELD(1971053207, "m_Color.r", render::SpriteShapeRenderer, color.r);
    FIELD(1971053207, "m_Color.g", render::SpriteShapeRenderer, color.g);
    FIELD(1971053207, "m_Color.b", render::SpriteShapeRenderer, color.b);
    FIELD(1971053207, "m_Color.a", render::SpriteShapeRenderer, color.a);
    register_float_property(
        212, "m_Size.x", [](Component* c) -> float { return SR(c)->size.x; },
        [](Component* c, float v) {
            auto* sr = SR(c);
            if (sr->size.x != v) {
                sr->size.x = v;
                if (sr->draw_mode != 0) sr->note_bounds_changed();
            }
            note_anim_target_write(c, AnimWriteDomain::FloatField, in_controller_write());
        },
        true, uint8_t(AnimWriteDomain::FloatField));
    register_float_property(
        212, "m_Size.y", [](Component* c) -> float { return SR(c)->size.y; },
        [](Component* c, float v) {
            auto* sr = SR(c);
            if (sr->size.y != v) {
                sr->size.y = v;
                if (sr->draw_mode != 0) sr->note_bounds_changed();
            }
            note_anim_target_write(c, AnimWriteDomain::FloatField, in_controller_write());
        },
        true, uint8_t(AnimWriteDomain::FloatField));
    PROP_RPROP(212, "m_FlipX", SR(c)->flip_x ? 1.0f : 0.0f, SR(c)->set_flip_x(float_to_bool(v)));
    PROP_RPROP(212, "m_FlipY", SR(c)->flip_y ? 1.0f : 0.0f, SR(c)->set_flip_y(float_to_bool(v)));
    PROP_RPROP(212, "m_DrawMode", float(SR(c)->draw_mode), SR(c)->set_draw_mode(int32_t(v + 0.5f)));
    // Every Renderer (25 stands for its subclasses).
    PROP_RPROP(25, "m_SortingOrder", float(R(c)->sorting_order), R(c)->sorting_order = int32_t(v < 0 ? v - 0.5f : v + 0.5f));
    PROP_RPROP(25, "m_SortingLayerID", float(R(c)->sorting_layer_id), R(c)->sorting_layer_id = int32_t(v));
    PROP_RPROP(25, "m_MaskInteraction", float(R(c)->mask_interaction), R(c)->mask_interaction = int32_t(v + 0.5f));
    // SortingGroup (210).
    PROP_RPROP(210, "m_SortingOrder", float(static_cast<render::SortingGroup*>(c)->sorting_order),
               static_cast<render::SortingGroup*>(c)->sorting_order = int32_t(v < 0 ? v - 0.5f : v + 0.5f));
    PROP_RPROP(210, "m_SortingLayerID", float(static_cast<render::SortingGroup*>(c)->sorting_layer_id),
               static_cast<render::SortingGroup*>(c)->sorting_layer_id = int32_t(v));
    // SpriteMask (331).
    FIELD(331, "m_MaskAlphaCutoff", SpriteMask, alpha_cutoff);
    // Tilemap (1839735485).
    PROP_RPROP(int32_t(ClassID::Tilemap), "m_Color.r", TM(c)->color.r,
               if (TM(c)->color.r != v) { TM(c)->color.r = v; TM(c)->touch_all(); });
    PROP_RPROP(int32_t(ClassID::Tilemap), "m_Color.g", TM(c)->color.g,
               if (TM(c)->color.g != v) { TM(c)->color.g = v; TM(c)->touch_all(); });
    PROP_RPROP(int32_t(ClassID::Tilemap), "m_Color.b", TM(c)->color.b,
               if (TM(c)->color.b != v) { TM(c)->color.b = v; TM(c)->touch_all(); });
    PROP_RPROP(int32_t(ClassID::Tilemap), "m_Color.a", TM(c)->color.a,
               if (TM(c)->color.a != v) { TM(c)->color.a = v; TM(c)->touch_all(); });
    // CanvasGroup (225): non-pure setters clamp alpha to [0, 1] and notify OnCanvasGroupChanged when changed.
    register_float_property(
        225, "m_Alpha", [](Component* c) -> float { return CG(c)->alpha; },
        [](Component* c, float v) {
            auto* cg = CG(c);
            const float clamped = std::clamp(v, 0.0f, 1.0f);
            if (cg->alpha == clamped) return;
            cg->alpha = clamped;
            notify_canvas_group(cg);
        },
        false);
    register_float_property(
        225, "m_Interactable", [](Component* c) -> float { return CG(c)->interactable ? 1.0f : 0.0f; },
        [](Component* c, float v) {
            auto* cg = CG(c);
            const bool on = float_to_bool(v);
            if (cg->interactable == on) return;
            cg->interactable = on;
            notify_canvas_group(cg);
        },
        false);
    register_float_property(
        225, "m_BlocksRaycasts", [](Component* c) -> float { return CG(c)->blocks_raycasts ? 1.0f : 0.0f; },
        [](Component* c, float v) {
            auto* cg = CG(c);
            const bool on = float_to_bool(v);
            if (cg->blocks_raycasts == on) return;
            cg->blocks_raycasts = on;
            notify_canvas_group(cg);
        },
        false);
    register_float_property(
        225, "m_IgnoreParentGroups", [](Component* c) -> float { return CG(c)->ignore_parent_groups ? 1.0f : 0.0f; },
        [](Component* c, float v) {
            auto* cg = CG(c);
            const bool on = float_to_bool(v);
            if (cg->ignore_parent_groups == on) return;
            cg->ignore_parent_groups = on;
            notify_canvas_group(cg);
        },
        false);
    // RectTransform (224).
    PROP(224, "m_AnchoredPosition.x", RT(c)->anchored_position.x,
         if (RT(c)->anchored_position.x != v) { RT(c)->anchored_position.x = v; RT(c)->mark_transform_changed(); });
    PROP(224, "m_AnchoredPosition.y", RT(c)->anchored_position.y,
         if (RT(c)->anchored_position.y != v) { RT(c)->anchored_position.y = v; RT(c)->mark_transform_changed(); });
    PROP(224, "m_SizeDelta.x", RT(c)->size_delta.x,
         RESIZE(c, if (RT(c)->size_delta.x != v) { RT(c)->size_delta.x = v; RT(c)->mark_transform_changed(); }));
    PROP(224, "m_SizeDelta.y", RT(c)->size_delta.y,
         RESIZE(c, if (RT(c)->size_delta.y != v) { RT(c)->size_delta.y = v; RT(c)->mark_transform_changed(); }));
    PROP(224, "m_AnchorMin.x", RT(c)->anchor_min.x,
         RESIZE(c, if (RT(c)->anchor_min.x != v) { RT(c)->anchor_min.x = v; RT(c)->mark_transform_changed(); }));
    PROP(224, "m_AnchorMin.y", RT(c)->anchor_min.y,
         RESIZE(c, if (RT(c)->anchor_min.y != v) { RT(c)->anchor_min.y = v; RT(c)->mark_transform_changed(); }));
    PROP(224, "m_AnchorMax.x", RT(c)->anchor_max.x,
         RESIZE(c, if (RT(c)->anchor_max.x != v) { RT(c)->anchor_max.x = v; RT(c)->mark_transform_changed(); }));
    PROP(224, "m_AnchorMax.y", RT(c)->anchor_max.y,
         RESIZE(c, if (RT(c)->anchor_max.y != v) { RT(c)->anchor_max.y = v; RT(c)->mark_transform_changed(); }));
    PROP(224, "m_Pivot.x", RT(c)->pivot.x,
         if (RT(c)->pivot.x != v) { RT(c)->pivot.x = v; RT(c)->mark_transform_changed(); });
    PROP(224, "m_Pivot.y", RT(c)->pivot.y,
         if (RT(c)->pivot.y != v) { RT(c)->pivot.y = v; RT(c)->mark_transform_changed(); });
    // Unity's RectTransform custom binder (customType=28) animates m_AnchoredPosition.{x,y} and m_LocalPosition.z
    // only. Timeline/Animation clips that key Pos Z also serialize RectTransform.m_LocalPosition.{x,y} with
    // customType=0, which Unity's runtime Animator ignores (binding them here would clobber m_AnchoredPosition.{x,y}).
    // Whole-vector Transform.m_LocalPosition (typeID=4, attr=1) is handled in animator_binding.cpp and still moves
    // RectTransforms as in Unity.
    PROP(224, "m_LocalPosition.z", RT(c)->local_position.z,
         if (RT(c)->local_position.z != v) { RT(c)->local_position.z = v; RT(c)->mark_transform_changed(); });
    // LineRenderer (120) and TrailRenderer (96): their LineParameters (m_Parameters) and the trail's own fields.
    // Witch's meteorite clip animates the trail's width; Faye's 0_Attack4 its emitting.
#define LR(c) static_cast<render::LineRenderer*>(c)
#define TR(c) static_cast<render::TrailRenderer*>(c)
    FIELD(120, "m_Parameters.widthMultiplier", render::LineRenderer, width_multiplier);
    FIELD(96, "m_Parameters.widthMultiplier", render::TrailRenderer, width_multiplier);
    FIELD(96, "m_Time", render::TrailRenderer, time);
    FIELD(96, "m_MinVertexDistance", render::TrailRenderer, min_vertex_distance);
    PROP_RPROP(96, "m_Emitting", TR(c)->emitting ? 1.0f : 0.0f, TR(c)->emitting = float_to_bool(v));
    PROP_RPROP(96, "m_Autodestruct", TR(c)->autodestruct ? 1.0f : 0.0f, TR(c)->autodestruct = float_to_bool(v));
    // The colour gradient's keys, m_Parameters.colorGradient.key<i>.r/g/b (colour keys) and .a (alpha keys), as Unity
    // stores both in key<i>. The names are built here, so register_float_property's lambdas can't capture <i>: one
    // getter and setter per key and channel, by template.
    register_gradient_keys();
#undef LR
#undef TR
    // Camera (20).
    FIELD(20, "orthographic size", Camera, orthographic_size);
    FIELD(20, "field of view", Camera, field_of_view);
    FIELD(20, "m_BackGroundColor.r", Camera, background.r);
    FIELD(20, "m_BackGroundColor.g", Camera, background.g);
    FIELD(20, "m_BackGroundColor.b", Camera, background.b);
    FIELD(20, "m_BackGroundColor.a", Camera, background.a);
    // AudioSource (82) and Light (108).
    register_audio_source_properties();
    register_light_properties();
    return true;
}();

}  // namespace

}  // namespace radical::anim
