// Icalls of UnityEngine.Canvas, UnityEngine.CanvasGroup, and UnityEngine.CanvasRenderer.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#include "assets/settings.h"
#include "bindings/direct.h"
#include "bindings/managed_list.h"
#include "core/object.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/renderer.h"
#include "render/ui.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"
#include "text/layout.h"

using namespace radical;
using namespace radical::render;
using managed::ManagedSpanWrapper;

// --- Canvas --------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Canvas::get_renderMode_Injected(System.IntPtr)", int32_t, canvas_get_render_mode,
              (intptr_t self)) {
    auto* c = object_cast<Canvas>(self);
    return c ? c->effective_render_mode() : 0;
}

RADICAL_ICALL("UnityEngine.Canvas::set_renderMode_Injected(System.IntPtr,UnityEngine.RenderMode)", void,
              canvas_set_render_mode, (intptr_t self, int32_t v)) {
    if (auto* c = object_cast<Canvas>(self)) {
        Canvas* root = c->root_canvas();
        if (root->render_mode != v) {
            root->render_mode = v;
            bump_canvas_drive_generation();
        }
    }
}

RADICAL_ICALL("UnityEngine.Canvas::get_isRootCanvas_Injected(System.IntPtr)", bool, canvas_get_is_root,
              (intptr_t self)) {
    auto* c = object_cast<Canvas>(self);
    return c && c->is_root_canvas();
}

static Canvas* canvas_root_canvas(intptr_t self) {
    auto* c = object_cast<Canvas>(self);
    return c ? c->root_canvas() : nullptr;
}

RADICAL_ICALL("UnityEngine.Canvas::get_rootCanvas_Injected(System.IntPtr)", intptr_t, canvas_get_root_canvas,
              (intptr_t self)) {
    return managed::return_object(canvas_root_canvas(self));
}

RADICAL_ICALL("UnityEngine.Canvas::get_pixelRect_Injected(System.IntPtr,UnityEngine.Rect&)", void,
              canvas_get_pixel_rect, (intptr_t self, Rect* ret)) {
    auto* c = object_cast<Canvas>(self);
    *ret = c ? c->pixel_rect() : Rect{0, 0, 0, 0};
}

RADICAL_ICALL("UnityEngine.Canvas::get_renderingDisplaySize_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              canvas_get_rendering_display_size, (intptr_t self, Vector2* ret)) {
    auto* c = object_cast<Canvas>(self);
    *ret = c ? c->rendering_display_size() : Vector2{0, 0};
}

RADICAL_ICALL("UnityEngine.Canvas::get_scaleFactor_Injected(System.IntPtr)", float, canvas_get_scale_factor,
              (intptr_t self)) {
    auto* c = object_cast<Canvas>(self);
    return c ? c->root_canvas()->scale_factor : 1.0f;
}

RADICAL_ICALL("UnityEngine.Canvas::set_scaleFactor_Injected(System.IntPtr,System.Single)", void,
              canvas_set_scale_factor, (intptr_t self, float v)) {
    if (auto* c = object_cast<Canvas>(self)) {
        const float next = (v > 1e-4f && std::isfinite(v)) ? v : 1e-4f;
        const bool changed = (c->scale_factor != next);
        if (changed) {
            c->scale_factor = next;
            bump_canvas_drive_generation();
        }
        // Only a true root canvas (no ancestor Canvas, regardless of activity) drives its own RectTransform.
        c->update_rect_transform(true);
        if (changed && !c->is_destroyed() && c->game_object) notify_go_dimensions_change(c->game_object);
    }
}

RADICAL_ICALL("UnityEngine.Canvas::get_referencePixelsPerUnit_Injected(System.IntPtr)", float,
              canvas_get_reference_ppu, (intptr_t self)) {
    auto* c = object_cast<Canvas>(self);
    return c ? c->root_canvas()->reference_pixels_per_unit : 100.0f;
}

RADICAL_ICALL("UnityEngine.Canvas::set_referencePixelsPerUnit_Injected(System.IntPtr,System.Single)", void,
              canvas_set_reference_ppu, (intptr_t self, float v)) {
    if (auto* c = object_cast<Canvas>(self)) c->root_canvas()->reference_pixels_per_unit = v;
}

RADICAL_ICALL("UnityEngine.Canvas::get_overridePixelPerfect_Injected(System.IntPtr)", bool,
              canvas_get_override_pixel_perfect, (intptr_t self)) {
    auto* c = object_cast<Canvas>(self);
    return c && c->override_pixel_perfect;
}

RADICAL_ICALL("UnityEngine.Canvas::set_overridePixelPerfect_Injected(System.IntPtr,System.Boolean)", void,
              canvas_set_override_pixel_perfect, (intptr_t self, bool v)) {
    if (auto* c = object_cast<Canvas>(self); c && c->override_pixel_perfect != v) {
        c->override_pixel_perfect = v;
        bump_canvas_drive_generation();
    }
}

RADICAL_ICALL("UnityEngine.Canvas::get_vertexColorAlwaysGammaSpace_Injected(System.IntPtr)", bool,
              canvas_get_vertex_color_gamma, (intptr_t self)) {
    auto* c = object_cast<Canvas>(self);
    return c && c->vertex_color_always_gamma_space;
}

RADICAL_ICALL("UnityEngine.Canvas::set_vertexColorAlwaysGammaSpace_Injected(System.IntPtr,System.Boolean)", void,
              canvas_set_vertex_color_gamma, (intptr_t self, bool v)) {
    if (auto* c = object_cast<Canvas>(self)) c->vertex_color_always_gamma_space = v;
}

// A nested canvas takes its root's pixelPerfect unless it overrides it (Canvas.overridePixelPerfect).
RADICAL_ICALL("UnityEngine.Canvas::get_pixelPerfect_Injected(System.IntPtr)", bool, canvas_get_pixel_perfect,
              (intptr_t self)) {
    auto* c = object_cast<Canvas>(self);
    return c ? c->effective_pixel_perfect() : false;
}

RADICAL_ICALL("UnityEngine.Canvas::set_pixelPerfect_Injected(System.IntPtr,System.Boolean)", void,
              canvas_set_pixel_perfect, (intptr_t self, bool v)) {
    if (auto* c = object_cast<Canvas>(self); c && c->pixel_perfect != v) {
        c->pixel_perfect = v;
        bump_canvas_drive_generation();
    }
}

RADICAL_ICALL("UnityEngine.Canvas::get_planeDistance_Injected(System.IntPtr)", float, canvas_get_plane_distance,
              (intptr_t self)) {
    auto* c = object_cast<Canvas>(self);
    return c ? c->root_canvas()->plane_distance : 100.0f;
}

RADICAL_ICALL("UnityEngine.Canvas::set_planeDistance_Injected(System.IntPtr,System.Single)", void,
              canvas_set_plane_distance, (intptr_t self, float v)) {
    if (auto* c = object_cast<Canvas>(self); c && c->plane_distance != v) {
        c->plane_distance = v;
        bump_canvas_drive_generation();
    }
}

RADICAL_ICALL("UnityEngine.Canvas::get_renderOrder_Injected(System.IntPtr)", int32_t, canvas_get_render_order,
              (intptr_t self)) {
    auto* c = object_cast<Canvas>(self);
    return c ? c->render_order : 0;
}

RADICAL_ICALL("UnityEngine.Canvas::get_overrideSorting_Injected(System.IntPtr)", bool, canvas_get_override_sorting,
              (intptr_t self)) {
    auto* c = object_cast<Canvas>(self);
    return c && c->override_sorting;
}

RADICAL_ICALL("UnityEngine.Canvas::set_overrideSorting_Injected(System.IntPtr,System.Boolean)", void,
              canvas_set_override_sorting, (intptr_t self, bool v)) {
    // Unity ignores overrideSorting writes when isRootCanvas is true (including inactive/disabled nested canvases).
    if (auto* c = object_cast<Canvas>(self); c && !c->is_root_canvas()) {
        if (c->override_sorting != v) {
            c->override_sorting = v;
            bump_canvas_drive_generation();
        }
    }
}

RADICAL_ICALL("UnityEngine.Canvas::get_sortingOrder_Injected(System.IntPtr)", int32_t, canvas_get_sorting_order,
              (intptr_t self)) {
    auto* c = object_cast<Canvas>(self);
    return c ? c->effective_sorting_order() : 0;
}

RADICAL_ICALL("UnityEngine.Canvas::set_sortingOrder_Injected(System.IntPtr,System.Int32)", void,
              canvas_set_sorting_order, (intptr_t self, int32_t v)) {
    if (auto* c = object_cast<Canvas>(self)) {
        const int32_t next = static_cast<int16_t>(v);
        if (c->sorting_order != next) {
            c->sorting_order = next;
            bump_canvas_drive_generation();
        }
    }
}

RADICAL_ICALL("UnityEngine.Canvas::get_targetDisplay_Injected(System.IntPtr)", int32_t, canvas_get_target_display,
              (intptr_t self)) {
    auto* c = object_cast<Canvas>(self);
    if (!c) return 0;
    const Canvas* root = c->root_canvas();
    if (root->render_mode == 1 && root->live_world_camera()) return 0;
    return root->target_display;
}

RADICAL_ICALL("UnityEngine.Canvas::set_targetDisplay_Injected(System.IntPtr,System.Int32)", void,
              canvas_set_target_display, (intptr_t self, int32_t v)) {
    if (auto* c = object_cast<Canvas>(self)) c->target_display = v;
}

RADICAL_ICALL("UnityEngine.Canvas::get_sortingLayerID_Injected(System.IntPtr)", int32_t, canvas_get_sorting_layer_id,
              (intptr_t self)) {
    auto* c = object_cast<Canvas>(self);
    return c ? c->effective_sorting_layer_id() : 0;
}

RADICAL_ICALL("UnityEngine.Canvas::set_sortingLayerID_Injected(System.IntPtr,System.Int32)", void,
              canvas_set_sorting_layer_id, (intptr_t self, int32_t v)) {
    if (auto* c = object_cast<Canvas>(self)) c->sorting_layer_id = v;
}

RADICAL_ICALL("UnityEngine.Canvas::get_cachedSortingLayerValue_Injected(System.IntPtr)", int32_t,
              canvas_get_cached_sorting_layer_value, (intptr_t self)) {
    auto* c = object_cast<Canvas>(self);
    return c ? assets::sorting_layer_order(uint32_t(c->effective_sorting_layer_id())) : 0;
}

RADICAL_ICALL("UnityEngine.Canvas::get_additionalShaderChannels_Injected(System.IntPtr)", int32_t,
              canvas_get_additional_channels, (intptr_t self)) {
    auto* c = object_cast<Canvas>(self);
    return c ? c->additional_shader_channels : 0;
}

RADICAL_ICALL("UnityEngine.Canvas::set_additionalShaderChannels_Injected(System.IntPtr,UnityEngine.AdditionalCanvasShaderChannels)",
              void, canvas_set_additional_channels, (intptr_t self, int32_t v)) {
    if (auto* c = object_cast<Canvas>(self)) c->additional_shader_channels = v;
}

RADICAL_ICALL("UnityEngine.Canvas::get_sortingLayerName_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, canvas_get_sorting_layer_name, (intptr_t self, ManagedSpanWrapper* ret)) {
    auto* c = object_cast<Canvas>(self);
    managed::set_out_string(ret, c ? assets::sorting_layer_name(c->effective_sorting_layer_id(), "Default") : "Default");
}

RADICAL_ICALL("UnityEngine.Canvas::set_sortingLayerName_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, canvas_set_sorting_layer_name, (intptr_t self, ManagedSpanWrapper* name)) {
    if (auto* c = object_cast<Canvas>(self)) c->sorting_layer_id = assets::sorting_layer_id(managed::to_utf8(name));
}

static Camera* canvas_world_camera(intptr_t self) {
    auto* c = object_cast<Canvas>(self);
    return c ? c->effective_world_camera() : nullptr;
}

RADICAL_ICALL("UnityEngine.Canvas::get_worldCamera_Injected(System.IntPtr)", intptr_t, canvas_get_world_camera,
              (intptr_t self)) {
    return managed::return_object(canvas_world_camera(self));
}

RADICAL_ICALL("UnityEngine.Canvas::set_worldCamera_Injected(System.IntPtr,System.IntPtr)", void,
              canvas_set_world_camera, (intptr_t self, intptr_t cam)) {
    if (auto* c = object_cast<Canvas>(self)) {
        Canvas* root = c->root_canvas();
        Camera* next = object_cast<Camera>(cam);
        if (root->world_camera != next) {
            root->world_camera = next;
            bump_canvas_drive_generation();
        }
    }
}

RADICAL_ICALL("UnityEngine.Canvas::get_updateRectTransformForStandalone_Injected(System.IntPtr)", int32_t,
              canvas_get_update_rt_standalone, (intptr_t self)) {
    auto* c = object_cast<Canvas>(self);
    return c ? c->update_rect_transform_for_standalone : 0;
}

RADICAL_ICALL("UnityEngine.Canvas::set_updateRectTransformForStandalone_Injected(System.IntPtr,UnityEngine.StandaloneRenderResize)",
              void, canvas_set_update_rt_standalone, (intptr_t self, int32_t v)) {
    if (auto* c = object_cast<Canvas>(self)) c->update_rect_transform_for_standalone = v;
}

RADICAL_ICALL("UnityEngine.Canvas::get_normalizedSortingGridSize_Injected(System.IntPtr)", float,
              canvas_get_norm_grid_size, (intptr_t self)) {
    auto* c = object_cast<Canvas>(self);
    return c ? c->normalized_sorting_grid_size : 0.1f;
}

RADICAL_ICALL("UnityEngine.Canvas::set_normalizedSortingGridSize_Injected(System.IntPtr,System.Single)", void,
              canvas_set_norm_grid_size, (intptr_t self, float v)) {
    if (auto* c = object_cast<Canvas>(self))
        c->normalized_sorting_grid_size = (v <= 0.0f || !std::isfinite(v)) ? 0.1f : std::min(v, 1.0f);
}

RADICAL_ICALL("UnityEngine.Canvas::GetDefaultCanvasMaterial_Injected()", intptr_t, canvas_get_default_material, ()) {
    return managed::return_object(default_canvas_material());
}

RADICAL_ICALL("UnityEngine.Canvas::GetETC1SupportedCanvasMaterial_Injected()", intptr_t,
              canvas_get_etc1_material, ()) {
    return managed::return_object(default_canvas_etc1_material());
}

RADICAL_ICALL("UnityEngine.Canvas::GetDefaultCanvasTextMaterial_Injected()", intptr_t,
              canvas_get_default_text_material, ()) {
    return managed::return_object(default_canvas_text_material());
}

RADICAL_ICALL("UnityEngine.Canvas::UpdateCanvasRectTransform_Injected(System.IntPtr,System.Boolean)", void,
              canvas_update_rect_transform, (intptr_t self, bool align_with_camera)) {
    (void)align_with_camera;
    if (auto* c = object_cast<Canvas>(self)) c->update_rect_transform(true);
}

// Unity 2020 passes managed wrappers and expects a wrapper back for object getters and default materials.
RADICAL_DIRECT_GET_OBJ("UnityEngine.Canvas::get_worldCamera()", canvas_get_world_camera_direct, canvas_world_camera)
RADICAL_DIRECT_SET_OBJ("UnityEngine.Canvas::set_worldCamera(UnityEngine.Camera)", canvas_set_world_camera_direct,
                       canvas_set_world_camera)
RADICAL_DIRECT_GET_OBJ("UnityEngine.Canvas::get_rootCanvas()", canvas_get_root_canvas_direct, canvas_root_canvas)
RADICAL_DIRECT_GET("UnityEngine.Canvas::get_renderMode()", int32_t, canvas_get_render_mode_direct,
                   canvas_get_render_mode)
RADICAL_DIRECT_SET("UnityEngine.Canvas::set_renderMode(UnityEngine.RenderMode)", canvas_set_render_mode_direct,
                   canvas_set_render_mode, int32_t)
RADICAL_DIRECT_PROP("UnityEngine.Canvas", additionalShaderChannels, int32_t,
                    "UnityEngine.AdditionalCanvasShaderChannels", canvas_get_additional_channels,
                    canvas_set_additional_channels)
RADICAL_DIRECT_GET("UnityEngine.Canvas::get_isRootCanvas()", bool, canvas_get_is_root_direct, canvas_get_is_root)
RADICAL_DIRECT_GET("UnityEngine.Canvas::get_renderOrder()", int32_t, canvas_get_render_order_direct,
                   canvas_get_render_order)
RADICAL_DIRECT_VOID1("UnityEngine.Canvas::get_renderingDisplaySize_Injected(UnityEngine.Vector2&)",
                     canvas_get_rendering_display_size_direct, canvas_get_rendering_display_size, Vector2*)
RADICAL_DIRECT_PROP("UnityEngine.Canvas", scaleFactor, float, "System.Single", canvas_get_scale_factor,
                    canvas_set_scale_factor)
RADICAL_DIRECT_PROP("UnityEngine.Canvas", referencePixelsPerUnit, float, "System.Single", canvas_get_reference_ppu,
                    canvas_set_reference_ppu)
RADICAL_DIRECT_PROP("UnityEngine.Canvas", targetDisplay, int32_t, "System.Int32", canvas_get_target_display,
                    canvas_set_target_display)
RADICAL_DIRECT_PROP("UnityEngine.Canvas", pixelPerfect, bool, "System.Boolean", canvas_get_pixel_perfect,
                    canvas_set_pixel_perfect)
RADICAL_DIRECT_PROP("UnityEngine.Canvas", overridePixelPerfect, bool, "System.Boolean",
                    canvas_get_override_pixel_perfect, canvas_set_override_pixel_perfect)
RADICAL_DIRECT_PROP("UnityEngine.Canvas", overrideSorting, bool, "System.Boolean", canvas_get_override_sorting,
                    canvas_set_override_sorting)
RADICAL_DIRECT_PROP("UnityEngine.Canvas", sortingLayerID, int32_t, "System.Int32", canvas_get_sorting_layer_id,
                    canvas_set_sorting_layer_id)
RADICAL_DIRECT_PROP("UnityEngine.Canvas", sortingOrder, int32_t, "System.Int32", canvas_get_sorting_order,
                    canvas_set_sorting_order)

RADICAL_ICALL("UnityEngine.Canvas::GetDefaultCanvasMaterial()", Il2CppObject*, canvas_get_default_material_direct, ()) {
    return managed::wrapper_of(default_canvas_material());
}

RADICAL_ICALL("UnityEngine.Canvas::GetETC1SupportedCanvasMaterial()", Il2CppObject*, canvas_get_etc1_material_direct,
              ()) {
    return managed::wrapper_of(default_canvas_etc1_material());
}

// --- CanvasGroup ---------------------------------------------------------------------------

namespace {
// A property that changes tells the group's hierarchy (OnCanvasGroupChanged), as Unity's CanvasGroup does: Selectables
// recompute whether their groups allow interaction.
void notify_group_changed(CanvasGroup* cg) {
    if (cg->enabled && cg->game_object && !cg->persistent_asset)
        player::send_hierarchy_message(cg->game_object, "OnCanvasGroupChanged");
}

template <class T>
void set_group_value(CanvasGroup* cg, T& field, T v) {
    if (field == v) return;
    field = v;
    note_anim_target_write(cg, AnimWriteDomain::RenderProp);
    notify_group_changed(cg);
}
}  // namespace

RADICAL_ICALL("UnityEngine.CanvasGroup::get_alpha_Injected(System.IntPtr)", float, canvas_group_get_alpha,
              (intptr_t self)) {
    auto* cg = object_cast<CanvasGroup>(self);
    return cg ? cg->alpha : 1.0f;
}

RADICAL_ICALL("UnityEngine.CanvasGroup::set_alpha_Injected(System.IntPtr,System.Single)", void, canvas_group_set_alpha,
              (intptr_t self, float v)) {
    // Unity compares the raw value with the stored one, then stores it clamped to [0, 1] and notifies: a tween that
    // overshoots to 1.1 every frame notifies every frame.
    auto* cg = object_cast<CanvasGroup>(self);
    if (!cg || cg->alpha == v) return;
    cg->alpha = std::clamp(v, 0.0f, 1.0f);
    note_anim_target_write(cg, AnimWriteDomain::FloatField);
    notify_group_changed(cg);
}

RADICAL_ICALL("UnityEngine.CanvasGroup::get_interactable_Injected(System.IntPtr)", bool, canvas_group_get_interactable,
              (intptr_t self)) {
    auto* cg = object_cast<CanvasGroup>(self);
    return cg && cg->interactable;
}

RADICAL_ICALL("UnityEngine.CanvasGroup::set_interactable_Injected(System.IntPtr,System.Boolean)", void,
              canvas_group_set_interactable, (intptr_t self, bool v)) {
    if (auto* cg = object_cast<CanvasGroup>(self)) set_group_value(cg, cg->interactable, v);
}

RADICAL_ICALL("UnityEngine.CanvasGroup::get_blocksRaycasts_Injected(System.IntPtr)", bool,
              canvas_group_get_blocks_raycasts, (intptr_t self)) {
    auto* cg = object_cast<CanvasGroup>(self);
    return cg && cg->blocks_raycasts;
}

RADICAL_ICALL("UnityEngine.CanvasGroup::set_blocksRaycasts_Injected(System.IntPtr,System.Boolean)", void,
              canvas_group_set_blocks_raycasts, (intptr_t self, bool v)) {
    if (auto* cg = object_cast<CanvasGroup>(self)) set_group_value(cg, cg->blocks_raycasts, v);
}

RADICAL_ICALL("UnityEngine.CanvasGroup::get_ignoreParentGroups_Injected(System.IntPtr)", bool,
              canvas_group_get_ignore_parent_groups, (intptr_t self)) {
    auto* cg = object_cast<CanvasGroup>(self);
    return cg && cg->ignore_parent_groups;
}

RADICAL_ICALL("UnityEngine.CanvasGroup::set_ignoreParentGroups_Injected(System.IntPtr,System.Boolean)", void,
              canvas_group_set_ignore_parent_groups, (intptr_t self, bool v)) {
    if (auto* cg = object_cast<CanvasGroup>(self)) set_group_value(cg, cg->ignore_parent_groups, v);
}

RADICAL_DIRECT_PROP("UnityEngine.CanvasGroup", alpha, float, "System.Single", canvas_group_get_alpha,
                    canvas_group_set_alpha)
RADICAL_DIRECT_PROP("UnityEngine.CanvasGroup", interactable, bool, "System.Boolean", canvas_group_get_interactable,
                    canvas_group_set_interactable)
RADICAL_DIRECT_PROP("UnityEngine.CanvasGroup", blocksRaycasts, bool, "System.Boolean", canvas_group_get_blocks_raycasts,
                    canvas_group_set_blocks_raycasts)
RADICAL_DIRECT_PROP("UnityEngine.CanvasGroup", ignoreParentGroups, bool, "System.Boolean",
                    canvas_group_get_ignore_parent_groups, canvas_group_set_ignore_parent_groups)

// --- CanvasRenderer ------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.CanvasRenderer::get_hasPopInstruction_Injected(System.IntPtr)", bool, cr_get_has_pop,
              (intptr_t self)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    return cr && cr->has_pop_instruction();
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::set_hasPopInstruction_Injected(System.IntPtr,System.Boolean)", void,
              cr_set_has_pop, (intptr_t self, bool v)) {
    if (auto* cr = object_cast<CanvasRenderer>(self)) cr->set_has_pop_instruction(v);
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::get_materialCount_Injected(System.IntPtr)", int32_t, cr_get_material_count,
              (intptr_t self)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    return (cr && cr->data()) ? int32_t(cr->data()->materials.size()) : 0;
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::set_materialCount_Injected(System.IntPtr,System.Int32)", void,
              cr_set_material_count, (intptr_t self, int32_t n)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    if (!cr) return;
    const size_t count = size_t(std::max(n, 0));
    if ((cr->data() ? cr->data()->materials.size() : 0) != count)
        cr->ensure_data().materials.resize(count);
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::get_popMaterialCount_Injected(System.IntPtr)", int32_t,
              cr_get_pop_material_count, (intptr_t self)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    return (cr && cr->data()) ? int32_t(cr->data()->pop_materials.size()) : 0;
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::set_popMaterialCount_Injected(System.IntPtr,System.Int32)", void,
              cr_set_pop_material_count, (intptr_t self, int32_t n)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    if (!cr) return;
    const size_t count = size_t(std::max(n, 0));
    if ((cr->data() ? cr->data()->pop_materials.size() : 0) != count)
        cr->ensure_data().pop_materials.resize(count);
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::get_absoluteDepth_Injected(System.IntPtr)", int32_t, cr_get_absolute_depth,
              (intptr_t self)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    return cr ? cr->absolute_depth() : -1;
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::get_relativeDepth_Injected(System.IntPtr)", int32_t, cr_get_relative_depth,
              (intptr_t self)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    return cr ? cr->relative_depth() : -1;
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::get_hasMoved_Injected(System.IntPtr)", bool, cr_get_has_moved,
              (intptr_t self)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    return cr && cr->has_moved;
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::get_cullTransparentMesh_Injected(System.IntPtr)", bool,
              cr_get_cull_transparent, (intptr_t self)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    return cr && cr->cull_transparent_mesh();
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::set_cullTransparentMesh_Injected(System.IntPtr,System.Boolean)", void,
              cr_set_cull_transparent, (intptr_t self, bool v)) {
    if (auto* cr = object_cast<CanvasRenderer>(self)) cr->set_cull_transparent_mesh(v);
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::get_hasRectClipping_Injected(System.IntPtr)", bool, cr_get_has_rect_clipping,
              (intptr_t self)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    return cr && cr->has_rect_clipping();
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::get_cull_Injected(System.IntPtr)", bool, cr_get_cull, (intptr_t self)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    return cr && cr->cull();
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::set_cull_Injected(System.IntPtr,System.Boolean)", void, cr_set_cull,
              (intptr_t self, bool v)) {
    if (auto* cr = object_cast<CanvasRenderer>(self)) cr->set_cull(v);
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::SetColor_Injected(System.IntPtr,UnityEngine.Color&)", void, cr_set_color,
              (intptr_t self, const Color* c)) {
    if (auto* cr = object_cast<CanvasRenderer>(self)) cr->set_color(*c);
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::GetColor_Injected(System.IntPtr,UnityEngine.Color&)", void, cr_get_color,
              (intptr_t self, Color* ret)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    *ret = cr ? cr->color() : Color{1, 1, 1, 1};
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::EnableRectClipping_Injected(System.IntPtr,UnityEngine.Rect&)", void,
              cr_enable_rect_clipping, (intptr_t self, const Rect* r)) {
    if (auto* cr = object_cast<CanvasRenderer>(self)) cr->enable_rect_clipping(*r);
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::DisableRectClipping_Injected(System.IntPtr)", void,
              cr_disable_rect_clipping, (intptr_t self)) {
    if (auto* cr = object_cast<CanvasRenderer>(self)) cr->disable_rect_clipping();
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::get_clippingSoftness_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              cr_get_clipping_softness, (intptr_t self, Vector2* ret)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    *ret = (cr && cr->data()) ? cr->data()->clipping_softness : Vector2{0, 0};
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::set_clippingSoftness_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              cr_set_clipping_softness, (intptr_t self, const Vector2* v)) {
    if (auto* cr = object_cast<CanvasRenderer>(self)) cr->set_clipping_softness(*v);
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::SetMaterial_Injected(System.IntPtr,System.IntPtr,System.Int32)", void,
              cr_set_material, (intptr_t self, intptr_t mat, int32_t index)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    if (!cr || index < 0) return;
    Material* m = object_cast<Material>(mat);
    const auto* d = cr->data();
    if (d && size_t(index) < d->materials.size() && d->materials[size_t(index)] == m) return;
    auto& mats = cr->ensure_data().materials;
    if (size_t(index) >= mats.size()) mats.resize(size_t(index) + 1, nullptr);
    if (m) m->note_ui_ref();
    mats[size_t(index)] = m;
    if (m) player::note_post_start_prewarm_dirty(cr);
}

static Material* cr_material_at(intptr_t self, int32_t index) {
    auto* cr = object_cast<CanvasRenderer>(self);
    if (!cr || !cr->data() || index < 0 || size_t(index) >= cr->data()->materials.size()) return nullptr;
    Material* m = cr->data()->materials[size_t(index)];
    return (m && !m->is_destroyed()) ? m : nullptr;
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::GetMaterial_Injected(System.IntPtr,System.Int32)", intptr_t, cr_get_material,
              (intptr_t self, int32_t index)) {
    return managed::return_object(cr_material_at(self, index));
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::SetPopMaterial_Injected(System.IntPtr,System.IntPtr,System.Int32)", void,
              cr_set_pop_material, (intptr_t self, intptr_t mat, int32_t index)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    if (!cr || index < 0) return;
    Material* m = object_cast<Material>(mat);
    const auto* d = cr->data();
    if (d && size_t(index) < d->pop_materials.size() && d->pop_materials[size_t(index)] == m) return;
    auto& mats = cr->ensure_data().pop_materials;
    if (size_t(index) >= mats.size()) mats.resize(size_t(index) + 1, nullptr);
    if (m) m->note_ui_ref();
    mats[size_t(index)] = m;
    if (m) player::note_post_start_prewarm_dirty(cr);
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::GetPopMaterial_Injected(System.IntPtr,System.Int32)", intptr_t,
              cr_get_pop_material, (intptr_t self, int32_t index)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    if (!cr || !cr->data() || index < 0 || size_t(index) >= cr->data()->pop_materials.size()) return 0;
    Material* m = cr->data()->pop_materials[size_t(index)];
    return managed::return_object((m && !m->is_destroyed()) ? m : nullptr);
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::SetTexture_Injected(System.IntPtr,System.IntPtr)", void, cr_set_texture,
              (intptr_t self, intptr_t tex)) {
    if (auto* cr = object_cast<CanvasRenderer>(self)) {
        Texture* t = object_cast<Texture>(tex);
        if ((cr->data() ? cr->data()->texture : nullptr) != t) {
            cr->ensure_data().texture = t;
            if (t) player::note_post_start_prewarm_dirty(cr);
        }
    }
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::SetAlphaTexture_Injected(System.IntPtr,System.IntPtr)", void,
              cr_set_alpha_texture, (intptr_t self, intptr_t tex)) {
    if (auto* cr = object_cast<CanvasRenderer>(self)) {
        Texture* t = object_cast<Texture>(tex);
        if ((cr->data() ? cr->data()->alpha_texture : nullptr) != t) {
            cr->ensure_data().alpha_texture = t;
            if (t) player::note_post_start_prewarm_dirty(cr);
        }
    }
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::GetSecondaryTextureCount_Injected(System.IntPtr)", int32_t,
              cr_get_secondary_tex_count, (intptr_t self)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    return (cr && cr->data()) ? int32_t(cr->data()->secondary_textures.size()) : 0;
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::SetSecondaryTextureCount_Injected(System.IntPtr,System.Int32)", void,
              cr_set_secondary_tex_count, (intptr_t self, int32_t n)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    if (!cr) return;
    const size_t count = size_t(std::max(n, 0));
    if ((cr->data() ? cr->data()->secondary_textures.size() : 0) != count)
        cr->ensure_data().secondary_textures.resize(count);
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::GetSecondaryTextureName_Injected(System.IntPtr,System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, cr_get_secondary_tex_name, (intptr_t self, int32_t index, ManagedSpanWrapper* ret)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    std::string s = (cr && cr->data() && index >= 0 && size_t(index) < cr->data()->secondary_textures.size())
                        ? cr->data()->secondary_textures[size_t(index)].name
                        : std::string();
    managed::set_out_string(ret, s);
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::GetSecondaryTexture_Injected(System.IntPtr,System.Int32)", intptr_t,
              cr_get_secondary_tex, (intptr_t self, int32_t index)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    if (!cr || !cr->data() || index < 0 || size_t(index) >= cr->data()->secondary_textures.size()) return 0;
    Texture* t = cr->data()->secondary_textures[size_t(index)].texture;
    return managed::return_object((t && !t->is_destroyed()) ? t : nullptr);
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::SetSecondaryTexture_Injected(System.IntPtr,System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&,System.IntPtr)",
              void, cr_set_secondary_tex, (intptr_t self, int32_t index, ManagedSpanWrapper* name, intptr_t tex)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    if (!cr || index < 0) return;
    auto label = managed::to_utf8(name);
    Texture* t = object_cast<Texture>(tex);
    const auto* d = cr->data();
    if (d && size_t(index) < d->secondary_textures.size()) {
        const auto& old = d->secondary_textures[size_t(index)];
        if (old.texture == t && old.name == label) return;
    }
    auto& sec = cr->ensure_data().secondary_textures;
    if (size_t(index) >= sec.size()) sec.resize(size_t(index) + 1);
    sec[size_t(index)] = {std::move(label), t};
    if (t) player::note_post_start_prewarm_dirty(cr);
}

// --- CanvasRenderer's UIVertex streams --------------------------------------------------------------------------------
// uGUI's VertexHelper keeps a mesh as one list per channel plus indices; a mesh effect (Shadow, Outline,
// PositionAsUV1, a game's own BaseMeshEffect) reads it as a triangle list of UIVertex (GetUIVertexStream ->
// CreateUIVertexStream) and writes it back (AddUIVertexTriangleStream -> SplitUIVertexStreams). As Unity's: each
// output list is replaced, sized to the vertices; a missing channel reads as zero.
namespace {

using text::UIVertex;
struct V3 {
    float v[3];
};
struct V4 {
    float v[4];
};
struct C32 {
    uint8_t c[4];
};

template <class T, class F>
void split_channel(Il2CppObject* list, const UIVertex* verts, size_t n, F get) {
    if (T* out = bindings::resize_list<T>(list, n, "CanvasRenderer.SplitUIVertexStreams"))
        for (size_t i = 0; i < n; i++) std::memcpy(&out[i], get(verts[i]), sizeof(T));
}

}  // namespace

RADICAL_ICALL("UnityEngine.CanvasRenderer::SplitUIVertexStreamsInternal(System.Object,System.Object,System.Object,System.Object,System.Object,System.Object,System.Object,System.Object,System.Object)",
              void, cr_split_ui_vertex_streams,
              (Il2CppObject* verts, Il2CppObject* positions, Il2CppObject* colors, Il2CppObject* uv0s,
               Il2CppObject* uv1s, Il2CppObject* uv2s, Il2CppObject* uv3s, Il2CppObject* normals,
               Il2CppObject* tangents)) {
    size_t n = 0;
    const UIVertex* v = bindings::read_list<UIVertex>(verts, n, "CanvasRenderer.SplitUIVertexStreams");
    split_channel<V3>(positions, v, n, [](const UIVertex& x) { return x.position; });
    split_channel<C32>(colors, v, n, [](const UIVertex& x) { return x.color; });
    split_channel<V4>(uv0s, v, n, [](const UIVertex& x) { return x.uv0; });
    split_channel<V4>(uv1s, v, n, [](const UIVertex& x) { return x.uv1; });
    split_channel<V4>(uv2s, v, n, [](const UIVertex& x) { return x.uv2; });
    split_channel<V4>(uv3s, v, n, [](const UIVertex& x) { return x.uv3; });
    split_channel<V3>(normals, v, n, [](const UIVertex& x) { return x.normal; });
    split_channel<V4>(tangents, v, n, [](const UIVertex& x) { return x.tangent; });
}

// The triangle list's indices: one per vertex, in order.
RADICAL_ICALL("UnityEngine.CanvasRenderer::SplitIndicesStreamsInternal(System.Object,System.Object)", void,
              cr_split_indices_streams, (Il2CppObject* verts, Il2CppObject* indices)) {
    size_t n = 0;
    bindings::read_list<UIVertex>(verts, n, "CanvasRenderer.SplitUIVertexStreams");
    if (int32_t* out = bindings::resize_list<int32_t>(indices, n, "CanvasRenderer.SplitUIVertexStreams"))
        for (size_t i = 0; i < n; i++) out[i] = int32_t(i);
}

// One UIVertex per index, from the channels (a channel shorter than an index reads as zero).
RADICAL_ICALL("UnityEngine.CanvasRenderer::CreateUIVertexStreamInternal(System.Object,System.Object,System.Object,System.Object,System.Object,System.Object,System.Object,System.Object,System.Object,System.Object)",
              void, cr_create_ui_vertex_stream,
              (Il2CppObject* verts, Il2CppObject* positions, Il2CppObject* colors, Il2CppObject* uv0s,
               Il2CppObject* uv1s, Il2CppObject* uv2s, Il2CppObject* uv3s, Il2CppObject* normals,
               Il2CppObject* tangents, Il2CppObject* indices)) {
    const char* what = "CanvasRenderer.CreateUIVertexStream";
    size_t ni = 0, np = 0, nc = 0, n0 = 0, n1 = 0, n2 = 0, n3 = 0, nn = 0, nt = 0;
    const int32_t* idx = bindings::read_list<int32_t>(indices, ni, what);
    const V3* pos = bindings::read_list<V3>(positions, np, what);
    const C32* col = bindings::read_list<C32>(colors, nc, what);
    const V4* uv0 = bindings::read_list<V4>(uv0s, n0, what);
    const V4* uv1 = bindings::read_list<V4>(uv1s, n1, what);
    const V4* uv2 = bindings::read_list<V4>(uv2s, n2, what);
    const V4* uv3 = bindings::read_list<V4>(uv3s, n3, what);
    const V3* nor = bindings::read_list<V3>(normals, nn, what);
    const V4* tan = bindings::read_list<V4>(tangents, nt, what);
    // Built aside: writing `verts` may allocate (a collection) while the channels are still being read. The buffer is
    // kept between calls (main thread only), so a mesh effect rebuilt every frame doesn't allocate here.
    static std::vector<UIVertex> out;
    out.resize(ni);
    for (size_t i = 0; i < ni; i++) {
        UIVertex& o = out[i];
        std::memset(&o, 0, sizeof o);
        const int32_t k = idx[i];
        if (k < 0) continue;
        const size_t j = size_t(k);
        if (j < np) std::memcpy(o.position, pos[j].v, sizeof o.position);
        if (j < nc) std::memcpy(o.color, col[j].c, sizeof o.color);
        if (j < n0) std::memcpy(o.uv0, uv0[j].v, sizeof o.uv0);
        if (j < n1) std::memcpy(o.uv1, uv1[j].v, sizeof o.uv1);
        if (j < n2) std::memcpy(o.uv2, uv2[j].v, sizeof o.uv2);
        if (j < n3) std::memcpy(o.uv3, uv3[j].v, sizeof o.uv3);
        if (j < nn) std::memcpy(o.normal, nor[j].v, sizeof o.normal);
        if (j < nt) std::memcpy(o.tangent, tan[j].v, sizeof o.tangent);
    }
    bindings::fill_list(verts, out.data(), out.size(), what);
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::SetMesh_Injected(System.IntPtr,System.IntPtr)", void, cr_set_mesh,
              (intptr_t self, intptr_t mesh)) {
    if (auto* cr = object_cast<CanvasRenderer>(self)) cr->set_mesh(object_cast<Mesh>(mesh));
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::GetMesh_Injected(System.IntPtr)", intptr_t, cr_get_mesh, (intptr_t self)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    Mesh* m = (cr && cr->data()) ? cr->data()->source_mesh : nullptr;
    return managed::return_object((m && !m->is_destroyed()) ? m : nullptr);
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::Clear_Injected(System.IntPtr)", void, cr_clear, (intptr_t self)) {
    if (auto* cr = object_cast<CanvasRenderer>(self)) cr->clear();
}

RADICAL_DIRECT_PROP("UnityEngine.CanvasRenderer", cull, bool, "System.Boolean", cr_get_cull, cr_set_cull)
RADICAL_DIRECT_PROP("UnityEngine.CanvasRenderer", hasPopInstruction, bool, "System.Boolean", cr_get_has_pop,
                    cr_set_has_pop)
RADICAL_DIRECT_PROP("UnityEngine.CanvasRenderer", materialCount, int32_t, "System.Int32", cr_get_material_count,
                    cr_set_material_count)
RADICAL_DIRECT_PROP("UnityEngine.CanvasRenderer", popMaterialCount, int32_t, "System.Int32", cr_get_pop_material_count,
                    cr_set_pop_material_count)
RADICAL_DIRECT_GET("UnityEngine.CanvasRenderer::get_absoluteDepth()", int32_t, cr_get_absolute_depth_direct,
                   cr_get_absolute_depth)
RADICAL_DIRECT_GET("UnityEngine.CanvasRenderer::get_hasMoved()", bool, cr_get_has_moved_direct, cr_get_has_moved)
RADICAL_DIRECT_VOID1("UnityEngine.CanvasRenderer::SetColor_Injected(UnityEngine.Color&)", cr_set_color_direct,
                     cr_set_color, const Color*)
RADICAL_DIRECT_VOID1("UnityEngine.CanvasRenderer::GetColor_Injected(UnityEngine.Color&)", cr_get_color_direct,
                     cr_get_color, Color*)
RADICAL_DIRECT_VOID1("UnityEngine.CanvasRenderer::EnableRectClipping_Injected(UnityEngine.Rect&)",
                     cr_enable_rect_clipping_direct, cr_enable_rect_clipping, const Rect*)
RADICAL_DIRECT_VOID0("UnityEngine.CanvasRenderer::DisableRectClipping()", cr_disable_rect_clipping_direct,
                     cr_disable_rect_clipping)
RADICAL_DIRECT_VOID1("UnityEngine.CanvasRenderer::set_clippingSoftness_Injected(UnityEngine.Vector2&)",
                     cr_set_clipping_softness_direct, cr_set_clipping_softness, const Vector2*)
RADICAL_DIRECT_CALL1_OBJ("UnityEngine.CanvasRenderer::GetMaterial(System.Int32)", cr_get_material_direct,
                         cr_material_at, int32_t)
RADICAL_DIRECT_VOID_OBJ1("UnityEngine.CanvasRenderer::SetMaterial(UnityEngine.Material,System.Int32)",
                         cr_set_material_direct, cr_set_material, int32_t)
RADICAL_DIRECT_VOID_OBJ1("UnityEngine.CanvasRenderer::SetPopMaterial(UnityEngine.Material,System.Int32)",
                         cr_set_pop_material_direct, cr_set_pop_material, int32_t)
RADICAL_DIRECT_SET_OBJ("UnityEngine.CanvasRenderer::SetTexture(UnityEngine.Texture)", cr_set_texture_direct,
                       cr_set_texture)
RADICAL_DIRECT_SET_OBJ("UnityEngine.CanvasRenderer::SetAlphaTexture(UnityEngine.Texture)",
                       cr_set_alpha_texture_direct, cr_set_alpha_texture)
RADICAL_DIRECT_SET_OBJ("UnityEngine.CanvasRenderer::SetMesh(UnityEngine.Mesh)", cr_set_mesh_direct, cr_set_mesh)
RADICAL_DIRECT_VOID0("UnityEngine.CanvasRenderer::Clear()", cr_clear_direct, cr_clear)

// --- RectTransformUtility -------------------------------------------------------------------

namespace {

// Strict 4x4 matrix inversion matching Unity's Matrix4x4::Invert_Full: double-precision cofactors avoid
// premature float32 determinant underflow on tiny uniform scales (e.g. 1e-20), while singular matrices
// (any zero-scale axis, including Z) fail and return false rather than identity.
bool invert_4x4_strict(const Matrix4& m, Matrix4& out) {
    double a[16];
    for (int i = 0; i < 16; ++i) a[i] = double(m.m[i]);
    double inv[16];
    inv[0] = a[5] * a[10] * a[15] - a[5] * a[11] * a[14] - a[9] * a[6] * a[15] + a[9] * a[7] * a[14] +
             a[13] * a[6] * a[11] - a[13] * a[7] * a[10];
    inv[4] = -a[4] * a[10] * a[15] + a[4] * a[11] * a[14] + a[8] * a[6] * a[15] - a[8] * a[7] * a[14] -
             a[12] * a[6] * a[11] + a[12] * a[7] * a[10];
    inv[8] = a[4] * a[9] * a[15] - a[4] * a[11] * a[13] - a[8] * a[5] * a[15] + a[8] * a[7] * a[13] +
             a[12] * a[5] * a[11] - a[12] * a[7] * a[9];
    inv[12] = -a[4] * a[9] * a[14] + a[4] * a[10] * a[13] + a[8] * a[5] * a[14] - a[8] * a[6] * a[13] -
              a[12] * a[5] * a[10] + a[12] * a[6] * a[9];
    inv[1] = -a[1] * a[10] * a[15] + a[1] * a[11] * a[14] + a[9] * a[2] * a[15] - a[9] * a[3] * a[14] -
             a[13] * a[2] * a[11] + a[13] * a[3] * a[10];
    inv[5] = a[0] * a[10] * a[15] - a[0] * a[11] * a[14] - a[8] * a[2] * a[15] + a[8] * a[3] * a[14] +
             a[12] * a[2] * a[11] - a[12] * a[3] * a[10];
    inv[9] = -a[0] * a[9] * a[15] + a[0] * a[11] * a[13] + a[8] * a[1] * a[15] - a[8] * a[3] * a[13] -
             a[12] * a[1] * a[11] + a[12] * a[3] * a[9];
    inv[13] = a[0] * a[9] * a[14] - a[0] * a[10] * a[13] - a[8] * a[1] * a[14] + a[8] * a[2] * a[13] +
              a[12] * a[1] * a[10] - a[12] * a[2] * a[9];
    inv[2] = a[1] * a[6] * a[15] - a[1] * a[7] * a[14] - a[5] * a[2] * a[15] + a[5] * a[3] * a[14] +
             a[13] * a[2] * a[7] - a[13] * a[3] * a[6];
    inv[6] = -a[0] * a[6] * a[15] + a[0] * a[7] * a[14] + a[4] * a[2] * a[15] - a[4] * a[3] * a[14] -
             a[12] * a[2] * a[7] + a[12] * a[3] * a[6];
    inv[10] = a[0] * a[5] * a[15] - a[0] * a[7] * a[13] - a[4] * a[1] * a[15] + a[4] * a[3] * a[13] +
              a[12] * a[1] * a[7] - a[12] * a[3] * a[5];
    inv[14] = -a[0] * a[5] * a[14] + a[0] * a[6] * a[13] + a[4] * a[1] * a[14] - a[4] * a[2] * a[13] -
              a[12] * a[1] * a[6] + a[12] * a[2] * a[5];
    inv[3] = -a[1] * a[6] * a[11] + a[1] * a[7] * a[10] + a[5] * a[2] * a[11] - a[5] * a[3] * a[10] -
             a[9] * a[2] * a[7] + a[9] * a[3] * a[6];
    inv[7] = a[0] * a[6] * a[11] - a[0] * a[7] * a[10] - a[4] * a[2] * a[11] + a[4] * a[3] * a[10] +
             a[8] * a[2] * a[7] - a[8] * a[3] * a[6];
    inv[11] = -a[0] * a[5] * a[11] + a[0] * a[7] * a[9] + a[4] * a[1] * a[11] - a[4] * a[3] * a[9] -
              a[8] * a[1] * a[7] + a[8] * a[3] * a[5];
    inv[15] = a[0] * a[5] * a[10] - a[0] * a[6] * a[9] - a[4] * a[1] * a[10] + a[4] * a[2] * a[9] +
              a[8] * a[1] * a[6] - a[8] * a[2] * a[5];
    const double det = a[0] * inv[0] + a[1] * inv[4] + a[2] * inv[8] + a[3] * inv[12];
    if (det == 0.0 || !std::isfinite(det)) {
        out = Matrix4{};
        return false;
    }
    const double idet = 1.0 / det;
    for (int i = 0; i < 16; ++i) out.m[i] = float(inv[i] * idet);
    return true;
}

// True if any localScale axis is zero or non-finite. Checking per-node scale along the TRS chain before
// float32 matrix composition avoids rounding noise (e.g. parent rot 30° scale (0,1,1) + child rot 30° gives
// det ~ -6.7e-9 in float32 instead of 0, which would blow up the inverse to tens of millions).
inline bool has_singular_scale(const Transform* t) {
    const Vector3& s = t->local_scale;
    return s.x == 0.0f || s.y == 0.0f || s.z == 0.0f || !std::isfinite(s.x) || !std::isfinite(s.y) ||
           !std::isfinite(s.z);
}

// Element-local to root-canvas-local transform matrix, and its strict 4x4 inverse.
// Returns true if the transform is invertible; false if singular (e.g. any zero-scale axis on elem or an ancestor).
bool elem_to_root_matrices(const Transform* elem, const Transform* root_t, Matrix4& elem_to_root,
                           Matrix4& root_to_elem) {
    if (elem == root_t) {
        elem_to_root = Matrix4::identity();
        root_to_elem = Matrix4::identity();
        return true;
    }
    // Fast path when elem is a descendant of root_t: compose local TRS chain directly without round-tripping
    // through root_t's world transform.
    constexpr int kStackMax = 64;
    const Transform* stack_buf[kStackMax];
    std::vector<const Transform*> heap_buf;
    int count = 0;
    bool under_root = false;
    for (const Transform* cur = elem; cur && !cur->is_destroyed(); cur = cur->parent) {
        if (cur == root_t) {
            under_root = true;
            break;
        }
        if (has_singular_scale(cur)) {
            elem_to_root = Matrix4{};
            root_to_elem = Matrix4{};
            return false;
        }
        if (count < kStackMax) {
            stack_buf[count++] = cur;
        } else {
            if (heap_buf.empty()) heap_buf.assign(stack_buf, stack_buf + kStackMax);
            heap_buf.push_back(cur);
            count++;
        }
        if (count > 4096) break;
    }
    if (under_root) {
        elem_to_root = Matrix4::identity();
        for (int i = count - 1; i >= 0; --i) {
            const Transform* node = heap_buf.empty() ? stack_buf[i] : heap_buf[size_t(i)];
            elem_to_root = compose_transform_local(elem_to_root, node);
        }
        return invert_4x4_strict(elem_to_root, root_to_elem);
    }
    int root_depth = 0;
    for (const Transform* cur = root_t; cur && !cur->is_destroyed() && ++root_depth <= 4096; cur = cur->parent) {
        if (has_singular_scale(cur)) {
            elem_to_root = Matrix4{};
            root_to_elem = Matrix4{};
            return false;
        }
    }
    Matrix4 world_to_root;
    if (!invert_4x4_strict(transform_local_to_world(root_t), world_to_root)) {
        elem_to_root = Matrix4{};
        root_to_elem = Matrix4{};
        return false;
    }
    elem_to_root = world_to_root * transform_local_to_world(elem);
    return invert_4x4_strict(elem_to_root, root_to_elem);
}

struct PixelAdjustContext {
    Matrix4 elem_to_root;
    Matrix4 root_to_elem;
    float ox = 0.0f;
    float oy = 0.0f;
    float k = 1.0f;
    bool singular = false;

    Vector3 snap_to_root(Vector2 pt) const {
        const Vector3 local = elem_to_root.point(Vector3{pt.x, pt.y, 0.0f});
        const float sx = std::floor(ox + local.x * k + 0.5f);
        const float sy = std::floor(oy + local.y * k + 0.5f);
        return Vector3{(sx - ox) / k, (sy - oy) / k, local.z};
    }
};

// Prepares pixel adjustment for `elem` on `canvas`. Returns false when adjustment does not apply (null
// arguments, non-pixel-perfect canvas, world-space canvas, or non-positive scaleFactor), in which case callers
// return the unadjusted point/rect. When adjustment applies but the element's transform is singular (any zero
// scale axis on `elem` or an ancestor), returns true with `ctx.singular = true`, matching Unity's zero result.
bool prepare_pixel_adjust(Transform* elem, Canvas* canvas, PixelAdjustContext& ctx) {
    if (!elem || !canvas || !canvas->effective_pixel_perfect()) return false;
    Canvas* root = canvas->root_canvas();
    if (!root || root->effective_render_mode() == 2 || root->scale_factor <= 0.0f || !root->game_object) return false;
    Transform* root_t = root->game_object->transform();
    if (!root_t) return false;
    if (!elem_to_root_matrices(elem, root_t, ctx.elem_to_root, ctx.root_to_elem)) {
        ctx.singular = true;
        return true;
    }
    Vector2 pivot{0.5f, 0.5f};
    if (root_t->class_id == ClassID::RectTransform) pivot = static_cast<RectTransform*>(root_t)->pivot;
    const Rect screen = root->pixel_rect();
    ctx.ox = screen.x + screen.width * pivot.x;
    ctx.oy = screen.y + screen.height * pivot.y;
    ctx.k = root->scale_factor;
    ctx.singular = false;
    return true;
}

}  // namespace

// RectTransformUtility.PixelAdjustRect: moves the four edges of the element's rect onto the screen's pixel
// grid on a pixel-perfect screen-space canvas (conformance probes pixeladjust and pixeladjust-edge).
// Non-pixel-perfect, world-space, or null canvases return the unadjusted rect; singular transforms (any zero
// scale axis on the element or an ancestor) return Rect(0,0,0,0), matching Unity's 4x4 matrix inversion.
// Unity snaps the four edge midpoints — (x, cy), (x+w, cy), (cx, y), (cx, y+h) — and when a positive
// width collapses in root X (right_root.x == left_root.x) or a positive height collapses in root Y
// (top_root.y == bot_root.y), expands that root-space coordinate by +1 canvas unit before transforming
// back to local space (matching Unity 6000.3.23f1 across negative, mirrored, and rotated rects).
RADICAL_ICALL("UnityEngine.RectTransformUtility::PixelAdjustRect_Injected(System.IntPtr,System.IntPtr,UnityEngine.Rect&)",
              void, rtu_pixel_adjust_rect, (intptr_t rt_ptr, intptr_t canvas_ptr, Rect* ret)) {
    if (!ret) return;
    auto* rt = object_cast<RectTransform>(rt_ptr);
    if (!rt) {
        *ret = Rect{0, 0, 0, 0};
        return;
    }
    const Rect r = rt->rect();
    *ret = r;
    PixelAdjustContext ctx;
    if (!prepare_pixel_adjust(rt, object_cast<Canvas>(canvas_ptr), ctx)) return;
    if (ctx.singular) {
        *ret = Rect{0, 0, 0, 0};
        return;
    }
    const float cx = r.x + r.width * 0.5f;
    const float cy = r.y + r.height * 0.5f;
    Vector3 left_root = ctx.snap_to_root(Vector2{r.x, cy});
    Vector3 right_root = ctx.snap_to_root(Vector2{r.x + r.width, cy});
    Vector3 bot_root = ctx.snap_to_root(Vector2{cx, r.y});
    Vector3 top_root = ctx.snap_to_root(Vector2{cx, r.y + r.height});
    if (r.width > 0.0f && right_root.x == left_root.x) right_root.x = left_root.x + 1.0f;
    if (r.height > 0.0f && top_root.y == bot_root.y) top_root.y = bot_root.y + 1.0f;
    const Vector3 left = ctx.root_to_elem.point(left_root);
    const Vector3 right = ctx.root_to_elem.point(right_root);
    const Vector3 bot = ctx.root_to_elem.point(bot_root);
    const Vector3 top = ctx.root_to_elem.point(top_root);
    *ret = Rect{left.x, bot.y, right.x - left.x, top.y - bot.y};
}

// RectTransformUtility.PixelAdjustPoint: a point of an element moved onto the screen's pixel grid, on a
// pixel-perfect screen-space canvas (UI.Text moves its whole mesh by what its first vertex moves).
RADICAL_ICALL("UnityEngine.RectTransformUtility::PixelAdjustPoint_Injected(UnityEngine.Vector2&,System.IntPtr,System.IntPtr,UnityEngine.Vector2&)",
              void, rtu_pixel_adjust_point, (const Vector2* point, intptr_t elem_ptr, intptr_t canvas_ptr, Vector2* ret)) {
    if (!ret) return;
    if (!point) {
        *ret = Vector2{0, 0};
        return;
    }
    *ret = *point;
    PixelAdjustContext ctx;
    if (!prepare_pixel_adjust(object_cast<Transform>(elem_ptr), object_cast<Canvas>(canvas_ptr), ctx)) return;
    if (ctx.singular) {
        *ret = Vector2{0, 0};
        return;
    }
    const Vector3 snapped = ctx.root_to_elem.point(ctx.snap_to_root(*point));
    *ret = Vector2{snapped.x, snapped.y};
}

// RectTransformUtility.RectangleContainsScreenPoint (GraphicRaycaster's hit test). `offset` is
// Graphic.raycastPadding (left, bottom, right, top), which shrinks the rect.
RADICAL_ICALL("UnityEngine.RectTransformUtility::PointInRectangle_Injected(UnityEngine.Vector2&,System.IntPtr,System.IntPtr,UnityEngine.Vector4&)",
              bool, rtu_point_in_rectangle, (const Vector2* sp, intptr_t rt_ptr, intptr_t cam_ptr, const Vector4* offset)) {
    auto* rt = object_cast<RectTransform>(rt_ptr);
    if (!rt || !sp) return false;
    return rect_contains_screen_point(rt, *sp, object_cast<Camera>(cam_ptr), offset ? *offset : Vector4{0, 0, 0, 0});
}

RADICAL_ICALL("UnityEngine.RectTransformUtility::PixelAdjustRect_Injected(UnityEngine.RectTransform,UnityEngine.Canvas,UnityEngine.Rect&)",
              void, rtu_pixel_adjust_rect_direct, (Il2CppObject* rt, Il2CppObject* canvas, Rect* ret)) {
    rtu_pixel_adjust_rect(managed::cached_ptr(rt), managed::cached_ptr(canvas), ret);
}

RADICAL_ICALL("UnityEngine.RectTransformUtility::PixelAdjustPoint_Injected(UnityEngine.Vector2&,UnityEngine.Transform,UnityEngine.Canvas,UnityEngine.Vector2&)",
              void, rtu_pixel_adjust_point_direct,
              (const Vector2* point, Il2CppObject* elem, Il2CppObject* canvas, Vector2* ret)) {
    rtu_pixel_adjust_point(point, managed::cached_ptr(elem), managed::cached_ptr(canvas), ret);
}

RADICAL_ICALL("UnityEngine.RectTransformUtility::PointInRectangle_Injected(UnityEngine.Vector2&,UnityEngine.RectTransform,UnityEngine.Camera,UnityEngine.Vector4&)",
              bool, rtu_point_in_rectangle_direct,
              (const Vector2* sp, Il2CppObject* rt, Il2CppObject* cam, const Vector4* offset)) {
    return rtu_point_in_rectangle(sp, managed::cached_ptr(rt), managed::cached_ptr(cam), offset);
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::GetInheritedAlpha_Injected(System.IntPtr)", float, cr_get_inherited_alpha,
              (intptr_t self)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    return cr ? cr->inherited_alpha() : 1.0f;
}

// --- UISystemProfilerApi -------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.UISystemProfilerApi::AddMarker(System.String,UnityEngine.Object)", void,
              ui_system_profiler_add_marker, (Il2CppString* /*name*/, Il2CppObject* /*obj*/)) {}

RADICAL_ICALL("UnityEngine.UISystemProfilerApi::BeginSample(UnityEngine.UISystemProfilerApi/SampleType)", void,
              ui_system_profiler_begin_sample, (int32_t /*type*/)) {}

RADICAL_ICALL("UnityEngine.UISystemProfilerApi::EndSample(UnityEngine.UISystemProfilerApi/SampleType)", void,
              ui_system_profiler_end_sample, (int32_t /*type*/)) {}
