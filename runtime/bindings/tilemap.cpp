// Icalls of GridLayout, Grid, Tilemap and TilemapRenderer (render/tilemap.h).
//
// Cell geometry, the tilemap's own state and per-cell sprite, color, matrix, flags and animation are native.
// SetTile with a TileBase (which Unity resolves by calling the tile's GetTileData) only records the asset for now:
// the tiles a scene holds are already resolved in its data.
#include <cmath>

#include "core/log.h"
#include "render/renderer.h"
#include "render/tilemap.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

using namespace radical;
using namespace radical::render;

namespace {

struct Bounds {
    Vector3 center;
    Vector3 extents;
};

// The GridLayout behind `self`: a Grid's own cells, or the Grid a Tilemap belongs to.
bool geometry_of(intptr_t self, GridGeometry& g, Transform** transform = nullptr) {
    Object* o = object_from_ptr(self);
    if (!o) return false;
    if (o->class_id == ClassID::Grid) {
        auto* grid = static_cast<Grid*>(o);
        g.cell_size = grid->cell_size;
        g.cell_gap = grid->cell_gap;
        g.layout = grid->cell_layout;
        g.swizzle = grid->cell_swizzle;
    } else if (o->class_id == ClassID::Tilemap) {
        g = static_cast<Tilemap*>(o)->geometry();
    } else {
        return false;
    }
    if (transform) {
        auto* c = static_cast<Component*>(o);
        *transform = c->game_object ? c->game_object->transform() : nullptr;
    }
    return true;
}

Vector3 to_f(const Vector3Int& v) { return {float(v.x), float(v.y), float(v.z)}; }

Vector3 layout_cell_center(int32_t layout) {
    return layout == int32_t(CellLayout::Hexagon) ? Vector3{0, 0, 0} : Vector3{0.5f, 0.5f, 0};
}

Tilemap* tilemap(intptr_t self) { return object_cast<Tilemap>(self); }

}  // namespace

// --- GridLayout -------------------------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.GridLayout::get_cellSize_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              grid_layout_get_cell_size, (intptr_t self, Vector3* ret)) {
    GridGeometry g;
    if (ret) *ret = geometry_of(self, g) ? g.cell_size : Vector3{1, 1, 0};
}

RADICAL_ICALL("UnityEngine.GridLayout::get_cellGap_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              grid_layout_get_cell_gap, (intptr_t self, Vector3* ret)) {
    GridGeometry g;
    if (ret) *ret = geometry_of(self, g) ? g.cell_gap : Vector3{0, 0, 0};
}

RADICAL_ICALL("UnityEngine.GridLayout::get_cellLayout_Injected(System.IntPtr)", int32_t, grid_layout_get_cell_layout,
              (intptr_t self)) {
    GridGeometry g;
    return geometry_of(self, g) ? g.layout : 0;
}

RADICAL_ICALL("UnityEngine.GridLayout::get_cellSwizzle_Injected(System.IntPtr)", int32_t, grid_layout_get_cell_swizzle,
              (intptr_t self)) {
    GridGeometry g;
    return geometry_of(self, g) ? g.swizzle : 0;
}

RADICAL_ICALL("UnityEngine.GridLayout::CellToLocal_Injected(System.IntPtr,UnityEngine.Vector3Int&,UnityEngine.Vector3&)",
              void, grid_layout_cell_to_local, (intptr_t self, const Vector3Int* cell, Vector3* ret)) {
    GridGeometry g;
    geometry_of(self, g);
    if (ret) *ret = cell ? g.cell_to_local_interpolated(to_f(*cell)) : Vector3{0, 0, 0};
}

RADICAL_ICALL("UnityEngine.GridLayout::LocalToCell_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Vector3Int&)",
              void, grid_layout_local_to_cell, (intptr_t self, const Vector3* local, Vector3Int* ret)) {
    GridGeometry g;
    geometry_of(self, g);
    if (ret) *ret = local ? g.local_to_cell(*local) : Vector3Int{};
}

RADICAL_ICALL("UnityEngine.GridLayout::CellToLocalInterpolated_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Vector3&)",
              void, grid_layout_cell_to_local_interpolated, (intptr_t self, const Vector3* cell, Vector3* ret)) {
    GridGeometry g;
    geometry_of(self, g);
    if (ret) *ret = cell ? g.cell_to_local_interpolated(*cell) : Vector3{0, 0, 0};
}

RADICAL_ICALL("UnityEngine.GridLayout::LocalToCellInterpolated_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Vector3&)",
              void, grid_layout_local_to_cell_interpolated, (intptr_t self, const Vector3* local, Vector3* ret)) {
    GridGeometry g;
    geometry_of(self, g);
    if (ret) *ret = local ? g.local_to_cell_interpolated(*local) : Vector3{0, 0, 0};
}

RADICAL_ICALL("UnityEngine.GridLayout::CellToWorld_Injected(System.IntPtr,UnityEngine.Vector3Int&,UnityEngine.Vector3&)",
              void, grid_layout_cell_to_world, (intptr_t self, const Vector3Int* cell, Vector3* ret)) {
    GridGeometry g;
    Transform* t = nullptr;
    geometry_of(self, g, &t);
    if (!ret) return;
    const Vector3 l = cell ? g.cell_to_local_interpolated(to_f(*cell)) : Vector3{0, 0, 0};
    *ret = t ? t->transform_point(l) : l;
}

RADICAL_ICALL("UnityEngine.GridLayout::WorldToCell_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Vector3Int&)",
              void, grid_layout_world_to_cell, (intptr_t self, const Vector3* world, Vector3Int* ret)) {
    GridGeometry g;
    Transform* t = nullptr;
    geometry_of(self, g, &t);
    if (!ret) return;
    const Vector3 w = world ? *world : Vector3{0, 0, 0};
    *ret = g.local_to_cell(t ? t->inverse_transform_point(w) : w);
}

RADICAL_ICALL("UnityEngine.GridLayout::LocalToWorld_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Vector3&)",
              void, grid_layout_local_to_world, (intptr_t self, const Vector3* local, Vector3* ret)) {
    GridGeometry g;
    Transform* t = nullptr;
    geometry_of(self, g, &t);
    if (!ret) return;
    const Vector3 l = local ? *local : Vector3{0, 0, 0};
    *ret = t ? t->transform_point(l) : l;
}

RADICAL_ICALL("UnityEngine.GridLayout::WorldToLocal_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Vector3&)",
              void, grid_layout_world_to_local, (intptr_t self, const Vector3* world, Vector3* ret)) {
    GridGeometry g;
    Transform* t = nullptr;
    geometry_of(self, g, &t);
    if (!ret) return;
    const Vector3 w = world ? *world : Vector3{0, 0, 0};
    *ret = t ? t->inverse_transform_point(w) : w;
}

RADICAL_ICALL("UnityEngine.GridLayout::GetLayoutCellCenter_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              grid_layout_get_layout_cell_center, (intptr_t self, Vector3* ret)) {
    GridGeometry g;
    geometry_of(self, g);
    if (ret) *ret = layout_cell_center(g.layout);
}

RADICAL_ICALL("UnityEngine.GridLayout::GetBoundsLocal_Injected(System.IntPtr,UnityEngine.Vector3Int&,UnityEngine.Bounds&)",
              void, grid_layout_get_bounds_local, (intptr_t self, const Vector3Int* cell, Bounds* ret)) {
    GridGeometry g;
    geometry_of(self, g);
    if (!ret) return;
    const Vector3 c = cell ? to_f(*cell) : Vector3{0, 0, 0};
    const Vector3 cc = layout_cell_center(g.layout);
    ret->center = g.cell_to_local_interpolated({c.x + cc.x, c.y + cc.y, c.z + cc.z});
    ret->extents = grid_swizzle(g.swizzle, {g.cell_size.x * 0.5f, g.cell_size.y * 0.5f, g.cell_size.z * 0.5f});
}

RADICAL_ICALL("UnityEngine.GridLayout::GetBoundsLocalOriginSize_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.Bounds&)",
              void, grid_layout_get_bounds_local_origin_size,
              (intptr_t self, const Vector3* origin, const Vector3* size, Bounds* ret)) {
    GridGeometry g;
    geometry_of(self, g);
    if (!ret) return;
    const Vector3 o = origin ? *origin : Vector3{0, 0, 0};
    const Vector3 s = size ? *size : Vector3{0, 0, 0};
    const Vector3 a = g.cell_to_local_interpolated(o);
    const Vector3 b = g.cell_to_local_interpolated({o.x + s.x, o.y + s.y, o.z + s.z});
    ret->center = {(a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f, (a.z + b.z) * 0.5f};
    ret->extents = {std::fabs(b.x - a.x) * 0.5f, std::fabs(b.y - a.y) * 0.5f, std::fabs(b.z - a.z) * 0.5f};
}

// --- Grid -------------------------------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Grid::get_cellSize_Injected(System.IntPtr,UnityEngine.Vector3&)", void, grid_get_cell_size,
              (intptr_t self, Vector3* ret)) {
    auto* g = object_cast<Grid>(self);
    if (ret) *ret = g ? g->cell_size : Vector3{1, 1, 0};
}

RADICAL_ICALL("UnityEngine.Grid::set_cellSize_Injected(System.IntPtr,UnityEngine.Vector3&)", void, grid_set_cell_size,
              (intptr_t self, const Vector3* v)) {
    if (auto* g = object_cast<Grid>(self); g && v) g->cell_size = *v;
}

RADICAL_ICALL("UnityEngine.Grid::get_cellGap_Injected(System.IntPtr,UnityEngine.Vector3&)", void, grid_get_cell_gap,
              (intptr_t self, Vector3* ret)) {
    auto* g = object_cast<Grid>(self);
    if (ret) *ret = g ? g->cell_gap : Vector3{0, 0, 0};
}

RADICAL_ICALL("UnityEngine.Grid::set_cellGap_Injected(System.IntPtr,UnityEngine.Vector3&)", void, grid_set_cell_gap,
              (intptr_t self, const Vector3* v)) {
    if (auto* g = object_cast<Grid>(self); g && v) g->cell_gap = *v;
}

RADICAL_ICALL("UnityEngine.Grid::get_cellLayout_Injected(System.IntPtr)", int32_t, grid_get_cell_layout, (intptr_t self)) {
    auto* g = object_cast<Grid>(self);
    return g ? g->cell_layout : 0;
}

RADICAL_ICALL("UnityEngine.Grid::set_cellLayout_Injected(System.IntPtr,UnityEngine.GridLayout/CellLayout)", void,
              grid_set_cell_layout, (intptr_t self, int32_t v)) {
    if (auto* g = object_cast<Grid>(self)) g->cell_layout = v;
}

RADICAL_ICALL("UnityEngine.Grid::get_cellSwizzle_Injected(System.IntPtr)", int32_t, grid_get_cell_swizzle, (intptr_t self)) {
    auto* g = object_cast<Grid>(self);
    return g ? g->cell_swizzle : 0;
}

RADICAL_ICALL("UnityEngine.Grid::set_cellSwizzle_Injected(System.IntPtr,UnityEngine.GridLayout/CellSwizzle)", void,
              grid_set_cell_swizzle, (intptr_t self, int32_t v)) {
    if (auto* g = object_cast<Grid>(self)) g->cell_swizzle = v;
}

RADICAL_ICALL("UnityEngine.Grid::get_inverseCellStride_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              grid_get_inverse_cell_stride, (intptr_t self, Vector3* ret)) {
    auto* g = object_cast<Grid>(self);
    if (!ret) return;
    const Vector3 s = g ? Vector3{g->cell_size.x + g->cell_gap.x, g->cell_size.y + g->cell_gap.y,
                                  g->cell_size.z + g->cell_gap.z}
                        : Vector3{1, 1, 0};
    *ret = {s.x != 0 ? 1 / s.x : 0, s.y != 0 ? 1 / s.y : 0, s.z != 0 ? 1 / s.z : 0};
}

RADICAL_ICALL("UnityEngine.Grid::Swizzle_Injected(UnityEngine.GridLayout/CellSwizzle,UnityEngine.Vector3&,UnityEngine.Vector3&)",
              void, grid_swizzle_icall, (int32_t swizzle, const Vector3* v, Vector3* ret)) {
    if (ret) *ret = v ? grid_swizzle(swizzle, *v) : Vector3{0, 0, 0};
}

RADICAL_ICALL("UnityEngine.Grid::InverseSwizzle_Injected(UnityEngine.GridLayout/CellSwizzle,UnityEngine.Vector3&,UnityEngine.Vector3&)",
              void, grid_inverse_swizzle_icall, (int32_t swizzle, const Vector3* v, Vector3* ret)) {
    if (ret) *ret = v ? grid_inverse_swizzle(swizzle, *v) : Vector3{0, 0, 0};
}

// --- Tilemap ----------------------------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::get_layoutGrid_Injected(System.IntPtr)", intptr_t, tilemap_get_layout_grid,
              (intptr_t self)) {
    Tilemap* tm = tilemap(self);
    return managed::return_object(tm ? tm->layout_grid() : nullptr);
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::get_localBounds_Injected(System.IntPtr,UnityEngine.Bounds&)", void,
              tilemap_get_local_bounds, (intptr_t self, Bounds* ret)) {
    Tilemap* tm = tilemap(self);
    if (!ret) return;
    *ret = {{0, 0, 0}, {0, 0, 0}};
    if (tm) tm->local_bounds(ret->center, ret->extents);
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::get_localFrameBounds_Injected(System.IntPtr,UnityEngine.Bounds&)", void,
              tilemap_get_local_frame_bounds, (intptr_t self, Bounds* ret)) {
    Tilemap* tm = tilemap(self);
    if (!ret) return;
    *ret = {{0, 0, 0}, {0, 0, 0}};
    if (tm) tm->local_bounds(ret->center, ret->extents);
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::get_animationFrameRate_Injected(System.IntPtr)", float,
              tilemap_get_animation_frame_rate, (intptr_t self)) {
    Tilemap* tm = tilemap(self);
    return tm ? tm->animation_frame_rate : 1.0f;
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::set_animationFrameRate_Injected(System.IntPtr,System.Single)", void,
              tilemap_set_animation_frame_rate, (intptr_t self, float v)) {
    if (Tilemap* tm = tilemap(self)) tm->animation_frame_rate = v;
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::get_color_Injected(System.IntPtr,UnityEngine.Color&)", void,
              tilemap_get_color, (intptr_t self, Color* ret)) {
    Tilemap* tm = tilemap(self);
    if (ret) *ret = tm ? tm->color : Color{1, 1, 1, 1};
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::set_color_Injected(System.IntPtr,UnityEngine.Color&)", void,
              tilemap_set_color, (intptr_t self, const Color* v)) {
    Tilemap* tm = tilemap(self);
    if (!tm || !v) return;
    tm->color = *v;
    tm->touch();
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::get_origin_Injected(System.IntPtr,UnityEngine.Vector3Int&)", void,
              tilemap_get_origin, (intptr_t self, Vector3Int* ret)) {
    Tilemap* tm = tilemap(self);
    if (ret) *ret = tm ? tm->origin : Vector3Int{};
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::set_origin_Injected(System.IntPtr,UnityEngine.Vector3Int&)", void,
              tilemap_set_origin, (intptr_t self, const Vector3Int* v)) {
    if (Tilemap* tm = tilemap(self); tm && v) tm->origin = *v;
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::get_size_Injected(System.IntPtr,UnityEngine.Vector3Int&)", void,
              tilemap_get_size, (intptr_t self, Vector3Int* ret)) {
    Tilemap* tm = tilemap(self);
    if (ret) *ret = tm ? tm->size : Vector3Int{};
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::set_size_Injected(System.IntPtr,UnityEngine.Vector3Int&)", void,
              tilemap_set_size, (intptr_t self, const Vector3Int* v)) {
    if (Tilemap* tm = tilemap(self); tm && v) tm->size = *v;
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::get_tileAnchor_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              tilemap_get_tile_anchor, (intptr_t self, Vector3* ret)) {
    Tilemap* tm = tilemap(self);
    if (ret) *ret = tm ? tm->tile_anchor : Vector3{0.5f, 0.5f, 0};
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::set_tileAnchor_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              tilemap_set_tile_anchor, (intptr_t self, const Vector3* v)) {
    Tilemap* tm = tilemap(self);
    if (!tm || !v) return;
    tm->tile_anchor = *v;
    tm->touch();
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::get_orientation_Injected(System.IntPtr)", int32_t, tilemap_get_orientation,
              (intptr_t self)) {
    Tilemap* tm = tilemap(self);
    return tm ? tm->orientation : 0;
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::get_orientationMatrix_Injected(System.IntPtr,UnityEngine.Matrix4x4&)", void,
              tilemap_get_orientation_matrix, (intptr_t self, Matrix4* ret)) {
    Tilemap* tm = tilemap(self);
    if (ret) *ret = tm ? tm->orientation_matrix : Matrix4::identity();
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::set_orientationMatrix_Injected(System.IntPtr,UnityEngine.Matrix4x4&)", void,
              tilemap_set_orientation_matrix, (intptr_t self, const Matrix4* v)) {
    Tilemap* tm = tilemap(self);
    if (!tm || !v) return;
    tm->orientation_matrix = *v;
    tm->orientation = 6;  // Custom
    tm->touch();
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::GetTileAsset_Injected(System.IntPtr,UnityEngine.Vector3Int&)", intptr_t,
              tilemap_get_tile_asset, (intptr_t self, const Vector3Int* pos)) {
    Tilemap* tm = tilemap(self);
    const Tilemap::Tile* t = (tm && pos) ? tm->find(*pos) : nullptr;
    Object* a = (t && t->asset < tm->assets.size()) ? tm->assets[t->asset] : nullptr;
    return managed::return_object(a && !a->is_destroyed() ? a : nullptr);
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::SetTileAsset_Injected(System.IntPtr,UnityEngine.Vector3Int&,System.IntPtr)",
              void, tilemap_set_tile_asset, (intptr_t self, const Vector3Int* pos, intptr_t tile)) {
    Tilemap* tm = tilemap(self);
    if (!tm || !pos) return;
    Object* asset = object_from_ptr(tile);
    if (!asset) {
        tm->remove(*pos);
        return;
    }
    static bool warned = false;
    if (!warned) {
        warned = true;
        RLOG("tilemap", "SetTile with a TileBase records the asset only (its GetTileData isn't run yet)");
    }
    Tilemap::Tile& t = tm->cell(*pos);
    uint32_t i = 0;
    while (i < tm->assets.size() && tm->assets[i] != asset) i++;
    if (i == tm->assets.size()) tm->assets.push_back(asset);
    t.asset = i;
    tm->touch();
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::RefreshTile_Injected(System.IntPtr,UnityEngine.Vector3Int&)", void,
              tilemap_refresh_tile, (intptr_t self, const Vector3Int*)) {
    if (Tilemap* tm = tilemap(self)) tm->touch();
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::RefreshAllTiles_Injected(System.IntPtr)", void, tilemap_refresh_all_tiles,
              (intptr_t self)) {
    if (Tilemap* tm = tilemap(self)) tm->touch();
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::ClearAllTiles_Injected(System.IntPtr)", void, tilemap_clear_all_tiles,
              (intptr_t self)) {
    if (Tilemap* tm = tilemap(self)) tm->clear();
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::CompressTilemapBounds_Injected(System.IntPtr,System.Boolean)", void,
              tilemap_compress_bounds, (intptr_t self, bool)) {
    if (Tilemap* tm = tilemap(self)) tm->compress_bounds();
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::ResizeBounds_Injected(System.IntPtr)", void, tilemap_resize_bounds,
              (intptr_t self)) {
    Tilemap* tm = tilemap(self);
    if (!tm || tm->tiles.empty()) return;
    // Grows origin/size to hold every cell (Unity's ResizeBounds never shrinks).
    Vector3Int lo = tm->origin;
    Vector3Int hi{tm->origin.x + tm->size.x - 1, tm->origin.y + tm->size.y - 1, tm->origin.z + tm->size.z - 1};
    for (const Tilemap::Tile& t : tm->tiles) {
        lo = {std::min(lo.x, t.pos.x), std::min(lo.y, t.pos.y), std::min(lo.z, t.pos.z)};
        hi = {std::max(hi.x, t.pos.x), std::max(hi.y, t.pos.y), std::max(hi.z, t.pos.z)};
    }
    tm->origin = lo;
    tm->size = {hi.x - lo.x + 1, hi.y - lo.y + 1, hi.z - lo.z + 1};
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::GetSprite_Injected(System.IntPtr,UnityEngine.Vector3Int&)", intptr_t,
              tilemap_get_sprite, (intptr_t self, const Vector3Int* pos)) {
    Tilemap* tm = tilemap(self);
    const Tilemap::Tile* t = (tm && pos) ? tm->find(*pos) : nullptr;
    Sprite* sp = (t && t->sprite < tm->sprites.size()) ? tm->sprites[t->sprite] : nullptr;
    return managed::return_object(sp && !sp->is_destroyed() ? sp : nullptr);
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::GetTransformMatrix_Injected(System.IntPtr,UnityEngine.Vector3Int&,UnityEngine.Matrix4x4&)",
              void, tilemap_get_transform_matrix, (intptr_t self, const Vector3Int* pos, Matrix4* ret)) {
    Tilemap* tm = tilemap(self);
    const Tilemap::Tile* t = (tm && pos) ? tm->find(*pos) : nullptr;
    if (ret) *ret = (t && t->matrix < tm->matrices.size()) ? tm->matrices[t->matrix] : Matrix4::identity();
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::SetTransformMatrix_Injected(System.IntPtr,UnityEngine.Vector3Int&,UnityEngine.Matrix4x4&)",
              void, tilemap_set_transform_matrix, (intptr_t self, const Vector3Int* pos, const Matrix4* m)) {
    Tilemap* tm = tilemap(self);
    Tilemap::Tile* t = (tm && pos && m) ? tm->find(*pos) : nullptr;
    if (!t || (t->flags & 2u)) return;  // LockTransform
    t->matrix = tm->add_matrix(*m);
    tm->touch();
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::GetColor_Injected(System.IntPtr,UnityEngine.Vector3Int&,UnityEngine.Color&)",
              void, tilemap_get_cell_color, (intptr_t self, const Vector3Int* pos, Color* ret)) {
    Tilemap* tm = tilemap(self);
    const Tilemap::Tile* t = (tm && pos) ? tm->find(*pos) : nullptr;
    if (ret) *ret = (t && t->color < tm->colors.size()) ? tm->colors[t->color] : Color{1, 1, 1, 1};
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::SetColor_Injected(System.IntPtr,UnityEngine.Vector3Int&,UnityEngine.Color&)",
              void, tilemap_set_cell_color, (intptr_t self, const Vector3Int* pos, const Color* c)) {
    Tilemap* tm = tilemap(self);
    Tilemap::Tile* t = (tm && pos && c) ? tm->find(*pos) : nullptr;
    if (!t || (t->flags & 1u)) return;  // LockColor
    t->color = tm->add_color(*c);
    tm->touch();
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::GetTileFlags_Injected(System.IntPtr,UnityEngine.Vector3Int&)", int32_t,
              tilemap_get_tile_flags, (intptr_t self, const Vector3Int* pos)) {
    Tilemap* tm = tilemap(self);
    const Tilemap::Tile* t = (tm && pos) ? tm->find(*pos) : nullptr;
    return t ? int32_t(t->flags & 0x0fffffffu) : 0;
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::SetTileFlags_Injected(System.IntPtr,UnityEngine.Vector3Int&,UnityEngine.Tilemaps.TileFlags)",
              void, tilemap_set_tile_flags, (intptr_t self, const Vector3Int* pos, int32_t flags)) {
    Tilemap* tm = tilemap(self);
    if (Tilemap::Tile* t = (tm && pos) ? tm->find(*pos) : nullptr)
        t->flags = (t->flags & 0xf0000000u) | (uint32_t(flags) & 0x0fffffffu);
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::AddTileFlags_Injected(System.IntPtr,UnityEngine.Vector3Int&,UnityEngine.Tilemaps.TileFlags)",
              void, tilemap_add_tile_flags, (intptr_t self, const Vector3Int* pos, int32_t flags)) {
    Tilemap* tm = tilemap(self);
    if (Tilemap::Tile* t = (tm && pos) ? tm->find(*pos) : nullptr) t->flags |= uint32_t(flags) & 0x0fffffffu;
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::RemoveTileFlags_Injected(System.IntPtr,UnityEngine.Vector3Int&,UnityEngine.Tilemaps.TileFlags)",
              void, tilemap_remove_tile_flags, (intptr_t self, const Vector3Int* pos, int32_t flags)) {
    Tilemap* tm = tilemap(self);
    if (Tilemap::Tile* t = (tm && pos) ? tm->find(*pos) : nullptr) t->flags &= ~(uint32_t(flags) & 0x0fffffffu);
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::GetAnimationFrameCount_Injected(System.IntPtr,UnityEngine.Vector3Int&)",
              int32_t, tilemap_get_animation_frame_count, (intptr_t self, const Vector3Int* pos)) {
    Tilemap* tm = tilemap(self);
    const Tilemap::Tile* t = (tm && pos) ? tm->find(*pos) : nullptr;
    return (t && t->anim < tm->anims.size()) ? int32_t(tm->anims[t->anim].sprites.size()) : 0;
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::GetAnimationFrame_Injected(System.IntPtr,UnityEngine.Vector3Int&)", int32_t,
              tilemap_get_animation_frame, (intptr_t self, const Vector3Int* pos)) {
    Tilemap* tm = tilemap(self);
    const Tilemap::Tile* t = (tm && pos) ? tm->find(*pos) : nullptr;
    return t ? std::max(0, tm->current_frame(*t)) : 0;
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::SetAnimationFrame_Injected(System.IntPtr,UnityEngine.Vector3Int&,System.Int32)",
              void, tilemap_set_animation_frame, (intptr_t self, const Vector3Int* pos, int32_t frame)) {
    Tilemap* tm = tilemap(self);
    if (Tilemap::Tile* t = (tm && pos) ? tm->find(*pos) : nullptr) t->anim_frame_override = std::max(0, frame);
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::GetTileAnimationFlags_Injected(System.IntPtr,UnityEngine.Vector3Int&)",
              int32_t, tilemap_get_tile_animation_flags, (intptr_t self, const Vector3Int* pos)) {
    Tilemap* tm = tilemap(self);
    const Tilemap::Tile* t = (tm && pos) ? tm->find(*pos) : nullptr;
    return (t && t->anim < tm->anims.size()) ? int32_t(tm->anims[t->anim].flags) : 0;
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::GetUsedTilesCount_Injected(System.IntPtr)", int32_t,
              tilemap_get_used_tiles_count, (intptr_t self)) {
    Tilemap* tm = tilemap(self);
    if (!tm) return 0;
    std::vector<bool> used(tm->assets.size(), false);
    int32_t n = 0;
    for (const Tilemap::Tile& t : tm->tiles)
        if (t.asset < used.size() && !used[t.asset] && tm->assets[t.asset]) used[t.asset] = true, n++;
    return n;
}

RADICAL_ICALL("UnityEngine.Tilemaps.Tilemap::GetUsedSpritesCount_Injected(System.IntPtr)", int32_t,
              tilemap_get_used_sprites_count, (intptr_t self)) {
    Tilemap* tm = tilemap(self);
    if (!tm) return 0;
    std::vector<bool> used(tm->sprites.size(), false);
    int32_t n = 0;
    for (const Tilemap::Tile& t : tm->tiles)
        if (t.sprite < used.size() && !used[t.sprite] && tm->sprites[t.sprite]) used[t.sprite] = true, n++;
    return n;
}

// --- TilemapRenderer --------------------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Tilemaps.TilemapRenderer::get_chunkSize_Injected(System.IntPtr,UnityEngine.Vector3Int&)", void,
              tilemap_renderer_get_chunk_size, (intptr_t self, Vector3Int* ret)) {
    auto* r = object_cast<TilemapRenderer>(self);
    if (ret) *ret = r ? r->chunk_size : Vector3Int{32, 32, 32};
}

RADICAL_ICALL("UnityEngine.Tilemaps.TilemapRenderer::set_chunkSize_Injected(System.IntPtr,UnityEngine.Vector3Int&)", void,
              tilemap_renderer_set_chunk_size, (intptr_t self, const Vector3Int* v)) {
    if (auto* r = object_cast<TilemapRenderer>(self); r && v) r->chunk_size = *v;
}

RADICAL_ICALL("UnityEngine.Tilemaps.TilemapRenderer::get_chunkCullingBounds_Injected(System.IntPtr,UnityEngine.Vector3&)",
              void, tilemap_renderer_get_chunk_culling_bounds, (intptr_t self, Vector3* ret)) {
    auto* r = object_cast<TilemapRenderer>(self);
    if (ret) *ret = r ? r->chunk_culling_bounds : Vector3{0, 0, 0};
}

RADICAL_ICALL("UnityEngine.Tilemaps.TilemapRenderer::set_chunkCullingBounds_Injected(System.IntPtr,UnityEngine.Vector3&)",
              void, tilemap_renderer_set_chunk_culling_bounds, (intptr_t self, const Vector3* v)) {
    if (auto* r = object_cast<TilemapRenderer>(self); r && v) r->chunk_culling_bounds = *v;
}

RADICAL_ICALL("UnityEngine.Tilemaps.TilemapRenderer::get_maxChunkCount_Injected(System.IntPtr)", int32_t,
              tilemap_renderer_get_max_chunk_count, (intptr_t self)) {
    auto* r = object_cast<TilemapRenderer>(self);
    return r ? r->max_chunk_count : 16;
}

RADICAL_ICALL("UnityEngine.Tilemaps.TilemapRenderer::set_maxChunkCount_Injected(System.IntPtr,System.Int32)", void,
              tilemap_renderer_set_max_chunk_count, (intptr_t self, int32_t v)) {
    if (auto* r = object_cast<TilemapRenderer>(self)) r->max_chunk_count = v;
}

RADICAL_ICALL("UnityEngine.Tilemaps.TilemapRenderer::get_maxFrameAge_Injected(System.IntPtr)", int32_t,
              tilemap_renderer_get_max_frame_age, (intptr_t self)) {
    auto* r = object_cast<TilemapRenderer>(self);
    return r ? r->max_frame_age : 16;
}

RADICAL_ICALL("UnityEngine.Tilemaps.TilemapRenderer::set_maxFrameAge_Injected(System.IntPtr,System.Int32)", void,
              tilemap_renderer_set_max_frame_age, (intptr_t self, int32_t v)) {
    if (auto* r = object_cast<TilemapRenderer>(self)) r->max_frame_age = v;
}

RADICAL_ICALL("UnityEngine.Tilemaps.TilemapRenderer::get_sortOrder_Injected(System.IntPtr)", int32_t,
              tilemap_renderer_get_sort_order, (intptr_t self)) {
    auto* r = object_cast<TilemapRenderer>(self);
    return r ? r->sort_order : 0;
}

RADICAL_ICALL("UnityEngine.Tilemaps.TilemapRenderer::set_sortOrder_Injected(System.IntPtr,UnityEngine.Tilemaps.TilemapRenderer/SortOrder)",
              void, tilemap_renderer_set_sort_order, (intptr_t self, int32_t v)) {
    if (auto* r = object_cast<TilemapRenderer>(self)) r->sort_order = v;
}

RADICAL_ICALL("UnityEngine.Tilemaps.TilemapRenderer::get_mode_Injected(System.IntPtr)", int32_t, tilemap_renderer_get_mode,
              (intptr_t self)) {
    auto* r = object_cast<TilemapRenderer>(self);
    return r ? r->mode : 0;
}

RADICAL_ICALL("UnityEngine.Tilemaps.TilemapRenderer::set_mode_Injected(System.IntPtr,UnityEngine.Tilemaps.TilemapRenderer/Mode)",
              void, tilemap_renderer_set_mode, (intptr_t self, int32_t v)) {
    if (auto* r = object_cast<TilemapRenderer>(self)) r->mode = v;
}

RADICAL_ICALL("UnityEngine.Tilemaps.TilemapRenderer::get_detectChunkCullingBounds_Injected(System.IntPtr)", int32_t,
              tilemap_renderer_get_detect_chunk_culling_bounds, (intptr_t self)) {
    auto* r = object_cast<TilemapRenderer>(self);
    return r ? r->detect_chunk_culling_bounds : 0;
}

RADICAL_ICALL("UnityEngine.Tilemaps.TilemapRenderer::set_detectChunkCullingBounds_Injected(System.IntPtr,UnityEngine.Tilemaps.TilemapRenderer/DetectChunkCullingBounds)",
              void, tilemap_renderer_set_detect_chunk_culling_bounds, (intptr_t self, int32_t v)) {
    if (auto* r = object_cast<TilemapRenderer>(self)) r->detect_chunk_culling_bounds = v;
}

RADICAL_ICALL("UnityEngine.Tilemaps.TilemapRenderer::get_maskInteraction_Injected(System.IntPtr)", int32_t,
              tilemap_renderer_get_mask_interaction, (intptr_t self)) {
    auto* r = object_cast<TilemapRenderer>(self);
    return r ? r->mask_interaction : 0;
}

RADICAL_ICALL("UnityEngine.Tilemaps.TilemapRenderer::set_maskInteraction_Injected(System.IntPtr,UnityEngine.SpriteMaskInteraction)",
              void, tilemap_renderer_set_mask_interaction, (intptr_t self, int32_t v)) {
    if (auto* r = object_cast<TilemapRenderer>(self)) r->mask_interaction = v;
}
