// Icalls of UnityEngine.Canvas, UnityEngine.CanvasGroup, and UnityEngine.CanvasRenderer.
#include <algorithm>
#include <cstring>

#include "assets/settings.h"
#include "core/log.h"
#include "core/object.h"
#include "player/player.h"
#include "render/ui.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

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
    if (auto* c = object_cast<Canvas>(self)) c->render_mode = v;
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
        c->scale_factor = v > 1e-5f ? v : 1.0f;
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
    if (auto* c = object_cast<Canvas>(self)) c->override_pixel_perfect = v;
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

RADICAL_ICALL("UnityEngine.Canvas::get_pixelPerfect_Injected(System.IntPtr)", bool, canvas_get_pixel_perfect,
              (intptr_t self)) {
    auto* c = object_cast<Canvas>(self);
    return c && c->pixel_perfect;
}

RADICAL_ICALL("UnityEngine.Canvas::set_pixelPerfect_Injected(System.IntPtr,System.Boolean)", void,
              canvas_set_pixel_perfect, (intptr_t self, bool v)) {
    if (auto* c = object_cast<Canvas>(self)) c->pixel_perfect = v;
}

RADICAL_ICALL("UnityEngine.Canvas::get_planeDistance_Injected(System.IntPtr)", float, canvas_get_plane_distance,
              (intptr_t self)) {
    auto* c = object_cast<Canvas>(self);
    return c ? c->plane_distance : 100.0f;
}

RADICAL_ICALL("UnityEngine.Canvas::set_planeDistance_Injected(System.IntPtr,System.Single)", void,
              canvas_set_plane_distance, (intptr_t self, float v)) {
    if (auto* c = object_cast<Canvas>(self)) c->plane_distance = v;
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
    if (auto* c = object_cast<Canvas>(self)) c->sorting_order = v;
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
    if (auto* c = object_cast<Canvas>(self)) c->world_camera = object_cast<Camera>(cam);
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
    mats[size_t(index)] = object_cast<Material>(mat);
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
    mats[size_t(index)] = object_cast<Material>(mat);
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

// --- RectTransformUtility -------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.RectTransformUtility::PixelAdjustRect_Injected(System.IntPtr,System.IntPtr,UnityEngine.Rect&)",
              void, rtu_pixel_adjust_rect, (intptr_t rt_ptr, intptr_t canvas_ptr, Rect* ret)) {
    if (!ret) return;
    auto* rt = object_cast<RectTransform>(rt_ptr);
    *ret = rt ? rt->rect() : Rect{0, 0, 0, 0};
}

RADICAL_ICALL("UnityEngine.RectTransformUtility::PixelAdjustPoint_Injected(UnityEngine.Vector2&,System.IntPtr,System.IntPtr,UnityEngine.Vector2&)",
              void, rtu_pixel_adjust_point, (const Vector2* point, intptr_t elem_ptr, intptr_t canvas_ptr, Vector2* ret)) {
    if (ret) *ret = point ? *point : Vector2{0, 0};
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

// --- TextGenerator (legacy uGUI Text, TextMesh) ------------------------------------------------------------------
//
// Radical lays out no legacy-font text yet: there is no glyph rasterizer for Font assets. Until then a TextGenerator
// gets a real native handle that generates nothing (no vertices, characters or lines; Populate succeeds), so a
// Text draws empty. Without a handle every Text threw NullReferenceException from Canvas.SendWillRenderCanvases each
// frame, and the exception ended that callback, so the canvases after it were never rebuilt either.
namespace {
struct TextGeneratorHandle {
    int32_t font_size = 0;
};
}  // namespace

RADICAL_ICALL("UnityEngine.TextGenerator::Internal_Create()", intptr_t, text_generator_create, ()) {
    RLOG_ONCE("text", "TextGenerator: legacy font text is laid out empty (no glyph rasterizer for Font assets)");
    return reinterpret_cast<intptr_t>(new TextGeneratorHandle());
}

RADICAL_ICALL("UnityEngine.TextGenerator::Internal_Destroy(System.IntPtr)", void, text_generator_destroy, (intptr_t ptr)) {
    delete reinterpret_cast<TextGeneratorHandle*>(ptr);
}

RADICAL_ICALL("UnityEngine.TextGenerator::Populate_Internal_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.IntPtr,UnityEngine.Color&,System.Int32,System.Single,System.Single,UnityEngine.FontStyle,System.Boolean,System.Boolean,System.Int32,System.Int32,System.Int32,System.Int32,System.Boolean,UnityEngine.TextAnchor,System.Single,System.Single,System.Single,System.Single,System.Boolean,System.Boolean,System.UInt32&)",
              bool, text_generator_populate,
              (intptr_t ptr, ManagedSpanWrapper* /*text*/, intptr_t /*font*/, const Color* /*color*/, int32_t font_size,
               float /*scale*/, float /*line_spacing*/, int32_t /*style*/, bool /*rich*/, bool /*best_fit*/,
               int32_t /*min_size*/, int32_t /*max_size*/, int32_t /*v_overflow*/, int32_t /*h_overflow*/,
               bool /*update_bounds*/, int32_t /*anchor*/, float /*extents_x*/, float /*extents_y*/, float /*pivot_x*/,
               float /*pivot_y*/, bool /*out_of_bounds*/, bool /*align_by_geometry*/, uint32_t* error)) {
    if (auto* h = reinterpret_cast<TextGeneratorHandle*>(ptr)) h->font_size = font_size;
    if (error) *error = 0;
    return true;
}

RADICAL_ICALL("UnityEngine.TextGenerator::get_rectExtents_Injected(System.IntPtr,UnityEngine.Rect&)", void,
              text_generator_rect_extents, (intptr_t, Rect* ret)) {
    if (ret) *ret = Rect{0, 0, 0, 0};
}

RADICAL_ICALL("UnityEngine.TextGenerator::get_vertexCount_Injected(System.IntPtr)", int32_t, text_generator_vertex_count,
              (intptr_t)) {
    return 0;
}

RADICAL_ICALL("UnityEngine.TextGenerator::get_characterCount_Injected(System.IntPtr)", int32_t,
              text_generator_character_count, (intptr_t)) {
    return 0;
}

RADICAL_ICALL("UnityEngine.TextGenerator::get_lineCount_Injected(System.IntPtr)", int32_t, text_generator_line_count,
              (intptr_t)) {
    return 0;
}

RADICAL_ICALL("UnityEngine.TextGenerator::get_fontSizeUsedForBestFit_Injected(System.IntPtr)", int32_t,
              text_generator_best_fit_size, (intptr_t ptr)) {
    auto* h = reinterpret_cast<TextGeneratorHandle*>(ptr);
    return h ? h->font_size : 0;
}

// The lists stay as the generator's constructor made them: empty.
RADICAL_ICALL("UnityEngine.TextGenerator::GetVerticesInternal_Injected(System.IntPtr,System.Object)", void,
              text_generator_get_vertices, (intptr_t, Il2CppObject*)) {}
RADICAL_ICALL("UnityEngine.TextGenerator::GetCharactersInternal_Injected(System.IntPtr,System.Object)", void,
              text_generator_get_characters, (intptr_t, Il2CppObject*)) {}
RADICAL_ICALL("UnityEngine.TextGenerator::GetLinesInternal_Injected(System.IntPtr,System.Object)", void,
              text_generator_get_lines, (intptr_t, Il2CppObject*)) {}
