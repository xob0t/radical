// Icalls of UnityEngine.Canvas, UnityEngine.CanvasGroup, and UnityEngine.CanvasRenderer.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#include "assets/settings.h"
#include "bindings/managed_list.h"
#include "core/object.h"
#include "player/player.h"
#include "render/camera.h"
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
    if (auto* c = object_cast<Canvas>(self); c && c->render_mode != v) {
        c->render_mode = v;
        bump_canvas_drive_generation();
    }
}

RADICAL_ICALL("UnityEngine.Canvas::get_isRootCanvas_Injected(System.IntPtr)", bool, canvas_get_is_root,
              (intptr_t self)) {
    auto* c = object_cast<Canvas>(self);
    return c && c->is_root_canvas();
}

RADICAL_ICALL("UnityEngine.Canvas::get_rootCanvas_Injected(System.IntPtr)", intptr_t, canvas_get_root_canvas,
              (intptr_t self)) {
    auto* c = object_cast<Canvas>(self);
    return managed::return_object(c ? c->root_canvas() : nullptr);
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
    return c ? c->scale_factor : 1.0f;
}

RADICAL_ICALL("UnityEngine.Canvas::set_scaleFactor_Injected(System.IntPtr,System.Single)", void,
              canvas_set_scale_factor, (intptr_t self, float v)) {
    if (auto* c = object_cast<Canvas>(self)) {
        const float next = v > 1e-5f ? v : 1.0f;
        if (c->scale_factor != next) {
            c->scale_factor = next;
            bump_canvas_drive_generation();
        }
        // The canvas's rect changes size with its scale: its subtree hears of it (OnRectTransformDimensionsChange).
        if (c->is_root_canvas()) c->update_rect_transform(true);
    }
}

RADICAL_ICALL("UnityEngine.Canvas::get_referencePixelsPerUnit_Injected(System.IntPtr)", float,
              canvas_get_reference_ppu, (intptr_t self)) {
    auto* c = object_cast<Canvas>(self);
    return c ? c->reference_pixels_per_unit : 100.0f;
}

RADICAL_ICALL("UnityEngine.Canvas::set_referencePixelsPerUnit_Injected(System.IntPtr,System.Single)", void,
              canvas_set_reference_ppu, (intptr_t self, float v)) {
    if (auto* c = object_cast<Canvas>(self)) c->reference_pixels_per_unit = v;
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
    if (!c) return false;
    if (c->override_pixel_perfect) return c->pixel_perfect;
    Canvas* root = c->root_canvas();
    return root ? root->pixel_perfect : c->pixel_perfect;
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
    return c ? c->plane_distance : 100.0f;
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
    if (auto* c = object_cast<Canvas>(self)) c->override_sorting = v;
}

RADICAL_ICALL("UnityEngine.Canvas::get_sortingOrder_Injected(System.IntPtr)", int32_t, canvas_get_sorting_order,
              (intptr_t self)) {
    auto* c = object_cast<Canvas>(self);
    return c ? c->sorting_order : 0;
}

RADICAL_ICALL("UnityEngine.Canvas::set_sortingOrder_Injected(System.IntPtr,System.Int32)", void,
              canvas_set_sorting_order, (intptr_t self, int32_t v)) {
    if (auto* c = object_cast<Canvas>(self); c && c->sorting_order != v) {
        c->sorting_order = v;
        bump_canvas_drive_generation();
    }
}

RADICAL_ICALL("UnityEngine.Canvas::get_targetDisplay_Injected(System.IntPtr)", int32_t, canvas_get_target_display,
              (intptr_t self)) {
    auto* c = object_cast<Canvas>(self);
    return c ? c->target_display : 0;
}

RADICAL_ICALL("UnityEngine.Canvas::set_targetDisplay_Injected(System.IntPtr,System.Int32)", void,
              canvas_set_target_display, (intptr_t self, int32_t v)) {
    if (auto* c = object_cast<Canvas>(self)) c->target_display = v;
}

RADICAL_ICALL("UnityEngine.Canvas::get_sortingLayerID_Injected(System.IntPtr)", int32_t, canvas_get_sorting_layer_id,
              (intptr_t self)) {
    auto* c = object_cast<Canvas>(self);
    return c ? c->sorting_layer_id : 0;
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
    managed::set_out_string(ret, c ? assets::sorting_layer_name(c->sorting_layer_id, "Default") : "Default");
}

RADICAL_ICALL("UnityEngine.Canvas::set_sortingLayerName_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, canvas_set_sorting_layer_name, (intptr_t self, ManagedSpanWrapper* name)) {
    if (auto* c = object_cast<Canvas>(self)) c->sorting_layer_id = assets::sorting_layer_id(managed::to_utf8(name));
}

RADICAL_ICALL("UnityEngine.Canvas::get_worldCamera_Injected(System.IntPtr)", intptr_t, canvas_get_world_camera,
              (intptr_t self)) {
    auto* c = object_cast<Canvas>(self);
    return managed::return_object(c ? c->effective_world_camera() : nullptr);
}

RADICAL_ICALL("UnityEngine.Canvas::set_worldCamera_Injected(System.IntPtr,System.IntPtr)", void,
              canvas_set_world_camera, (intptr_t self, intptr_t cam)) {
    if (auto* c = object_cast<Canvas>(self)) {
        Camera* next = object_cast<Camera>(cam);
        if (c->world_camera != next) {
            c->world_camera = next;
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
    return c ? c->normalized_sorting_grid_size : 0.0f;
}

RADICAL_ICALL("UnityEngine.Canvas::set_normalizedSortingGridSize_Injected(System.IntPtr,System.Single)", void,
              canvas_set_norm_grid_size, (intptr_t self, float v)) {
    if (auto* c = object_cast<Canvas>(self)) c->normalized_sorting_grid_size = v;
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

// Unity 2020 passes managed wrappers and expects a wrapper back for the default material.
RADICAL_ICALL("UnityEngine.Canvas::set_worldCamera(UnityEngine.Camera)", void, canvas_set_world_camera_direct,
              (Il2CppObject* self, Il2CppObject* camera)) {
    canvas_set_world_camera(managed::cached_ptr(self), managed::cached_ptr(camera));
}

RADICAL_ICALL("UnityEngine.Canvas::get_renderMode()", int32_t, canvas_get_render_mode_direct, (Il2CppObject* self)) {
    return canvas_get_render_mode(managed::cached_ptr(self));
}

RADICAL_ICALL("UnityEngine.Canvas::get_isRootCanvas()", bool, canvas_get_is_root_direct, (Il2CppObject* self)) {
    return canvas_get_is_root(managed::cached_ptr(self));
}

RADICAL_ICALL("UnityEngine.Canvas::get_scaleFactor()", float, canvas_get_scale_factor_direct, (Il2CppObject* self)) {
    return canvas_get_scale_factor(managed::cached_ptr(self));
}

RADICAL_ICALL("UnityEngine.Canvas::get_renderingDisplaySize_Injected(UnityEngine.Vector2&)", void,
              canvas_get_rendering_display_size_direct, (Il2CppObject* self, Vector2* ret)) {
    canvas_get_rendering_display_size(managed::cached_ptr(self), ret);
}

RADICAL_ICALL("UnityEngine.Canvas::set_scaleFactor(System.Single)", void, canvas_set_scale_factor_direct,
              (Il2CppObject* self, float value)) {
    canvas_set_scale_factor(managed::cached_ptr(self), value);
}

RADICAL_ICALL("UnityEngine.Canvas::get_targetDisplay()", int32_t, canvas_get_target_display_direct,
              (Il2CppObject* self)) {
    return canvas_get_target_display(managed::cached_ptr(self));
}

RADICAL_ICALL("UnityEngine.Canvas::set_targetDisplay(System.Int32)", void, canvas_set_target_display_direct,
              (Il2CppObject* self, int32_t value)) {
    canvas_set_target_display(managed::cached_ptr(self), value);
}

RADICAL_ICALL("UnityEngine.Canvas::get_pixelPerfect()", bool, canvas_get_pixel_perfect_direct, (Il2CppObject* self)) {
    return canvas_get_pixel_perfect(managed::cached_ptr(self));
}

RADICAL_ICALL("UnityEngine.Canvas::set_pixelPerfect(System.Boolean)", void, canvas_set_pixel_perfect_direct,
              (Il2CppObject* self, bool value)) {
    canvas_set_pixel_perfect(managed::cached_ptr(self), value);
}

RADICAL_ICALL("UnityEngine.Canvas::get_overridePixelPerfect()", bool, canvas_get_override_pixel_perfect_direct,
              (Il2CppObject* self)) {
    return canvas_get_override_pixel_perfect(managed::cached_ptr(self));
}

RADICAL_ICALL("UnityEngine.Canvas::set_overridePixelPerfect(System.Boolean)", void,
              canvas_set_override_pixel_perfect_direct, (Il2CppObject* self, bool value)) {
    canvas_set_override_pixel_perfect(managed::cached_ptr(self), value);
}

RADICAL_ICALL("UnityEngine.Canvas::get_overrideSorting()", bool, canvas_get_override_sorting_direct,
              (Il2CppObject* self)) {
    return canvas_get_override_sorting(managed::cached_ptr(self));
}

RADICAL_ICALL("UnityEngine.Canvas::GetDefaultCanvasMaterial()", Il2CppObject*, canvas_get_default_material_direct, ()) {
    return managed::wrapper_of(default_canvas_material());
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

// --- CanvasRenderer ------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.CanvasRenderer::get_hasPopInstruction_Injected(System.IntPtr)", bool, cr_get_has_pop,
              (intptr_t self)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    return cr && cr->has_pop_instruction;
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::set_hasPopInstruction_Injected(System.IntPtr,System.Boolean)", void,
              cr_set_has_pop, (intptr_t self, bool v)) {
    if (auto* cr = object_cast<CanvasRenderer>(self)) cr->has_pop_instruction = v;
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
    if (n <= 0) {
        if (cr->data_) cr->data_->materials.clear();
        return;
    }
    cr->ensure_data().materials.resize(size_t(n), nullptr);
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
    if (n <= 0) {
        if (cr->data_) cr->data_->pop_materials.clear();
        return;
    }
    cr->ensure_data().pop_materials.resize(size_t(n), nullptr);
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::get_absoluteDepth_Injected(System.IntPtr)", int32_t, cr_get_absolute_depth,
              (intptr_t self)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    return cr ? cr->absolute_depth : -1;
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::get_relativeDepth_Injected(System.IntPtr)", int32_t, cr_get_relative_depth,
              (intptr_t self)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    return cr ? cr->relative_depth : -1;
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::get_hasMoved_Injected(System.IntPtr)", bool, cr_get_has_moved,
              (intptr_t self)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    return cr && cr->has_moved;
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::get_cullTransparentMesh_Injected(System.IntPtr)", bool,
              cr_get_cull_transparent, (intptr_t self)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    return cr && cr->cull_transparent_mesh;
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::set_cullTransparentMesh_Injected(System.IntPtr,System.Boolean)", void,
              cr_set_cull_transparent, (intptr_t self, bool v)) {
    if (auto* cr = object_cast<CanvasRenderer>(self)) cr->cull_transparent_mesh = v;
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::get_hasRectClipping_Injected(System.IntPtr)", bool, cr_get_has_rect_clipping,
              (intptr_t self)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    return cr && cr->has_rect_clipping;
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::get_cull_Injected(System.IntPtr)", bool, cr_get_cull, (intptr_t self)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    return cr && cr->cull;
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::set_cull_Injected(System.IntPtr,System.Boolean)", void, cr_set_cull,
              (intptr_t self, bool v)) {
    if (auto* cr = object_cast<CanvasRenderer>(self)) cr->cull = v;
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::SetColor_Injected(System.IntPtr,UnityEngine.Color&)", void, cr_set_color,
              (intptr_t self, const Color* c)) {
    if (auto* cr = object_cast<CanvasRenderer>(self)) cr->color = *c;
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::GetColor_Injected(System.IntPtr,UnityEngine.Color&)", void, cr_get_color,
              (intptr_t self, Color* ret)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    *ret = cr ? cr->color : Color{1, 1, 1, 1};
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::EnableRectClipping_Injected(System.IntPtr,UnityEngine.Rect&)", void,
              cr_enable_rect_clipping, (intptr_t self, const Rect* r)) {
    if (auto* cr = object_cast<CanvasRenderer>(self)) {
        cr->has_rect_clipping = true;
        cr->ensure_data().clip_rect = *r;
    }
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::DisableRectClipping_Injected(System.IntPtr)", void,
              cr_disable_rect_clipping, (intptr_t self)) {
    if (auto* cr = object_cast<CanvasRenderer>(self)) cr->has_rect_clipping = false;
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::get_clippingSoftness_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              cr_get_clipping_softness, (intptr_t self, Vector2* ret)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    *ret = (cr && cr->data()) ? cr->data()->clipping_softness : Vector2{0, 0};
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::set_clippingSoftness_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              cr_set_clipping_softness, (intptr_t self, const Vector2* v)) {
    if (auto* cr = object_cast<CanvasRenderer>(self)) {
        if (!cr->data_ && v->x == 0 && v->y == 0) return;
        cr->ensure_data().clipping_softness = *v;
    }
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::SetMaterial_Injected(System.IntPtr,System.IntPtr,System.Int32)", void,
              cr_set_material, (intptr_t self, intptr_t mat, int32_t index)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    if (!cr || index < 0) return;
    auto& mats = cr->ensure_data().materials;
    if (size_t(index) >= mats.size()) mats.resize(size_t(index) + 1, nullptr);
    Material* m = object_cast<Material>(mat);
    if (m) m->note_ui_ref();
    mats[size_t(index)] = m;
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::GetMaterial_Injected(System.IntPtr,System.Int32)", intptr_t, cr_get_material,
              (intptr_t self, int32_t index)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    if (!cr || !cr->data() || index < 0 || size_t(index) >= cr->data()->materials.size()) return 0;
    Material* m = cr->data()->materials[size_t(index)];
    return managed::return_object((m && !m->is_destroyed()) ? m : nullptr);
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::SetPopMaterial_Injected(System.IntPtr,System.IntPtr,System.Int32)", void,
              cr_set_pop_material, (intptr_t self, intptr_t mat, int32_t index)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    if (!cr || index < 0) return;
    auto& mats = cr->ensure_data().pop_materials;
    if (size_t(index) >= mats.size()) mats.resize(size_t(index) + 1, nullptr);
    Material* m = object_cast<Material>(mat);
    if (m) m->note_ui_ref();
    mats[size_t(index)] = m;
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
        if (!t && !cr->data_) return;
        cr->ensure_data().texture = t;
    }
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::SetAlphaTexture_Injected(System.IntPtr,System.IntPtr)", void,
              cr_set_alpha_texture, (intptr_t self, intptr_t tex)) {
    if (auto* cr = object_cast<CanvasRenderer>(self)) {
        Texture* t = object_cast<Texture>(tex);
        if (!t && !cr->data_) return;
        cr->ensure_data().alpha_texture = t;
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
    if (n <= 0) {
        if (cr->data_) cr->data_->secondary_textures.clear();
        return;
    }
    cr->ensure_data().secondary_textures.resize(size_t(n));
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
    auto& sec = cr->ensure_data().secondary_textures;
    if (size_t(index) >= sec.size()) sec.resize(size_t(index) + 1);
    sec[size_t(index)].name = managed::to_utf8(name);
    sec[size_t(index)].texture = object_cast<Texture>(tex);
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

RADICAL_ICALL("UnityEngine.CanvasRenderer::get_cull()", bool, cr_get_cull_direct, (Il2CppObject* self)) {
    return cr_get_cull(managed::cached_ptr(self));
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::set_materialCount(System.Int32)", void, cr_set_material_count_direct,
              (Il2CppObject* self, int32_t count)) {
    cr_set_material_count(managed::cached_ptr(self), count);
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::SetMaterial(UnityEngine.Material,System.Int32)", void, cr_set_material_direct,
              (Il2CppObject* self, Il2CppObject* material, int32_t index)) {
    cr_set_material(managed::cached_ptr(self), managed::cached_ptr(material), index);
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::SetTexture(UnityEngine.Texture)", void, cr_set_texture_direct,
              (Il2CppObject* self, Il2CppObject* texture)) {
    cr_set_texture(managed::cached_ptr(self), managed::cached_ptr(texture));
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::SetAlphaTexture(UnityEngine.Texture)", void, cr_set_alpha_texture_direct,
              (Il2CppObject* self, Il2CppObject* texture)) {
    cr_set_alpha_texture(managed::cached_ptr(self), managed::cached_ptr(texture));
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::SetMesh(UnityEngine.Mesh)", void, cr_set_mesh_direct,
              (Il2CppObject* self, Il2CppObject* mesh)) {
    cr_set_mesh(managed::cached_ptr(self), managed::cached_ptr(mesh));
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::Clear()", void, cr_clear_direct, (Il2CppObject* self)) {
    cr_clear(managed::cached_ptr(self));
}

// --- RectTransformUtility -------------------------------------------------------------------

namespace {

// A point of an element (in its local space) moved onto the screen's pixel grid, on a screen-space canvas. The point
// goes to the root canvas's pixels (its local space times the scale factor, from the screen position of its pivot), is
// rounded there (halves up, as Unity does: conformance probe pixeladjust), and comes back. False (the point as it is) on a world-space canvas or one with no
// scale.
bool pixel_adjust(Vector2 point, Transform* elem, Canvas* canvas, Vector2& out) {
    out = point;
    if (!elem || !canvas) return false;
    Canvas* root = canvas->root_canvas();
    if (!root || root->effective_render_mode() == 2 || root->scale_factor <= 0 || !root->game_object) return false;
    Transform* rt = root->game_object->transform();
    if (!rt) return false;
    Vector2 pivot{0.5f, 0.5f};
    if (rt->class_id == ClassID::RectTransform) pivot = static_cast<RectTransform*>(rt)->pivot;
    const Rect screen = root->pixel_rect();
    const float ox = screen.x + screen.width * pivot.x, oy = screen.y + screen.height * pivot.y;
    const float k = root->scale_factor;
    const Vector3 local = rt->inverse_transform_point(elem->transform_point(Vector3{point.x, point.y, 0}));
    const float sx = std::floor(ox + local.x * k + 0.5f), sy = std::floor(oy + local.y * k + 0.5f);
    const Vector3 snapped = elem->inverse_transform_point(rt->transform_point(Vector3{(sx - ox) / k, (sy - oy) / k, local.z}));
    out = Vector2{snapped.x, snapped.y};
    return true;
}

}  // namespace

// RectTransformUtility.PixelAdjustRect: the element's rect with its corners moved onto the screen's pixel grid
// (Graphic.GetPixelAdjustedRect asks only on pixel-perfect screen-space canvases; Image, RawImage and the rest draw
// that rect). Both corners snap as PixelAdjustPoint snaps a point, so an edge never sits half way across a pixel.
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
    Vector2 a, b;
    auto* canvas = object_cast<Canvas>(canvas_ptr);
    if (!pixel_adjust(Vector2{r.x, r.y}, rt, canvas, a) || !pixel_adjust(Vector2{r.x + r.width, r.y + r.height}, rt, canvas, b))
        return;
    const float x0 = std::min(a.x, b.x), y0 = std::min(a.y, b.y);
    *ret = Rect{x0, y0, std::max(a.x, b.x) - x0, std::max(a.y, b.y) - y0};
}

// RectTransformUtility.PixelAdjustPoint: a point of an element moved onto the screen's pixel grid, on a screen-space
// canvas (Graphic.PixelAdjustPoint asks only on pixel-perfect ones; UI.Text moves its whole mesh by what its first
// vertex moves).
RADICAL_ICALL("UnityEngine.RectTransformUtility::PixelAdjustPoint_Injected(UnityEngine.Vector2&,System.IntPtr,System.IntPtr,UnityEngine.Vector2&)",
              void, rtu_pixel_adjust_point, (const Vector2* point, intptr_t elem_ptr, intptr_t canvas_ptr, Vector2* ret)) {
    if (!ret) return;
    if (!point) {
        *ret = Vector2{0, 0};
        return;
    }
    pixel_adjust(*point, object_cast<Transform>(elem_ptr), object_cast<Canvas>(canvas_ptr), *ret);
}

// RectTransformUtility.RectangleContainsScreenPoint (GraphicRaycaster's hit test). `offset` is
// Graphic.raycastPadding (left, bottom, right, top), which shrinks the rect.
RADICAL_ICALL("UnityEngine.RectTransformUtility::PointInRectangle_Injected(UnityEngine.Vector2&,System.IntPtr,System.IntPtr,UnityEngine.Vector4&)",
              bool, rtu_point_in_rectangle, (const Vector2* sp, intptr_t rt_ptr, intptr_t cam_ptr, const Vector4* offset)) {
    auto* rt = object_cast<RectTransform>(rt_ptr);
    if (!rt || !sp) return false;
    return rect_contains_screen_point(rt, *sp, object_cast<Camera>(cam_ptr), offset ? *offset : Vector4{0, 0, 0, 0});
}

RADICAL_ICALL("UnityEngine.CanvasRenderer::GetInheritedAlpha_Injected(System.IntPtr)", float, cr_get_inherited_alpha,
              (intptr_t self)) {
    auto* cr = object_cast<CanvasRenderer>(self);
    return cr ? cr->inherited_alpha() : 1.0f;
}
