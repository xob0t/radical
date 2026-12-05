// The engine components' float properties an Animator can drive, by their serialized names (the bindings'
// attributes are CRC-32s of these). Transforms, GameObject.m_IsActive, m_Enabled, sprites, materials and script
// fields are bound in animator.cpp; other modules register theirs with anim::register_float_property.
#include "animation/animation.h"
#include "render/objects.h"
#include "render/sprite.h"
#include "render/ui.h"

namespace radical::anim {

namespace {

using render::CanvasGroup;
using render::Renderer;
using render::SpriteMask;
using render::SpriteRenderer;

#define SR(c) static_cast<SpriteRenderer*>(c)
#define R(c) static_cast<Renderer*>(c)
#define CG(c) static_cast<CanvasGroup*>(c)
#define RT(c) static_cast<RectTransform*>(c)
#define CAM(c) static_cast<Camera*>(c)
// A size or anchor write: OnRectTransformDimensionsChange follows after the animation pass (render/ui.h).
#define RESIZE(c, stmt)                       \
    do {                                      \
        render::rect_transform_animated(RT(c)); \
        stmt;                                 \
    } while (0)
#define PROP(cls, name, get_expr, set_stmt)                                          \
    register_float_property(cls, name, [](Component* c) -> float { return get_expr; }, \
                            [](Component* c, float v) { set_stmt; })

const bool g_registered = [] {
    // SpriteRenderer (212).
    PROP(212, "m_Color.r", SR(c)->color.r, SR(c)->color.r = v);
    PROP(212, "m_Color.g", SR(c)->color.g, SR(c)->color.g = v);
    PROP(212, "m_Color.b", SR(c)->color.b, SR(c)->color.b = v);
    PROP(212, "m_Color.a", SR(c)->color.a, SR(c)->color.a = v);
    // SpriteShapeRenderer (1971053207).
#define SSR(c) static_cast<render::SpriteShapeRenderer*>(c)
    PROP(1971053207, "m_Color.r", SSR(c)->color.r, SSR(c)->color.r = v);
    PROP(1971053207, "m_Color.g", SSR(c)->color.g, SSR(c)->color.g = v);
    PROP(1971053207, "m_Color.b", SSR(c)->color.b, SSR(c)->color.b = v);
    PROP(1971053207, "m_Color.a", SSR(c)->color.a, SSR(c)->color.a = v);
#undef SSR
    PROP(212, "m_Size.x", SR(c)->size.x, SR(c)->size.x = v);
    PROP(212, "m_Size.y", SR(c)->size.y, SR(c)->size.y = v);
    PROP(212, "m_FlipX", SR(c)->flip_x ? 1.0f : 0.0f, SR(c)->flip_x = v > 0.5f);
    PROP(212, "m_FlipY", SR(c)->flip_y ? 1.0f : 0.0f, SR(c)->flip_y = v > 0.5f);
    PROP(212, "m_DrawMode", float(SR(c)->draw_mode), SR(c)->draw_mode = int32_t(v + 0.5f));
    // Every Renderer (25 stands for its subclasses).
    PROP(25, "m_SortingOrder", float(R(c)->sorting_order), R(c)->sorting_order = int32_t(v < 0 ? v - 0.5f : v + 0.5f));
    PROP(25, "m_SortingLayerID", float(R(c)->sorting_layer_id), R(c)->sorting_layer_id = int32_t(v));
    PROP(25, "m_MaskInteraction", float(R(c)->mask_interaction), R(c)->mask_interaction = int32_t(v + 0.5f));
    // SpriteMask (331).
    PROP(331, "m_MaskAlphaCutoff", static_cast<SpriteMask*>(c)->alpha_cutoff, static_cast<SpriteMask*>(c)->alpha_cutoff = v);
    // CanvasGroup (225).
    PROP(225, "m_Alpha", CG(c)->alpha, CG(c)->alpha = v);
    PROP(225, "m_Interactable", CG(c)->interactable ? 1.0f : 0.0f, CG(c)->interactable = v > 0.5f);
    PROP(225, "m_BlocksRaycasts", CG(c)->blocks_raycasts ? 1.0f : 0.0f, CG(c)->blocks_raycasts = v > 0.5f);
    PROP(225, "m_IgnoreParentGroups", CG(c)->ignore_parent_groups ? 1.0f : 0.0f, CG(c)->ignore_parent_groups = v > 0.5f);
    // RectTransform (224).
    PROP(224, "m_AnchoredPosition.x", RT(c)->anchored_position.x, RT(c)->anchored_position.x = v);
    PROP(224, "m_AnchoredPosition.y", RT(c)->anchored_position.y, RT(c)->anchored_position.y = v);
    PROP(224, "m_SizeDelta.x", RT(c)->size_delta.x, RESIZE(c, RT(c)->size_delta.x = v));
    PROP(224, "m_SizeDelta.y", RT(c)->size_delta.y, RESIZE(c, RT(c)->size_delta.y = v));
    PROP(224, "m_AnchorMin.x", RT(c)->anchor_min.x, RESIZE(c, RT(c)->anchor_min.x = v));
    PROP(224, "m_AnchorMin.y", RT(c)->anchor_min.y, RESIZE(c, RT(c)->anchor_min.y = v));
    PROP(224, "m_AnchorMax.x", RT(c)->anchor_max.x, RESIZE(c, RT(c)->anchor_max.x = v));
    PROP(224, "m_AnchorMax.y", RT(c)->anchor_max.y, RESIZE(c, RT(c)->anchor_max.y = v));
    PROP(224, "m_Pivot.x", RT(c)->pivot.x, RT(c)->pivot.x = v);
    PROP(224, "m_Pivot.y", RT(c)->pivot.y, RT(c)->pivot.y = v);
    PROP(224, "m_LocalPosition.z", RT(c)->local_position.z, RT(c)->local_position.z = v);
    // Camera (20).
    PROP(20, "orthographic size", CAM(c)->orthographic_size, CAM(c)->orthographic_size = v);
    PROP(20, "field of view", CAM(c)->field_of_view, CAM(c)->field_of_view = v);
    PROP(20, "m_BackGroundColor.r", CAM(c)->background.r, CAM(c)->background.r = v);
    PROP(20, "m_BackGroundColor.g", CAM(c)->background.g, CAM(c)->background.g = v);
    PROP(20, "m_BackGroundColor.b", CAM(c)->background.b, CAM(c)->background.b = v);
    PROP(20, "m_BackGroundColor.a", CAM(c)->background.a, CAM(c)->background.a = v);
    return true;
}();

}  // namespace

}  // namespace radical::anim
