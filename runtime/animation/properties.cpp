// The engine components' float properties an Animator can drive, by their serialized names (the bindings'
// attributes are CRC-32s of these). Transforms, GameObject.m_IsActive, m_Enabled, sprites, materials and script
// fields are bound in animator_binding.cpp; other modules register theirs with anim::register_float_property.
#include <algorithm>
#include <string>

#include "animation/animation.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/line.h"
#include "render/objects.h"
#include "render/sprite.h"
#include "render/tilemap.h"
#include "render/ui.h"

namespace radical::anim {

namespace {

using render::CanvasGroup;
using render::Renderer;
using render::SpriteMask;
using render::SpriteRenderer;
using render::Tilemap;

#define SR(c) static_cast<SpriteRenderer*>(c)
#define R(c) static_cast<Renderer*>(c)
#define CG(c) static_cast<CanvasGroup*>(c)
#define RT(c) static_cast<RectTransform*>(c)
#define CAM(c) static_cast<Camera*>(c)
#define TM(c) static_cast<Tilemap*>(c)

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
    FIELD(212, "m_Size.x", SpriteRenderer, size.x);
    FIELD(212, "m_Size.y", SpriteRenderer, size.y);
    PROP_RPROP(212, "m_FlipX", SR(c)->flip_x ? 1.0f : 0.0f, SR(c)->flip_x = float_to_bool(v));
    PROP_RPROP(212, "m_FlipY", SR(c)->flip_y ? 1.0f : 0.0f, SR(c)->flip_y = float_to_bool(v));
    PROP_RPROP(212, "m_DrawMode", float(SR(c)->draw_mode), SR(c)->draw_mode = int32_t(v + 0.5f));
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
    return true;
}();

}  // namespace

}  // namespace radical::anim
