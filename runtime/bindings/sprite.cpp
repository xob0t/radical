// Icalls of Sprite, SortingLayer, Renderer, SpriteRenderer, MeshFilter, and SpriteMask.
#include <algorithm>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "assets/settings.h"
#include "bindings/direct.h"
#include "bindings/managed_list.h"
#include "bindings/marshal.h"
#include "core/log.h"
#include "player/player.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/skinning.h"
#include "render/sprite.h"
#include "render/visibility.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

namespace radical::render {
MaterialPropertyBlock* property_block(intptr_t p);
intptr_t property_block_m_ptr(Il2CppObject* self);
}

using namespace radical;
using namespace radical::render;
using bindings::Bounds;
using bindings::fill_blittable_array;
using managed::BlittableArrayWrapper;
using managed::ManagedSpanWrapper;

namespace {

Il2CppClass* vector2_class() {
    static Il2CppClass* k = managed::find_class("UnityEngine", "Vector2");
    return k;
}

Il2CppClass* uint16_class() {
    static Il2CppClass* k = managed::find_class("System", "UInt16");
    return k;
}

Il2CppClass* material_class() {
    static Il2CppClass* k = managed::find_class("UnityEngine", "Material");
    return k;
}

int32_t prop_main_tex() { static int32_t id = property_id("_MainTex"); return id; }
int32_t prop_alpha_tex() { static int32_t id = property_id("_AlphaTex"); return id; }

}  // namespace

// --- Sprite ---------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Sprite::GetPackingMode_Injected(System.IntPtr)", int32_t, sprite_get_packing_mode, (intptr_t self)) {
    auto* s = object_cast<Sprite>(self);
    return s ? s->packing_mode() : 1;
}

RADICAL_ICALL("UnityEngine.Sprite::GetPackingRotation_Injected(System.IntPtr)", int32_t, sprite_get_packing_rotation,
              (intptr_t self)) {
    auto* s = object_cast<Sprite>(self);
    return s ? s->packing_rotation() : 0;
}

RADICAL_ICALL("UnityEngine.Sprite::GetPacked_Injected(System.IntPtr)", int32_t, sprite_get_packed, (intptr_t self)) {
    auto* s = object_cast<Sprite>(self);
    return (s && s->is_packed()) ? 1 : 0;
}

RADICAL_ICALL("UnityEngine.Sprite::GetTextureRect_Injected(System.IntPtr,UnityEngine.Rect&)", void, sprite_get_texture_rect,
              (intptr_t self, Rect* ret)) {
    auto* s = object_cast<Sprite>(self);
    if (!ret) return;
    if (!s) { *ret = {0, 0, 0, 0}; return; }
    *ret = (s->texture_rect.width > 0.0f && s->texture_rect.height > 0.0f) ? s->texture_rect : s->rect;
}

RADICAL_ICALL("UnityEngine.Sprite::GetTextureRectOffset_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              sprite_get_texture_rect_offset, (intptr_t self, Vector2* ret)) {
    auto* s = object_cast<Sprite>(self);
    if (ret) *ret = s ? s->texture_rect_offset : Vector2{0, 0};
}

RADICAL_ICALL("UnityEngine.Sprite::GetInnerUVs_Injected(System.IntPtr,UnityEngine.Vector4&)", void, sprite_get_inner_uvs,
              (intptr_t self, Vector4* ret)) {
    auto* s = object_cast<Sprite>(self);
    if (ret) *ret = s ? s->inner_uvs() : Vector4{0, 0, 1, 1};
}

RADICAL_ICALL("UnityEngine.Sprite::GetOuterUVs_Injected(System.IntPtr,UnityEngine.Vector4&)", void, sprite_get_outer_uvs,
              (intptr_t self, Vector4* ret)) {
    auto* s = object_cast<Sprite>(self);
    if (ret) *ret = s ? s->outer_uvs() : Vector4{0, 0, 1, 1};
}

RADICAL_ICALL("UnityEngine.Sprite::GetPadding_Injected(System.IntPtr,UnityEngine.Vector4&)", void, sprite_get_padding,
              (intptr_t self, Vector4* ret)) {
    auto* s = object_cast<Sprite>(self);
    if (ret) *ret = s ? s->padding() : Vector4{0, 0, 0, 0};
}

RADICAL_ICALL("UnityEngine.Sprite::get_bounds_Injected(System.IntPtr,UnityEngine.Bounds&)", void, sprite_get_bounds,
              (intptr_t self, Bounds* ret)) {
    auto* s = object_cast<Sprite>(self);
    if (ret) *ret = s ? Bounds{s->bounds_center, s->bounds_extents} : Bounds{{0, 0, 0}, {0, 0, 0}};
}

RADICAL_ICALL("UnityEngine.Sprite::get_rect_Injected(System.IntPtr,UnityEngine.Rect&)", void, sprite_get_rect,
              (intptr_t self, Rect* ret)) {
    auto* s = object_cast<Sprite>(self);
    if (ret) *ret = s ? s->rect : Rect{0, 0, 0, 0};
}

RADICAL_ICALL("UnityEngine.Sprite::get_border_Injected(System.IntPtr,UnityEngine.Vector4&)", void, sprite_get_border,
              (intptr_t self, Vector4* ret)) {
    auto* s = object_cast<Sprite>(self);
    if (ret) *ret = s ? s->border : Vector4{0, 0, 0, 0};
}

static Texture2D* sprite_texture(intptr_t self) {
    auto* s = object_cast<Sprite>(self);
    return (s && s->texture && !s->texture->is_destroyed()) ? s->texture : nullptr;
}

RADICAL_ICALL("UnityEngine.Sprite::get_texture_Injected(System.IntPtr)", intptr_t, sprite_get_texture, (intptr_t self)) {
    return managed::return_object(sprite_texture(self));
}

RADICAL_DIRECT_GET_OBJ("UnityEngine.Sprite::get_texture()", sprite_get_texture_direct, sprite_texture)

RADICAL_ICALL("UnityEngine.Sprite::get_extrude_Injected(System.IntPtr)", uint32_t, sprite_get_extrude, (intptr_t self)) {
    auto* s = object_cast<Sprite>(self);
    return s ? s->extrude : 0u;
}

RADICAL_ICALL("UnityEngine.Sprite::get_pixelsPerUnit_Injected(System.IntPtr)", float, sprite_get_ppu, (intptr_t self)) {
    auto* s = object_cast<Sprite>(self);
    return s ? s->pixels_per_unit : 100.0f;
}

RADICAL_ICALL("UnityEngine.Sprite::get_spriteAtlasTextureScale_Injected(System.IntPtr)", float, sprite_get_atlas_scale,
              (intptr_t self)) {
    auto* s = object_cast<Sprite>(self);
    return s ? s->downscale_multiplier : 1.0f;
}

static Texture2D* sprite_alpha_split_texture(intptr_t self) {
    auto* s = object_cast<Sprite>(self);
    return (s && s->alpha_texture && !s->alpha_texture->is_destroyed()) ? s->alpha_texture : nullptr;
}

RADICAL_ICALL("UnityEngine.Sprite::get_associatedAlphaSplitTexture_Injected(System.IntPtr)", intptr_t,
              sprite_get_alpha_split_texture, (intptr_t self)) {
    return managed::return_object(sprite_alpha_split_texture(self));
}

RADICAL_ICALL("UnityEngine.Sprite::get_pivot_Injected(System.IntPtr,UnityEngine.Vector2&)", void, sprite_get_pivot,
              (intptr_t self, Vector2* ret)) {
    auto* s = object_cast<Sprite>(self);
    if (ret) *ret = s ? s->pivot_pixels() : Vector2{0, 0};
}

RADICAL_ICALL("UnityEngine.Sprite::GetPhysicsShapeCount_Injected(System.IntPtr)", int32_t,
              sprite_get_physics_shape_count, (intptr_t self)) {
    auto* s = object_cast<Sprite>(self);
    return s ? int32_t(s->physics_shapes.size()) : 0;
}

RADICAL_DIRECT_GET("UnityEngine.Sprite::GetPhysicsShapeCount()", int32_t, sprite_get_physics_shape_count_direct,
                   sprite_get_physics_shape_count)

RADICAL_ICALL("UnityEngine.Sprite::Internal_GetPhysicsShapePointCount_Injected(System.IntPtr,System.Int32)", int32_t,
              sprite_get_physics_shape_point_count, (intptr_t self, int32_t shape_idx)) {
    auto* s = object_cast<Sprite>(self);
    if (!s || shape_idx < 0 || size_t(shape_idx) >= s->physics_shapes.size()) return 0;
    return int32_t(s->physics_shapes[size_t(shape_idx)].size());
}

RADICAL_DIRECT_CALL1("UnityEngine.Sprite::Internal_GetPhysicsShapePointCount(System.Int32)", int32_t,
                     sprite_get_physics_shape_point_count_direct, sprite_get_physics_shape_point_count, int32_t)

RADICAL_ICALL("UnityEngine.Sprite::GetPhysicsShapeImpl(UnityEngine.Sprite,System.Int32,System.Collections.Generic.List_UnityEngine_Vector2)",
              void, sprite_get_physics_shape_impl, (Il2CppObject* sprite, int32_t shape_idx, Il2CppObject* physics_shape)) {
    auto* s = object_cast<Sprite>(managed::cached_ptr(sprite));
    if (!s || !physics_shape || shape_idx < 0 || size_t(shape_idx) >= s->physics_shapes.size()) {
        if (physics_shape) bindings::fill_list<Vector2>(physics_shape, nullptr, 0, "Sprite.GetPhysicsShape");
        return;
    }
    const auto& poly = s->physics_shapes[size_t(shape_idx)];
    bindings::fill_list<Vector2>(physics_shape, poly.data(), poly.size(), "Sprite.GetPhysicsShape");
}

RADICAL_ICALL("UnityEngine.Sprite::GetSecondaryTextureCount_Injected(System.IntPtr)", int32_t,
              sprite_get_secondary_texture_count, (intptr_t self)) {
    auto* s = object_cast<Sprite>(self);
    return s ? int32_t(s->secondary_textures.size()) : 0;
}

RADICAL_ICALL("UnityEngine.Sprite::GetSecondaryTexture_Injected(System.IntPtr,System.Int32)", intptr_t,
              sprite_get_secondary_texture, (intptr_t self, int32_t index)) {
    auto* s = object_cast<Sprite>(self);
    if (!s || index < 0 || size_t(index) >= s->secondary_textures.size()) return 0;
    Texture2D* t = s->secondary_textures[size_t(index)].texture;
    return managed::return_object((t && !t->is_destroyed()) ? t : nullptr);
}

RADICAL_ICALL("UnityEngine.Sprite::GetSecondaryTextures_Injected(System.IntPtr,UnityEngine.SecondarySpriteTexture[])", int32_t,
              sprite_get_secondary_textures, (intptr_t self, Il2CppArray* out)) {
    auto* s = object_cast<Sprite>(self);
    if (!s || !out || s->secondary_textures.empty()) return 0;
    uint32_t cap = il2cpp::il2cpp_array_length(out);
    uint32_t n = std::min<uint32_t>(cap, uint32_t(s->secondary_textures.size()));
    struct SecondaryManaged {
        Il2CppString* name;
        Il2CppObject* texture;
    };
    auto* dst = static_cast<SecondaryManaged*>(managed::array_data(out));
    for (uint32_t i = 0; i < n; i++) {
        Il2CppString* ns = il2cpp::il2cpp_string_new(s->secondary_textures[i].name.c_str());
        Texture2D* t = s->secondary_textures[i].texture;
        Il2CppObject* tw = (t && !t->is_destroyed()) ? managed::wrapper_of(t) : nullptr;
        managed::store_ref(reinterpret_cast<Il2CppObject*>(out), &dst[i].name, reinterpret_cast<Il2CppObject*>(ns));
        managed::store_ref(reinterpret_cast<Il2CppObject*>(out), &dst[i].texture, tw);
    }
    return int32_t(n);
}

RADICAL_ICALL("UnityEngine.Sprite::get_vertices_Injected(System.IntPtr)", Il2CppArray*, sprite_get_vertices, (intptr_t self)) {
    auto* s = object_cast<Sprite>(self);
    size_t n = s ? s->positions.size() : 0;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(vector2_class(), n);
    if (n > 0) {
        auto* dst = static_cast<Vector2*>(managed::array_data(arr));
        for (size_t i = 0; i < n; i++) dst[i] = {s->positions[i].x, s->positions[i].y};
    }
    return arr;
}

RADICAL_ICALL("UnityEngine.Sprite::get_triangles_Injected(System.IntPtr)", Il2CppArray*, sprite_get_triangles, (intptr_t self)) {
    auto* s = object_cast<Sprite>(self);
    size_t n = s ? s->indices.size() : 0;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(uint16_class(), n);
    if (n > 0) std::memcpy(managed::array_data(arr), s->indices.data(), n * sizeof(uint16_t));
    return arr;
}

RADICAL_ICALL("UnityEngine.Sprite::get_uv_Injected(System.IntPtr)", Il2CppArray*, sprite_get_uv, (intptr_t self)) {
    auto* s = object_cast<Sprite>(self);
    size_t n = s ? s->uvs.size() : 0;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(vector2_class(), n);
    if (n > 0) std::memcpy(managed::array_data(arr), s->uvs.data(), n * sizeof(Vector2));
    return arr;
}

RADICAL_DIRECT_CALL0("UnityEngine.Sprite::GetPackingMode()", int32_t, sprite_get_packing_mode_direct,
                     sprite_get_packing_mode)
RADICAL_DIRECT_CALL0("UnityEngine.Sprite::GetPacked()", int32_t, sprite_get_packed_direct, sprite_get_packed)
RADICAL_DIRECT_VOID1("UnityEngine.Sprite::GetTextureRect_Injected(UnityEngine.Rect&)", sprite_get_texture_rect_direct,
                     sprite_get_texture_rect, Rect*)
RADICAL_DIRECT_VOID1("UnityEngine.Sprite::GetInnerUVs_Injected(UnityEngine.Vector4&)", sprite_get_inner_uvs_direct,
                     sprite_get_inner_uvs, Vector4*)
RADICAL_DIRECT_VOID1("UnityEngine.Sprite::GetOuterUVs_Injected(UnityEngine.Vector4&)", sprite_get_outer_uvs_direct,
                     sprite_get_outer_uvs, Vector4*)
RADICAL_DIRECT_VOID1("UnityEngine.Sprite::GetPadding_Injected(UnityEngine.Vector4&)", sprite_get_padding_direct,
                     sprite_get_padding, Vector4*)
RADICAL_DIRECT_VOID1("UnityEngine.Sprite::get_bounds_Injected(UnityEngine.Bounds&)", sprite_get_bounds_direct,
                     sprite_get_bounds, Bounds*)
RADICAL_DIRECT_VOID1("UnityEngine.Sprite::get_rect_Injected(UnityEngine.Rect&)", sprite_get_rect_direct,
                     sprite_get_rect, Rect*)
RADICAL_DIRECT_VOID1("UnityEngine.Sprite::get_border_Injected(UnityEngine.Vector4&)", sprite_get_border_direct,
                     sprite_get_border, Vector4*)
RADICAL_DIRECT_GET("UnityEngine.Sprite::get_pixelsPerUnit()", float, sprite_get_ppu_direct, sprite_get_ppu)
RADICAL_DIRECT_GET_OBJ("UnityEngine.Sprite::get_associatedAlphaSplitTexture()", sprite_get_alpha_split_texture_direct,
                       sprite_alpha_split_texture)
RADICAL_DIRECT_VOID1("UnityEngine.Sprite::get_pivot_Injected(UnityEngine.Vector2&)", sprite_get_pivot_direct,
                     sprite_get_pivot, Vector2*)
RADICAL_DIRECT_GET("UnityEngine.Sprite::get_vertices()", Il2CppArray*, sprite_get_vertices_direct, sprite_get_vertices)
RADICAL_DIRECT_GET("UnityEngine.Sprite::get_triangles()", Il2CppArray*, sprite_get_triangles_direct,
                   sprite_get_triangles)
RADICAL_DIRECT_GET("UnityEngine.Sprite::get_uv()", Il2CppArray*, sprite_get_uv_direct, sprite_get_uv)

RADICAL_ICALL("UnityEngine.Sprite::OverrideGeometry_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, sprite_override_geometry_injected,
              (intptr_t self, ManagedSpanWrapper* vertices, ManagedSpanWrapper* triangles)) {
    auto* s = object_cast<Sprite>(self);
    if (!s || !vertices || !triangles || vertices->length < 0 || triangles->length < 0) return;
    s->override_geometry(static_cast<const Vector2*>(vertices->begin), size_t(vertices->length),
                         static_cast<const uint16_t*>(triangles->begin), size_t(triangles->length));
}

RADICAL_ICALL("UnityEngine.Sprite::OverrideGeometry(UnityEngine.Vector2[],System.UInt16[])",
              void, sprite_override_geometry_direct,
              (Il2CppObject* self, Il2CppArray* vertices, Il2CppArray* triangles)) {
    auto* s = object_cast<Sprite>(managed::cached_ptr(self));
    if (!s || !vertices || !triangles) return;
    const uint32_t vcount = il2cpp::il2cpp_array_length(vertices);
    const uint32_t icount = il2cpp::il2cpp_array_length(triangles);
    s->override_geometry(static_cast<const Vector2*>(managed::array_data(vertices)), vcount,
                         static_cast<const uint16_t*>(managed::array_data(triangles)), icount);
}

static Sprite* create_sprite_native(intptr_t tex, const Rect* rect, const Vector2* pivot, float ppu, uint32_t extrude,
                                    int32_t /*mesh_type*/, const Vector4* border, bool fallback_physics,
                                    Il2CppArray* /*secondary_tex*/) {
    auto* sp = new Sprite();
    sp->managed_class = render_classes().sprite;
    sp->texture = object_cast<Texture2D>(tex);
    if (rect) {
        sp->rect = *rect;
        sp->texture_rect = *rect;
    }
    if (pivot) sp->pivot_norm = *pivot;
    sp->pixels_per_unit = ppu > 0.0f ? ppu : 100.0f;
    sp->extrude = extrude;
    if (border) sp->border = *border;
    sp->build_fallback_quad();
    if (fallback_physics && sp->positions.size() >= 4) {
        sp->physics_shapes.push_back({{sp->positions[0].x, sp->positions[0].y},
                                      {sp->positions[1].x, sp->positions[1].y},
                                      {sp->positions[2].x, sp->positions[2].y},
                                      {sp->positions[3].x, sp->positions[3].y}});
    }
    return sp;
}

RADICAL_ICALL("UnityEngine.Sprite::CreateSprite_Injected(System.IntPtr,UnityEngine.Rect&,UnityEngine.Vector2&,System.Single,System.UInt32,UnityEngine.SpriteMeshType,UnityEngine.Vector4&,System.Boolean,UnityEngine.SecondarySpriteTexture[])",
              intptr_t, sprite_create,
              (intptr_t tex, const Rect* rect, const Vector2* pivot, float ppu, uint32_t extrude, int32_t mesh_type,
               const Vector4* border, bool fallback_physics, Il2CppArray* secondary_tex)) {
    return managed::return_object(
        create_sprite_native(tex, rect, pivot, ppu, extrude, mesh_type, border, fallback_physics, secondary_tex));
}

RADICAL_ICALL("UnityEngine.Sprite::CreateSprite_Injected(UnityEngine.Texture2D,UnityEngine.Rect&,UnityEngine.Vector2&,System.Single,System.UInt32,UnityEngine.SpriteMeshType,UnityEngine.Vector4&,System.Boolean)",
              Il2CppObject*, sprite_create_direct,
              (Il2CppObject* tex, const Rect* rect, const Vector2* pivot, float ppu, uint32_t extrude,
               int32_t mesh_type, const Vector4* border, bool fallback_physics)) {
    return managed::wrapper_of(create_sprite_native(managed::cached_ptr(tex), rect, pivot, ppu, extrude, mesh_type,
                                                    border, fallback_physics, nullptr));
}

RADICAL_ICALL("UnityEngine.Sprite::CreateSpriteWithoutTextureScripting_Injected(UnityEngine.Rect&,UnityEngine.Vector2&,System.Single,System.IntPtr)",
              intptr_t, sprite_create_without_texture,
              (const Rect* rect, const Vector2* pivot, float ppu, intptr_t tex)) {
    auto* sp = new Sprite();
    sp->managed_class = render_classes().sprite;
    sp->texture = object_cast<Texture2D>(tex);
    if (rect) {
        sp->rect = *rect;
        sp->texture_rect = *rect;
    }
    if (pivot) sp->pivot_norm = *pivot;
    sp->pixels_per_unit = ppu > 0.0f ? ppu : 100.0f;
    sp->build_fallback_quad();
    return managed::return_object(sp);
}

// --- SortingLayer ---------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.SortingLayer::GetLayerValueFromID(System.Int32)", int32_t, sorting_layer_get_value_from_id,
              (int32_t id)) {
    return assets::sorting_layer_order(uint32_t(id));
}

RADICAL_ICALL("UnityEngine.SortingLayer::IsValid(System.Int32)", bool, sorting_layer_is_valid, (int32_t id)) {
    if (id == 0) return true;
    for (const assets::SortingLayer& sl : assets::settings().sorting_layers)
        if (sl.unique_id == uint32_t(id)) return true;
    return false;
}

RADICAL_ICALL("UnityEngine.SortingLayer::GetSortingLayerIDsInternal_Injected(UnityEngine.Bindings.BlittableArrayWrapper&)",
              void, sorting_layer_get_ids, (BlittableArrayWrapper* ret)) {
    const auto& layers = assets::settings().sorting_layers;
    std::vector<int32_t> ids;
    if (layers.empty()) {
        ids.push_back(0);
    } else {
        ids.reserve(layers.size());
        for (const assets::SortingLayer& sl : layers) ids.push_back(int32_t(sl.unique_id));
    }
    fill_blittable_array(ret, ids.data(), ids.size(), sizeof(int32_t));
}

RADICAL_ICALL("UnityEngine.SortingLayer::NameToID_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", int32_t,
              sorting_layer_name_to_id, (ManagedSpanWrapper* name)) {
    return assets::sorting_layer_id(managed::to_utf8(name));
}

RADICAL_ICALL("UnityEngine.SortingLayer::NameToID(System.String)", int32_t, sorting_layer_name_to_id_direct,
              (Il2CppString* name)) {
    return assets::sorting_layer_id(managed::to_utf8(name));
}

RADICAL_ICALL("UnityEngine.SortingLayer::GetLayerValueFromName_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", int32_t,
              sorting_layer_get_value_from_name, (ManagedSpanWrapper* name)) {
    return assets::sorting_layer_order_from_name(managed::to_utf8(name));
}

RADICAL_ICALL("UnityEngine.SortingLayer::IDToName_Injected(System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              sorting_layer_id_to_name, (int32_t id, ManagedSpanWrapper* ret)) {
    managed::set_out_string(ret, assets::sorting_layer_name(id, id == 0 ? "Default" : ""));
}

RADICAL_ICALL("UnityEngine.SortingLayer::IDToName(System.Int32)", Il2CppString*, sorting_layer_id_to_name_direct,
              (int32_t id)) {
    const std::string name = assets::sorting_layer_name(id, id == 0 ? "Default" : "");
    return il2cpp::il2cpp_string_new_len(name.data(), uint32_t(name.size()));
}

// --- Renderer -------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Renderer::get_enabled_Injected(System.IntPtr)", bool, renderer_get_enabled, (intptr_t self)) {
    auto* r = object_cast<Renderer>(self);
    return r && r->enabled;
}

RADICAL_ICALL("UnityEngine.Renderer::set_enabled_Injected(System.IntPtr,System.Boolean)", void, renderer_set_enabled,
              (intptr_t self, bool v)) {
    // Turning off: OnBecameInvisible at once, as Unity's (render/visibility.h).
    if (auto* r = object_cast<Renderer>(self)) render::set_renderer_enabled(r, v);
}

RADICAL_ICALL("UnityEngine.Renderer::get_isVisible_Injected(System.IntPtr)", bool, renderer_get_is_visible, (intptr_t self)) {
    return render::renderer_is_visible(object_cast<Renderer>(self));
}

RADICAL_ICALL("UnityEngine.Renderer::get_forceRenderingOff_Injected(System.IntPtr)", bool, renderer_get_force_off,
              (intptr_t self)) {
    auto* r = object_cast<Renderer>(self);
    return r && r->force_rendering_off;
}

RADICAL_ICALL("UnityEngine.Renderer::set_forceRenderingOff_Injected(System.IntPtr,System.Boolean)", void,
              renderer_set_force_off, (intptr_t self, bool v)) {
    if (auto* r = object_cast<Renderer>(self)) render::set_renderer_force_rendering_off(r, v);
}

RADICAL_ICALL("UnityEngine.Renderer::get_bounds_Injected(System.IntPtr,UnityEngine.Bounds&)", void, renderer_get_bounds,
              (intptr_t self, Bounds* ret)) {
    auto* r = object_cast<Renderer>(self);
    if (!ret) return;
    if (!r) { *ret = {{0, 0, 0}, {0, 0, 0}}; return; }
    r->compute_world_bounds(ret->center, ret->extents);
}

RADICAL_DIRECT_VOID1("UnityEngine.Renderer::get_bounds_Injected(UnityEngine.Bounds&)", renderer_get_bounds_direct,
                     renderer_get_bounds, Bounds*)

RADICAL_ICALL("UnityEngine.Renderer::set_bounds_Injected(System.IntPtr,UnityEngine.Bounds&)", void, renderer_set_bounds,
              (intptr_t self, const Bounds* b)) {
    if (auto* r = object_cast<Renderer>(self); r && b) r->set_custom_bounds(b->center, b->extents);
}

RADICAL_ICALL("UnityEngine.Renderer::get_localBounds_Injected(System.IntPtr,UnityEngine.Bounds&)", void,
              renderer_get_local_bounds, (intptr_t self, Bounds* ret)) {
    auto* r = object_cast<Renderer>(self);
    if (!ret) return;
    if (!r) { *ret = {{0, 0, 0}, {0, 0, 0}}; return; }
    r->compute_local_bounds(ret->center, ret->extents);
}

RADICAL_ICALL("UnityEngine.Renderer::set_localBounds_Injected(System.IntPtr,UnityEngine.Bounds&)", void,
              renderer_set_local_bounds, (intptr_t self, const Bounds* b)) {
    if (auto* r = object_cast<Renderer>(self); r && b) r->set_custom_bounds(b->center, b->extents);
}

RADICAL_ICALL("UnityEngine.Renderer::ResetBounds_Injected(System.IntPtr)", void, renderer_reset_bounds, (intptr_t self)) {
    if (auto* r = object_cast<Renderer>(self)) r->reset_custom_bounds();
}

RADICAL_ICALL("UnityEngine.Renderer::ResetLocalBounds_Injected(System.IntPtr)", void, renderer_reset_local_bounds,
              (intptr_t self)) {
    if (auto* r = object_cast<Renderer>(self)) r->reset_custom_bounds();
}

static Material* renderer_material(intptr_t self) {
    auto* r = object_cast<Renderer>(self);
    return r ? r->get_or_clone_material(0) : nullptr;
}

static Material* renderer_shared_material(intptr_t self) {
    auto* r = object_cast<Renderer>(self);
    return r ? r->shared_material(0) : nullptr;
}

RADICAL_ICALL("UnityEngine.Renderer::GetMaterial_Injected(System.IntPtr)", intptr_t, renderer_get_material, (intptr_t self)) {
    return managed::return_object(renderer_material(self));
}

RADICAL_ICALL("UnityEngine.Renderer::GetSharedMaterial_Injected(System.IntPtr)", intptr_t, renderer_get_shared_material,
              (intptr_t self)) {
    return managed::return_object(renderer_shared_material(self));
}

RADICAL_ICALL("UnityEngine.Renderer::SetMaterial_Injected(System.IntPtr,System.IntPtr)", void, renderer_set_material,
              (intptr_t self, intptr_t mat)) {
    if (auto* r = object_cast<Renderer>(self)) {
        Material* m = object_cast<Material>(mat);
        r->set_shared_material(0, m);
        if (m) player::note_post_start_prewarm_dirty(r);
    }
}

RADICAL_ICALL("UnityEngine.Renderer::GetMaterialCount_Injected(System.IntPtr)", int32_t, renderer_get_material_count,
              (intptr_t self)) {
    auto* r = object_cast<Renderer>(self);
    return r ? int32_t(r->material_count()) : 0;
}

RADICAL_ICALL("UnityEngine.Renderer::GetMaterialArray_Injected(System.IntPtr)", Il2CppArray*, renderer_get_material_array,
              (intptr_t self)) {
    auto* r = object_cast<Renderer>(self);
    size_t n = r ? r->material_count() : 0;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(material_class(), n);
    auto** slots = static_cast<Il2CppObject**>(managed::array_data(arr));
    for (size_t i = 0; i < n; i++) {
        Material* m = r->get_or_clone_material(i);
        managed::store_ref(reinterpret_cast<Il2CppObject*>(arr), &slots[i], managed::wrapper_of(m));
    }
    return arr;
}

RADICAL_ICALL("UnityEngine.Renderer::GetSharedMaterialArray_Injected(System.IntPtr)", Il2CppArray*,
              renderer_get_shared_material_array, (intptr_t self)) {
    auto* r = object_cast<Renderer>(self);
    size_t n = r ? r->shared_material_count() : 0;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(material_class(), n);
    auto** slots = static_cast<Il2CppObject**>(managed::array_data(arr));
    for (size_t i = 0; i < n; i++) {
        Material* m = r->shared_material(i);
        managed::store_ref(reinterpret_cast<Il2CppObject*>(arr), &slots[i], managed::wrapper_of(m));
    }
    return arr;
}

RADICAL_ICALL("UnityEngine.Renderer::CopyMaterialArray_Injected(System.IntPtr,UnityEngine.Material[])", void,
              renderer_copy_material_array, (intptr_t self, Il2CppArray* out)) {
    auto* r = object_cast<Renderer>(self);
    if (!r || !out) return;
    size_t n = std::min<size_t>(il2cpp::il2cpp_array_length(out), r->material_count());
    auto** slots = static_cast<Il2CppObject**>(managed::array_data(out));
    for (size_t i = 0; i < n; i++)
        managed::store_ref(reinterpret_cast<Il2CppObject*>(out), &slots[i], managed::wrapper_of(r->get_or_clone_material(i)));
}

RADICAL_ICALL("UnityEngine.Renderer::CopySharedMaterialArray_Injected(System.IntPtr,UnityEngine.Material[])", void,
              renderer_copy_shared_material_array, (intptr_t self, Il2CppArray* out)) {
    auto* r = object_cast<Renderer>(self);
    if (!r || !out) return;
    size_t n = std::min<size_t>(il2cpp::il2cpp_array_length(out), r->shared_material_count());
    auto** slots = static_cast<Il2CppObject**>(managed::array_data(out));
    for (size_t i = 0; i < n; i++)
        managed::store_ref(reinterpret_cast<Il2CppObject*>(out), &slots[i], managed::wrapper_of(r->shared_material(i)));
}

RADICAL_ICALL("UnityEngine.Renderer::SetMaterialArray_Injected(System.IntPtr,UnityEngine.Material[],System.Int32)", void,
              renderer_set_material_array, (intptr_t self, Il2CppArray* mats, int32_t length)) {
    auto* r = object_cast<Renderer>(self);
    if (!r) return;
    if (!mats || length <= 0) {
        r->set_shared_materials(nullptr, 0);
        return;
    }
    const uint32_t n = std::min<uint32_t>(uint32_t(length), il2cpp::il2cpp_array_length(mats));
    auto** slots = static_cast<Il2CppObject**>(managed::array_data(mats));
    if (n <= 16) {
        Material* stack_buf[16];
        for (uint32_t i = 0; i < n; i++) stack_buf[i] = object_cast<Material>(managed::cached_ptr(slots[i]));
        r->set_shared_materials(stack_buf, n);
        player::note_post_start_prewarm_dirty(r);
        return;
    }
    std::vector<Material*> out;
    out.reserve(n);
    for (uint32_t i = 0; i < n; i++) out.push_back(object_cast<Material>(managed::cached_ptr(slots[i])));
    r->set_shared_materials(out.data(), out.size());
    player::note_post_start_prewarm_dirty(r);
}

// Unity 2020 passes object wrappers directly. Single materials come back as wrappers instead of
// GCHandles, while both binding forms use managed Material[] for the array operations.
RADICAL_DIRECT_GET_OBJ("UnityEngine.Renderer::GetMaterial()", renderer_get_material_direct, renderer_material)
RADICAL_DIRECT_GET_OBJ("UnityEngine.Renderer::GetSharedMaterial()", renderer_get_shared_material_direct,
                       renderer_shared_material)
RADICAL_DIRECT_SET_OBJ("UnityEngine.Renderer::SetMaterial(UnityEngine.Material)", renderer_set_material_direct,
                       renderer_set_material)
RADICAL_DIRECT_CALL0("UnityEngine.Renderer::GetMaterialCount()", int32_t, renderer_get_material_count_direct,
                     renderer_get_material_count)
RADICAL_DIRECT_CALL0("UnityEngine.Renderer::GetMaterialArray()", Il2CppArray*, renderer_get_material_array_direct,
                     renderer_get_material_array)
RADICAL_DIRECT_CALL0("UnityEngine.Renderer::GetSharedMaterialArray()", Il2CppArray*,
                     renderer_get_shared_material_array_direct, renderer_get_shared_material_array)
RADICAL_DIRECT_VOID1("UnityEngine.Renderer::CopyMaterialArray(UnityEngine.Material[])",
                     renderer_copy_material_array_direct, renderer_copy_material_array, Il2CppArray*)
RADICAL_DIRECT_VOID1("UnityEngine.Renderer::CopySharedMaterialArray(UnityEngine.Material[])",
                     renderer_copy_shared_material_array_direct, renderer_copy_shared_material_array, Il2CppArray*)

RADICAL_ICALL("UnityEngine.Renderer::SetMaterialArray(UnityEngine.Material[])", void, renderer_set_material_array_direct,
              (Il2CppObject* self, Il2CppArray* mats)) {
    renderer_set_material_array(managed::cached_ptr(self), mats, mats ? int32_t(il2cpp::il2cpp_array_length(mats)) : 0);
}

RADICAL_DIRECT_PROP("UnityEngine.Renderer", enabled, bool, "System.Boolean", renderer_get_enabled, renderer_set_enabled)
RADICAL_DIRECT_GET("UnityEngine.Renderer::get_isVisible()", bool, renderer_get_is_visible_direct,
                   renderer_get_is_visible)

RADICAL_ICALL("UnityEngine.Renderer::Internal_SetPropertyBlock_Injected(System.IntPtr,System.IntPtr)", void,
              renderer_set_property_block, (intptr_t self, intptr_t mpb_ptr)) {
    auto* r = object_cast<Renderer>(self);
    if (!r) return;
    MaterialPropertyBlock* mpb = property_block(mpb_ptr);
    if (!mpb) {
        // SetPropertyBlock(null) clears user overrides while SpriteRenderer keeps its sprite's _MainTex at draw time.
        r->clear_property_block();
        return;
    }
    PropertySheet& pb = r->edit_property_block();
    pb = mpb->props;
    player::note_post_start_prewarm_dirty(r);
    // If the user fetched a SpriteRenderer's block via GetPropertyBlock and passed it back unchanged for _MainTex,
    // keep _MainTex dynamic so subsequent sr.sprite assignments stay in sync.
    if (r->class_id == ClassID::SpriteRenderer) {
        auto* sr = static_cast<SpriteRenderer*>(r);
        if (sr->sprite && !sr->sprite->is_destroyed() && sr->sprite->texture) {
            if (const PropValue* v = pb.find(prop_main_tex())) {
                if (v->texture() == sr->sprite->texture) {
                    pb.erase(prop_main_tex());
                }
            }
        }
    }
}

RADICAL_ICALL("UnityEngine.Renderer::Internal_GetPropertyBlock_Injected(System.IntPtr,System.IntPtr)", void,
              renderer_get_property_block, (intptr_t self, intptr_t mpb_ptr)) {
    auto* r = object_cast<Renderer>(self);
    MaterialPropertyBlock* mpb = property_block(mpb_ptr);
    if (!r || !mpb) return;
    const PropertySheet* pb = r->global_property_block();
    if (pb) mpb->props = *pb;
    else mpb->props.clear();
    if (r->class_id == ClassID::SpriteRenderer) {
        auto* sr = static_cast<SpriteRenderer*>(r);
        if (sr->sprite && !sr->sprite->is_destroyed()) {
            if (!mpb->props.find(prop_main_tex()) && sr->sprite->texture && !sr->sprite->texture->is_destroyed())
                mpb->props.set_texture(prop_main_tex(), sr->sprite->texture);
            if (!mpb->props.find(prop_alpha_tex()) && sr->sprite->alpha_texture && !sr->sprite->alpha_texture->is_destroyed())
                mpb->props.set_texture(prop_alpha_tex(), sr->sprite->alpha_texture);
            for (const Sprite::SecondaryTexture& st : sr->sprite->secondary_textures) {
                if (st.name.empty() || !st.texture || st.texture->is_destroyed()) continue;
                int32_t pid = property_id(st.name);
                if (!mpb->props.find(pid)) mpb->props.set_texture(pid, st.texture);
            }
        }
    }
}

RADICAL_ICALL("UnityEngine.Renderer::Internal_SetPropertyBlockMaterialIndex_Injected(System.IntPtr,System.IntPtr,System.Int32)",
              void, renderer_set_property_block_idx, (intptr_t self, intptr_t mpb_ptr, int32_t mat_index)) {
    auto* r = object_cast<Renderer>(self);
    if (!r || mat_index < 0) return;
    MaterialPropertyBlock* mpb = property_block(mpb_ptr);
    if (!mpb) {
        r->clear_property_block_for_material(mat_index);
        return;
    }
    PropertySheet& pb = r->edit_property_block_for_material(mat_index);
    pb = mpb->props;
    player::note_post_start_prewarm_dirty(r);
}

RADICAL_ICALL("UnityEngine.Renderer::Internal_GetPropertyBlockMaterialIndex_Injected(System.IntPtr,System.IntPtr,System.Int32)",
              void, renderer_get_property_block_idx, (intptr_t self, intptr_t mpb_ptr, int32_t mat_index)) {
    auto* r = object_cast<Renderer>(self);
    MaterialPropertyBlock* mpb = property_block(mpb_ptr);
    if (!r || !mpb) return;
    const PropertySheet* pb = r->property_block_for_material(mat_index);
    if (pb) mpb->props = *pb;
    else mpb->props.clear();
}

RADICAL_ICALL("UnityEngine.Renderer::HasPropertyBlock_Injected(System.IntPtr)", bool, renderer_has_property_block,
              (intptr_t self)) {
    auto* r = object_cast<Renderer>(self);
    return r && r->has_property_block;
}

RADICAL_ICALL("UnityEngine.Renderer::Internal_SetPropertyBlock(UnityEngine.MaterialPropertyBlock)", void,
              renderer_set_property_block_direct, (Il2CppObject* self, Il2CppObject* mpb)) {
    renderer_set_property_block(managed::cached_ptr(self), property_block_m_ptr(mpb));
}

RADICAL_ICALL("UnityEngine.Renderer::Internal_GetPropertyBlock(UnityEngine.MaterialPropertyBlock)", void,
              renderer_get_property_block_direct, (Il2CppObject* self, Il2CppObject* mpb)) {
    renderer_get_property_block(managed::cached_ptr(self), property_block_m_ptr(mpb));
}

RADICAL_ICALL("UnityEngine.Renderer::Internal_SetPropertyBlockMaterialIndex(UnityEngine.MaterialPropertyBlock,System.Int32)",
              void, renderer_set_property_block_idx_direct,
              (Il2CppObject* self, Il2CppObject* mpb, int32_t mat_index)) {
    renderer_set_property_block_idx(managed::cached_ptr(self), property_block_m_ptr(mpb), mat_index);
}

RADICAL_ICALL("UnityEngine.Renderer::Internal_GetPropertyBlockMaterialIndex(UnityEngine.MaterialPropertyBlock,System.Int32)",
              void, renderer_get_property_block_idx_direct,
              (Il2CppObject* self, Il2CppObject* mpb, int32_t mat_index)) {
    renderer_get_property_block_idx(managed::cached_ptr(self), property_block_m_ptr(mpb), mat_index);
}

RADICAL_DIRECT_CALL0("UnityEngine.Renderer::HasPropertyBlock()", bool, renderer_has_property_block_direct,
                     renderer_has_property_block)

RADICAL_ICALL("UnityEngine.Renderer::get_sortingLayerID_Injected(System.IntPtr)", int32_t, renderer_get_sorting_layer_id,
              (intptr_t self)) {
    auto* r = object_cast<Renderer>(self);
    return r ? r->sorting_layer_id : 0;
}

RADICAL_ICALL("UnityEngine.Renderer::set_sortingLayerID_Injected(System.IntPtr,System.Int32)", void,
              renderer_set_sorting_layer_id, (intptr_t self, int32_t v)) {
    if (auto* r = object_cast<Renderer>(self); r && r->sorting_layer_id != v) {
        r->sorting_layer_id = v;
        note_anim_target_write(r, AnimWriteDomain::RenderProp);
    }
}

RADICAL_ICALL("UnityEngine.Renderer::get_sortingLayerName_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, renderer_get_sorting_layer_name, (intptr_t self, ManagedSpanWrapper* ret)) {
    auto* r = object_cast<Renderer>(self);
    sorting_layer_id_to_name(r ? r->sorting_layer_id : 0, ret);
}

RADICAL_ICALL("UnityEngine.Renderer::set_sortingLayerName_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, renderer_set_sorting_layer_name, (intptr_t self, ManagedSpanWrapper* name)) {
    if (auto* r = object_cast<Renderer>(self)) {
        const int32_t next = sorting_layer_name_to_id(name);
        if (r->sorting_layer_id != next) {
            r->sorting_layer_id = next;
            note_anim_target_write(r, AnimWriteDomain::RenderProp);
        }
    }
}

RADICAL_ICALL("UnityEngine.Renderer::get_sortingOrder_Injected(System.IntPtr)", int32_t, renderer_get_sorting_order,
              (intptr_t self)) {
    auto* r = object_cast<Renderer>(self);
    return r ? r->sorting_order : 0;
}

RADICAL_ICALL("UnityEngine.Renderer::set_sortingOrder_Injected(System.IntPtr,System.Int32)", void,
              renderer_set_sorting_order, (intptr_t self, int32_t v)) {
    if (auto* r = object_cast<Renderer>(self); r && r->sorting_order != v) {
        r->sorting_order = v;
        note_anim_target_write(r, AnimWriteDomain::RenderProp);
    }
}

RADICAL_DIRECT_PROP("UnityEngine.Renderer", sortingLayerID, int32_t, "System.Int32", renderer_get_sorting_layer_id,
                    renderer_set_sorting_layer_id)
RADICAL_DIRECT_PROP("UnityEngine.Renderer", sortingOrder, int32_t, "System.Int32", renderer_get_sorting_order,
                    renderer_set_sorting_order)

RADICAL_ICALL("UnityEngine.Renderer::get_sortingLayerName()", Il2CppString*, renderer_get_sorting_layer_name_direct,
              (Il2CppObject* self)) {
    auto* r = object_cast<Renderer>(managed::cached_ptr(self));
    const int32_t id = r ? r->sorting_layer_id : 0;
    const std::string name = assets::sorting_layer_name(id, id == 0 ? "Default" : "");
    return il2cpp::il2cpp_string_new_len(name.data(), uint32_t(name.size()));
}

RADICAL_ICALL("UnityEngine.Renderer::set_sortingLayerName(System.String)", void, renderer_set_sorting_layer_name_direct,
              (Il2CppObject* self, Il2CppString* name)) {
    if (auto* r = object_cast<Renderer>(managed::cached_ptr(self))) {
        const int32_t next = assets::sorting_layer_id(managed::to_utf8(name));
        if (r->sorting_layer_id != next) {
            r->sorting_layer_id = next;
            note_anim_target_write(r, AnimWriteDomain::RenderProp);
        }
    }
}

RADICAL_ICALL("UnityEngine.Renderer::get_rendererPriority_Injected(System.IntPtr)", int32_t, renderer_get_priority,
              (intptr_t self)) {
    auto* r = object_cast<Renderer>(self);
    return r ? r->renderer_priority : 0;
}

RADICAL_ICALL("UnityEngine.Renderer::set_rendererPriority_Injected(System.IntPtr,System.Int32)", void, renderer_set_priority,
              (intptr_t self, int32_t v)) {
    if (auto* r = object_cast<Renderer>(self)) r->renderer_priority = v;
}

RADICAL_ICALL("UnityEngine.Renderer::get_shadowCastingMode_Injected(System.IntPtr)", int32_t, renderer_get_cast,
              (intptr_t self)) {
    auto* r = object_cast<Renderer>(self);
    return r ? r->shadow_casting_mode : 0;
}

RADICAL_ICALL("UnityEngine.Renderer::set_shadowCastingMode_Injected(System.IntPtr,UnityEngine.Rendering.ShadowCastingMode)",
              void, renderer_set_cast, (intptr_t self, int32_t v)) {
    if (auto* r = object_cast<Renderer>(self)) r->shadow_casting_mode = v;
}

RADICAL_ICALL("UnityEngine.Renderer::get_receiveShadows_Injected(System.IntPtr)", bool, renderer_get_receive,
              (intptr_t self)) {
    auto* r = object_cast<Renderer>(self);
    return r && r->receive_shadows;
}

RADICAL_ICALL("UnityEngine.Renderer::set_receiveShadows_Injected(System.IntPtr,System.Boolean)", void,
              renderer_set_receive, (intptr_t self, bool v)) {
    if (auto* r = object_cast<Renderer>(self)) r->receive_shadows = v;
}

// Older players pass the managed Renderer as the receiver.
RADICAL_DIRECT_PROP("UnityEngine.Renderer", shadowCastingMode, int32_t, "UnityEngine.Rendering.ShadowCastingMode",
                    renderer_get_cast, renderer_set_cast)
RADICAL_DIRECT_PROP("UnityEngine.Renderer", receiveShadows, bool, "System.Boolean", renderer_get_receive,
                    renderer_set_receive)

RADICAL_ICALL("UnityEngine.Renderer::get_renderingLayerMask_Injected(System.IntPtr)", uint32_t, renderer_get_layer_mask,
              (intptr_t self)) {
    auto* r = object_cast<Renderer>(self);
    return r ? r->rendering_layer_mask : 1u;
}

RADICAL_ICALL("UnityEngine.Renderer::set_renderingLayerMask_Injected(System.IntPtr,System.UInt32)", void,
              renderer_set_layer_mask, (intptr_t self, uint32_t v)) {
    if (auto* r = object_cast<Renderer>(self)) r->rendering_layer_mask = v;
}

RADICAL_ICALL("UnityEngine.Renderer::Internal_GetSpriteMaskInteraction_Injected(System.IntPtr)", int32_t,
              renderer_get_mask_interaction, (intptr_t self)) {
    auto* r = object_cast<Renderer>(self);
    return r ? r->mask_interaction : 0;
}

RADICAL_ICALL("UnityEngine.Renderer::Internal_SetSpriteMaskInteraction_Injected(System.IntPtr,UnityEngine.SpriteMaskInteraction)",
              void, renderer_set_mask_interaction, (intptr_t self, int32_t v)) {
    if (auto* r = object_cast<Renderer>(self); r && r->mask_interaction != v) {
        r->mask_interaction = v;
        note_anim_target_write(r, AnimWriteDomain::RenderProp);
    }
}

RADICAL_ICALL("UnityEngine.Renderer::get_isPartOfStaticBatch_Injected(System.IntPtr)", bool,
              renderer_is_part_of_static_batch, (intptr_t self)) {
    auto* mr = object_cast<MeshRenderer>(self);
    return mr && mr->batch_count != 0;
}

RADICAL_DIRECT_GET("UnityEngine.Renderer::get_isPartOfStaticBatch()", bool, renderer_is_part_of_static_batch_direct,
                   renderer_is_part_of_static_batch)

RADICAL_ICALL("UnityEngine.Renderer::get_localToWorldMatrix_Injected(System.IntPtr,UnityEngine.Matrix4x4&)", void,
              renderer_get_l2w, (intptr_t self, Matrix4* ret)) {
    auto* r = object_cast<Renderer>(self);
    Transform* t = r ? r->render_transform() : nullptr;
    if (ret) *ret = t ? transform_local_to_world(t) : Matrix4::identity();
}

RADICAL_DIRECT_VOID1("UnityEngine.Renderer::get_localToWorldMatrix_Injected(UnityEngine.Matrix4x4&)",
                     renderer_get_l2w_direct, renderer_get_l2w, Matrix4*)

RADICAL_ICALL("UnityEngine.Renderer::get_worldToLocalMatrix_Injected(System.IntPtr,UnityEngine.Matrix4x4&)", void,
              renderer_get_w2l, (intptr_t self, Matrix4* ret)) {
    auto* r = object_cast<Renderer>(self);
    Transform* t = r ? r->render_transform() : nullptr;
    if (ret) *ret = t ? transform_world_to_local(t) : Matrix4::identity();
}

RADICAL_ICALL("UnityEngine.Renderer::get_lightProbeUsage()", int32_t, renderer_get_light_probe_usage_direct,
              (Il2CppObject* self)) {
    auto* r = object_cast<Renderer>(managed::cached_ptr(self));
    return r ? int32_t(r->light_probe_usage) : 1;
}

RADICAL_ICALL("UnityEngine.Renderer::set_lightProbeUsage(UnityEngine.Rendering.LightProbeUsage)", void,
              renderer_set_light_probe_usage_direct, (Il2CppObject* self, int32_t v)) {
    if (auto* r = object_cast<Renderer>(managed::cached_ptr(self))) r->light_probe_usage = int8_t(v);
}

RADICAL_ICALL("UnityEngine.Renderer::get_reflectionProbeUsage()", int32_t, renderer_get_reflection_probe_usage_direct,
              (Il2CppObject* self)) {
    auto* r = object_cast<Renderer>(managed::cached_ptr(self));
    return r ? int32_t(r->reflection_probe_usage) : 1;
}

RADICAL_ICALL("UnityEngine.Renderer::set_reflectionProbeUsage(UnityEngine.Rendering.ReflectionProbeUsage)", void,
              renderer_set_reflection_probe_usage_direct, (Il2CppObject* self, int32_t v)) {
    if (auto* r = object_cast<Renderer>(managed::cached_ptr(self))) r->reflection_probe_usage = int8_t(v);
}

RADICAL_ICALL("UnityEngine.Renderer::get_motionVectorGenerationMode()", int32_t,
              renderer_get_motion_vector_mode_direct, (Il2CppObject* self)) {
    auto* r = object_cast<Renderer>(managed::cached_ptr(self));
    return r ? int32_t(r->motion_vector_mode) : 1;
}

RADICAL_ICALL("UnityEngine.Renderer::set_motionVectorGenerationMode(UnityEngine.MotionVectorGenerationMode)", void,
              renderer_set_motion_vector_mode_direct, (Il2CppObject* self, int32_t v)) {
    if (auto* r = object_cast<Renderer>(managed::cached_ptr(self))) r->motion_vector_mode = int8_t(v);
}

RADICAL_ICALL("UnityEngine.Renderer::get_probeAnchor()", Il2CppObject*, renderer_get_probe_anchor_direct,
              (Il2CppObject* self)) {
    auto* r = object_cast<Renderer>(managed::cached_ptr(self));
    if (!r || !r->rare_ || !r->rare_->probe_anchor_id) return nullptr;
    auto* tf = fast_object_cast<Transform>(find_object(r->rare_->probe_anchor_id));
    return managed::wrapper_of(tf && !tf->is_destroyed() ? tf : nullptr);
}

RADICAL_ICALL("UnityEngine.Renderer::SetStaticBatchInfo(System.Int32,System.Int32)", void,
              renderer_set_static_batch_info_direct,
              (Il2CppObject* self, int32_t first_submesh, int32_t submesh_count)) {
    if (auto* mr = object_cast<MeshRenderer>(managed::cached_ptr(self))) {
        mr->set_static_batch_info(first_submesh, submesh_count);
    }
}

RADICAL_ICALL("UnityEngine.Renderer::get_staticBatchIndex()", int32_t, renderer_get_static_batch_index_direct,
              (Il2CppObject* self)) {
    auto* mr = object_cast<MeshRenderer>(managed::cached_ptr(self));
    return (mr && mr->batch_count != 0) ? (int32_t(mr->first_submesh) + 1) : 0;
}

RADICAL_ICALL("UnityEngine.Renderer::set_staticBatchRootTransform(UnityEngine.Transform)", void,
              renderer_set_static_batch_root_direct, (Il2CppObject* self, Il2CppObject* root)) {
    if (auto* mr = object_cast<MeshRenderer>(managed::cached_ptr(self))) {
        auto* tf = object_cast<Transform>(managed::cached_ptr(root));
        mr->batch_root_id = (tf && !tf->is_destroyed()) ? tf->instance_id : 0;
        mr->cull_cache.valid = false;
    }
}

// --- MeshRenderer ---------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.MeshRenderer::get_additionalVertexStreams()", Il2CppObject*,
              mesh_renderer_get_additional_vertex_streams_direct, (Il2CppObject* self)) {
    auto* mr = object_cast<MeshRenderer>(managed::cached_ptr(self));
    if (!mr || !mr->additional_vertex_streams_id) return nullptr;
    auto* m = fast_object_cast<Mesh>(find_object(mr->additional_vertex_streams_id));
    return managed::wrapper_of(m && !m->is_destroyed() ? m : nullptr);
}

RADICAL_ICALL("UnityEngine.MeshRenderer::set_additionalVertexStreams(UnityEngine.Mesh)", void,
              mesh_renderer_set_additional_vertex_streams_direct, (Il2CppObject* self, Il2CppObject* value)) {
    if (auto* mr = object_cast<MeshRenderer>(managed::cached_ptr(self))) {
        auto* m = object_cast<Mesh>(managed::cached_ptr(value));
        mr->additional_vertex_streams_id = (m && !m->is_destroyed()) ? m->instance_id : 0;
    }
}

RADICAL_ICALL("UnityEngine.MeshRenderer::get_enlightenVertexStream()", Il2CppObject*,
              mesh_renderer_get_enlighten_vertex_stream_direct, (Il2CppObject* self)) {
    auto* mr = object_cast<MeshRenderer>(managed::cached_ptr(self));
    if (!mr || !mr->enlighten_vertex_stream_id) return nullptr;
    auto* m = fast_object_cast<Mesh>(find_object(mr->enlighten_vertex_stream_id));
    return managed::wrapper_of(m && !m->is_destroyed() ? m : nullptr);
}

RADICAL_ICALL("UnityEngine.MeshRenderer::set_enlightenVertexStream(UnityEngine.Mesh)", void,
              mesh_renderer_set_enlighten_vertex_stream_direct, (Il2CppObject* self, Il2CppObject* value)) {
    if (auto* mr = object_cast<MeshRenderer>(managed::cached_ptr(self))) {
        auto* m = object_cast<Mesh>(managed::cached_ptr(value));
        mr->enlighten_vertex_stream_id = (m && !m->is_destroyed()) ? m->instance_id : 0;
    }
}

// --- SpriteRenderer -------------------------------------------------------------------------

static Sprite* sprite_renderer_sprite(intptr_t self) {
    auto* sr = object_cast<SpriteRenderer>(self);
    return (sr && sr->sprite && !sr->sprite->is_destroyed()) ? sr->sprite : nullptr;
}

RADICAL_ICALL("UnityEngine.SpriteRenderer::get_sprite_Injected(System.IntPtr)", intptr_t, sprite_renderer_get_sprite,
              (intptr_t self)) {
    return managed::return_object(sprite_renderer_sprite(self));
}

RADICAL_ICALL("UnityEngine.SpriteRenderer::set_sprite_Injected(System.IntPtr,System.IntPtr)", void, sprite_renderer_set_sprite,
              (intptr_t self, intptr_t sp)) {
    if (auto* sr = object_cast<SpriteRenderer>(self)) {
        Sprite* next = object_cast<Sprite>(sp);
        if (sr->sprite != next) {
            sr->sprite = next;
            note_anim_target_write(sr, AnimWriteDomain::Sprite);
            if (next) player::note_post_start_prewarm_dirty(sr);
        }
    }
}

RADICAL_ICALL("UnityEngine.SpriteRenderer::get_color_Injected(System.IntPtr,UnityEngine.Color&)", void,
              sprite_renderer_get_color, (intptr_t self, Color* ret)) {
    auto* sr = object_cast<SpriteRenderer>(self);
    if (ret) *ret = sr ? sr->color : Color{1, 1, 1, 1};
}

RADICAL_ICALL("UnityEngine.SpriteRenderer::set_color_Injected(System.IntPtr,UnityEngine.Color&)", void,
              sprite_renderer_set_color, (intptr_t self, const Color* c)) {
    if (auto* sr = object_cast<SpriteRenderer>(self); sr && c) {
        if (sr->color.r != c->r || sr->color.g != c->g || sr->color.b != c->b || sr->color.a != c->a) {
            sr->color = *c;
            note_anim_target_write(sr, AnimWriteDomain::FloatField);
        }
    }
}

RADICAL_DIRECT_GET_OBJ("UnityEngine.SpriteRenderer::get_sprite()", sprite_renderer_get_sprite_direct,
                       sprite_renderer_sprite)
RADICAL_DIRECT_SET_OBJ("UnityEngine.SpriteRenderer::set_sprite(UnityEngine.Sprite)", sprite_renderer_set_sprite_direct,
                       sprite_renderer_set_sprite)
RADICAL_DIRECT_VOID1("UnityEngine.SpriteRenderer::get_color_Injected(UnityEngine.Color&)",
                     sprite_renderer_get_color_direct, sprite_renderer_get_color, Color*)
RADICAL_DIRECT_VOID1("UnityEngine.SpriteRenderer::set_color_Injected(UnityEngine.Color&)",
                     sprite_renderer_set_color_direct, sprite_renderer_set_color, const Color*)

RADICAL_ICALL("UnityEngine.SpriteRenderer::get_flipX_Injected(System.IntPtr)", bool, sprite_renderer_get_flip_x,
              (intptr_t self)) {
    auto* sr = object_cast<SpriteRenderer>(self);
    return sr && sr->flip_x;
}

RADICAL_ICALL("UnityEngine.SpriteRenderer::set_flipX_Injected(System.IntPtr,System.Boolean)", void,
              sprite_renderer_set_flip_x, (intptr_t self, bool v)) {
    if (auto* sr = object_cast<SpriteRenderer>(self); sr && sr->flip_x != v) {
        sr->flip_x = v;
        note_anim_target_write(sr, AnimWriteDomain::RenderProp);
    }
}

RADICAL_ICALL("UnityEngine.SpriteRenderer::get_flipY_Injected(System.IntPtr)", bool, sprite_renderer_get_flip_y,
              (intptr_t self)) {
    auto* sr = object_cast<SpriteRenderer>(self);
    return sr && sr->flip_y;
}

RADICAL_ICALL("UnityEngine.SpriteRenderer::set_flipY_Injected(System.IntPtr,System.Boolean)", void,
              sprite_renderer_set_flip_y, (intptr_t self, bool v)) {
    if (auto* sr = object_cast<SpriteRenderer>(self); sr && sr->flip_y != v) {
        sr->flip_y = v;
        note_anim_target_write(sr, AnimWriteDomain::RenderProp);
    }
}

RADICAL_DIRECT_PROP("UnityEngine.SpriteRenderer", flipX, bool, "System.Boolean", sprite_renderer_get_flip_x,
                    sprite_renderer_set_flip_x)
RADICAL_DIRECT_PROP("UnityEngine.SpriteRenderer", flipY, bool, "System.Boolean", sprite_renderer_get_flip_y,
                    sprite_renderer_set_flip_y)

RADICAL_ICALL("UnityEngine.SpriteRenderer::get_drawMode_Injected(System.IntPtr)", int32_t, sprite_renderer_get_draw_mode,
              (intptr_t self)) {
    auto* sr = object_cast<SpriteRenderer>(self);
    return sr ? sr->draw_mode : 0;
}

RADICAL_ICALL("UnityEngine.SpriteRenderer::set_drawMode_Injected(System.IntPtr,UnityEngine.SpriteDrawMode)", void,
              sprite_renderer_set_draw_mode, (intptr_t self, int32_t v)) {
    if (auto* sr = object_cast<SpriteRenderer>(self); sr && sr->draw_mode != v) {
        sr->draw_mode = v;
        note_anim_target_write(sr, AnimWriteDomain::RenderProp);
    }
}

RADICAL_ICALL("UnityEngine.SpriteRenderer::get_size_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              sprite_renderer_get_size, (intptr_t self, Vector2* ret)) {
    auto* sr = object_cast<SpriteRenderer>(self);
    if (ret) *ret = sr ? sr->size : Vector2{1, 1};
}

RADICAL_ICALL("UnityEngine.SpriteRenderer::set_size_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              sprite_renderer_set_size, (intptr_t self, const Vector2* v)) {
    if (auto* sr = object_cast<SpriteRenderer>(self); sr && v) {
        if (sr->size.x != v->x || sr->size.y != v->y) {
            sr->size = *v;
            note_anim_target_write(sr, AnimWriteDomain::FloatField);
        }
    }
}

RADICAL_DIRECT_VOID1("UnityEngine.SpriteRenderer::get_size_Injected(UnityEngine.Vector2&)",
                     sprite_renderer_get_size_direct, sprite_renderer_get_size, Vector2*)
RADICAL_DIRECT_VOID1("UnityEngine.SpriteRenderer::set_size_Injected(UnityEngine.Vector2&)",
                     sprite_renderer_set_size_direct, sprite_renderer_set_size, const Vector2*)

RADICAL_ICALL("UnityEngine.SpriteRenderer::get_tileMode_Injected(System.IntPtr)", int32_t, sprite_renderer_get_tile_mode,
              (intptr_t self)) {
    auto* sr = object_cast<SpriteRenderer>(self);
    return sr ? sr->tile_mode : 0;
}

RADICAL_ICALL("UnityEngine.SpriteRenderer::set_tileMode_Injected(System.IntPtr,UnityEngine.SpriteTileMode)", void,
              sprite_renderer_set_tile_mode, (intptr_t self, int32_t v)) {
    if (auto* sr = object_cast<SpriteRenderer>(self)) sr->tile_mode = v;
}

RADICAL_ICALL("UnityEngine.SpriteRenderer::get_adaptiveModeThreshold_Injected(System.IntPtr)", float,
              sprite_renderer_get_adaptive_threshold, (intptr_t self)) {
    auto* sr = object_cast<SpriteRenderer>(self);
    return sr ? sr->adaptive_mode_threshold : 0.5f;
}

RADICAL_ICALL("UnityEngine.SpriteRenderer::set_adaptiveModeThreshold_Injected(System.IntPtr,System.Single)", void,
              sprite_renderer_set_adaptive_threshold, (intptr_t self, float v)) {
    if (auto* sr = object_cast<SpriteRenderer>(self)) sr->adaptive_mode_threshold = v;
}

RADICAL_ICALL("UnityEngine.SpriteRenderer::get_maskInteraction_Injected(System.IntPtr)", int32_t,
              sprite_renderer_get_mask_interaction, (intptr_t self)) {
    auto* sr = object_cast<SpriteRenderer>(self);
    return sr ? sr->mask_interaction : 0;
}

RADICAL_ICALL("UnityEngine.SpriteRenderer::set_maskInteraction_Injected(System.IntPtr,UnityEngine.SpriteMaskInteraction)", void,
              sprite_renderer_set_mask_interaction, (intptr_t self, int32_t v)) {
    if (auto* sr = object_cast<SpriteRenderer>(self); sr && sr->mask_interaction != v) {
        sr->mask_interaction = v;
        note_anim_target_write(sr, AnimWriteDomain::RenderProp);
    }
}
RADICAL_DIRECT_PROP("UnityEngine.SpriteRenderer", maskInteraction, int32_t, "UnityEngine.SpriteMaskInteraction",
                    sprite_renderer_get_mask_interaction, sprite_renderer_set_mask_interaction)

RADICAL_ICALL("UnityEngine.SpriteRenderer::get_spriteSortPoint_Injected(System.IntPtr)", int32_t,
              sprite_renderer_get_sort_point, (intptr_t self)) {
    auto* sr = object_cast<SpriteRenderer>(self);
    return sr ? sr->sprite_sort_point : 0;
}

RADICAL_ICALL("UnityEngine.SpriteRenderer::set_spriteSortPoint_Injected(System.IntPtr,UnityEngine.SpriteSortPoint)", void,
              sprite_renderer_set_sort_point, (intptr_t self, int32_t v)) {
    if (auto* sr = object_cast<SpriteRenderer>(self)) sr->sprite_sort_point = v;
}

RADICAL_ICALL("UnityEngine.SpriteRenderer::Internal_GetSpriteBounds_Injected(System.IntPtr,UnityEngine.SpriteDrawMode,UnityEngine.Bounds&)",
              void, sprite_renderer_get_sprite_bounds, (intptr_t self, int32_t mode, Bounds* ret)) {
    auto* sr = object_cast<SpriteRenderer>(self);
    if (!ret) return;
    if (!sr) { *ret = {{0, 0, 0}, {0, 0, 0}}; return; }
    int32_t saved = sr->draw_mode;
    sr->draw_mode = mode;
    sr->compute_local_bounds(ret->center, ret->extents);
    sr->draw_mode = saved;
}

RADICAL_ICALL("UnityEngine.SpriteRenderer::GetSecondaryTextureProperties_Injected(System.IntPtr,System.IntPtr)", void,
              sprite_renderer_get_secondary_props, (intptr_t self, intptr_t mpb_ptr)) {
    auto* sr = object_cast<SpriteRenderer>(self);
    MaterialPropertyBlock* mpb = property_block(mpb_ptr);
    if (!sr || !mpb || !sr->sprite || sr->sprite->is_destroyed()) return;
    for (const Sprite::SecondaryTexture& st : sr->sprite->secondary_textures) {
        if (st.name.empty() || !st.texture || st.texture->is_destroyed()) continue;
        mpb->props.set_texture(property_id(st.name), st.texture);
    }
}

// --- SkinnedMeshRenderer --------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.SkinnedMeshRenderer::get_updateWhenOffscreen_Injected(System.IntPtr)", bool,
              skinned_get_offscreen, (intptr_t self)) {
    auto* skin = object_cast<SkinnedMeshRenderer>(self);
    return skin && skin->update_when_offscreen;
}

RADICAL_ICALL("UnityEngine.SkinnedMeshRenderer::set_updateWhenOffscreen_Injected(System.IntPtr,System.Boolean)", void,
              skinned_set_offscreen, (intptr_t self, bool value)) {
    if (auto* skin = object_cast<SkinnedMeshRenderer>(self)) skin->update_when_offscreen = value;
}

RADICAL_DIRECT_PROP("UnityEngine.SkinnedMeshRenderer", updateWhenOffscreen, bool, "System.Boolean",
                    skinned_get_offscreen, skinned_set_offscreen)

// Unity 2020 exposes localBounds on SkinnedMeshRenderer via this pair.
RADICAL_DIRECT_VOID1("UnityEngine.SkinnedMeshRenderer::GetLocalAABB_Injected(UnityEngine.Bounds&)",
                     skinned_get_local_aabb, renderer_get_local_bounds, Bounds*)
RADICAL_DIRECT_VOID1("UnityEngine.SkinnedMeshRenderer::SetLocalAABB_Injected(UnityEngine.Bounds&)",
                     skinned_set_local_aabb, renderer_set_local_bounds, const Bounds*)

static Mesh* skinned_mesh(intptr_t self) {
    auto* skin = object_cast<SkinnedMeshRenderer>(self);
    return skin ? fast_object_cast<Mesh>(find_object(skin->mesh_id)) : nullptr;
}

static Transform* skinned_root_bone(intptr_t self) {
    auto* skin = object_cast<SkinnedMeshRenderer>(self);
    return skin ? fast_object_cast<Transform>(find_object(skin->root_bone_id)) : nullptr;
}

RADICAL_ICALL("UnityEngine.SkinnedMeshRenderer::get_sharedMesh_Injected(System.IntPtr)", intptr_t,
              skinned_get_mesh, (intptr_t self)) {
    return managed::return_object(skinned_mesh(self));
}

RADICAL_ICALL("UnityEngine.SkinnedMeshRenderer::set_sharedMesh_Injected(System.IntPtr,System.IntPtr)", void,
              skinned_set_mesh, (intptr_t self, intptr_t value)) {
    if (auto* skin = object_cast<SkinnedMeshRenderer>(self)) {
        auto* mesh = object_cast<Mesh>(value);
        skin->mesh_id = mesh ? mesh->instance_id : 0;
    }
}

RADICAL_ICALL("UnityEngine.SkinnedMeshRenderer::get_rootBone_Injected(System.IntPtr)", intptr_t,
              skinned_get_root, (intptr_t self)) {
    return managed::return_object(skinned_root_bone(self));
}

RADICAL_ICALL("UnityEngine.SkinnedMeshRenderer::set_rootBone_Injected(System.IntPtr,System.IntPtr)", void,
              skinned_set_root, (intptr_t self, intptr_t value)) {
    if (auto* skin = object_cast<SkinnedMeshRenderer>(self)) {
        auto* bone = object_cast<Transform>(value);
        skin->root_bone_id = bone ? bone->instance_id : 0;
    }
}

RADICAL_ICALL("UnityEngine.SkinnedMeshRenderer::get_bones_Injected(System.IntPtr)", Il2CppArray*,
              skinned_get_bones, (intptr_t self)) {
    auto* skin = object_cast<SkinnedMeshRenderer>(self);
    const auto* bids = skin ? &skin->bone_ids : nullptr;
    size_t n = bids ? bids->size() : 0;
    auto* arr = il2cpp::il2cpp_array_new(managed::classes.transform, n);
    auto** slots = static_cast<Il2CppObject**>(managed::array_data(arr));
    for (size_t i = 0; i < n; ++i) {
        auto* bone = fast_object_cast<Transform>(find_object((*bids)[i]));
        managed::store_ref(reinterpret_cast<Il2CppObject*>(arr), &slots[i], managed::wrapper_of(bone));
    }
    return arr;
}

RADICAL_ICALL("UnityEngine.SkinnedMeshRenderer::set_bones_Injected(System.IntPtr,UnityEngine.Transform[])", void,
              skinned_set_bones, (intptr_t self, Il2CppArray* bones)) {
    auto* skin = object_cast<SkinnedMeshRenderer>(self);
    if (!skin) return;
    skin->bone_ids.clear();
    if (!bones) return;
    size_t n = il2cpp::il2cpp_array_length(bones);
    auto** slots = static_cast<Il2CppObject**>(managed::array_data(bones));
    skin->bone_ids.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        auto* bone = object_cast<Transform>(managed::cached_ptr(slots[i]));
        skin->bone_ids.push_back(bone ? bone->instance_id : 0);
    }
}

RADICAL_ICALL("UnityEngine.SkinnedMeshRenderer::BakeMesh_Injected(System.IntPtr,System.IntPtr,System.Boolean)", void,
              skinned_bake_mesh, (intptr_t self, intptr_t mesh, bool use_scale)) {
    auto* skin = object_cast<SkinnedMeshRenderer>(self);
    auto* dst = object_cast<Mesh>(mesh);
    if (!skin || !dst) return;
    bake_skinned_mesh(*skin, *dst, use_scale);
}

RADICAL_DIRECT_VOID_OBJ1("UnityEngine.SkinnedMeshRenderer::BakeMesh(UnityEngine.Mesh,System.Boolean)",
                         skinned_bake_mesh_direct, skinned_bake_mesh, bool)

RADICAL_ICALL("UnityEngine.SkinnedMeshRenderer::BakeMesh(UnityEngine.Mesh)", void, skinned_bake_mesh_direct_1,
              (Il2CppObject* self, Il2CppObject* mesh)) {
    skinned_bake_mesh(managed::cached_ptr(self), managed::cached_ptr(mesh), false);
}

RADICAL_DIRECT_GET_OBJ("UnityEngine.SkinnedMeshRenderer::get_sharedMesh()", skinned_get_mesh_direct, skinned_mesh)
RADICAL_DIRECT_SET_OBJ("UnityEngine.SkinnedMeshRenderer::set_sharedMesh(UnityEngine.Mesh)", skinned_set_mesh_direct,
                       skinned_set_mesh)
RADICAL_DIRECT_GET_OBJ("UnityEngine.SkinnedMeshRenderer::get_rootBone()", skinned_get_root_direct, skinned_root_bone)
RADICAL_DIRECT_SET_OBJ("UnityEngine.SkinnedMeshRenderer::set_rootBone(UnityEngine.Transform)", skinned_set_root_direct,
                       skinned_set_root)
RADICAL_DIRECT_PROP("UnityEngine.SkinnedMeshRenderer", bones, Il2CppArray*, "UnityEngine.Transform[]",
                    skinned_get_bones, skinned_set_bones)

RADICAL_ICALL("UnityEngine.SkinnedMeshRenderer::set_quality(UnityEngine.SkinQuality)", void,
              skinned_set_quality_direct, (Il2CppObject* self, int32_t value)) {
    if (auto* skin = object_cast<SkinnedMeshRenderer>(managed::cached_ptr(self))) skin->quality = value;
}

// --- MeshFilter -----------------------------------------------------------------------------

static Mesh* mesh_filter_shared_mesh(intptr_t self) {
    auto* mf = object_cast<MeshFilter>(self);
    return mf && mf->shared_mesh && !mf->shared_mesh->is_destroyed() ? mf->shared_mesh : nullptr;
}

static Mesh* mesh_filter_active_mesh(intptr_t self) {
    auto* mf = object_cast<MeshFilter>(self);
    if (!mf) return nullptr;
    if (Mesh* mesh = mf->active_mesh()) return mesh;
    // Reading MeshFilter.mesh creates a writable mesh on an empty filter.
    // Keep sharedMesh, renderer lookups and culling side-effect free.
    auto* mesh = new Mesh();
    mesh->managed_class = render_classes().mesh;
    mf->shared_mesh = mesh;
    mf->instanced_mesh = mesh;
    return mesh;
}

RADICAL_ICALL("UnityEngine.MeshFilter::get_sharedMesh_Injected(System.IntPtr)", intptr_t, mesh_filter_get_shared_mesh,
              (intptr_t self)) {
    return managed::return_object(mesh_filter_shared_mesh(self));
}

RADICAL_ICALL("UnityEngine.MeshFilter::set_sharedMesh_Injected(System.IntPtr,System.IntPtr)", void,
              mesh_filter_set_shared_mesh, (intptr_t self, intptr_t mesh)) {
    if (auto* mf = object_cast<MeshFilter>(self)) {
        mf->shared_mesh = object_cast<Mesh>(mesh);
        mf->instanced_mesh = nullptr;
    }
}

RADICAL_ICALL("UnityEngine.MeshFilter::get_mesh_Injected(System.IntPtr)", intptr_t, mesh_filter_get_mesh, (intptr_t self)) {
    return managed::return_object(mesh_filter_active_mesh(self));
}

RADICAL_ICALL("UnityEngine.MeshFilter::set_mesh_Injected(System.IntPtr,System.IntPtr)", void, mesh_filter_set_mesh,
              (intptr_t self, intptr_t mesh)) {
    if (auto* mf = object_cast<MeshFilter>(self)) {
        mf->instanced_mesh = object_cast<Mesh>(mesh);
        if (!mf->shared_mesh) mf->shared_mesh = mf->instanced_mesh;
    }
}

// Unity 2020 passes and returns managed Mesh wrappers directly.
RADICAL_DIRECT_GET_OBJ("UnityEngine.MeshFilter::get_sharedMesh()", mesh_filter_get_shared_mesh_direct,
                       mesh_filter_shared_mesh)
RADICAL_DIRECT_SET_OBJ("UnityEngine.MeshFilter::set_sharedMesh(UnityEngine.Mesh)", mesh_filter_set_shared_mesh_direct,
                       mesh_filter_set_shared_mesh)
RADICAL_DIRECT_GET_OBJ("UnityEngine.MeshFilter::get_mesh()", mesh_filter_get_mesh_direct, mesh_filter_active_mesh)
RADICAL_DIRECT_SET_OBJ("UnityEngine.MeshFilter::set_mesh(UnityEngine.Mesh)", mesh_filter_set_mesh_direct,
                       mesh_filter_set_mesh)

// --- SpriteMask -----------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.SpriteMask::get_sprite_Injected(System.IntPtr)", intptr_t, sprite_mask_get_sprite, (intptr_t self)) {
    auto* sm = object_cast<SpriteMask>(self);
    Sprite* sp = (sm && sm->sprite && !sm->sprite->is_destroyed()) ? sm->sprite : nullptr;
    return managed::return_object(sp);
}

RADICAL_ICALL("UnityEngine.SpriteMask::set_sprite_Injected(System.IntPtr,System.IntPtr)", void, sprite_mask_set_sprite,
              (intptr_t self, intptr_t sp)) {
    if (auto* sm = object_cast<SpriteMask>(self)) {
        Sprite* next = object_cast<Sprite>(sp);
        sm->sprite = next;
        if (next) player::note_post_start_prewarm_dirty(sm);
    }
}

RADICAL_ICALL("UnityEngine.SpriteMask::get_alphaCutoff_Injected(System.IntPtr)", float, sprite_mask_get_alpha_cutoff,
              (intptr_t self)) {
    auto* sm = object_cast<SpriteMask>(self);
    return sm ? sm->alpha_cutoff : 0.2f;
}

RADICAL_ICALL("UnityEngine.SpriteMask::set_alphaCutoff_Injected(System.IntPtr,System.Single)", void,
              sprite_mask_set_alpha_cutoff, (intptr_t self, float v)) {
    if (auto* sm = object_cast<SpriteMask>(self); sm && sm->alpha_cutoff != v) {
        sm->alpha_cutoff = v;
        note_anim_target_write(sm, AnimWriteDomain::FloatField);
    }
}

RADICAL_ICALL("UnityEngine.SpriteMask::get_frontSortingLayerID_Injected(System.IntPtr)", int32_t, sprite_mask_get_front_layer,
              (intptr_t self)) {
    auto* sm = object_cast<SpriteMask>(self);
    return sm ? sm->front_sorting_layer_id : 0;
}

RADICAL_ICALL("UnityEngine.SpriteMask::set_frontSortingLayerID_Injected(System.IntPtr,System.Int32)", void,
              sprite_mask_set_front_layer, (intptr_t self, int32_t v)) {
    if (auto* sm = object_cast<SpriteMask>(self)) sm->front_sorting_layer_id = v;
}

RADICAL_ICALL("UnityEngine.SpriteMask::get_frontSortingOrder_Injected(System.IntPtr)", int32_t, sprite_mask_get_front_order,
              (intptr_t self)) {
    auto* sm = object_cast<SpriteMask>(self);
    return sm ? sm->front_sorting_order : 0;
}

RADICAL_ICALL("UnityEngine.SpriteMask::set_frontSortingOrder_Injected(System.IntPtr,System.Int32)", void,
              sprite_mask_set_front_order, (intptr_t self, int32_t v)) {
    if (auto* sm = object_cast<SpriteMask>(self)) sm->front_sorting_order = v;
}

RADICAL_ICALL("UnityEngine.SpriteMask::get_backSortingLayerID_Injected(System.IntPtr)", int32_t, sprite_mask_get_back_layer,
              (intptr_t self)) {
    auto* sm = object_cast<SpriteMask>(self);
    return sm ? sm->back_sorting_layer_id : 0;
}

RADICAL_ICALL("UnityEngine.SpriteMask::set_backSortingLayerID_Injected(System.IntPtr,System.Int32)", void,
              sprite_mask_set_back_layer, (intptr_t self, int32_t v)) {
    if (auto* sm = object_cast<SpriteMask>(self)) sm->back_sorting_layer_id = v;
}

RADICAL_ICALL("UnityEngine.SpriteMask::get_backSortingOrder_Injected(System.IntPtr)", int32_t, sprite_mask_get_back_order,
              (intptr_t self)) {
    auto* sm = object_cast<SpriteMask>(self);
    return sm ? sm->back_sorting_order : 0;
}

RADICAL_ICALL("UnityEngine.SpriteMask::set_backSortingOrder_Injected(System.IntPtr,System.Int32)", void,
              sprite_mask_set_back_order, (intptr_t self, int32_t v)) {
    if (auto* sm = object_cast<SpriteMask>(self)) sm->back_sorting_order = v;
}

RADICAL_ICALL("UnityEngine.SpriteMask::get_isCustomRangeActive_Injected(System.IntPtr)", bool, sprite_mask_get_custom_range,
              (intptr_t self)) {
    auto* sm = object_cast<SpriteMask>(self);
    return sm && sm->is_custom_range_active;
}

RADICAL_ICALL("UnityEngine.SpriteMask::set_isCustomRangeActive_Injected(System.IntPtr,System.Boolean)", void,
              sprite_mask_set_custom_range, (intptr_t self, bool v)) {
    if (auto* sm = object_cast<SpriteMask>(self)) sm->is_custom_range_active = v;
}

RADICAL_ICALL("UnityEngine.SpriteMask::GetSpriteBounds_Injected(System.IntPtr,UnityEngine.Bounds&)", void,
              sprite_mask_get_bounds, (intptr_t self, Bounds* ret)) {
    auto* sm = object_cast<SpriteMask>(self);
    if (!ret) return;
    if (!sm) { *ret = {{0, 0, 0}, {0, 0, 0}}; return; }
    sm->compute_local_bounds(ret->center, ret->extents);
}
RADICAL_DIRECT_SET_OBJ("UnityEngine.SpriteMask::set_sprite(UnityEngine.Sprite)", sprite_mask_set_sprite_direct,
                       sprite_mask_set_sprite)
RADICAL_DIRECT_SET("UnityEngine.SpriteMask::set_frontSortingOrder(System.Int32)",
                   sprite_mask_set_front_order_direct, sprite_mask_set_front_order, int32_t)
RADICAL_DIRECT_SET("UnityEngine.SpriteMask::set_backSortingOrder(System.Int32)",
                   sprite_mask_set_back_order_direct, sprite_mask_set_back_order, int32_t)
RADICAL_DIRECT_SET("UnityEngine.SpriteMask::set_isCustomRangeActive(System.Boolean)",
                   sprite_mask_set_custom_range_direct, sprite_mask_set_custom_range, bool)

// --- SpriteShapeRenderer ------------------------------------------------------------------------------------------
// The SpriteShapeModule's managed side sizes the renderer's buffers (SetSegmentCount, SetMeshDataCount,
// SetMeshChannelInfo), asks where each is (GetDataInfo, GetChannelInfo) and wraps that memory as NativeArrays or
// NativeSlices for the controller to write; Prepare hands over the fill texture and the sprites (render/sprite.h).

namespace {

struct SpriteChannelInfo {  // UnityEngine.U2D.SpriteChannelInfo
    void* buffer;
    int32_t count, offset, stride;
};

template <class T>
void channel_info(std::vector<T>& v, SpriteChannelInfo* out) {
    *out = {v.empty() ? nullptr : v.data(), int32_t(v.size()), 0, int32_t(sizeof(T))};
}

}  // namespace

RADICAL_ICALL("UnityEngine.U2D.SpriteShapeRenderer::get_color_Injected(System.IntPtr,UnityEngine.Color&)", void,
              sprite_shape_get_color, (intptr_t self, Color* out)) {
    auto* r = object_cast<SpriteShapeRenderer>(self);
    if (out) *out = r ? r->color : Color{1, 1, 1, 1};
}

RADICAL_ICALL("UnityEngine.U2D.SpriteShapeRenderer::set_color_Injected(System.IntPtr,UnityEngine.Color&)", void,
              sprite_shape_set_color, (intptr_t self, const Color* c)) {
    if (auto* r = object_cast<SpriteShapeRenderer>(self); r && c) {
        if (r->color.r != c->r || r->color.g != c->g || r->color.b != c->b || r->color.a != c->a) {
            r->color = *c;
            note_anim_target_write(r, AnimWriteDomain::FloatField);
        }
    }
}

RADICAL_ICALL("UnityEngine.U2D.SpriteShapeRenderer::get_maskInteraction_Injected(System.IntPtr)", int32_t,
              sprite_shape_get_mask_interaction, (intptr_t self)) {
    auto* r = object_cast<SpriteShapeRenderer>(self);
    return r ? r->mask_interaction : 0;
}

RADICAL_ICALL("UnityEngine.U2D.SpriteShapeRenderer::set_maskInteraction_Injected(System.IntPtr,UnityEngine.SpriteMaskInteraction)",
              void, sprite_shape_set_mask_interaction, (intptr_t self, int32_t v)) {
    if (auto* r = object_cast<SpriteShapeRenderer>(self); r && r->mask_interaction != v) {
        r->mask_interaction = v;
        note_anim_target_write(r, AnimWriteDomain::RenderProp);
    }
}

// Prepare(JobHandle, SpriteShapeParameters, Sprite[]): the job has run (the controller generates on the main
// thread); the parameters' fill texture (after the 64-byte transform) and the sprites the segments index.
RADICAL_ICALL("UnityEngine.U2D.SpriteShapeRenderer::Prepare_Injected(System.IntPtr,Unity.Jobs.JobHandle&,UnityEngine.U2D.SpriteShapeParameters&,UnityEngine.Sprite[])",
              void, sprite_shape_prepare, (intptr_t self, const void* job, const uint8_t* params, Il2CppArray* sprites)) {
    (void)job;
    auto* r = object_cast<SpriteShapeRenderer>(self);
    if (!r) return;
    r->fill_texture = nullptr;
    if (params) {
        Il2CppObject* fill;
        std::memcpy(&fill, params + 64, sizeof fill);
        r->fill_texture = fill ? object_cast<Texture2D>(managed::cached_ptr(fill)) : nullptr;
    }
    r->sprites.clear();
    if (sprites) {
        const uint32_t n = il2cpp::il2cpp_array_length(sprites);
        auto** slots = static_cast<Il2CppObject**>(managed::array_data(sprites));
        r->sprites.reserve(n);
        for (uint32_t i = 0; i < n; i++)
            r->sprites.push_back(slots[i] ? object_cast<Sprite>(managed::cached_ptr(slots[i])) : nullptr);
    }
    r->release_gpu_geometry();
    r->prepared = true;
}

RADICAL_ICALL("UnityEngine.U2D.SpriteShapeRenderer::SetSegmentCount_Injected(System.IntPtr,System.Int32)", void,
              sprite_shape_set_segment_count, (intptr_t self, int32_t n)) {
    if (auto* r = object_cast<SpriteShapeRenderer>(self)) {
        r->invalidate_gpu_geometry();
        r->segments.resize(size_t(std::max(0, n)));
    }
}

RADICAL_ICALL("UnityEngine.U2D.SpriteShapeRenderer::SetMeshDataCount_Injected(System.IntPtr,System.Int32,System.Int32)", void,
              sprite_shape_set_mesh_data_count, (intptr_t self, int32_t vertices, int32_t indices)) {
    if (auto* r = object_cast<SpriteShapeRenderer>(self)) r->set_mesh_data_count(vertices, indices, 0);
}

RADICAL_ICALL("UnityEngine.U2D.SpriteShapeRenderer::SetMeshChannelInfo_Injected(System.IntPtr,System.Int32,System.Int32,System.Int32)",
              void, sprite_shape_set_mesh_channel_info, (intptr_t self, int32_t vertices, int32_t indices, int32_t mask)) {
    if (auto* r = object_cast<SpriteShapeRenderer>(self)) r->set_mesh_data_count(vertices, indices, uint32_t(mask));
}

// SpriteShapeDataType: Index 0, Segment 1, BoundingBox 2, ChannelVertex 3, ChannelTexCoord0 4, ChannelNormal 5,
// ChannelTangent 6, ChannelColor 7.
RADICAL_ICALL("UnityEngine.U2D.SpriteShapeRenderer::GetDataInfo_Injected(System.IntPtr,UnityEngine.U2D.SpriteShapeDataType,UnityEngine.U2D.SpriteChannelInfo&)",
              void, sprite_shape_get_data_info, (intptr_t self, int32_t type, SpriteChannelInfo* out)) {
    if (!out) return;
    *out = {nullptr, 0, 0, 0};
    auto* r = object_cast<SpriteShapeRenderer>(self);
    if (!r) return;
    switch (type) {
        case 0:
            r->invalidate_gpu_geometry();
            channel_info(r->indices, out);
            break;
        case 1:
            r->invalidate_gpu_geometry();
            channel_info(r->segments, out);
            break;
        case 2:  // GetBounds(): one Bounds the controller writes, unified with SetLocalAABB
            *out = {r->bounds, 1, 0, int32_t(sizeof r->bounds)};
            r->has_bounds = true;
            break;
        case 3:
            r->invalidate_gpu_geometry();
            channel_info(r->positions, out);
            break;
        case 4:
            r->invalidate_gpu_geometry();
            channel_info(r->uv0, out);
            break;
        case 5: channel_info(r->normals, out); break;
        case 6: channel_info(r->tangents, out); break;
        case 7:
            r->invalidate_gpu_geometry();
            channel_info(r->colors, out);
            break;
        default: break;
    }
}

// VertexAttribute: Position 0, Normal 1, Tangent 2, Color 3, TexCoord0 4.
RADICAL_ICALL("UnityEngine.U2D.SpriteShapeRenderer::GetChannelInfo_Injected(System.IntPtr,UnityEngine.Rendering.VertexAttribute,UnityEngine.U2D.SpriteChannelInfo&)",
              void, sprite_shape_get_channel_info, (intptr_t self, int32_t channel, SpriteChannelInfo* out)) {
    if (!out) return;
    *out = {nullptr, 0, 0, 0};
    auto* r = object_cast<SpriteShapeRenderer>(self);
    if (!r) return;
    switch (channel) {
        case 0:
            r->invalidate_gpu_geometry();
            channel_info(r->positions, out);
            break;
        case 1: channel_info(r->normals, out); break;
        case 2: channel_info(r->tangents, out); break;
        case 3:
            r->invalidate_gpu_geometry();
            channel_info(r->colors, out);
            break;
        case 4:
            r->invalidate_gpu_geometry();
            channel_info(r->uv0, out);
            break;
        default: break;
    }
}

RADICAL_ICALL("UnityEngine.U2D.SpriteShapeRenderer::SetLocalAABB_Injected(System.IntPtr,UnityEngine.Bounds&)", void,
              sprite_shape_set_local_aabb, (intptr_t self, const Vector3* bounds)) {
    auto* r = object_cast<SpriteShapeRenderer>(self);
    if (!r || !bounds) return;
    r->has_bounds = true;
    r->bounds[0] = bounds[0];
    r->bounds[1] = bounds[1];
}

RADICAL_ICALL("UnityEngine.U2D.SpriteShapeRenderer::GetSplineMeshCount_Injected(System.IntPtr)", int32_t,
              sprite_shape_get_spline_mesh_count, (intptr_t self)) {
    auto* r = object_cast<SpriteShapeRenderer>(self);
    return r ? int32_t(r->segments.size()) : 0;
}

RADICAL_ICALL("UnityEngine.U2D.SpriteShapeRenderer::Internal_SetShaderUserValueUInt_Injected(System.IntPtr,System.UInt32)", void,
              sprite_shape_set_user_value, (intptr_t self, uint32_t v)) {
    if (auto* r = object_cast<SpriteShapeRenderer>(self)) r->shader_user_value = v;
}

RADICAL_ICALL("UnityEngine.U2D.SpriteShapeRenderer::Internal_GetShaderUserValueUInt_Injected(System.IntPtr)", uint32_t,
              sprite_shape_get_user_value, (intptr_t self)) {
    auto* r = object_cast<SpriteShapeRenderer>(self);
    return r ? r->shader_user_value : 0u;
}

// --- StaticBatchingHelper -------------------------------------------------------------------

// Returning false from IsMeshBatchable causes Unity's StaticBatchingUtility.Combine to skip runtime
// vertex merging while leaving every original MeshFilter/MeshRenderer intact and drawable.
RADICAL_ICALL("UnityEngine.StaticBatchingHelper::IsMeshBatchable(UnityEngine.Mesh)", bool,
              static_batching_is_mesh_batchable, (Il2CppObject* /*mesh*/)) {
    return false;
}

RADICAL_ICALL("UnityEngine.StaticBatchingHelper::InternalCombineVertices(UnityEngine.MeshSubsetCombineUtility/MeshInstance[],System.String)",
              Il2CppObject*, static_batching_combine_vertices, (Il2CppArray* /*meshes*/, Il2CppString* mesh_name)) {
    auto* m = new Mesh();
    m->managed_class = render_classes().mesh;
    if (mesh_name) m->name = managed::to_utf8(mesh_name);
    return managed::wrapper_of(m);
}

RADICAL_ICALL("UnityEngine.StaticBatchingHelper::InternalCombineIndices(UnityEngine.MeshSubsetCombineUtility/SubMeshInstance[],UnityEngine.Mesh)",
              void, static_batching_combine_indices, (Il2CppArray* /*submeshes*/, Il2CppObject* /*combined_mesh*/)) {}

// --- SpriteAtlas / SpriteAtlasManager -------------------------------------------------------

RADICAL_ICALL("UnityEngine.U2D.SpriteAtlas::CanBindTo_Injected(System.IntPtr,System.IntPtr)", bool,
              sprite_atlas_can_bind_to_injected, (intptr_t /*self*/, intptr_t /*sprite*/)) {
    return false;
}

RADICAL_ICALL("UnityEngine.U2D.SpriteAtlas::CanBindTo(UnityEngine.Sprite)", bool, sprite_atlas_can_bind_to,
              (Il2CppObject* /*self*/, Il2CppObject* /*sprite*/)) {
    return false;
}

RADICAL_ICALL("UnityEngine.U2D.SpriteAtlasManager::Register_Injected(System.IntPtr)", void,
              sprite_atlas_manager_register_injected, (intptr_t /*atlas*/)) {}

RADICAL_ICALL("UnityEngine.U2D.SpriteAtlasManager::Register(UnityEngine.U2D.SpriteAtlas)", void,
              sprite_atlas_manager_register, (Il2CppObject* /*atlas*/)) {}

// --- SortingGroup & Renderer sortingGroup accessors -----------------------------------------

namespace {

constexpr int32_t kInvalidSortingGroupID = 0;

struct SortingGroupState {
    int32_t sorting_layer_id = 0;
    int32_t sorting_order = 0;
    bool sort_at_root = false;
    int32_t index = -1;
};

struct SortingGroupRegistry {
    std::unordered_map<int32_t, SortingGroupState> by_id;
    std::vector<int32_t> by_index;

    void prune() {
        for (auto it = by_id.begin(); it != by_id.end();) {
            Object* o = find_object(it->first);
            if (!o || o->is_destroyed()) {
                const int32_t idx = it->second.index;
                if (idx >= 0 && size_t(idx) < by_index.size() && by_index[size_t(idx)] == it->first)
                    by_index[size_t(idx)] = 0;
                it = by_id.erase(it);
            } else {
                ++it;
            }
        }
    }

    void erase(int32_t instance_id) {
        auto it = by_id.find(instance_id);
        if (it == by_id.end()) return;
        const int32_t idx = it->second.index;
        if (idx >= 0 && size_t(idx) < by_index.size() && by_index[size_t(idx)] == instance_id)
            by_index[size_t(idx)] = 0;
        by_id.erase(it);
    }

    SortingGroupState& ensure(Object* obj) {
        auto it = by_id.find(obj->instance_id);
        if (it != by_id.end()) return it->second;
        prune();
        int32_t slot = -1;
        for (size_t i = 0; i < by_index.size(); ++i) {
            if (by_index[i] == 0) {
                slot = int32_t(i);
                by_index[i] = obj->instance_id;
                break;
            }
        }
        if (slot < 0) {
            slot = int32_t(by_index.size());
            by_index.push_back(obj->instance_id);
        }
        SortingGroupState st{};
        st.index = slot;
        return by_id.emplace(obj->instance_id, st).first->second;
    }

    Object* by_index_obj(int32_t index) {
        if (index < 0 || size_t(index) >= by_index.size()) return nullptr;
        const int32_t id = by_index[size_t(index)];
        if (!id) return nullptr;
        Object* o = find_object(id);
        if (!o || o->is_destroyed()) {
            by_index[size_t(index)] = 0;
            by_id.erase(id);
            return nullptr;
        }
        return o;
    }
};

SortingGroupRegistry& sorting_groups() {
    static auto* reg = new SortingGroupRegistry();
    return *reg;
}

void on_sorting_group_placeholder_retire(Placeholder* p) {
    if (!p) return;
    auto& reg = sorting_groups();
    if (!reg.by_id.empty()) reg.erase(p->instance_id);
}

uint32_t pack_sorting_key(int32_t layer_id, int32_t order) {
    const uint32_t hi = uint32_t(assets::sorting_layer_order(uint32_t(layer_id)) + 32768) & 0xffffu;
    const uint32_t lo = uint32_t(std::clamp(order, -32768, 32767) + 32768) & 0xffffu;
    return (hi << 16) | lo;
}

Placeholder* find_enclosing_sorting_group(const GameObject* go, const Object* skip = nullptr) {
    for (Transform* t = go ? go->transform() : nullptr; t; t = t->parent) {
        if (!t->game_object) continue;
        for (Component* c : t->game_object->components) {
            if (!c || c == skip || c->is_destroyed()) continue;
            if (c->class_id == ClassID::Placeholder && static_cast<Placeholder*>(c)->serialized_class_id == 210 &&
                static_cast<Placeholder*>(c)->enabled != 0)
                return static_cast<Placeholder*>(c);
        }
    }
    return nullptr;
}

const bool g_sorting_group_registered = [] {
    add_placeholder_retire_hook(on_sorting_group_placeholder_retire);
    player::register_component_maker(
        "UnityEngine.Rendering.SortingGroup",
        []() -> Component* {
            auto* p = new Placeholder();
            p->serialized_class_id = 210;
            p->component = true;
            sorting_groups().ensure(p);
            return p;
        },
        [](const Component* src) -> Component* {
            auto* p = new Placeholder();
            p->serialized_class_id = 210;
            p->component = true;
            auto& dst = sorting_groups().ensure(p);
            if (src) {
                auto& reg = sorting_groups();
                if (auto it = reg.by_id.find(src->instance_id); it != reg.by_id.end()) {
                    dst.sorting_layer_id = it->second.sorting_layer_id;
                    dst.sorting_order = it->second.sorting_order;
                    dst.sort_at_root = it->second.sort_at_root;
                }
            }
            return p;
        });
    return true;
}();

}  // namespace

RADICAL_ICALL("UnityEngine.Rendering.SortingGroup::get_invalidSortingGroupID()", int32_t,
              sorting_group_get_invalid_id, ()) {
    (void)g_sorting_group_registered;
    return kInvalidSortingGroupID;
}

RADICAL_ICALL("UnityEngine.Rendering.SortingGroup::GetSortingGroupByIndex_Injected(System.Int32)", intptr_t,
              sorting_group_get_by_index, (int32_t index)) {
    return managed::return_object(sorting_groups().by_index_obj(index));
}

RADICAL_ICALL("UnityEngine.Rendering.SortingGroup::get_sortingOrder_Injected(System.IntPtr)", int32_t,
              sorting_group_get_sorting_order, (intptr_t self)) {
    Object* o = object_from_ptr(self);
    return o ? sorting_groups().ensure(o).sorting_order : 0;
}

RADICAL_ICALL("UnityEngine.Rendering.SortingGroup::set_sortingOrder_Injected(System.IntPtr,System.Int32)", void,
              sorting_group_set_sorting_order, (intptr_t self, int32_t value)) {
    if (Object* o = object_from_ptr(self)) sorting_groups().ensure(o).sorting_order = value;
}

RADICAL_ICALL("UnityEngine.Rendering.SortingGroup::get_sortingLayerID_Injected(System.IntPtr)", int32_t,
              sorting_group_get_sorting_layer_id, (intptr_t self)) {
    Object* o = object_from_ptr(self);
    return o ? sorting_groups().ensure(o).sorting_layer_id : 0;
}

RADICAL_ICALL("UnityEngine.Rendering.SortingGroup::set_sortingLayerID_Injected(System.IntPtr,System.Int32)", void,
              sorting_group_set_sorting_layer_id, (intptr_t self, int32_t value)) {
    if (Object* o = object_from_ptr(self)) sorting_groups().ensure(o).sorting_layer_id = value;
}

RADICAL_ICALL("UnityEngine.Rendering.SortingGroup::get_sortingLayerName_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, sorting_group_get_sorting_layer_name, (intptr_t self, ManagedSpanWrapper* ret)) {
    Object* o = object_from_ptr(self);
    const int32_t id = o ? sorting_groups().ensure(o).sorting_layer_id : 0;
    sorting_layer_id_to_name(id, ret);
}

RADICAL_ICALL("UnityEngine.Rendering.SortingGroup::set_sortingLayerName_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, sorting_group_set_sorting_layer_name, (intptr_t self, ManagedSpanWrapper* name)) {
    if (Object* o = object_from_ptr(self)) sorting_groups().ensure(o).sorting_layer_id = sorting_layer_name_to_id(name);
}

RADICAL_ICALL("UnityEngine.Rendering.SortingGroup::get_sortAtRoot_Injected(System.IntPtr)", bool,
              sorting_group_get_sort_at_root, (intptr_t self)) {
    Object* o = object_from_ptr(self);
    return o && sorting_groups().ensure(o).sort_at_root;
}

RADICAL_ICALL("UnityEngine.Rendering.SortingGroup::set_sortAtRoot_Injected(System.IntPtr,System.Boolean)", void,
              sorting_group_set_sort_at_root, (intptr_t self, bool value)) {
    if (Object* o = object_from_ptr(self)) sorting_groups().ensure(o).sort_at_root = value;
}

RADICAL_ICALL("UnityEngine.Rendering.SortingGroup::get_index_Injected(System.IntPtr)", int32_t,
              sorting_group_get_index, (intptr_t self)) {
    Object* o = object_from_ptr(self);
    return o ? sorting_groups().ensure(o).index : -1;
}

RADICAL_ICALL("UnityEngine.Rendering.SortingGroup::get_sortingGroupID_Injected(System.IntPtr)", int32_t,
              sorting_group_get_sorting_group_id, (intptr_t self)) {
    Object* o = object_from_ptr(self);
    if (!o) return kInvalidSortingGroupID;
    return sorting_groups().ensure(o).index + 1;
}

RADICAL_ICALL("UnityEngine.Rendering.SortingGroup::get_sortingGroupOrder_Injected(System.IntPtr)", int32_t,
              sorting_group_get_sorting_group_order, (intptr_t self)) {
    Object* o = object_from_ptr(self);
    return o ? sorting_groups().ensure(o).sorting_order : 0;
}

RADICAL_ICALL("UnityEngine.Rendering.SortingGroup::get_sortingKey_Injected(System.IntPtr)", uint32_t,
              sorting_group_get_sorting_key, (intptr_t self)) {
    Object* o = object_from_ptr(self);
    if (!o) return 0u;
    const auto& st = sorting_groups().ensure(o);
    return pack_sorting_key(st.sorting_layer_id, st.sorting_order);
}

RADICAL_ICALL("UnityEngine.Renderer::get_sortingGroupID_Injected(System.IntPtr)", int32_t,
              renderer_get_sorting_group_id, (intptr_t self)) {
    auto* r = object_cast<Renderer>(self);
    if (!r) return kInvalidSortingGroupID;
    Placeholder* sg = find_enclosing_sorting_group(r->game_object);
    return sg ? (sorting_groups().ensure(sg).index + 1) : kInvalidSortingGroupID;
}

RADICAL_ICALL("UnityEngine.Renderer::get_sortingGroupOrder_Injected(System.IntPtr)", int32_t,
              renderer_get_sorting_group_order, (intptr_t self)) {
    auto* r = object_cast<Renderer>(self);
    if (!r) return 0;
    Placeholder* sg = find_enclosing_sorting_group(r->game_object);
    return sg ? r->sorting_order : 0;
}

RADICAL_ICALL("UnityEngine.Renderer::get_sortingGroupKey_Injected(System.IntPtr)", uint32_t,
              renderer_get_sorting_group_key, (intptr_t self)) {
    auto* r = object_cast<Renderer>(self);
    if (!r) return 0u;
    if (Placeholder* sg = find_enclosing_sorting_group(r->game_object)) {
        const auto& st = sorting_groups().ensure(sg);
        return pack_sorting_key(st.sorting_layer_id, st.sorting_order);
    }
    return pack_sorting_key(r->sorting_layer_id, r->sorting_order);
}

// --- LODGroup -------------------------------------------------------------------------------

namespace {

// UnityEngine.LOD managed struct layout (16 bytes on 64-bit, 12 bytes on 32-bit).
struct ManagedLOD {
    float screen_relative_transition_height;
    float fade_transition_width;
    Il2CppArray* renderers;
};

struct LodEntry {
    float screen_relative_transition_height = 0.0f;
    float fade_transition_width = 0.0f;
    std::vector<int32_t> renderer_ids;
};

struct LodGroupState {
    std::vector<LodEntry> lods;
    Vector3 local_reference_point{0.0f, 0.0f, 0.0f};
    float size = 1.0f;
    int32_t fade_mode = 0;
    bool animate_cross_fading = false;
    bool enabled = true;
};

std::unordered_map<int32_t, LodGroupState>& lod_groups() {
    static auto* map = new std::unordered_map<int32_t, LodGroupState>();
    return *map;
}

void on_lod_group_placeholder_retire(Placeholder* p) {
    if (!p) return;
    auto& map = lod_groups();
    if (!map.empty()) map.erase(p->instance_id);
}

const bool g_lod_group_retire_hook = (add_placeholder_retire_hook(on_lod_group_placeholder_retire), true);

void prune_destroyed_lod_groups() {
    auto& map = lod_groups();
    for (auto it = map.begin(); it != map.end();) {
        Object* obj = find_object(it->first);
        if (!obj || obj->is_destroyed()) it = map.erase(it);
        else ++it;
    }
}

Il2CppClass* lod_class() {
    static Il2CppClass* k = managed::find_class("UnityEngine", "LOD");
    return k;
}

Il2CppClass* renderer_class() {
    static Il2CppClass* k = managed::find_class("UnityEngine", "Renderer");
    return k;
}

}  // namespace

RADICAL_ICALL("UnityEngine.LODGroup::GetLODs()", Il2CppArray*, lod_group_get_lods, (Il2CppObject* self)) {
    Il2CppClass* lod_cls = lod_class();
    if (!lod_cls) return nullptr;
    Object* obj = object_from_ptr(managed::cached_ptr(self));
    const LodGroupState* st = nullptr;
    if (obj) {
        auto& map = lod_groups();
        auto it = map.find(obj->instance_id);
        if (it != map.end()) st = &it->second;
    }
    const size_t n = st ? st->lods.size() : 0;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(lod_cls, n);
    if (!arr || n == 0) return arr;
    Il2CppClass* rend_cls = renderer_class();
    auto* dst = static_cast<ManagedLOD*>(managed::array_data(arr));
    for (size_t i = 0; i < n; ++i) {
        const LodEntry& src = st->lods[i];
        dst[i].screen_relative_transition_height = src.screen_relative_transition_height;
        dst[i].fade_transition_width = src.fade_transition_width;
        Il2CppArray* rend_arr = rend_cls ? il2cpp::il2cpp_array_new(rend_cls, src.renderer_ids.size()) : nullptr;
        if (rend_arr && !src.renderer_ids.empty()) {
            auto** slots = static_cast<Il2CppObject**>(managed::array_data(rend_arr));
            for (size_t j = 0; j < src.renderer_ids.size(); ++j) {
                auto* r = fast_object_cast<Renderer>(find_object(src.renderer_ids[j]));
                managed::store_ref(reinterpret_cast<Il2CppObject*>(rend_arr), &slots[j],
                                   managed::wrapper_of(r && !r->is_destroyed() ? r : nullptr));
            }
        }
        managed::store_ref(reinterpret_cast<Il2CppObject*>(arr), &dst[i].renderers,
                           reinterpret_cast<Il2CppObject*>(rend_arr));
    }
    return arr;
}

RADICAL_ICALL("UnityEngine.LODGroup::SetLODs(UnityEngine.LOD[])", void, lod_group_set_lods,
              (Il2CppObject* self, Il2CppArray* lods)) {
    (void)g_lod_group_retire_hook;
    Object* obj = object_from_ptr(managed::cached_ptr(self));
    if (!obj) return;
    prune_destroyed_lod_groups();
    LodGroupState& st = lod_groups()[obj->instance_id];
    st.lods.clear();
    if (!lods) return;
    const uint32_t n = il2cpp::il2cpp_array_length(lods);
    const auto* src = static_cast<const ManagedLOD*>(managed::array_data(lods));
    st.lods.reserve(n);
    for (uint32_t i = 0; i < n; ++i) {
        LodEntry entry;
        entry.screen_relative_transition_height = src[i].screen_relative_transition_height;
        entry.fade_transition_width = src[i].fade_transition_width;
        if (src[i].renderers) {
            const uint32_t rcount = il2cpp::il2cpp_array_length(src[i].renderers);
            auto** rslots = static_cast<Il2CppObject**>(managed::array_data(src[i].renderers));
            entry.renderer_ids.reserve(rcount);
            for (uint32_t j = 0; j < rcount; ++j) {
                auto* r = object_cast<Renderer>(managed::cached_ptr(rslots[j]));
                entry.renderer_ids.push_back((r && !r->is_destroyed()) ? r->instance_id : 0);
            }
        }
        st.lods.push_back(std::move(entry));
    }
}

RADICAL_ICALL("UnityEngine.LODGroup::get_animateCrossFading()", bool, lod_group_get_animate_cross_fading,
              (Il2CppObject* self)) {
    Object* obj = object_from_ptr(managed::cached_ptr(self));
    if (!obj) return false;
    auto& map = lod_groups();
    auto it = map.find(obj->instance_id);
    return it != map.end() && it->second.animate_cross_fading;
}

RADICAL_ICALL("UnityEngine.LODGroup::set_animateCrossFading(System.Boolean)", void, lod_group_set_animate_cross_fading,
              (Il2CppObject* self, bool value)) {
    Object* obj = object_from_ptr(managed::cached_ptr(self));
    if (!obj) return;
    prune_destroyed_lod_groups();
    lod_groups()[obj->instance_id].animate_cross_fading = value;
}

RADICAL_ICALL("UnityEngine.LODGroup::get_fadeMode()", int32_t, lod_group_get_fade_mode, (Il2CppObject* self)) {
    Object* obj = object_from_ptr(managed::cached_ptr(self));
    if (!obj) return 0;
    auto& map = lod_groups();
    auto it = map.find(obj->instance_id);
    return it != map.end() ? it->second.fade_mode : 0;
}

RADICAL_ICALL("UnityEngine.LODGroup::set_fadeMode(UnityEngine.LODFadeMode)", void, lod_group_set_fade_mode,
              (Il2CppObject* self, int32_t value)) {
    Object* obj = object_from_ptr(managed::cached_ptr(self));
    if (!obj) return;
    prune_destroyed_lod_groups();
    lod_groups()[obj->instance_id].fade_mode = value;
}

RADICAL_ICALL("UnityEngine.LODGroup::set_size(System.Single)", void, lod_group_set_size,
              (Il2CppObject* self, float value)) {
    Object* obj = object_from_ptr(managed::cached_ptr(self));
    if (!obj) return;
    prune_destroyed_lod_groups();
    lod_groups()[obj->instance_id].size = value;
}

RADICAL_ICALL("UnityEngine.LODGroup::set_enabled(System.Boolean)", void, lod_group_set_enabled,
              (Il2CppObject* self, bool value)) {
    Object* obj = object_from_ptr(managed::cached_ptr(self));
    if (!obj) return;
    prune_destroyed_lod_groups();
    lod_groups()[obj->instance_id].enabled = value;
}

RADICAL_ICALL("UnityEngine.LODGroup::set_localReferencePoint_Injected(UnityEngine.Vector3&)", void,
              lod_group_set_local_reference_point, (Il2CppObject* self, const Vector3* value)) {
    Object* obj = object_from_ptr(managed::cached_ptr(self));
    if (!obj || !value) return;
    prune_destroyed_lod_groups();
    lod_groups()[obj->instance_id].local_reference_point = *value;
}
