#include "render/sprite.h"
#include "render/line.h"

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <climits>
#include <cmath>
#include <limits>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <tuple>
#include <unordered_map>

#include "assets/assets.h"
#include "assets/settings.h"
#include "core/env_switch.h"
#include "core/log.h"
#include "core/profile.h"
#include "core/unity_math.h"
#include "particles/particles.h"
#include "player/active.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/camera_blits.h"
#include "render/draw_log.h"
#include "render/instancing.h"
#include "render/lighting.h"
#include "render/material.h"
#include "render/renderer.h"
#include "render/renderer_internal.h"
#include "render/skinning.h"
#include "render/tilemap.h"
#include "render/ui.h"
#include "render/visibility.h"
#include "render/scene_internal.h"
#include "serialize/asset_db.h"
#include "serialize/classes.h"
#include "core/mutex.h"

namespace radical::render {

using namespace detail;

namespace {

size_t vertex_format_bytes(uint8_t fmt) {
    switch (fmt) {
        case 0: return 4;  // Float32
        case 1: return 2;  // Float16
        case 2: case 3: case 6: case 7: return 1;
        case 4: case 5: case 8: case 9: return 2;
        case 10: case 11: return 4;
        default: return 4;
    }
}

float read_vcomp(uint8_t fmt, const uint8_t* p) {
    switch (fmt) {
        case 0: { float v; std::memcpy(&v, p, 4); return v; }
        case 1: { uint16_t v; std::memcpy(&v, p, 2); return unity_math::half_to_float(v); }
        case 2: return float(p[0]) / 255.0f;
        case 3: return std::max(float(int8_t(p[0])) / 127.0f, -1.0f);
        case 4: { uint16_t v; std::memcpy(&v, p, 2); return float(v) / 65535.0f; }
        case 5: { int16_t v; std::memcpy(&v, p, 2); return std::max(float(v) / 32767.0f, -1.0f); }
        default: return 0.0f;
    }
}

namespace ser = serialize;
namespace u = serialize::unity;

// All upload paths fill every field. Skip value-initializing the scratch vector on every resize.
struct SpritePosUv {
    SpritePosUv() noexcept {}
    Vector3 pos;
    Vector2 uv;
};
static_assert(sizeof(SpritePosUv) == 20, "SpritePosUv must be tightly packed");

// Unity keeps SpriteRenderer.color as floats but sends normalized bytes to
// the shader. Half-byte values round up, including alpha before blending.
Color sprite_vertex_color(const Color& c) {
    auto channel = [](float v) { return std::round(std::clamp(v, 0.0f, 1.0f) * 255.0f) / 255.0f; };
    return {channel(c.r), channel(c.g), channel(c.b), channel(c.a)};
}

struct SpriteBatchVert {
    SpriteBatchVert() noexcept {}
    Vector3 pos;
    Vector2 uv;
    Color col;
};
static_assert(sizeof(SpriteBatchVert) == 36, "SpriteBatchVert must be tightly packed");

}  // namespace

// --- Sprite ---------------------------------------------------------------------------------

void Sprite::release_gpu_geometry() const {
    if (gpu_geo_.vb.valid()) {
        geometry::release(gfx::BufferKind::Vertex, gpu_geo_.vb, gpu_geo_.vb_bytes);
        gpu_geo_.vb = {};
    }
    if (gpu_geo_.ib.valid()) {
        geometry::release(gfx::BufferKind::Index, gpu_geo_.ib, gpu_geo_.ib_bytes);
        gpu_geo_.ib = {};
    }
    gpu_geo_.vb_bytes = 0;
    gpu_geo_.ib_bytes = 0;
    gpu_geo_.dev = nullptr;
    gpu_geo_.attempted = false;
    gpu_geo_.finite_state = 0;
    gpu_geo_.finite_count = 0;
    if (++gpu_geo_.geo_ver == 0) gpu_geo_.geo_ver = 1;
}

bool Sprite::ensure_gpu_geometry(gfx::Buffer*& vb_out, uint32_t& vb_off, gfx::Buffer*& ib_out, uint32_t& ib_off) const {
    gfx::Device* dev = device();
    if (!dev) return false;
    if (gpu_geo_.dev && gpu_geo_.dev != dev) release_gpu_geometry();
    if (gpu_geo_.vb.valid() && gpu_geo_.ib.valid()) {
        vb_out = geometry::buffer(gfx::BufferKind::Vertex, gpu_geo_.vb);
        ib_out = geometry::buffer(gfx::BufferKind::Index, gpu_geo_.ib);
        if (vb_out && ib_out) {
            vb_off = gpu_geo_.vb.offset;
            ib_off = gpu_geo_.ib.offset;
            return true;
        }
        release_gpu_geometry();
    }
    if (gpu_geo_.attempted) return false;
    const MeshView dm = draw_mesh();
    const size_t vcount = dm.vertex_count;
    const size_t icount = dm.index_count;
    if (vcount == 0 || icount == 0 || (!simplified_quad && uvs.size() < vcount)) return false;

    gpu_geo_.dev = dev;
    gpu_geo_.attempted = true;

    constexpr size_t kStackVerts = 64;
    SpritePosUv stack_v[kStackVerts];
    static std::vector<SpritePosUv> heap_v;
    SpritePosUv* dst = stack_v;
    if (vcount > kStackVerts) {
        heap_v.resize(vcount);
        dst = heap_v.data();
    }
    for (size_t i = 0; i < vcount; ++i) {
        dst[i].pos = dm.positions[i];
        dst[i].uv = dm.uvs[i];
    }

    const size_t vb_bytes = vcount * sizeof(SpritePosUv);
    const size_t ib_bytes = icount * sizeof(uint16_t);
    geometry::Span vb_span, ib_span;
    if (!geometry::alloc(gfx::BufferKind::Vertex, dst, vb_bytes, vb_span)) return false;
    if (!geometry::alloc(gfx::BufferKind::Index, dm.indices, ib_bytes, ib_span)) {
        geometry::release(gfx::BufferKind::Vertex, vb_span, vb_bytes);
        return false;
    }
    gpu_geo_.vb = vb_span;
    gpu_geo_.ib = ib_span;
    gpu_geo_.vb_bytes = uint32_t(vb_bytes);
    gpu_geo_.ib_bytes = uint32_t(ib_bytes);
    vb_out = geometry::buffer(gfx::BufferKind::Vertex, vb_span.page);
    ib_out = geometry::buffer(gfx::BufferKind::Index, ib_span.page);
    vb_off = vb_span.offset;
    ib_off = ib_span.offset;
    return vb_out && ib_out;
}

void Sprite::on_retire() {
    release_gpu_geometry();
    simplified_quad.reset();
    forget_sprite_in_renderers(this);
    std::vector<Vector3>().swap(positions);
    std::vector<Vector2>().swap(uvs);
    std::vector<uint16_t>().swap(indices);
    std::vector<std::vector<Vector2>>().swap(physics_shapes);
}

Sprite::~Sprite() {
    begin_destroy();
    release_gpu_geometry();
    if (!retired_) forget_sprite_in_renderers(this);
}

Vector4 Sprite::outer_uvs() const {
    float tw = (texture && !texture->is_destroyed() && texture->width > 0) ? float(texture->width) : 0.0f;
    float th = (texture && !texture->is_destroyed() && texture->height > 0) ? float(texture->height) : 0.0f;
    if (tw <= 0.0f || th <= 0.0f) return {0, 0, 1, 1};
    const Rect& r = (texture_rect.width > 0.0f && texture_rect.height > 0.0f) ? texture_rect : rect;
    return {r.x / tw, r.y / th, (r.x + r.width) / tw, (r.y + r.height) / th};
}

Vector4 Sprite::padding() const {
    if (texture_rect.width <= 0.0f || texture_rect.height <= 0.0f) return {0, 0, 0, 0};
    float left = std::max(0.0f, texture_rect_offset.x);
    float bottom = std::max(0.0f, texture_rect_offset.y);
    float right = std::max(0.0f, rect.width - texture_rect_offset.x - texture_rect.width);
    float top = std::max(0.0f, rect.height - texture_rect_offset.y - texture_rect.height);
    return {left, bottom, right, top};
}

Vector4 Sprite::inner_uvs() const {
    float tw = (texture && !texture->is_destroyed() && texture->width > 0) ? float(texture->width) : 0.0f;
    float th = (texture && !texture->is_destroyed() && texture->height > 0) ? float(texture->height) : 0.0f;
    if (tw <= 0.0f || th <= 0.0f) return {0, 0, 1, 1};
    const Rect& r = (texture_rect.width > 0.0f && texture_rect.height > 0.0f) ? texture_rect : rect;
    Vector4 pad = padding();
    float bl = std::max(0.0f, border.x - pad.x);
    float bb = std::max(0.0f, border.y - pad.y);
    float br = std::max(0.0f, border.z - pad.z);
    float bt = std::max(0.0f, border.w - pad.w);
    return {(r.x + bl) / tw, (r.y + bb) / th, (r.x + r.width - br) / tw, (r.y + r.height - bt) / th};
}

namespace detail {
std::atomic<uint64_t> g_sprite_bounds_epoch{1};
std::atomic<uint64_t> g_sprite_quiet_slab_gen{1};
std::atomic<uint64_t> g_mesh_quiet_slab_gen{1};
}  // namespace detail

Vector2 Sprite::uv_from_local(float px, float py, float tw, float th) const {
    if (!(tw > 0.0f) || !(th > 0.0f)) return {0.0f, 0.0f};
    const int32_t pack_rot = packing_rotation();
    const bool has_tr = texture_rect.width > 0.0f && texture_rect.height > 0.0f &&
                        std::isfinite(texture_rect.x) && std::isfinite(texture_rect.y) &&
                        std::isfinite(texture_rect.width) && std::isfinite(texture_rect.height);
    if (has_tr) {
        const float u0 = px * uv_transform.x + uv_transform.y;
        const float v0 = py * uv_transform.z + uv_transform.w;
        float u = u0;
        float v = v0;
        if (pack_rot == 1) {
            u = 2.0f * texture_rect.x + texture_rect.width - u0;
        } else if (pack_rot == 2) {
            v = 2.0f * texture_rect.y + texture_rect.height - v0;
        } else if (pack_rot == 3) {
            u = 2.0f * texture_rect.x + texture_rect.width - u0;
            v = 2.0f * texture_rect.y + texture_rect.height - v0;
        } else if (pack_rot == 4) {
            u = texture_rect.x + (v0 - texture_rect.y);
            v = texture_rect.y + texture_rect.height - (u0 - texture_rect.x);
        }
        return {u / tw, v / th};
    }
    // Fallback when texture_rect is unset: transform around local origin before uv_transform.
    float ux = px, uy = py;
    if (pack_rot == 1) ux = -px;
    else if (pack_rot == 2) uy = -py;
    else if (pack_rot == 3) { ux = -px; uy = -py; }
    else if (pack_rot == 4) { ux = py; uy = -px; }
    return {(ux * uv_transform.x + uv_transform.y) / tw,
            (uy * uv_transform.z + uv_transform.w) / th};
}

void Sprite::build_fallback_quad() {
    release_gpu_geometry();
    simplified_quad.reset();
    positions.clear();
    uvs.clear();
    indices.clear();
    float ppu = pixels_per_unit > 0.0f ? pixels_per_unit : 100.0f;
    float w = rect.width / ppu;
    float h = rect.height / ppu;
    if (w <= 0.0f || h <= 0.0f) {
        bounds_center = bounds_extents = {0, 0, 0};
        if (++bounds_ver == 0) bounds_ver = 1;
        g_sprite_bounds_epoch.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    float x0 = -pivot_norm.x * w;
    float y0 = -pivot_norm.y * h;
    float x1 = x0 + w;
    float y1 = y0 + h;
    Vector4 uv = outer_uvs();
    positions = {
        {x0, y0, 0},
        {x0, y1, 0},
        {x1, y1, 0},
        {x1, y0, 0},
    };
    const int32_t pack_rot = packing_rotation();
    if (pack_rot == 1) {
        uvs = {{uv.z, uv.y}, {uv.z, uv.w}, {uv.x, uv.w}, {uv.x, uv.y}};
    } else if (pack_rot == 2) {
        uvs = {{uv.x, uv.w}, {uv.x, uv.y}, {uv.z, uv.y}, {uv.z, uv.w}};
    } else if (pack_rot == 3) {
        uvs = {{uv.z, uv.w}, {uv.z, uv.y}, {uv.x, uv.y}, {uv.x, uv.w}};
    } else if (pack_rot == 4) {
        uvs = {{uv.x, uv.w}, {uv.z, uv.w}, {uv.z, uv.y}, {uv.x, uv.y}};
    } else {
        uvs = {{uv.x, uv.y}, {uv.x, uv.w}, {uv.z, uv.w}, {uv.z, uv.y}};
    }
    indices = {0, 1, 2, 0, 2, 3};
    recompute_bounds();
}

bool Sprite::override_geometry(const Vector2* verts, size_t vcount, const uint16_t* tris, size_t icount) {
    if (!verts || !tris || vcount == 0 || vcount > 65536u || icount == 0 || (icount % 3u) != 0)
        return false;
    if (!std::isfinite(rect.x) || !std::isfinite(rect.y) ||
        !std::isfinite(rect.width) || !std::isfinite(rect.height) ||
        !(rect.width > 0.0f) || !(rect.height > 0.0f))
        return false;
    for (size_t i = 0; i < vcount; ++i) {
        if (!std::isfinite(verts[i].x) || !std::isfinite(verts[i].y)) return false;
    }
    for (size_t i = 0; i < icount; ++i) {
        if (tris[i] >= vcount) return false;
    }

    const float ppu = (pixels_per_unit > 0.0f && std::isfinite(pixels_per_unit)) ? pixels_per_unit : 100.0f;
    const float pivot_x = (std::isfinite(pivot_norm.x) ? pivot_norm.x : 0.5f) * rect.width;
    const float pivot_y = (std::isfinite(pivot_norm.y) ? pivot_norm.y : 0.5f) * rect.height;
    if (!std::isfinite(pivot_x) || !std::isfinite(pivot_y)) return false;
    const bool has_tex = texture && !texture->is_destroyed() && texture->width > 0 && texture->height > 0;
    const float tw = has_tex ? float(texture->width) : 0.0f;
    const float th = has_tex ? float(texture->height) : 0.0f;
    const bool has_uv_transform =
        std::isfinite(uv_transform.x) && std::isfinite(uv_transform.y) &&
        std::isfinite(uv_transform.z) && std::isfinite(uv_transform.w) &&
        (uv_transform.x != 0.0f || uv_transform.z != 0.0f);

    std::vector<Vector3> new_positions(vcount);
    std::vector<Vector2> new_uvs(vcount);
    float lo_x = FLT_MAX, lo_y = FLT_MAX;
    float hi_x = -FLT_MAX, hi_y = -FLT_MAX;
    for (size_t i = 0; i < vcount; ++i) {
        const float vx = std::clamp(verts[i].x, 0.0f, rect.width);
        const float vy = std::clamp(verts[i].y, 0.0f, rect.height);
        const float lx = (vx - pivot_x) / ppu;
        const float ly = (vy - pivot_y) / ppu;
        if (!std::isfinite(lx) || !std::isfinite(ly)) return false;
        new_positions[i] = {lx, ly, 0.0f};
        lo_x = std::min(lo_x, lx);
        lo_y = std::min(lo_y, ly);
        hi_x = std::max(hi_x, lx);
        hi_y = std::max(hi_y, ly);
        Vector2 uv{0.0f, 0.0f};
        if (has_tex && has_uv_transform) {
            uv = uv_from_local(lx, ly, tw, th);
        } else if (has_tex) {
            uv = {(rect.x + vx) / tw, (rect.y + vy) / th};
        } else {
            uv = {vx / rect.width, vy / rect.height};
        }
        if (!std::isfinite(uv.x) || !std::isfinite(uv.y)) return false;
        new_uvs[i] = uv;
    }
    const float cx = (lo_x + hi_x) * 0.5f;
    const float cy = (lo_y + hi_y) * 0.5f;
    const float ex = (hi_x - lo_x) * 0.5f;
    const float ey = (hi_y - lo_y) * 0.5f;
    if (!std::isfinite(cx) || !std::isfinite(cy) || !std::isfinite(ex) || !std::isfinite(ey)) return false;

    std::vector<uint16_t> new_indices(tris, tris + icount);

    release_gpu_geometry();
    simplified_quad.reset();
    positions = std::move(new_positions);
    uvs = std::move(new_uvs);
    indices = std::move(new_indices);
    recompute_bounds();
    invalidate_sprite_in_tilemaps(this);
    return true;
}

uint32_t Sprite::parse_rect_mesh_over(const char* v) {
    if (!v || v[0] < '0' || v[0] > '9') return 0u;
    uint32_t acc = 0;
    for (const char* p = v; *p; ++p) {
        if (*p < '0' || *p > '9') return 0u;
        acc = acc * 10u + uint32_t(*p - '0');
        if (acc > 65536u) return 0u;
    }
    return acc >= 4u ? acc : 0u;
}

bool Sprite::simplify_tight_mesh(uint32_t max_verts) {
    auto reject = [&]() -> bool {
        if (simplified_quad) {
            simplified_quad.reset();
            release_gpu_geometry();
        }
        return false;
    };
    if (max_verts < 4u || positions.size() <= max_verts || positions.size() != uvs.size()) return reject();
    if (indices.size() < 3u || (indices.size() % 3u) != 0u) return reject();
    // Polygon sprites can intentionally clip away opaque texels inside their bounding rectangle.
    // Tight-packed atlases (is_packed() && packing_mode() == 0) may place neighbouring sprites inside this
    // sprite's bounding box; rotated atlas entries swap/flip U/V axes. Fail closed on all three.
    if (is_polygon || (is_packed() && packing_mode() == 0) || packing_rotation() != 0) return reject();

    const size_t n = positions.size();
    float min_x = positions[0].x, max_x = positions[0].x;
    float min_y = positions[0].y, max_y = positions[0].y;
    size_t idx_min_x = 0, idx_max_x = 0, idx_min_y = 0, idx_max_y = 0;
    for (size_t i = 0; i < n; i++) {
        const Vector3& p = positions[i];
        const Vector2& uv = uvs[i];
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z) ||
            !std::isfinite(uv.x) || !std::isfinite(uv.y))
            return reject();
        if (p.z != 0.0f) return reject();
        if (p.x < min_x) { min_x = p.x; idx_min_x = i; }
        if (p.x > max_x) { max_x = p.x; idx_max_x = i; }
        if (p.y < min_y) { min_y = p.y; idx_min_y = i; }
        if (p.y > max_y) { max_y = p.y; idx_max_y = i; }
    }
    const double dx = double(max_x) - double(min_x);
    const double dy = double(max_y) - double(min_y);
    if (!(dx > 1e-5) || !(dy > 1e-5)) return reject();

    // Fit exact axis-aligned affine UV mapping from the extrema and verify every vertex agrees within 1e-4.
    const double du_dx = (double(uvs[idx_max_x].x) - double(uvs[idx_min_x].x)) / dx;
    const double dv_dy = (double(uvs[idx_max_y].y) - double(uvs[idx_min_y].y)) / dy;
    const double u_off = double(uvs[idx_min_x].x) - du_dx * double(min_x);
    const double v_off = double(uvs[idx_min_y].y) - dv_dy * double(min_y);
    if (!std::isfinite(du_dx) || !std::isfinite(dv_dy) || !std::isfinite(u_off) || !std::isfinite(v_off))
        return reject();
    for (size_t i = 0; i < n; i++) {
        const double eu = du_dx * double(positions[i].x) + u_off;
        const double ev = dv_dy * double(positions[i].y) + v_off;
        if (std::fabs(eu - double(uvs[i].x)) > 1e-4 || std::fabs(ev - double(uvs[i].y)) > 1e-4) return reject();
    }

    const double u_lo_d = du_dx * double(min_x) + u_off;
    const double u_hi_d = du_dx * double(max_x) + u_off;
    const double v_lo_d = dv_dy * double(min_y) + v_off;
    const double v_hi_d = dv_dy * double(max_y) + v_off;
    // Reject degenerate / constant UVs (including the missing-UV {0, 0} fallback).
    if (!(std::fabs(u_hi_d - u_lo_d) > 1e-5) || !(std::fabs(v_hi_d - v_lo_d) > 1e-5)) return reject();

    // Require a valid texture with positive dimensions; a missing texture substitutes opaque white, which
    // would turn a perforated tight mesh into a solid white rectangle.
    if (!texture || texture->is_destroyed() || texture->width <= 0 || texture->height <= 0) return reject();
    // Validate sorted UV extrema against the sprite's owned texture sub-rectangle.
    // For unpacked sprites, Unity's SpriteMeshType.Tight with extrude > 0 can extend outside
    // trimmed texture_rect (into rect), while float-sliced sprites touching a texture boundary
    // (within < 1 texel of 0 or tex_dim, where no adjacent sheet cell can exist) can snap
    // texture_rect to tex_dim or up to 2 texels past it on Clamp-wrapped axes. Never expand
    // internal edges beyond rect, so contiguous sprite-sheet cells cannot bleed into the quad.
    double lim_u0 = 0.0, lim_u1 = 1.0, lim_v0 = 0.0, lim_v1 = 1.0;
    const double tw = double(texture->width);
    const double th = double(texture->height);
    if (!is_packed()) {
        const bool has_r = rect.width > 0.0f && rect.height > 0.0f;
        const bool has_tr = texture_rect.width > 0.0f && texture_rect.height > 0.0f;
        if (has_r || has_tr) {
            constexpr double kExtrudePadPx = 2.0;
            double x0 = has_r ? double(rect.x) : double(texture_rect.x);
            double y0 = has_r ? double(rect.y) : double(texture_rect.y);
            double x1 = has_r ? double(rect.x) + double(rect.width)
                              : double(texture_rect.x) + double(texture_rect.width);
            double y1 = has_r ? double(rect.y) + double(rect.height)
                              : double(texture_rect.y) + double(texture_rect.height);
            const double pad_u = (texture->wrap_u == 1) ? kExtrudePadPx : 0.0;
            const double pad_v = (texture->wrap_v == 1) ? kExtrudePadPx : 0.0;
            if (has_r && has_tr) {
                const double tr_x0 = double(texture_rect.x);
                const double tr_y0 = double(texture_rect.y);
                const double tr_x1 = tr_x0 + double(texture_rect.width);
                const double tr_y1 = tr_y0 + double(texture_rect.height);
                // Only permit boundary rounding/extrusion on edges already touching the texture border
                // (< 1 texel remaining), where no neighbouring sprite cell can exist.
                if (x0 < 1.0) x0 = std::max(-pad_u, std::min(x0, tr_x0));
                if (y0 < 1.0) y0 = std::max(-pad_v, std::min(y0, tr_y0));
                if (x1 > tw - 1.0) x1 = std::min(tw + pad_u, std::max(x1, tr_x1));
                if (y1 > th - 1.0) y1 = std::min(th + pad_v, std::max(y1, tr_y1));
            }
            lim_u0 = std::clamp(x0, -pad_u, tw + pad_u) / tw;
            lim_u1 = std::clamp(x1, -pad_u, tw + pad_u) / tw;
            lim_v0 = std::clamp(y0, -pad_v, th + pad_v) / th;
            lim_v1 = std::clamp(y1, -pad_v, th + pad_v) / th;
            if (!(lim_u1 > lim_u0) || !(lim_v1 > lim_v0)) return reject();
        }
    } else {
        const Rect& r = (texture_rect.width > 0.0f && texture_rect.height > 0.0f) ? texture_rect : rect;
        if (r.width > 0.0f && r.height > 0.0f) {
            lim_u0 = std::clamp(double(r.x) / tw, 0.0, 1.0);
            lim_u1 = std::clamp(double(r.x + r.width) / tw, 0.0, 1.0);
            lim_v0 = std::clamp(double(r.y) / th, 0.0, 1.0);
            lim_v1 = std::clamp(double(r.y + r.height) / th, 0.0, 1.0);
        }
    }
    const double u_min = std::min(u_lo_d, u_hi_d);
    const double u_max = std::max(u_lo_d, u_hi_d);
    const double v_min = std::min(v_lo_d, v_hi_d);
    const double v_max = std::max(v_lo_d, v_hi_d);
    if (u_min < lim_u0 - 1e-4 || u_max > lim_u1 + 1e-4 ||
        v_min < lim_v0 - 1e-4 || v_max > lim_v1 + 1e-4)
        return reject();

    // Verify consistent dominant triangle winding (signed 2D area in XY: negative = CW matching Unity's Sprite
    // quad). Unity's SpriteMeshType.Tight triangulator with extrude > 0 routinely emits 1-pixel inverted corner
    // slivers (< 0.1% of total area); tolerate sub-0.1% opposite-sign area while rejecting genuinely mixed-winding
    // or double-sided meshes.
    double pos_area2 = 0.0;
    double neg_area2 = 0.0;
    for (size_t i = 0; i < indices.size(); i += 3) {
        const uint16_t i0 = indices[i], i1 = indices[i + 1], i2 = indices[i + 2];
        if (i0 >= n || i1 >= n || i2 >= n) return reject();
        const Vector3& p0 = positions[i0];
        const Vector3& p1 = positions[i1];
        const Vector3& p2 = positions[i2];
        const double tri2 = (double(p1.x) - double(p0.x)) * (double(p2.y) - double(p0.y)) -
                            (double(p1.y) - double(p0.y)) * (double(p2.x) - double(p0.x));
        if (!std::isfinite(tri2)) return reject();
        if (tri2 < 0.0) neg_area2 += -tri2;
        else if (tri2 > 0.0) pos_area2 += tri2;
    }
    const double major_area2 = std::max(pos_area2, neg_area2);
    const double minor_area2 = std::min(pos_area2, neg_area2);
    if (!std::isfinite(major_area2) || !std::isfinite(minor_area2) || major_area2 == 0.0) return reject();
    if (minor_area2 > major_area2 * 1e-3) return reject();
    const int winding_sign = (neg_area2 >= pos_area2) ? -1 : 1;

    const float u_lo = std::clamp(float(u_lo_d), float(lim_u0), float(lim_u1));
    const float u_hi = std::clamp(float(u_hi_d), float(lim_u0), float(lim_u1));
    const float v_lo = std::clamp(float(v_lo_d), float(lim_v0), float(lim_v1));
    const float v_hi = std::clamp(float(v_hi_d), float(lim_v0), float(lim_v1));
    if (!(std::fabs(u_hi - u_lo) > 1e-5f) || !(std::fabs(v_hi - v_lo) > 1e-5f)) return reject();

    auto quad = std::make_unique<SimpleQuad>();
    quad->positions[0] = {min_x, min_y, 0.0f};
    quad->positions[1] = {min_x, max_y, 0.0f};
    quad->positions[2] = {max_x, max_y, 0.0f};
    quad->positions[3] = {max_x, min_y, 0.0f};
    quad->uvs[0] = {u_lo, v_lo};
    quad->uvs[1] = {u_lo, v_hi};
    quad->uvs[2] = {u_hi, v_hi};
    quad->uvs[3] = {u_hi, v_lo};
    if (winding_sign < 0) {
        const uint16_t cw[6] = {0, 1, 2, 0, 2, 3};
        std::memcpy(quad->indices, cw, sizeof(cw));
    } else {
        const uint16_t ccw[6] = {0, 2, 1, 0, 3, 2};
        std::memcpy(quad->indices, ccw, sizeof(ccw));
    }
    simplified_quad = std::move(quad);
    release_gpu_geometry();
    return true;
}

void Sprite::recompute_bounds() {
    planar_bounds_ = {};
    if (positions.empty()) {
        float ppu = pixels_per_unit > 0.0f ? pixels_per_unit : 100.0f;
        float w = rect.width / ppu, h = rect.height / ppu;
        bounds_center = {(0.5f - pivot_norm.x) * w, (0.5f - pivot_norm.y) * h, 0.0f};
        bounds_extents = {w * 0.5f, h * 0.5f, 0.1f};
        if (++bounds_ver == 0) bounds_ver = 1;
        g_sprite_bounds_epoch.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    Vector3 lo{FLT_MAX, FLT_MAX, FLT_MAX}, hi{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    bool planar_z0 = true;
    for (const Vector3& p : positions) {
        if (p.z != 0.0f) planar_z0 = false;
        lo.x = std::min(lo.x, p.x); lo.y = std::min(lo.y, p.y); lo.z = std::min(lo.z, p.z);
        hi.x = std::max(hi.x, p.x); hi.y = std::max(hi.y, p.y); hi.z = std::max(hi.z, p.z);
    }
    bounds_center = {(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f};
    bounds_extents = {(hi.x - lo.x) * 0.5f, (hi.y - lo.y) * 0.5f, std::max((hi.z - lo.z) * 0.5f, 0.1f)};
    if (++bounds_ver == 0) bounds_ver = 1;
    planar_bounds_.bounds_ver = bounds_ver;
    planar_bounds_.vertex_count = uint32_t(positions.size());
    planar_bounds_.valid = true;
    planar_bounds_.planar_z0 = planar_z0;
    planar_bounds_.min_x = lo.x;
    planar_bounds_.max_x = hi.x;
    planar_bounds_.min_y = lo.y;
    planar_bounds_.max_y = hi.y;
    g_sprite_bounds_epoch.fetch_add(1, std::memory_order_relaxed);
}

// --- Renderer -------------------------------------------------------------------------------

namespace {
void ensure_renderer_hooks();
void remove_active_renderer(Renderer* r);
}  // namespace

Renderer::Renderer(ClassID id, DeferRegister) : Component(id, DeferRegister{}) { ensure_renderer_hooks(); }

void Renderer::on_retire() {
    remove_active_renderer(this);
    visibility_forget(this);
    clear_materials();
    clear_property_block();
    has_custom_bounds = false;
    rare_.reset();
    Component::on_retire();  // unlinks from game_object->components
}

Renderer::~Renderer() {
    begin_destroy();
    if (!retired_) clear_materials();
    remove_active_renderer(this);
}

Renderer::Rare& Renderer::ensure_rare() {
    if (!rare_) rare_ = std::make_unique<Rare>();
    return *rare_;
}

void Renderer::set_lightmap(Lightmap map, bool realtime) {
    // Unity stores both indices as unsigned shorts. 0xffff means unassigned.
    map.index = uint16_t(map.index);
    if (map.index == 0xffff) map.index = -1;
    if (!rare_ && map.is_default()) return;
    Rare& state = ensure_rare();
    (realtime ? state.realtime : state.baked) = map;
}

size_t Renderer::shared_material_count() const {
    if (!has_primary_shared_) return 0;
    return 1 + (rare_ ? rare_->extra_shared.size() : 0);
}

size_t Renderer::material_count() const {
    const size_t sc = shared_material_count();
    const size_t ic = rare_ ? rare_->instanced_materials.size() : 0;
    return std::max(sc, ic);
}

Material* Renderer::active_material(size_t index) const {
    if (rare_ && index < rare_->instanced_materials.size() && rare_->instanced_materials[index] &&
        !rare_->instanced_materials[index]->is_destroyed())
        return rare_->instanced_materials[index];
    return shared_material(index);
}

Material* Renderer::shared_material(size_t index) const {
    Material* m = nullptr;
    if (index == 0) {
        if (has_primary_shared_) m = primary_shared_material_;
    } else if (rare_ && index - 1 < rare_->extra_shared.size()) {
        m = rare_->extra_shared[index - 1];
    }
    return (m && !m->is_destroyed()) ? m : nullptr;
}

bool Renderer::references_material(const Material* m) const {
    if (!m) return false;
    if (has_primary_shared_ && primary_shared_material_ == m) return true;
    if (rare_) {
        for (const Material* slot : rare_->extra_shared)
            if (slot == m) return true;
        for (const Material* slot : rare_->instanced_materials)
            if (slot == m) return true;
    }
    return false;
}

void Renderer::maybe_clear_sole_renderer(Material* prev) {
    if (!prev || prev->is_destroyed()) return;
    if (!references_material(prev)) prev->clear_sole_renderer(this);
}

Material* Renderer::get_or_clone_material(size_t index) {
    if (rare_ && index < rare_->instanced_materials.size() && rare_->instanced_materials[index] &&
        !rare_->instanced_materials[index]->is_destroyed())
        return rare_->instanced_materials[index];
    Material* prev_shared = nullptr;
    if (index == 0) {
        if (has_primary_shared_) prev_shared = primary_shared_material_;
    } else if (rare_ && index - 1 < rare_->extra_shared.size()) {
        prev_shared = rare_->extra_shared[index - 1];
    }
    Material* prev_inst =
        (rare_ && index < rare_->instanced_materials.size()) ? rare_->instanced_materials[index] : nullptr;

    Material* src = shared_material(index);
    if (!src) src = default_primitive_material();
    if (!src) return nullptr;
    auto* clone = new Material();
    clone->name = src->name + " (Instance)";
    clone->managed_class = render_classes().material;
    clone->shader = src->shader;
    clone->props = src->props;
    clone->keywords = src->keywords;
    clone->touch_keywords();
    clone->render_queue = src->render_queue;
    // Mirror Unity's Renderer::GetAndAssignInstantiatedMaterial: replace the slot in place so
    // subsequent sharedMaterial / sharedMaterials / Instantiate calls observe the instanced clone.
    if (index == 0) {
        primary_shared_material_ = clone;
        has_primary_shared_ = true;
    } else {
        if (!has_primary_shared_) {
            primary_shared_material_ = nullptr;
            has_primary_shared_ = true;
        }
        auto& extra = ensure_rare().extra_shared;
        if (extra.size() < index) extra.resize(index, nullptr);
        extra[index - 1] = clone;
    }
    auto& inst = ensure_rare().instanced_materials;
    if (inst.size() <= index) inst.resize(index + 1, nullptr);
    inst[index] = clone;
    clone->note_renderer_ref(this);
    if (prev_shared && prev_shared != clone) maybe_clear_sole_renderer(prev_shared);
    if (prev_inst && prev_inst != clone && prev_inst != prev_shared) maybe_clear_sole_renderer(prev_inst);
    if (anim_material_bound) {
        clone->anim_bound = true;
        note_anim_target_write(this, AnimWriteDomain::Material, false);
    }
    return clone;
}

void Renderer::push_shared_material(Material* m) {
    if (m) m->note_renderer_ref(this);
    if (!has_primary_shared_) {
        primary_shared_material_ = m;
        has_primary_shared_ = true;
        if (anim_material_bound) {
            if (m) m->anim_bound = true;
            if (Material* fallback = active_material(0)) fallback->anim_bound = true;
            note_anim_target_write(this, AnimWriteDomain::Material, false);
        }
    } else {
        ensure_rare().extra_shared.push_back(m);
        if (anim_material_bound) {
            if (m) m->anim_bound = true;
            note_anim_target_write(this, AnimWriteDomain::Material, false);
        }
    }
}

void Renderer::set_shared_material(size_t index, Material* m) {
    Material* prev_shared = nullptr;
    if (index == 0) {
        if (has_primary_shared_) prev_shared = primary_shared_material_;
    } else if (rare_ && index - 1 < rare_->extra_shared.size()) {
        prev_shared = rare_->extra_shared[index - 1];
    }
    Material* prev_inst =
        (rare_ && index < rare_->instanced_materials.size()) ? rare_->instanced_materials[index] : nullptr;

    if (m) m->note_renderer_ref(this);
    if (index == 0) {
        primary_shared_material_ = m;
        has_primary_shared_ = true;
        if (anim_material_bound) {
            if (m) m->anim_bound = true;
            if (Material* fallback = active_material(0)) fallback->anim_bound = true;
            note_anim_target_write(this, AnimWriteDomain::Material, false);
        }
    } else {
        if (!has_primary_shared_) {
            primary_shared_material_ = nullptr;
            has_primary_shared_ = true;
        }
        auto& extra = ensure_rare().extra_shared;
        if (extra.size() < index) extra.resize(index, nullptr);
        extra[index - 1] = m;
        if (anim_material_bound) {
            if (m) m->anim_bound = true;
            note_anim_target_write(this, AnimWriteDomain::Material, false);
        }
    }
    if (rare_ && index < rare_->instanced_materials.size()) rare_->instanced_materials[index] = nullptr;

    if (prev_shared && prev_shared != m) maybe_clear_sole_renderer(prev_shared);
    if (prev_inst && prev_inst != m && prev_inst != prev_shared) maybe_clear_sole_renderer(prev_inst);
}

void Renderer::set_material(size_t index, Material* m) {
    Material* prev_inst =
        (rare_ && index < rare_->instanced_materials.size()) ? rare_->instanced_materials[index] : nullptr;

    if (m) m->note_renderer_ref(this);
    auto& inst = ensure_rare().instanced_materials;
    if (inst.size() <= index) inst.resize(index + 1, nullptr);
    inst[index] = m;
    if (index == 0) {
        if (!has_primary_shared_ || !primary_shared_material_) {
            primary_shared_material_ = m;
            has_primary_shared_ = true;
        }
        if (anim_material_bound) {
            if (m) m->anim_bound = true;
            if (Material* fallback = active_material(0)) fallback->anim_bound = true;
            note_anim_target_write(this, AnimWriteDomain::Material, false);
        }
    } else {
        if (!has_primary_shared_) {
            primary_shared_material_ = nullptr;
            has_primary_shared_ = true;
        }
        auto& extra = ensure_rare().extra_shared;
        if (extra.size() < index) extra.resize(index, nullptr);
        if (!extra[index - 1]) extra[index - 1] = m;
        if (anim_material_bound) {
            if (m) m->anim_bound = true;
            note_anim_target_write(this, AnimWriteDomain::Material, false);
        }
    }
    if (prev_inst && prev_inst != m) maybe_clear_sole_renderer(prev_inst);
}

void Renderer::set_shared_materials(Material* const* mats, size_t count) {
    if (count == 0 || !mats) {
        clear_materials();
        return;
    }
    const size_t cur_extra = rare_ ? rare_->extra_shared.size() : 0;
    const bool no_inst = !rare_ || rare_->instanced_materials.empty();
    if (has_primary_shared_ && primary_shared_material_ == mats[0] && no_inst && cur_extra == count - 1) {
        bool same = true;
        if (count > 1) {
            const auto& extra = rare_->extra_shared;
            for (size_t i = 1; i < count; ++i) {
                if (extra[i - 1] != mats[i]) {
                    same = false;
                    break;
                }
            }
        }
        if (same) return;
    }
    // Detach sole_renderer(this) from every previously held slot before noting incoming slots, so
    // dropped materials don't retain a dangling back-pointer while retained materials re-attach cleanly.
    if (has_primary_shared_ && primary_shared_material_ && !primary_shared_material_->is_destroyed())
        primary_shared_material_->clear_sole_renderer(this);
    if (rare_) {
        for (Material* old : rare_->extra_shared)
            if (old && !old->is_destroyed()) old->clear_sole_renderer(this);
        for (Material* old : rare_->instanced_materials)
            if (old && !old->is_destroyed()) old->clear_sole_renderer(this);
    }
    for (size_t i = 0; i < count; ++i)
        if (mats[i]) mats[i]->note_renderer_ref(this);
    primary_shared_material_ = mats[0];
    has_primary_shared_ = true;
    if (anim_material_bound) {
        for (size_t i = 0; i < count; ++i)
            if (mats[i]) mats[i]->anim_bound = true;
        note_anim_target_write(this, AnimWriteDomain::Material, false);
    }
    if (count > 1) {
        ensure_rare().extra_shared.assign(mats + 1, mats + count);
    } else if (rare_) {
        rare_->extra_shared.clear();
    }
    if (rare_) rare_->instanced_materials.clear();
}

void Renderer::clear_materials() {
    if (anim_material_bound) note_anim_target_write(this, AnimWriteDomain::Material, false);
    if (primary_shared_material_ && !primary_shared_material_->is_destroyed())
        primary_shared_material_->clear_sole_renderer(this);
    primary_shared_material_ = nullptr;
    has_primary_shared_ = false;
    if (rare_) {
        for (Material* m : rare_->extra_shared)
            if (m && !m->is_destroyed()) m->clear_sole_renderer(this);
        for (Material* m : rare_->instanced_materials)
            if (m && !m->is_destroyed()) m->clear_sole_renderer(this);
        rare_->extra_shared.clear();
        rare_->instanced_materials.clear();
    }
}

void Renderer::forget_material(const Material* m) {
    bool cleared0 = false;
    if (primary_shared_material_ == m) {
        primary_shared_material_ = nullptr;
        cleared0 = true;
    }
    if (rare_) {
        for (Material*& slot : rare_->extra_shared)
            if (slot == m) slot = nullptr;
        for (size_t i = 0; i < rare_->instanced_materials.size(); ++i) {
            if (rare_->instanced_materials[i] == m) {
                rare_->instanced_materials[i] = nullptr;
                if (i == 0) cleared0 = true;
            }
        }
    }
    if (cleared0 && anim_material_bound) {
        if (Material* fallback = active_material(0)) fallback->anim_bound = true;
        note_anim_target_write(this, AnimWriteDomain::Material, false);
    }
}

void Renderer::forget_materials(const std::vector<const Material*>& sorted) {
    if (sorted.empty()) return;
    const Material* lo = sorted.front();
    const Material* hi = sorted.back();
    const std::less<const Material*> lt;
    auto gone = [&](const Material* m) {
        return m && !lt(m, lo) && !lt(hi, m) && std::binary_search(sorted.begin(), sorted.end(), m, lt);
    };
    bool cleared0 = false;
    if (gone(primary_shared_material_)) {
        primary_shared_material_ = nullptr;
        cleared0 = true;
    }
    if (rare_) {
        for (Material*& slot : rare_->extra_shared)
            if (gone(slot)) slot = nullptr;
        for (size_t i = 0; i < rare_->instanced_materials.size(); ++i) {
            if (gone(rare_->instanced_materials[i])) {
                rare_->instanced_materials[i] = nullptr;
                if (i == 0) cleared0 = true;
            }
        }
    }
    if (cleared0 && anim_material_bound) {
        if (Material* fallback = active_material(0)) fallback->anim_bound = true;
        note_anim_target_write(this, AnimWriteDomain::Material, false);
    }
}

PropertySheet& Renderer::edit_property_block(bool from_animator) {
    Rare& r = ensure_rare();
    r.has_global_property_block = true;
    has_property_block = true;
    if (anim_material_bound) note_anim_target_write(this, AnimWriteDomain::Material, from_animator);
    return r.property_block;
}

PropertySheet& Renderer::edit_property_block_for_material(int32_t mat_index) {
    Rare& r = ensure_rare();
    const int32_t idx = std::max<int32_t>(0, mat_index);
    has_property_block = true;
    if (anim_material_bound) note_anim_target_write(this, AnimWriteDomain::Material, false);
    for (auto& slot : r.material_property_blocks)
        if (slot.index == idx) return slot.props;
    r.material_property_blocks.push_back({idx, {}});
    return r.material_property_blocks.back().props;
}

void Renderer::clear_property_block() {
    const bool had = has_property_block || (rare_ && (rare_->has_global_property_block || !rare_->property_block.empty()));
    if (rare_) {
        rare_->has_global_property_block = false;
        rare_->property_block.clear();
        has_property_block = !rare_->material_property_blocks.empty();
    } else {
        has_property_block = false;
    }
    if (had && anim_material_bound) note_anim_target_write(this, AnimWriteDomain::Material, false);
}

void Renderer::clear_property_block_for_material(int32_t mat_index) {
    if (!rare_ || mat_index < 0) return;
    auto& vec = rare_->material_property_blocks;
    bool had = false;
    for (auto it = vec.begin(); it != vec.end(); ++it) {
        if (it->index == mat_index) {
            vec.erase(it);
            had = true;
            break;
        }
    }
    has_property_block = rare_->has_global_property_block || !vec.empty();
    if (had && anim_material_bound) note_anim_target_write(this, AnimWriteDomain::Material, false);
}

void Renderer::forget_property_block_texture(const Texture* t) {
    if (!rare_) return;
    rare_->property_block.forget_texture(t);
    for (auto& slot : rare_->material_property_blocks) slot.props.forget_texture(t);
}

void Renderer::forget_property_block_textures(const std::vector<const Texture*>& sorted) {
    if (!rare_) return;
    rare_->property_block.forget_textures(sorted);
    for (auto& slot : rare_->material_property_blocks) slot.props.forget_textures(sorted);
}

void Renderer::set_custom_bounds(Vector3 center, Vector3 extents) {
    has_custom_bounds = true;
    Rare& r = ensure_rare();
    r.custom_bounds_center = center;
    r.custom_bounds_extents = extents;
    if (class_id == ClassID::SpriteRenderer)
        static_cast<SpriteRenderer*>(this)->note_bounds_changed();
    else if (class_id == ClassID::MeshRenderer)
        static_cast<MeshRenderer*>(this)->note_bounds_changed();
}

void Renderer::reset_custom_bounds() {
    if (!has_custom_bounds) return;
    has_custom_bounds = false;
    if (class_id == ClassID::SpriteRenderer)
        static_cast<SpriteRenderer*>(this)->note_bounds_changed();
    else if (class_id == ClassID::MeshRenderer)
        static_cast<MeshRenderer*>(this)->note_bounds_changed();
}

bool Renderer::get_custom_bounds(Vector3& center, Vector3& extents) const {
    if (!has_custom_bounds || !rare_) return false;
    center = rare_->custom_bounds_center;
    extents = rare_->custom_bounds_extents;
    return true;
}

void Renderer::copy_rare_from(const Renderer& src) {
    primary_shared_material_ = src.primary_shared_material_;
    if (primary_shared_material_) primary_shared_material_->note_renderer_ref(this);
    has_primary_shared_ = src.has_primary_shared_;
    has_property_block = src.has_property_block;
    const bool bounds_changed = (has_custom_bounds != src.has_custom_bounds) || src.has_custom_bounds;
    has_custom_bounds = src.has_custom_bounds;
    if (bounds_changed) {
        if (class_id == ClassID::SpriteRenderer)
            static_cast<SpriteRenderer*>(this)->note_bounds_changed();
        else if (class_id == ClassID::MeshRenderer)
            static_cast<MeshRenderer*>(this)->note_bounds_changed();
    }
    if (src.rare_) {
        const Rare& sr = *src.rare_;
        if (!sr.extra_shared.empty() || src.has_property_block || src.has_custom_bounds ||
            !sr.baked.is_default() || !sr.realtime.is_default()) {
            Rare& dr = ensure_rare();
            dr.extra_shared = sr.extra_shared;
            for (Material* m : dr.extra_shared)
                if (m) m->note_renderer_ref(this);
            dr.baked = sr.baked;
            dr.realtime = sr.realtime;
            if (src.has_property_block) {
                dr.has_global_property_block = sr.has_global_property_block;
                dr.property_block = sr.property_block;
                dr.material_property_blocks = sr.material_property_blocks;
            }
            if (src.has_custom_bounds) {
                dr.custom_bounds_center = sr.custom_bounds_center;
                dr.custom_bounds_extents = sr.custom_bounds_extents;
            }
        }
    }
}

void Renderer::add_renderer_memory(HeapBytes& h) const {
    if (!rare_) return;
    h.add(sizeof(Rare));
    h.add(rare_->extra_shared.capacity() * sizeof(Material*));
    h.add(rare_->instanced_materials.capacity() * sizeof(Material*));
    h.add(rare_->property_block.all().capacity() * sizeof(std::pair<int32_t, PropValue>));
    for (const auto& kv : rare_->property_block.all()) h.add(kv.second.heap_bytes());
    h.add(rare_->material_property_blocks.capacity() * sizeof(MaterialBlockSlot));
    for (const auto& slot : rare_->material_property_blocks) {
        h.add(slot.props.all().capacity() * sizeof(std::pair<int32_t, PropValue>));
        for (const auto& kv : slot.props.all()) h.add(kv.second.heap_bytes());
    }
}

void Renderer::compute_local_bounds(Vector3& center, Vector3& extents) const {
    if (get_custom_bounds(center, extents)) return;
    center = extents = {0, 0, 0};
}

namespace detail {

bool cull_cache_enabled() {
    static int on = -1;
    if (on < 0) {
        on = env_switch("RADICAL_CULL_CACHE", true);
        if (!on) RLOG("render", "cull/sort cache off (RADICAL_CULL_CACHE=0)");
    }
    return on != 0;
}

QuietBoundsSlab g_sprite_slabs[32];
QuietBoundsSlab g_mesh_slabs[32];
ActiveRendererTable g_active_sprites(g_sprite_slabs);
ActiveRendererTable g_active_meshes(g_mesh_slabs);
ActiveRendererTable g_active_shapes;
ActiveRendererTable g_active_lines;
ActiveRendererTable g_active_trails;
ActiveRendererTable g_active_masks;
ActiveRendererTable g_active_tilemaps;

}  // namespace detail

namespace {

ActiveRendererTable* active_table_for(ClassID id) {
    switch (id) {
        case ClassID::SpriteRenderer:      return &g_active_sprites;
        case ClassID::SkinnedMeshRenderer:
        case ClassID::MeshRenderer:        return &g_active_meshes;
        case ClassID::SpriteShapeRenderer: return &g_active_shapes;
        case ClassID::LineRenderer:        return &g_active_lines;
        case ClassID::TrailRenderer:       return &g_active_trails;
        case ClassID::SpriteMask:          return &g_active_masks;
        case ClassID::TilemapRenderer:     return &g_active_tilemaps;
        default: return nullptr;
    }
}

void remove_active_renderer(Renderer* r) {
    if (!r || r->active_slot < 0) return;
    if (ActiveRendererTable* tbl = active_table_for(r->class_id)) {
        std::lock_guard<platform::Mutex> lock(tbl->mutex);
        tbl->remove_locked(r);
    }
}

void on_game_object_activity_changed(GameObject* go) {
    if (!go || !go->has_activity_observer(GameObject::kObserverSpriteRenderer | GameObject::kObserverSceneRenderer))
        return;
    for (Component* c : go->components) {
        if (!c) continue;
        if (ActiveRendererTable* tbl = active_table_for(c->class_id)) {
            std::lock_guard<platform::Mutex> lock(tbl->mutex);
            tbl->sync_locked(static_cast<Renderer*>(c));
        }
    }
}

void on_component_attached_or_unlinked(Component* c) {
    if (!c) return;
    if (ActiveRendererTable* tbl = active_table_for(c->class_id)) {
        std::lock_guard<platform::Mutex> lock(tbl->mutex);
        tbl->sync_locked(static_cast<Renderer*>(c));
    }
}

void ensure_renderer_hooks() {
    static const bool installed = []() {
        add_game_object_activity_hook(on_game_object_activity_changed);
        add_component_attach_hook(on_component_attached_or_unlinked);
        return true;
    }();
    (void)installed;
}

}  // namespace

void sync_active_renderer(Renderer* r) {
    if (!r) return;
    if (ActiveRendererTable* tbl = active_table_for(r->class_id)) {
        std::lock_guard<platform::Mutex> lock(tbl->mutex);
        tbl->sync_locked(r);
    }
}

namespace detail {

CachedLayerList g_cache_meshes;
ClassCache<Object> g_cache_canvases(ClassID::Canvas);
ClassCache<Object> g_cache_tilemaps(ClassID::TilemapRenderer);
CachedLayerList g_cache_shapes;
CachedLayerList g_cache_lines;
CachedLayerList g_cache_trails;
CachedLayerList g_cache_masks;

}  // namespace detail

Transform* Renderer::render_transform() const {
    if (class_id == ClassID::MeshRenderer) {
        auto* mr = static_cast<const MeshRenderer*>(this);
        if (mr->batch_count) return fast_object_cast<Transform>(find_object(mr->batch_root_id));
    } else if (class_id == ClassID::SkinnedMeshRenderer) {
        const auto* skin = static_cast<const SkinnedMeshRenderer*>(this);
        if (auto* root = fast_object_cast<Transform>(find_object(skin->root_bone_id))) return root;
    }
    return game_object ? game_object->transform() : nullptr;
}

void Renderer::compute_world_bounds(Vector3& center, Vector3& extents) const {
    Vector3 lc, le;
    compute_local_bounds(lc, le);
    Transform* t = render_transform();
    if (!t) {
        center = lc;
        extents = le;
        return;
    }
    // Light selection falls back here on a cull-cache miss. Match the root-first
    // TransformWorldCache used for culling and batch eligibility exactly. The transform's
    // leaf-first cached basis can round to the opposite side of a light's range.
    if (t->parent && (class_id == ClassID::MeshRenderer || class_id == ClassID::SpriteRenderer)) {
        Matrix4 world;
        walk_ancestors_root_first(t, [&](const Transform* node) {
            world = node->parent ? compose_transform_local(world, node) : transform_local_matrix(node);
        });
        transform_aabb(world, lc, le, center, extents);
    } else {
        transform_aabb(transform_local_to_world(t), lc, le, center, extents);
    }
}

// --- SpriteRenderer / MeshFilter / MeshRenderer / SpriteMask --------------------------------

SpriteRenderer::SpriteRenderer() : Renderer(ClassID::SpriteRenderer, DeferRegister{}) { register_object(); }

SpriteRenderer::~SpriteRenderer() { begin_destroy(); }

void SpriteRenderer::on_retire() { Renderer::on_retire(); }

void SpriteRenderer::compute_local_bounds(Vector3& center, Vector3& extents) const {
    if (get_custom_bounds(center, extents)) return;
    if (!sprite || sprite->is_destroyed()) {
        center = extents = {0, 0, 0};
        return;
    }
    if (draw_mode != 0) {
        float w = std::max(0.0f, size.x);
        float h = std::max(0.0f, size.y);
        center = {(0.5f - sprite->pivot_norm.x) * w, (0.5f - sprite->pivot_norm.y) * h, 0.0f};
        extents = {w * 0.5f, h * 0.5f, 0.1f};
    } else {
        center = sprite->bounds_center;
        extents = sprite->bounds_extents;
    }
    if (flip_x) center.x = -center.x;
    if (flip_y) center.y = -center.y;
}

void MeshFilter::on_retire() {
    if (game_object) {
        for (Component* c : game_object->components) {
            if (c && c->class_id == ClassID::MeshRenderer) {
                auto* mr = static_cast<MeshRenderer*>(c);
                mr->cull_cache.valid = false;
                mr->cull_cache.mesh_filter = nullptr;
                mr->cull_cache.mesh = nullptr;
                mr->note_bounds_changed();
            }
        }
    }
    shared_mesh.watched = false;
    instanced_mesh.watched = false;
    shared_mesh = nullptr;
    instanced_mesh = nullptr;
    Component::on_retire();
}

MeshFilter::~MeshFilter() { begin_destroy(); }

Mesh* MeshFilter::active_mesh() const {
    if (instanced_mesh && !instanced_mesh->is_destroyed()) return instanced_mesh;
    if (shared_mesh && !shared_mesh->is_destroyed()) return shared_mesh;
    return nullptr;
}

const MeshFilter* MeshRenderer::cached_mesh_filter() const {
    if (!game_object) return nullptr;
    const uint64_t gy = cull_retire_epoch();
    const uint32_t ncomp = uint32_t(game_object->components.size());
    if (cull_cache.mf_gy_epoch == gy) {
        if (const MeshFilter* mf = cull_cache.mesh_filter) {
            if (!mf->is_destroyed() && mf->game_object == game_object && mf->creation == cull_cache.mf_creation)
                return mf;
        } else if (cull_cache.mf_comp_count == ncomp &&
                   cull_cache.mf_class_gen == class_generation(ClassID::MeshFilter)) {
            return nullptr;
        }
    }
    const MeshFilter* found = nullptr;
    for (Component* c : game_object->components) {
        if (!c || c->is_destroyed() || c->class_id != ClassID::MeshFilter) continue;
        found = static_cast<const MeshFilter*>(c);
        break;
    }
    if (found) const_cast<MeshFilter*>(found)->mark_cull_bound();
    cull_cache.mesh_filter = found;
    cull_cache.mf_creation = found ? found->creation : 0;
    cull_cache.mf_comp_count = ncomp;
    cull_cache.mf_gy_epoch = gy;
    cull_cache.mf_class_gen = class_generation(ClassID::MeshFilter);
    return found;
}

Mesh* MeshRenderer::active_mesh() const {
    if (!game_object) return nullptr;
    if (cull_cache.valid && cull_cache.mesh_cull_epoch == mesh_cull_epoch() &&
        cull_cache.cached_first_submesh == first_submesh && cull_cache.cached_batch_count == batch_count) {
        return const_cast<Mesh*>(cull_cache.mesh);
    }
    const MeshFilter* mf = cached_mesh_filter();
    if (!mf) return nullptr;
    Mesh* m = mf->active_mesh();
    // Never draw another member's geometry if the mesh changed or the range is malformed.
    if (m && batch_count && first_submesh + batch_count > m->submesh_count()) return nullptr;
    return m;
}

SkinnedMeshRenderer::~SkinnedMeshRenderer() {
    release_skin_cache();
    begin_destroy();
}

void SkinnedMeshRenderer::on_retire() {
    release_skin_cache();
    Renderer::on_retire();
}

Mesh* SkinnedMeshRenderer::active_mesh() const {
    return fast_object_cast<Mesh>(find_object(mesh_id));
}

bool MeshRenderer::mesh_bounds(Vector3& center, Vector3& extents) const {
    Mesh* mesh = active_mesh();
    if (batch_count && !mesh) return false;
    if (get_custom_bounds(center, extents)) return true;
    if (batch_count) return mesh->static_batch_bounds(first_submesh, batch_count, center, extents);
    center = mesh ? mesh->center : Vector3{};
    extents = mesh ? mesh->extents : Vector3{};
    return true;
}

namespace {
std::atomic<uint64_t> g_static_batch_change_gen{0};
}  // namespace

void note_static_batch_changed() { g_static_batch_change_gen.fetch_add(1, std::memory_order_relaxed); }
uint64_t static_batch_change_generation() { return g_static_batch_change_gen.load(std::memory_order_relaxed); }

void MeshRenderer::set_static_batch_info(int32_t first_submesh_in, int32_t submesh_count_in) {
    first_submesh = uint16_t(std::clamp(first_submesh_in, 0, 65535));
    batch_count = uint16_t(std::clamp(submesh_count_in, 0, 65535));
    cull_cache.valid = false;
    note_bounds_changed();
    if (batch_count != 0) note_static_batch_changed();
}

void MeshRenderer::compute_local_bounds(Vector3& center, Vector3& extents) const {
    if (!mesh_bounds(center, extents)) center = extents = {0, 0, 0};
}

void SpriteMask::compute_local_bounds(Vector3& center, Vector3& extents) const {
    if (sprite && !sprite->is_destroyed()) {
        center = sprite->bounds_center;
        extents = sprite->bounds_extents;
    } else {
        center = extents = {0, 0, 0};
    }
}

// --- SortingGroup ---------------------------------------------------------------------------

namespace {

struct SortingGroupRegistry {
    platform::Mutex mutex;
    std::vector<SortingGroup*> by_index;
    std::vector<int32_t> free_slots;
    std::atomic<uint32_t> live_count{0};

    void add(SortingGroup* sg) {
        std::lock_guard<platform::Mutex> lock(mutex);
        int32_t slot = -1;
        if (!free_slots.empty()) {
            slot = free_slots.back();
            free_slots.pop_back();
            by_index[size_t(slot)] = sg;
        } else {
            slot = int32_t(by_index.size());
            by_index.push_back(sg);
        }
        sg->group_index = slot;
        live_count.fetch_add(1u, std::memory_order_release);
    }

    void remove(SortingGroup* sg) {
        std::lock_guard<platform::Mutex> lock(mutex);
        const int32_t slot = sg->group_index;
        if (slot < 0) return;
        if (size_t(slot) < by_index.size() && by_index[size_t(slot)] == sg) {
            by_index[size_t(slot)] = nullptr;
            free_slots.push_back(slot);
        }
        sg->group_index = -1;
        live_count.fetch_sub(1u, std::memory_order_release);
    }

    SortingGroup* at(int32_t index) {
        std::lock_guard<platform::Mutex> lock(mutex);
        if (index < 0 || size_t(index) >= by_index.size()) return nullptr;
        SortingGroup* sg = by_index[size_t(index)];
        return (sg && !sg->is_destroyed()) ? sg : nullptr;
    }

    void collect_active(std::vector<SortingGroup*>& out) {
        out.clear();
        if (live_count.load(std::memory_order_acquire) == 0u) return;
        std::lock_guard<platform::Mutex> lock(mutex);
        for (SortingGroup* sg : by_index) {
            if (!sg || sg->is_destroyed() || sg->persistent_asset || !sg->enabled) continue;
            GameObject* go = sg->game_object;
            if (!go || go->is_destroyed() || go->persistent_asset || !go->active_in_hierarchy()) continue;
            out.push_back(sg);
        }
    }
};

SortingGroupRegistry& sorting_group_registry() {
    static auto* reg = new SortingGroupRegistry();
    return *reg;
}

}  // namespace

SortingGroup::SortingGroup() : Behaviour(ClassID::SortingGroup, DeferRegister{}) {
    sorting_group_registry().add(this);
    register_object();
}

void SortingGroup::on_retire() {
    sorting_group_registry().remove(this);
    Component::on_retire();
}

SortingGroup::~SortingGroup() {
    begin_destroy();
    if (!retired_) sorting_group_registry().remove(this);
}

SortingGroup* sorting_group_by_index(int32_t index) { return sorting_group_registry().at(index); }

SortingGroup* find_enclosing_sorting_group(const GameObject* go, const Object* skip) {
    if (!go || !has_live_sorting_groups()) return nullptr;
    for (Transform* t = go->transform(); t; t = t->parent) {
        GameObject* cur_go = t->game_object;
        if (!cur_go || cur_go->is_destroyed()) continue;
        for (Component* c : cur_go->components) {
            if (!c || c == skip || c->is_destroyed()) continue;
            if (c->class_id == ClassID::SortingGroup) {
                auto* sg = static_cast<SortingGroup*>(c);
                if (sg->enabled && cur_go->active_in_hierarchy()) return sg;
            }
        }
    }
    return nullptr;
}

bool has_live_sorting_groups() noexcept {
    return sorting_group_registry().live_count.load(std::memory_order_acquire) != 0u;
}

void collect_active_sorting_groups(std::vector<SortingGroup*>& out) { sorting_group_registry().collect_active(out); }

// --- default sprite material ----------------------------------------------------------------

namespace {
// Created on first use; forget_material_in_sprites() clears it when the material retires (scene unload or
// UnloadUnusedAssets can retire it), so the next call makes a new one instead of returning a dangling pointer.
Material* g_default_sprite_material = nullptr;
}  // namespace

Material* default_sprite_material() {
    Material*& mat = g_default_sprite_material;
    if (!mat) {
        Shader* s = find_shader("Sprites/Default");
        if (!s) {
            RWARN_ONCE("sprite", "Sprites/Default shader not found");
        }
        mat = new Material();
        mat->name = "Sprites-Default";
        mat->managed_class = render_classes().material;
        mat->shader = s;
        mat->hide_flags = 61;
        mat->apply_shader_defaults();
    }
    return mat;
}

// --- SpriteRenderer drawing -----------------------------------------------------------------

namespace {

void build_sliced_mesh(const Sprite* sp, const Vector2& target_size, std::vector<Vector3>& pos,
                       std::vector<Vector2>& uv, std::vector<uint16_t>& idx) {
    pos.clear();
    uv.clear();
    idx.clear();
    float w = std::max(0.0f, target_size.x);
    float h = std::max(0.0f, target_size.y);
    if (w <= 0.0f || h <= 0.0f) return;

    float ppu = sp->pixels_per_unit > 0.0f ? sp->pixels_per_unit : 100.0f;
    float x0 = -sp->pivot_norm.x * w;
    float y0 = -sp->pivot_norm.y * h;
    float x3 = x0 + w;
    float y3 = y0 + h;

    Vector4 outer = sp->outer_uvs();
    Vector4 inner = sp->inner_uvs();

    float bl = sp->border.x / ppu;
    float bb = sp->border.y / ppu;
    float br = sp->border.z / ppu;
    float bt = sp->border.w / ppu;

    if (bl <= 0.0f && bb <= 0.0f && br <= 0.0f && bt <= 0.0f) {
        pos = {{x0, y0, 0}, {x0, y3, 0}, {x3, y3, 0}, {x3, y0, 0}};
        uv = {{outer.x, outer.y}, {outer.x, outer.w}, {outer.z, outer.w}, {outer.z, outer.y}};
        idx = {0, 1, 2, 0, 2, 3};
        return;
    }

    float horiz = bl + br;
    if (horiz > w && horiz > 0.0f) {
        float s = w / horiz;
        bl *= s;
        br *= s;
    }
    float vert = bb + bt;
    if (vert > h && vert > 0.0f) {
        float s = h / vert;
        bb *= s;
        bt *= s;
    }

    float xs[4] = {x0, x0 + bl, x3 - br, x3};
    float ys[4] = {y0, y0 + bb, y3 - bt, y3};
    float us[4] = {outer.x, inner.x, inner.z, outer.z};
    float vs[4] = {outer.y, inner.y, inner.w, outer.w};

    pos.reserve(16);
    uv.reserve(16);
    for (int iy = 0; iy < 4; iy++) {
        for (int ix = 0; ix < 4; ix++) {
            pos.push_back({xs[ix], ys[iy], 0.0f});
            uv.push_back({us[ix], vs[iy]});
        }
    }
    idx.reserve(54);
    for (int iy = 0; iy < 3; iy++) {
        for (int ix = 0; ix < 3; ix++) {
            if (xs[ix + 1] <= xs[ix] || ys[iy + 1] <= ys[iy]) continue;
            uint16_t v00 = uint16_t(iy * 4 + ix);
            uint16_t v10 = uint16_t(v00 + 1);
            uint16_t v01 = uint16_t(v00 + 4);
            uint16_t v11 = uint16_t(v01 + 1);
            idx.push_back(v00); idx.push_back(v01); idx.push_back(v11);
            idx.push_back(v00); idx.push_back(v11); idx.push_back(v10);
        }
    }
}

// One axis of a Tiled sprite: segments of [pos0, pos1] showing texture [uv0, uv1].
struct TileSegment {
    float p0, p1, t0, t1;
};

// Splits one axis of length `len` starting at `start` into the fixed borders and the tiled middle. `natural` is the
// natural length of the sprite's middle section on this axis, `b0` and `b1` its borders (all in units), and
// `outer0..outer1` / `inner0..inner1` the UV bounds of the whole sprite and of its middle.
// Continuous mode repeats the middle at its natural size from the middle region's lower edge (so at the natural
// size the middle shows its whole UV span between the borders) and crops the last tile; Adaptive mode
// stretches whole tiles and adds one once the stretch beyond a whole number of tiles reaches `threshold`.
void tile_axis(float start, float len, float natural, float b0, float b1, float outer0, float inner0, float inner1,
               float outer1, bool adaptive, float threshold, std::vector<TileSegment>& out) {
    out.clear();
    if (len <= 0.0f) return;
    if (b0 + b1 > len && b0 + b1 > 0.0f) {
        const float k = len / (b0 + b1);
        b0 *= k;
        b1 *= k;
    }
    if (b0 > 0.0f) out.push_back({start, start + b0, outer0, inner0});
    const float lo = start + b0, hi = start + len - b1, mid = hi - lo;
    if (mid > 0.0f) {
        const float m = natural;
        if (m <= 1e-5f || mid / m > 4096.0f) {
            out.push_back({lo, hi, inner0, inner1});
        } else if (adaptive) {
            const float ratio = mid / m;
            int n = int(std::floor(ratio + 1e-5f));
            const float extra = ratio - float(n);  // stretch beyond whole tiles; none at an exact multiple
            if (extra > 1e-5f && extra >= threshold) n++;
            n = std::max(1, n);
            const float step = mid / float(n);
            for (int i = 0; i < n; i++) out.push_back({lo + step * float(i), lo + step * float(i + 1), inner0, inner1});
        } else {
            // Whole tiles from the middle region's lower edge (left, bottom), as Unity lays them; the last one is
            // cropped.
            for (float a = lo; a < hi - 1e-6f; a += m) {
                const float b = a + m;
                const float c0 = std::max(a, lo), c1 = std::min(b, hi);
                if (c1 <= c0) continue;
                out.push_back({c0, c1, inner0 + (inner1 - inner0) * ((c0 - a) / m),
                               inner0 + (inner1 - inner0) * ((c1 - a) / m)});
            }
        }
    }
    if (b1 > 0.0f) out.push_back({start + len - b1, start + len, inner1, outer1});
}

}  // namespace

// SpriteRenderer draw mode Tiled: the borders stay at their size and the edges and center repeat.
void build_tiled_mesh(const Sprite* sp, const Vector2& target_size, bool adaptive, float threshold,
                      std::vector<Vector3>& pos, std::vector<Vector2>& uv, std::vector<uint16_t>& idx) {
    pos.clear();
    uv.clear();
    idx.clear();
    const float w = std::max(0.0f, target_size.x), h = std::max(0.0f, target_size.y);
    if (w <= 0.0f || h <= 0.0f) return;
    const float ppu = sp->pixels_per_unit > 0.0f ? sp->pixels_per_unit : 100.0f;
    const Vector4 outer = sp->outer_uvs(), inner = sp->inner_uvs();
    const float bl = sp->border.x / ppu, bb = sp->border.y / ppu, br = sp->border.z / ppu, bt = sp->border.w / ppu;
    const float mid_w = sp->rect.width / ppu - bl - br, mid_h = sp->rect.height / ppu - bb - bt;
    static std::vector<TileSegment> xs, ys;
    tile_axis(-sp->pivot_norm.x * w, w, mid_w, bl, br, outer.x, inner.x, inner.z, outer.z, adaptive, threshold, xs);
    tile_axis(-sp->pivot_norm.y * h, h, mid_h, bb, bt, outer.y, inner.y, inner.w, outer.w, adaptive, threshold, ys);
    if (xs.empty() || ys.empty() || xs.size() * ys.size() * 4 > 0xffffu) {
        build_sliced_mesh(sp, target_size, pos, uv, idx);  // too many tiles for 16-bit indices: stretch instead
        return;
    }
    pos.reserve(xs.size() * ys.size() * 4);
    uv.reserve(pos.capacity());
    idx.reserve(xs.size() * ys.size() * 6);
    for (const TileSegment& y : ys) {
        for (const TileSegment& x : xs) {
            const uint16_t b = uint16_t(pos.size());
            pos.push_back({x.p0, y.p0, 0});
            pos.push_back({x.p0, y.p1, 0});
            pos.push_back({x.p1, y.p1, 0});
            pos.push_back({x.p1, y.p0, 0});
            uv.push_back({x.t0, y.t0});
            uv.push_back({x.t0, y.t1});
            uv.push_back({x.t1, y.t1});
            uv.push_back({x.t1, y.t0});
            for (uint16_t k : {0, 1, 2, 0, 2, 3}) idx.push_back(uint16_t(b + k));
        }
    }
}

namespace {

// ---- SpriteMask ----
//
// Two-tier SpriteMask stencil execution per camera (sprite.h):
// - Fast path (<= 4 distinct visible sorting ranges): pre-draws all visible masks once before the scene list into
//   static stencil bits 0x80, 0x40, 0x20, 0x10 with zero mid-scene clears or redraws.
// - Dynamic path (> 4 distinct visible sorting ranges): keeps all visible masks grouped by range and materializes
//   ranges on demand into a 4-bit LRU slot cache (SpriteMaskBitCache), clearing and redrawing evicted bits (or
//   unioning 5+ overlapping ranges for one renderer into a single bit). Only kSpriteMaskBits (0xf0) are ever written
//   or cleared, keeping the low 4 bits free for uGUI's Mask.
struct SeenSpriteMask {
    const SpriteMask* mask = nullptr;
    const Sprite* sprite = nullptr;
    Matrix4 world;
    uint32_t range_idx = 0;
};

struct MaskWriteRecord {
    uint32_t seen_idx = 0;
    Material* mat = nullptr;  // exact material that wrote this mask (clear must match it, never downgrade)
};

inline int sprite_mask_slot_index(uint8_t bit) {
    switch (bit) {
        case 0x80: return 0;
        case 0x40: return 1;
        case 0x20: return 2;
        case 0x10: return 3;
        default: return -1;
    }
}

struct ActiveSpriteMaskState {
    Camera* cam = nullptr;
    std::vector<SpriteMaskRange> ranges;
    // Retained on both paths so mid-camera stencil discard (tile-based GXM scene splits) can re-materialize cleanly:
    std::vector<SeenSpriteMask> seen;
    // Populated only on the dynamic path (ranges.size() > 4):
    std::vector<uint32_t> range_offsets;  // CSR offsets into `range_masks` (size = ranges.size() + 1)
    std::vector<uint32_t> range_masks;    // indices into `seen`, grouped by range_idx
    SpriteMaskBitCache bit_cache;
    std::vector<MaskWriteRecord> slot_writes[4];  // exact {seen_idx, material} writes currently live per slot bit
    uint64_t stencil_epoch = 0;  // last observed device()->stencil_discard_epoch()
    bool dynamic = false;
    bool static_valid = true;
    bool has_custom_range = false;

    void reset_dynamic_cache() {
        bit_cache.reset();
        for (auto& w : slot_writes) w.clear();
    }

    void clear() {
        cam = nullptr;
        ranges.clear();
        seen.clear();
        range_offsets.clear();
        range_masks.clear();
        reset_dynamic_cache();
        stencil_epoch = 0;
        dynamic = false;
        static_valid = true;
        has_custom_range = false;
    }
};

ActiveSpriteMaskState g_masks;  // this camera's, while it draws

int64_t sorting_key(int32_t layer_id, int32_t order) {
    return (int64_t(assets::sorting_layer_order(uint32_t(layer_id))) << 32) + int64_t(order);
}

// The nearest active+enabled SortingGroup at or above `go` (instance id), 0 for none.
int32_t sorting_group_of(const GameObject* go) {
    SortingGroup* sg = find_enclosing_sorting_group(go);
    return sg ? sg->instance_id : 0;
}

// What the mask masks with: its sprite, or the SpriteRenderer beside it (Mask Source: Supported Renderers).
const Sprite* mask_sprite(const SpriteMask* sm) {
    if (sm->mask_source == 1 && sm->game_object) {
        for (Component* c : sm->game_object->components)
            if (c && c->class_id == ClassID::SpriteRenderer && !c->is_destroyed()) {
                const Sprite* sp = static_cast<SpriteRenderer*>(c)->sprite;
                return sp && !sp->is_destroyed() ? sp : nullptr;
            }
        return nullptr;
    }
    return sm->sprite && !sm->sprite->is_destroyed() ? sm->sprite : nullptr;
}

bool submit_with(TransientDraw& draw, Material* mat, const StencilOverride& st) {
    draw.material = mat;
    set_stencil_override(&st);
    const bool drew = submit_transient_draw(draw);
    set_stencil_override(nullptr);
    return drew;
}

bool draw_sprite_mask(const SpriteMask* sm, const Sprite* sp, const Matrix4& world, uint8_t bit,
                      bool clear_mode = false, Material* exact_clear_mat = nullptr,
                      Material** out_used_mat = nullptr) {
    if (out_used_mat) *out_used_mat = nullptr;
    if (sp->positions.empty() || sp->indices.empty()) return false;
    const uint8_t mask_bit = uint8_t(bit & kSpriteMaskBits);
    if (!mask_bit) return false;
    static PropertySheet props;
    props.clear();
    Texture* tex = (sp->texture && !sp->texture->is_destroyed()) ? static_cast<Texture*>(sp->texture)
                                                                 : static_cast<Texture*>(white_texture());
    props.set_texture(prop_main_tex(), tex);
    // A split-alpha sprite's alpha is its own texture.
    const bool split_alpha = sp->alpha_texture && !sp->alpha_texture->is_destroyed();
    if (split_alpha) props.set_texture(prop_alpha_tex(), sp->alpha_texture);
    props.set_float(prop_enable_ext_alpha(), split_alpha ? 1.0f : 0.0f);
    static const int32_t cutoff = property_id("_Cutoff");
    props.set_float(cutoff, sm->alpha_cutoff);
    StencilOverride write;
    write.stencil.enabled = true;
    write.stencil.ref = clear_mode ? 0 : mask_bit;
    write.stencil.read_mask = 0xff;
    write.stencil.write_mask = mask_bit;
    // Always; Zero on clear, Replace on write. depth_off keeps mid-scene dynamic masks identical to pre-pass masks
    // even after opaque draws have populated the depth buffer, and ensures clear covers 100% of written pixels.
    write.stencil.front = clear_mode ? gfx::StencilFace{8, 1, 1, 1} : gfx::StencilFace{8, 2, 0, 0};
    write.stencil.back = write.stencil.front;
    write.color_off = true;
    write.depth_off = true;
    Material* mat = sm->active_material(0);
    gfx::Buffer* vb = nullptr;
    gfx::Buffer* ib = nullptr;
    uint32_t vb_off = 0, ib_off = 0;
    // SpriteMask always renders the canonical sprite mesh so perforated masks never turn into solid quads.
    if (!sp->simplified_quad && sp->ensure_gpu_geometry(vb, vb_off, ib, ib_off)) {
        static const gfx::VertexAttrib kMaskAttribs[2] = {
            {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0},
            {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 2, 0, 12},
        };
        gfx::DrawCall call;
        call.streams[0] = {vb, sizeof(SpritePosUv), vb_off};
        call.stream_count = 1;
        call.attribs = kMaskAttribs;
        call.attrib_count = 2;
        call.index_buffer = ib;
        call.index32 = false;
        call.first_index = ib_off / 2;
        call.index_count = uint32_t(sp->indices.size());
        call.topology = gfx::Topology::Triangles;
        auto submit_cached = [&](Material* m) -> bool {
            set_stencil_override(&write);
            const bool drew = submit_draw_call(m, &props, nullptr, world, true, call);
            set_stencil_override(nullptr);
            return drew;
        };
        if (clear_mode && exact_clear_mat) {
            if (exact_clear_mat->is_destroyed() || !submit_cached(exact_clear_mat)) return false;
            if (out_used_mat) *out_used_mat = exact_clear_mat;
            return true;
        }
        if (mat && !mat->is_destroyed() && submit_cached(mat)) {
            if (out_used_mat) *out_used_mat = mat;
            return true;
        }
        if (Material* fallback = default_sprite_material(); fallback && fallback != mat && submit_cached(fallback)) {
            if (out_used_mat) *out_used_mat = fallback;
            return true;
        }
        return false;
    }
    const size_t vcount = sp->positions.size();
    TransientStream streams[2];
    streams[0].attrib = {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0};
    streams[0].data = sp->positions.data();
    streams[0].stride = sizeof(Vector3);
    streams[0].vertex_count = uint32_t(vcount);
    streams[1].attrib = {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 2, 1, 0};
    streams[1].data = sp->uvs.data();
    streams[1].stride = sizeof(Vector2);
    streams[1].vertex_count = uint32_t(sp->uvs.size());
    TransientDraw draw;
    draw.override_props = &props;
    draw.world = world;
    draw.streams = streams;
    draw.stream_count = 2;
    draw.indices = sp->indices.data();
    draw.index_count = uint32_t(sp->indices.size());
    draw.camera_pass_only = true;
    // On clear with an explicit writer material, use ONLY that material (never downgrade a whole-mesh fallback write
    // to a narrower alpha-clipped material).
    if (clear_mode && exact_clear_mat) {
        if (exact_clear_mat->is_destroyed() || !submit_with(draw, exact_clear_mat, write)) return false;
        if (out_used_mat) *out_used_mat = exact_clear_mat;
        return true;
    }
    // The mask's own material (Sprites/Mask: clip(alpha - _Cutoff)); where it doesn't draw (missing, or no
    // program for this device), the default sprite material, which masks the sprite's whole mesh.
    if (mat && !mat->is_destroyed() && submit_with(draw, mat, write)) {
        if (out_used_mat) *out_used_mat = mat;
        return true;
    }
    if (Material* fallback = default_sprite_material(); fallback && fallback != mat && submit_with(draw, fallback, write)) {
        if (out_used_mat) *out_used_mat = fallback;
        return true;
    }
    return false;
}

// Clears the specified subset of SpriteMask's stencil bits over the whole target, leaving all other bits untouched.
// Returns true ONLY when a full-viewport clear quad was actually emitted to the device.
bool clear_sprite_mask_bits(Camera* cam, uint8_t bits = kSpriteMaskBits, Material* fallback_mat = nullptr) {
    const uint8_t mask_bits = uint8_t(bits & kSpriteMaskBits);
    if (!mask_bits) return true;
    auto can_draw = [](Material* m) { return material_has_drawable_pass(m, true); };
    Material* def = default_sprite_material();
    Material* mat = can_draw(def) ? def : (can_draw(fallback_mat) ? fallback_mat : nullptr);
    if (!mat) return false;
    // The camera's view volume at its middle depth, in world space: slightly oversized NDC square at z = 0
    // (OpenGL-style [-1, 1] clip space -> 0.5 in D3D/GXM [0, 1]) for conservative outward coverage.
    const Matrix4 vp = camera_projection(cam) * camera_world_to_camera(cam);
    const Matrix4 inv = vp.inverse();
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(inv.m[i])) return false;
    }
    // Matrix4::inverse() returns identity on singular matrices; verify vp * inv == I within tolerance.
    const Matrix4 prod = vp * inv;
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            const float expected = (r == c) ? 1.0f : 0.0f;
            if (!std::isfinite(prod.at(r, c)) || std::fabs(prod.at(r, c) - expected) > 1e-3f) return false;
        }
    }
    static Vector3 corners[4];
    static constexpr float kOversize = 1.01f;
    static constexpr float ndc[4][2] = {
        {-kOversize, -kOversize}, {kOversize, -kOversize}, {kOversize, kOversize}, {-kOversize, kOversize}};
    for (int i = 0; i < 4; i++) {
        float v[4];
        for (int r = 0; r < 4; r++) v[r] = inv.at(r, 0) * ndc[i][0] + inv.at(r, 1) * ndc[i][1] + inv.at(r, 3);
        if (!std::isfinite(v[3]) || std::fabs(v[3]) <= 1e-6f) return false;
        const float iw = 1.0f / v[3];
        corners[i] = {v[0] * iw, v[1] * iw, v[2] * iw};
        if (!std::isfinite(corners[i].x) || !std::isfinite(corners[i].y) || !std::isfinite(corners[i].z)) return false;
        // Re-project through vp and verify conservative outward coverage of [-1, 1]^2 inside the clip volume.
        float clip[4];
        for (int r = 0; r < 4; r++) {
            clip[r] = vp.at(r, 0) * corners[i].x + vp.at(r, 1) * corners[i].y + vp.at(r, 2) * corners[i].z + vp.at(r, 3);
        }
        if (!std::isfinite(clip[0]) || !std::isfinite(clip[1]) || !std::isfinite(clip[2]) || !std::isfinite(clip[3]) ||
            clip[3] <= 1e-6f)
            return false;
        const float rx = clip[0] / clip[3];
        const float ry = clip[1] / clip[3];
        const float rz = clip[2] / clip[3];
        const float sx = ndc[i][0] < 0.0f ? -1.0f : 1.0f;
        const float sy = ndc[i][1] < 0.0f ? -1.0f : 1.0f;
        if (rx * sx < 1.0f || ry * sy < 1.0f || rz < -0.99f || rz > 0.99f) return false;
    }
    static const Vector2 uvs[4] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    static const Color colors[4] = {{1, 1, 1, 1}, {1, 1, 1, 1}, {1, 1, 1, 1}, {1, 1, 1, 1}};
    static const uint16_t indices[6] = {0, 1, 2, 0, 2, 3};
    TransientStream streams[3];
    streams[0].attrib = {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0};
    streams[0].data = corners;
    streams[0].stride = sizeof(Vector3);
    streams[0].vertex_count = 4;
    streams[1].attrib = {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 2, 1, 0};
    streams[1].data = uvs;
    streams[1].stride = sizeof(Vector2);
    streams[1].vertex_count = 4;
    streams[2].attrib = {gfx::Semantic::Color, 0, gfx::AttribFormat::Float32, 4, 2, 0};
    streams[2].data = colors;
    streams[2].stride = sizeof(Color);
    streams[2].vertex_count = 4;
    static PropertySheet props;
    props.clear();
    props.set_texture(prop_main_tex(), white_texture());
    static const int32_t cutoff = property_id("_Cutoff");
    props.set_float(cutoff, 0.0f);
    StencilOverride clear;
    clear.stencil.enabled = true;
    clear.stencil.ref = 0;
    clear.stencil.read_mask = 0xff;
    clear.stencil.write_mask = mask_bits;
    clear.stencil.front = {8, 1, 1, 1};  // Always; Zero
    clear.stencil.back = clear.stencil.front;
    clear.color_off = true;
    clear.depth_off = true;
    TransientDraw draw;
    draw.override_props = &props;
    draw.streams = streams;
    draw.stream_count = 3;
    draw.indices = indices;
    draw.index_count = 6;
    draw.camera_pass_only = true;
    if (submit_with(draw, mat, clear)) return true;
    if (mat != fallback_mat && can_draw(fallback_mat)) return submit_with(draw, fallback_mat, clear);
    return false;
}

// Pure read-only mask query for a renderer (NEVER mutates the GPU stencil buffer or SpriteMaskBitCache).
// Safe to call during batch lookahead without risking eviction of the current batch's stencil bits.
struct MaskPlan {
    int32_t interaction = 0;
    bool visible = true;
    bool tested = false;
    uint8_t static_bits = 0;
    uint32_t inline_ranges[4] = {};
    uint32_t range_count = 0;
    std::vector<uint32_t> extra_ranges;  // only populated when range_count > 4 (stores all range_count indices)

    bool dynamic_ranges_equal(const MaskPlan& o) const {
        if (range_count != o.range_count) return false;
        if (range_count <= 4) {
            for (uint32_t i = 0; i < range_count; ++i)
                if (inline_ranges[i] != o.inline_ranges[i]) return false;
            return true;
        }
        return extra_ranges == o.extra_ranges;
    }
};

bool plan_mask_test(const Renderer* r, MaskPlan& out);
bool redraw_static_masks();
bool materialize_mask_stencil(const MaskPlan& plan, StencilOverride& out, bool* out_drew_stencil = nullptr);

// Collects the SpriteMasks `cam` sees and prepares g_masks.
// <= 4 distinct sorting ranges: pre-draws all masks into static bits 0x80..0x10 (zero mid-scene work).
// > 4 distinct sorting ranges: indexes masks by range for on-demand 4-bit LRU materialization during scene draw,
// and pre-warms the first masked drawable BEFORE any opaque draws run so tile-based GPUs (Vita sceGxm) enable
// stencil retention before depth becomes live (matching the <= 4 fast path).
void prepare_sprite_masks(Camera* cam, TransformWorldCache& tcache, const std::vector<Drawable>& list) {
    g_masks.clear();
    const bool use_fast = cull_cache_enabled();
    if (use_fast) {
        if (g_active_masks.empty_in_mask(cam->culling_mask)) return;
    } else {
        g_cache_masks.refresh(ClassID::SpriteMask);
        if (g_cache_masks.empty()) return;
    }
    const bool ortho_cull = cam->orthographic && cam->game_object && cam->game_object->transform();
    Vector3 cam_pos{0, 0, 0};
    float hh = 0.0f, hw = 0.0f;
    if (ortho_cull) {
        cam_pos = cam->game_object->transform()->position();
        hh = cam->orthographic_size;
        hw = hh * camera_aspect(cam);
    }
    static std::vector<SeenSpriteMask> seen;
    seen.clear();
    auto visit_mask = [&](Component* comp) {
        auto* sm = static_cast<SpriteMask*>(comp);
        if (!sm || sm->is_destroyed() || !sm->enabled || sm->force_rendering_off) return;
        if (!sm->game_object || sm->game_object->is_destroyed() || sm->game_object->persistent_asset) return;
        if (!player::active_in_hierarchy(sm->game_object)) return;
        const Sprite* sp = mask_sprite(sm);
        if (!sp || sp->positions.empty() || sp->indices.empty()) return;
        Transform* t = sm->game_object->transform();
        if (!t) return;
        const Matrix4 world = tcache.invalidated_in_pass ? transform_local_to_world(t) : tcache.world_of(t);
        if (ortho_cull) {
            Vector3 lc, le, wc, we;
            sm->compute_local_bounds(lc, le);
            transform_aabb(world, lc, le, wc, we);
            if (std::fabs(wc.x - cam_pos.x) > hw + we.x || std::fabs(wc.y - cam_pos.y) > hh + we.y) return;
        }
        seen.push_back({sm, sp, world, 0});
    };
    if (use_fast) {
        static std::vector<Renderer*> active_masks;
        g_active_masks.collect_in_mask(cam->culling_mask, active_masks);
        for (Renderer* r : active_masks) visit_mask(r);
    } else {
        g_cache_masks.for_each_in_mask(cam->culling_mask, visit_mask);
    }
    if (seen.empty()) return;

    // A camera that cleared its stencil starts at zero; one that didn't (Don't Clear) must clear SpriteMask's bits
    // before any mask writes or tests rely on them. If clearing fails (no drawable shader or singular VP), abort
    // mask activation so renderers never read uninitialized garbage stencil bits.
    if (cam->clear_flags == 4) {
        bool cleared = clear_sprite_mask_bits(cam, kSpriteMaskBits);
        if (!cleared) {
            for (const SeenSpriteMask& m : seen) {
                Material* mat = m.mask->active_material(0);
                if (mat && clear_sprite_mask_bits(cam, kSpriteMaskBits, mat)) {
                    cleared = true;
                    break;
                }
            }
        }
        if (!cleared) {
            RWARN_ONCE("render", "Don't Clear camera could not clear SpriteMask stencil bits: skipping masks");
            return;
        }
    }

    for (SeenSpriteMask& m : seen) {
        int64_t back = INT64_MIN, front = INT64_MAX;
        if (m.mask->is_custom_range_active) {
            g_masks.has_custom_range = true;
            back = sorting_key(m.mask->back_sorting_layer_id, m.mask->back_sorting_order);
            front = sorting_key(m.mask->front_sorting_layer_id, m.mask->front_sorting_order);
        }
        // Owner IDs only disambiguate ties at a custom range's lower boundary.
        const int32_t owner = m.mask->is_custom_range_active ? m.mask->game_object->instance_id : 0;
        m.range_idx = sprite_mask_range_add(g_masks.ranges, back, front, sorting_group_of(m.mask->game_object), owner);
    }

    g_masks.cam = cam;
    g_masks.seen = seen;
    gfx::Device* dev = device();
    if (g_masks.ranges.size() <= 4) {
        g_masks.dynamic = false;
        redraw_static_masks();
        return;
    }

    // Dynamic path (> 4 distinct sorting ranges): group visible masks by range for O(masks in range) draw/clear.
    g_masks.dynamic = true;
    const size_t nr = g_masks.ranges.size();
    g_masks.range_offsets.assign(nr + 1, 0);
    for (const SeenSpriteMask& m : g_masks.seen) g_masks.range_offsets[m.range_idx + 1]++;
    for (size_t r = 0; r < nr; ++r) g_masks.range_offsets[r + 1] += g_masks.range_offsets[r];
    g_masks.range_masks.resize(g_masks.seen.size());
    static std::vector<uint32_t> write_pos;
    write_pos.assign(g_masks.range_offsets.begin(), g_masks.range_offsets.begin() + ptrdiff_t(nr));
    for (uint32_t idx = 0; idx < uint32_t(g_masks.seen.size()); ++idx) {
        const uint32_t r = g_masks.seen[idx].range_idx;
        g_masks.range_masks[write_pos[r]++] = idx;
    }
    g_masks.reset_dynamic_cache();
    g_masks.stencil_epoch = dev ? dev->stencil_discard_epoch() : 0;

    // Pre-warm the first stencil-testing drawable whose mask actually emits a GPU draw BEFORE any opaque draws run.
    // This emits a stencil write while depth is still clean, so tile-based GPUs (Vita sceGxm) start a stencil-retaining
    // scene before opaque depth writes occur (matching the <= 4 fast path) and eliminates the first cold cache miss.
    for (const Drawable& d : list) {
        if (d.kind != Drawable::SpriteR && d.kind != Drawable::ParticleR && d.kind != Drawable::TilemapR &&
            d.kind != Drawable::ShapeR && d.kind != Drawable::LineR && d.kind != Drawable::TrailR)
            continue;
        auto* r = static_cast<const Renderer*>(d.obj);
        if (r->mask_interaction != 1 && r->mask_interaction != 2) continue;
        MaskPlan prewarm_plan;
        if (plan_mask_test(r, prewarm_plan) && prewarm_plan.tested) {
            StencilOverride prewarm_st;
            bool drew_stencil = false;
            materialize_mask_stencil(prewarm_plan, prewarm_st, &drew_stencil);
            if (drew_stencil) break;
        }
    }
}

bool plan_mask_test(const Renderer* r, MaskPlan& out) {
    out.interaction = r->mask_interaction;
    out.visible = true;
    out.tested = false;
    out.static_bits = 0;
    out.range_count = 0;
    if (!out.extra_ranges.empty()) out.extra_ranges.clear();
    if (r->mask_interaction != 1 && r->mask_interaction != 2) return true;
    if (g_masks.ranges.empty()) {
        out.visible = (r->mask_interaction == 2);
        return out.visible;
    }
    const int64_t key = g_masks.has_custom_range ? sorting_key(r->sorting_layer_id, r->sorting_order) : 0;
    const int32_t group = sorting_group_of(r->game_object);
    const int32_t go_id = r->game_object ? r->game_object->instance_id : 0;
    if (!g_masks.has_custom_range && g_masks.ranges.size() == 1) {
        const auto& range = g_masks.ranges.front();
        out.tested = group == range.group;
        out.static_bits = out.tested ? range.bit : 0;
        out.visible = out.tested || r->mask_interaction == 2;
        return out.visible;
    }
    if (!g_masks.dynamic) {
        gfx::StencilState st;
        out.visible = sprite_mask_stencil(r->mask_interaction, key, group, g_masks.ranges, &st, go_id);
        out.tested = st.enabled;
        out.static_bits = st.enabled ? st.read_mask : 0;
        return out.visible;
    }
    static std::vector<uint32_t> active_scratch;
    sprite_mask_active_ranges(key, group, g_masks.ranges, active_scratch, go_id);
    out.range_count = uint32_t(active_scratch.size());
    if (out.range_count == 0) {
        out.visible = (r->mask_interaction == 2);
        return out.visible;
    }
    if (out.range_count <= 4) {
        for (uint32_t i = 0; i < out.range_count; ++i) out.inline_ranges[i] = active_scratch[i];
    } else {
        out.extra_ranges = active_scratch;
    }
    out.tested = true;
    return true;
}

inline bool mask_plans_batch_compatible(const MaskPlan& a, const MaskPlan& b) {
    if (!a.visible || !b.visible) return false;
    if (a.tested != b.tested) return false;
    if (!a.tested) return true;
    if (a.interaction != b.interaction) return false;
    if (!g_masks.dynamic) return a.static_bits == b.static_bits;
    return a.dynamic_ranges_equal(b);
}

// Draws (or re-draws) all static (<= 4 ranges) masks into their fixed bits, verifying that no tile-based
// stencil discard occurred across the full pass. Retries once after clearing post-discard writes; on persistent
// discard or unrecoverable post-discard clear failure, marks g_masks.static_valid = false so callers fail closed.
bool redraw_static_masks() {
    gfx::Device* dev = device();
    auto cur_epoch = [&]() -> uint64_t { return dev ? dev->stencil_discard_epoch() : 0; };
    static std::vector<MaskWriteRecord> post_discard_writes;

    for (int attempt = 0; attempt < 2; ++attempt) {
        const uint64_t attempt_epoch = cur_epoch();
        uint64_t latest_epoch = attempt_epoch;
        post_discard_writes.clear();

        for (uint32_t idx = 0; idx < uint32_t(g_masks.seen.size()); ++idx) {
            const uint64_t before = cur_epoch();
            if (before != latest_epoch) {
                latest_epoch = before;
                post_discard_writes.clear();
            }
            const SeenSpriteMask& m = g_masks.seen[idx];
            const uint8_t bit = g_masks.ranges[m.range_idx].bit;
            Material* used_mat = nullptr;
            const bool drew = draw_sprite_mask(m.mask, m.sprite, m.world, bit, false, nullptr, &used_mat);
            const uint64_t after = cur_epoch();
            if (after != latest_epoch) {
                latest_epoch = after;
                post_discard_writes.clear();
                if (drew) post_discard_writes.push_back({idx, used_mat});
            } else if (latest_epoch != attempt_epoch && drew) {
                post_discard_writes.push_back({idx, used_mat});
            }
        }

        const uint64_t final_epoch = cur_epoch();
        if (final_epoch == attempt_epoch) {
            g_masks.stencil_epoch = final_epoch;
            g_masks.static_valid = true;
            return true;
        }

        // Discard occurred mid-redraw: clear any post-discard writes with their exact writer material before retrying.
        bool clean_ok = true;
        if (!post_discard_writes.empty() && final_epoch == latest_epoch) {
            uint8_t written_bits = 0;
            for (const MaskWriteRecord& w : post_discard_writes)
                written_bits |= g_masks.ranges[g_masks.seen[w.seen_idx].range_idx].bit;
            if (!clear_sprite_mask_bits(g_masks.cam, written_bits)) {
                for (const MaskWriteRecord& w : post_discard_writes) {
                    const SeenSpriteMask& m = g_masks.seen[w.seen_idx];
                    const uint8_t bit = g_masks.ranges[m.range_idx].bit;
                    clean_ok &= draw_sprite_mask(m.mask, m.sprite, m.world, bit, /*clear_mode=*/true,
                                                 /*exact_clear_mat=*/w.mat);
                }
            }
        }
        const uint64_t post_clean_epoch = cur_epoch();
        if (post_clean_epoch != final_epoch) clean_ok = true;  // hardware wiped stencil again
        g_masks.stencil_epoch = post_clean_epoch;
        if (!clean_ok) {
            g_masks.static_valid = false;
            return false;
        }
    }

    g_masks.stencil_epoch = cur_epoch();
    g_masks.static_valid = false;
    return false;
}

// Detects mid-camera stencil discards from tile-based backends (Vita sceGxm non-storing scene splits) and
// invalidates/re-draws cached SpriteMask stencil contents before the next masked renderer tests them.
void sync_stencil_epoch() {
    gfx::Device* dev = device();
    const uint64_t cur = dev ? dev->stencil_discard_epoch() : 0;
    if (cur == g_masks.stencil_epoch) return;
    g_masks.stencil_epoch = cur;
    if (!g_masks.dynamic) {
        redraw_static_masks();
    } else {
        // Non-storing scene end resets hardware stencil to background 0, so every slot (including poisoned ones) is clean.
        g_masks.reset_dynamic_cache();
    }
}

// Materializes `plan` into the GPU stencil buffer (on the dynamic > 4 ranges path) and fills `out`.
// Must only be called immediately before submitting a draw (never during batch lookahead).
// Returns false if the renderer must not draw (invisible, static masks invalid, or stencil slots poisoned/discarded).
bool materialize_mask_stencil(const MaskPlan& plan, StencilOverride& out, bool* out_drew_stencil) {
    out = StencilOverride{};
    if (out_drew_stencil) *out_drew_stencil = false;
    if (!plan.visible) return false;
    if (!plan.tested) return true;
    sync_stencil_epoch();
    uint8_t bits = 0;
    if (!g_masks.dynamic) {
        if (!g_masks.static_valid) {
            out = StencilOverride{};
            return false;  // fail closed: static mask redraw suffered persistent discard or unrecoverable clear
        }
        bits = plan.static_bits;
    } else {
        static std::vector<uint32_t> active_scratch;
        if (plan.range_count <= 4) {
            active_scratch.assign(plan.inline_ranges, plan.inline_ranges + plan.range_count);
        } else {
            active_scratch = plan.extra_ranges;
        }
        struct PostDiscardWrite {
            uint32_t seen_idx = 0;
            uint8_t bit = 0;
            Material* mat = nullptr;
        };
        static std::vector<PostDiscardWrite> post_discard_writes;

        gfx::Device* dev = device();
        auto cur_epoch = [&]() -> uint64_t { return dev ? dev->stencil_discard_epoch() : 0; };
        bool drew_any = false;

        for (int attempt = 0; attempt < 2; ++attempt) {
            const uint64_t attempt_epoch = cur_epoch();
            uint64_t latest_epoch = attempt_epoch;
            post_discard_writes.clear();

            auto clear_slot = [&](uint8_t bit, const std::vector<uint32_t>& /*old_ranges*/) -> bool {
                const int s = sprite_mask_slot_index(bit);
                if (s < 0) return false;
                auto& writes = g_masks.slot_writes[s];
                if (writes.empty()) return true;
                bool tried_fullscreen = false;
                if (writes.size() > 4) {
                    tried_fullscreen = true;
                    if (clear_sprite_mask_bits(g_masks.cam, bit)) {
                        drew_any = true;
                        writes.clear();
                        return true;
                    }
                }
                bool all_cleared = true;
                for (const MaskWriteRecord& rec : writes) {
                    const SeenSpriteMask& m = g_masks.seen[rec.seen_idx];
                    const bool drew = draw_sprite_mask(m.mask, m.sprite, m.world, bit, /*clear_mode=*/true,
                                                       /*exact_clear_mat=*/rec.mat);
                    drew_any |= drew;
                    all_cleared &= drew;
                }
                if (all_cleared) {
                    writes.clear();
                    return true;
                }
                if (!tried_fullscreen && clear_sprite_mask_bits(g_masks.cam, bit)) {
                    drew_any = true;
                    writes.clear();
                    return true;
                }
                writes.clear();
                RWARN_ONCE("render", "SpriteMask stencil bit clear failed: poisoning slot for this camera pass");
                return false;
            };
            auto draw_range = [&](uint32_t range_idx, uint8_t bit) {
                const int s = sprite_mask_slot_index(bit);
                const uint32_t begin = g_masks.range_offsets[range_idx];
                const uint32_t end = g_masks.range_offsets[range_idx + 1];
                for (uint32_t k = begin; k < end; ++k) {
                    const uint64_t before = cur_epoch();
                    if (before != latest_epoch) {
                        latest_epoch = before;
                        post_discard_writes.clear();
                    }
                    const uint32_t seen_idx = g_masks.range_masks[k];
                    const SeenSpriteMask& m = g_masks.seen[seen_idx];
                    Material* used_mat = nullptr;
                    const bool drew = draw_sprite_mask(m.mask, m.sprite, m.world, bit, /*clear_mode=*/false, nullptr,
                                                       &used_mat);
                    if (drew) {
                        drew_any = true;
                        if (s >= 0) g_masks.slot_writes[s].push_back({seen_idx, used_mat});
                    }
                    const uint64_t after = cur_epoch();
                    if (after != latest_epoch) {
                        latest_epoch = after;
                        post_discard_writes.clear();
                        if (drew) post_discard_writes.push_back({seen_idx, bit, used_mat});
                    } else if (latest_epoch != attempt_epoch && drew) {
                        post_discard_writes.push_back({seen_idx, bit, used_mat});
                    }
                }
            };

            bits = g_masks.bit_cache.materialize(active_scratch, clear_slot, draw_range);
            const uint64_t final_epoch = cur_epoch();
            if (final_epoch == attempt_epoch) {
                g_masks.stencil_epoch = final_epoch;
                break;
            }

            // A stencil discard occurred mid-materialization: clear (or poison) any physical bits written after
            // the last discard using their exact writer material before resetting the cache.
            uint8_t dirty_bits_to_poison = 0;
            if (!post_discard_writes.empty() && final_epoch == latest_epoch) {
                uint8_t written_bits = 0;
                for (const PostDiscardWrite& w : post_discard_writes) written_bits |= w.bit;
                if (!clear_sprite_mask_bits(g_masks.cam, written_bits)) {
                    for (const PostDiscardWrite& w : post_discard_writes) {
                        const SeenSpriteMask& m = g_masks.seen[w.seen_idx];
                        if (!draw_sprite_mask(m.mask, m.sprite, m.world, w.bit, /*clear_mode=*/true,
                                              /*exact_clear_mat=*/w.mat)) {
                            dirty_bits_to_poison |= w.bit;
                        }
                    }
                }
            }
            const uint64_t post_clean_epoch = cur_epoch();
            if (post_clean_epoch != final_epoch) dirty_bits_to_poison = 0;  // hardware wiped stencil again
            g_masks.stencil_epoch = post_clean_epoch;
            g_masks.reset_dynamic_cache();
            for (uint8_t b : {uint8_t(0x80), uint8_t(0x40), uint8_t(0x20), uint8_t(0x10)}) {
                if (dirty_bits_to_poison & b) g_masks.bit_cache.poison_bit(b);
            }

            if (attempt + 1 == 2) {
                // Second consecutive discard during materialization: fail closed rather than accepting incomplete masks.
                bits = 0;
                break;
            }
        }

        if (out_drew_stencil) *out_drew_stencil = drew_any;
        if (!bits) {
            // Fail closed: all 4 stencil slots poisoned or persistent mid-materialization discard.
            out = StencilOverride{};
            return false;
        }
    }
    return sprite_mask_stencil_for_bits(plan.interaction, bits, &out.stencil);
}

bool mask_test(const Renderer* r, StencilOverride& out) {
    MaskPlan plan;
    if (!plan_mask_test(r, plan)) {
        out = StencilOverride{};
        return false;
    }
    return materialize_mask_stencil(plan, out);
}

// Draws `draw_fn` under the renderer's mask test: nothing when it can't show.
template <class F>
void with_mask_test(const Renderer* r, F&& draw_fn) {
    if (r->mask_interaction != 1 && r->mask_interaction != 2) {
        draw_fn();
        return;
    }
    StencilOverride masked;
    if (!mask_test(r, masked)) return;
    if (masked.stencil.enabled) set_stencil_override(&masked);
    draw_fn();
    if (masked.stencil.enabled) set_stencil_override(nullptr);
}

bool sprite_zero_alpha_cull_enabled() {
    static int on = -1;
    if (on < 0) {
        on = env_switch("RADICAL_SPRITE_ZERO_ALPHA_CULL", true);
        if (!on) RLOG("render", "zero-alpha sprite culling off (RADICAL_SPRITE_ZERO_ALPHA_CULL=0)");
    }
    return on != 0;
}

inline bool texture_may_hold_non_finite(const Texture2D* t) {
    if (!t || t->is_destroyed()) return false;
    if (t->pixel_format == gfx::Format::RGBA16F || t->pixel_format == gfx::Format::RGBA32F) return true;
    // Unity TextureFormat: RHalf(15), RGHalf(16), RGBAHalf(17), RFloat(18), RGFloat(19), RGBAFloat(20), BC6H(24).
    const int32_t f = t->texture_format;
    return (f >= 15 && f <= 20) || f == 24;
}

constexpr float kMaxZeroAlphaColorChannel = 128.0f;

inline bool zero_alpha_channel_bounded(float v) {
    return std::isfinite(v) && std::fabs(v) <= kMaxZeroAlphaColorChannel;
}

// Fast per-sprite precondition for provably no-op zero-alpha sprite culling: exact color.a == 0.0f
// (negative alpha can produce positive premultiplied RGB when paired with negative RGB or write negative
// alpha on float targets), bounded finite RGB (|c| <= 128 so color.rgb * _Color.rgb <= 16384 < 65504 in
// FP16/FP32, preventing Inf * 0 = NaN), no MaterialPropertyBlock overrides, and non-floating-point sprite
// textures.
inline bool sprite_has_zero_alpha_candidate(const SpriteRenderer* sr) {
    if (!sr || sr->color.a != 0.0f) return false;
    if (!zero_alpha_channel_bounded(sr->color.r) || !zero_alpha_channel_bounded(sr->color.g) ||
        !zero_alpha_channel_bounded(sr->color.b))
        return false;
    if (const PropertySheet* pb = sr->property_block_if_any(); pb && !pb->all().empty()) return false;
    if (const Sprite* sp = sr->sprite; sp && !sp->is_destroyed()) {
        // Exclude split-alpha and secondary-texture sprites: split-alpha sets _EnableExternalAlpha = 1 at
        // draw time, which can recompute property-driven pipeline state (e.g. ZWrite [_EnableExternalAlpha]).
        if (sp->alpha_texture && !sp->alpha_texture->is_destroyed()) return false;
        if (!sp->secondary_textures.empty()) return false;
        if (texture_may_hold_non_finite(sp->texture)) return false;
    }
    return true;
}

inline bool stencil_override_writes(const StencilOverride* ovr) {
    if (!ovr || !ovr->stencil.enabled || ovr->stencil.write_mask == 0) return false;
    const auto& f = ovr->stencil.front;
    const auto& b = ovr->stencil.back;
    return f.pass != 0 || f.fail != 0 || f.zfail != 0 || b.pass != 0 || b.fail != 0 || b.zfail != 0;
}

inline bool sprite_is_zero_alpha_noop(const SpriteRenderer* sr, const Material* mat,
                                      const StencilOverride* pretested_stencil = nullptr) {
    if (!sprite_zero_alpha_cull_enabled()) return false;
    if (!sprite_has_zero_alpha_candidate(sr)) return false;
    if (stencil_override_writes(pretested_stencil)) return false;
    return material_allows_zero_alpha_sprite_cull(mat);
}


// Bounded persistent GPU geometry cache for static Sliced/Tiled SpriteRenderers (draw_mode == 1 or 2).
// Avoids rebuilding dense tiled meshes (e.g. map backgrounds with thousands of vertices) and uploading
// transient VB/IB ring copies every frame while keying strictly on every input read by build_sliced_mesh /
// build_tiled_mesh. Promotes on the second distinct frame seen unchanged so animated-size sprites never
// churn pooled geometry pages.
struct TiledSlicedSpriteGpuCache {
    static constexpr size_t kMaxTotalBytes = 512u << 10;
    static constexpr size_t kMaxSingleBytes = 240u << 10;  // below geometry_pool::kDedicated (256 KiB)
    static constexpr size_t kMaxEntries = 64;
    static constexpr size_t kHashSlots = 128;
    static constexpr uint16_t kEmptySlot = 0xffffu;
    static constexpr int kIdleFrames = 15;

    struct Key {
        const Sprite* sp = nullptr;
        uint32_t sp_creation = 0;
        uint32_t sp_geo_ver = 0;
        int32_t draw_mode = 0;
        bool adaptive = false;
        Vector2 size{0, 0};
        float adaptive_threshold = 0.0f;
        float ppu = 0.0f;
        Vector2 pivot_norm{0, 0};
        Vector4 border{0, 0, 0, 0};
        float rect_w = 0.0f;
        float rect_h = 0.0f;
        Vector4 outer_uv{0, 0, 0, 0};
        Vector4 inner_uv{0, 0, 0, 0};

        static uint32_t fbits(float v) {
            uint32_t b = 0;
            std::memcpy(&b, &v, sizeof(b));
            return b;
        }
        static bool feq(float a, float b) { return fbits(a) == fbits(b); }
        static uint64_t hmix(uint64_t h, uint64_t v) { return (h ^ v) * 1099511628211ull; }

        static Key make(const Sprite* sp, const SpriteRenderer* sr) {
            Key k;
            k.sp = sp;
            k.sp_creation = sp->creation;
            k.sp_geo_ver = sp->gpu_geo_.geo_ver;
            k.draw_mode = sr->draw_mode;
            k.adaptive = (sr->draw_mode == 2 && sr->tile_mode == 1);
            k.size = sr->size;
            k.adaptive_threshold = k.adaptive ? sr->adaptive_mode_threshold : 0.0f;
            k.ppu = sp->pixels_per_unit;
            k.pivot_norm = sp->pivot_norm;
            k.border = sp->border;
            k.rect_w = sp->rect.width;
            k.rect_h = sp->rect.height;
            k.outer_uv = sp->outer_uvs();
            k.inner_uv = sp->inner_uvs();
            return k;
        }

        uint64_t hash() const {
            uint64_t h = 14695981039346656037ull;
            h = hmix(h, uintptr_t(sp));
            h = hmix(h, sp_creation);
            h = hmix(h, sp_geo_ver);
            h = hmix(h, uint64_t(uint32_t(draw_mode)) | (uint64_t(adaptive ? 1u : 0u) << 32));
            h = hmix(h, uint64_t(fbits(size.x)) | (uint64_t(fbits(size.y)) << 32));
            h = hmix(h, uint64_t(fbits(adaptive_threshold)) | (uint64_t(fbits(ppu)) << 32));
            h = hmix(h, uint64_t(fbits(outer_uv.x)) | (uint64_t(fbits(outer_uv.z)) << 32));
            h = hmix(h, uint64_t(fbits(inner_uv.x)) | (uint64_t(fbits(inner_uv.z)) << 32));
            return h;
        }

        bool operator==(const Key& o) const {
            return sp == o.sp && sp_creation == o.sp_creation && sp_geo_ver == o.sp_geo_ver &&
                   draw_mode == o.draw_mode && adaptive == o.adaptive && feq(size.x, o.size.x) &&
                   feq(size.y, o.size.y) && feq(adaptive_threshold, o.adaptive_threshold) && feq(ppu, o.ppu) &&
                   feq(pivot_norm.x, o.pivot_norm.x) && feq(pivot_norm.y, o.pivot_norm.y) &&
                   feq(border.x, o.border.x) && feq(border.y, o.border.y) && feq(border.z, o.border.z) &&
                   feq(border.w, o.border.w) && feq(rect_w, o.rect_w) && feq(rect_h, o.rect_h) &&
                   feq(outer_uv.x, o.outer_uv.x) && feq(outer_uv.y, o.outer_uv.y) && feq(outer_uv.z, o.outer_uv.z) &&
                   feq(outer_uv.w, o.outer_uv.w) && feq(inner_uv.x, o.inner_uv.x) && feq(inner_uv.y, o.inner_uv.y) &&
                   feq(inner_uv.z, o.inner_uv.z) && feq(inner_uv.w, o.inner_uv.w);
        }
    };

    struct Entry {
        uint64_t hash = 0;
        Key key;
        const Texture* tex = nullptr;
        int last_seen_frame = -1;
        uint32_t stable_frames = 0;
        geometry::Span vb;
        geometry::Span ib;
        uint32_t vb_bytes = 0;
        uint32_t ib_bytes = 0;
        uint32_t index_count = 0;
        bool promoted = false;
        bool promote_failed = false;
    };

    const gfx::Device* dev = nullptr;
    uint64_t pool_gen = 0;
    size_t total_gpu_bytes = 0;
    int last_prune_frame = -1;
    std::vector<Entry> entries;
    uint16_t hash_table[kHashSlots];

    TiledSlicedSpriteGpuCache() { std::fill_n(hash_table, kHashSlots, kEmptySlot); }

    void rebuild_hash() {
        std::fill_n(hash_table, kHashSlots, kEmptySlot);
        for (uint16_t idx = 0; idx < uint16_t(entries.size()); ++idx) {
            size_t s = size_t(entries[idx].hash) & (kHashSlots - 1);
            while (hash_table[s] != kEmptySlot) s = (s + 1) & (kHashSlots - 1);
            hash_table[s] = idx;
        }
    }

    void release_entry_gpu(Entry& e) {
        if (e.vb.valid()) {
            geometry::release(gfx::BufferKind::Vertex, e.vb, e.vb_bytes);
            e.vb = {};
        }
        if (e.ib.valid()) {
            geometry::release(gfx::BufferKind::Index, e.ib, e.ib_bytes);
            e.ib = {};
        }
        const size_t freed = size_t(e.vb_bytes) + size_t(e.ib_bytes);
        total_gpu_bytes = (freed <= total_gpu_bytes) ? (total_gpu_bytes - freed) : 0;
        e.vb_bytes = 0;
        e.ib_bytes = 0;
        e.index_count = 0;
        e.promoted = false;
    }

    void clear() {
        for (Entry& e : entries) release_entry_gpu(e);
        entries.clear();
        std::fill_n(hash_table, kHashSlots, kEmptySlot);
        total_gpu_bytes = 0;
        dev = nullptr;
        pool_gen = 0;
        last_prune_frame = -1;
    }

    void sync_context(const gfx::Device* cur_dev, int cur_frame) {
        const uint64_t cur_pgen = geometry::pool_generation();
        if (dev != cur_dev || pool_gen != cur_pgen) {
            clear();
            dev = cur_dev;
            pool_gen = cur_pgen;
        }
        if (!entries.empty() && cur_frame != last_prune_frame &&
            (cur_frame < last_prune_frame || cur_frame - last_prune_frame >= 10)) {
            last_prune_frame = cur_frame;
            bool removed = false;
            for (size_t i = 0; i < entries.size();) {
                if (cur_frame - entries[i].last_seen_frame > kIdleFrames) {
                    release_entry_gpu(entries[i]);
                    entries[i] = std::move(entries.back());
                    entries.pop_back();
                    removed = true;
                } else {
                    ++i;
                }
            }
            if (removed) rebuild_hash();
        }
    }

    void evict_matching_texture(const Texture* t) {
        if (!t || entries.empty()) return;
        bool removed = false;
        for (size_t i = 0; i < entries.size();) {
            if (entries[i].tex == t) {
                release_entry_gpu(entries[i]);
                entries[i] = std::move(entries.back());
                entries.pop_back();
                removed = true;
            } else {
                ++i;
            }
        }
        if (removed) rebuild_hash();
    }

    template <typename Gone>
    void evict_matching_sprites(const Gone& gone) {
        if (entries.empty()) return;
        bool removed = false;
        for (size_t i = 0; i < entries.size();) {
            if (gone(entries[i].key.sp)) {
                release_entry_gpu(entries[i]);
                entries[i] = std::move(entries.back());
                entries.pop_back();
                removed = true;
            } else {
                ++i;
            }
        }
        if (removed) rebuild_hash();
    }

    template <typename TexGone, typename SpriteGone>
    void evict_matching_assets(bool check_tex, const TexGone& tex_gone, bool check_sp, const SpriteGone& sp_gone) {
        if (entries.empty()) return;
        bool removed = false;
        for (size_t i = 0; i < entries.size();) {
            if ((check_tex && tex_gone(entries[i].tex)) || (check_sp && sp_gone(entries[i].key.sp))) {
                release_entry_gpu(entries[i]);
                entries[i] = std::move(entries.back());
                entries.pop_back();
                removed = true;
            } else {
                ++i;
            }
        }
        if (removed) rebuild_hash();
    }

    bool make_room_for(size_t need_bytes, int cur_frame, const Entry* keep) {
        if (need_bytes > kMaxSingleBytes || need_bytes > kMaxTotalBytes) return false;
        while (total_gpu_bytes + need_bytes > kMaxTotalBytes) {
            Entry* victim = nullptr;
            for (Entry& e : entries) {
                if (&e == keep || !e.promoted || e.last_seen_frame == cur_frame) continue;
                if (!victim || e.last_seen_frame < victim->last_seen_frame) victim = &e;
            }
            if (!victim) return false;
            release_entry_gpu(*victim);
            victim->stable_frames = 0;
        }
        return true;
    }

    // Attempts to fetch (or promote on 2nd distinct frame) pooled SpritePosUv VB + uint16 IB for a
    // draw_mode == 1/2 SpriteRenderer. When returning false, `out_built` indicates whether scratch_pos/uv/idx
    // were already populated so the caller does not rebuild the mesh twice.
    bool acquire(const Sprite* sp, const SpriteRenderer* sr, int cur_frame, gfx::Buffer*& out_vb, uint32_t& out_vb_off,
                 gfx::Buffer*& out_ib, uint32_t& out_ib_off, uint32_t& out_icount, std::vector<Vector3>& scratch_pos,
                 std::vector<Vector2>& scratch_uv, std::vector<uint16_t>& scratch_idx, bool& out_built) {
        out_built = false;
        gfx::Device* cur_dev = device();
        if (!cur_dev || !sp || !sr || sr->size.x <= 0.0f || sr->size.y <= 0.0f) return false;
        sync_context(cur_dev, cur_frame);
        const Key key = Key::make(sp, sr);
        const uint64_t h = key.hash();
        Entry* entry = nullptr;
        size_t slot = size_t(h) & (kHashSlots - 1);
        while (hash_table[slot] != kEmptySlot) {
            Entry& e = entries[hash_table[slot]];
            if (e.hash == h && e.key == key) {
                entry = &e;
                break;
            }
            slot = (slot + 1) & (kHashSlots - 1);
        }
        if (entry) {
            if (entry->last_seen_frame != cur_frame) {
                entry->last_seen_frame = cur_frame;
                if (entry->stable_frames < 0xffffffffu) ++entry->stable_frames;
            }
            if (entry->promoted) {
                gfx::Buffer* vb = geometry::buffer(gfx::BufferKind::Vertex, entry->vb.page);
                gfx::Buffer* ib = geometry::buffer(gfx::BufferKind::Index, entry->ib.page);
                if (vb && ib) {
                    out_vb = vb;
                    out_vb_off = entry->vb.offset;
                    out_ib = ib;
                    out_ib_off = entry->ib.offset;
                    out_icount = entry->index_count;
                    return true;
                }
                release_entry_gpu(*entry);
            }
            if (entry->stable_frames >= 2u && !entry->promote_failed) {
                if (sr->draw_mode == 2) {
                    build_tiled_mesh(sp, sr->size, sr->tile_mode == 1, sr->adaptive_mode_threshold, scratch_pos,
                                     scratch_uv, scratch_idx);
                } else {
                    build_sliced_mesh(sp, sr->size, scratch_pos, scratch_uv, scratch_idx);
                }
                out_built = true;
                const size_t vc = scratch_pos.size();
                const size_t ic = scratch_idx.size();
                if (vc == 0 || ic == 0) return false;
                const size_t vbytes = vc * sizeof(SpritePosUv);
                const size_t ibytes = ic * sizeof(uint16_t);
                if (make_room_for(vbytes + ibytes, cur_frame, entry)) {
                    static std::vector<SpritePosUv> pack_v;
                    pack_v.resize(vc);
                    for (size_t k = 0; k < vc; ++k) {
                        pack_v[k].pos = scratch_pos[k];
                        pack_v[k].uv = scratch_uv[k];
                    }
                    geometry::Span vbs, ibs;
                    if (geometry::alloc(gfx::BufferKind::Vertex, pack_v.data(), vbytes, vbs)) {
                        if (geometry::alloc(gfx::BufferKind::Index, scratch_idx.data(), ibytes, ibs)) {
                            entry->vb = vbs;
                            entry->ib = ibs;
                            entry->vb_bytes = uint32_t(vbytes);
                            entry->ib_bytes = uint32_t(ibytes);
                            entry->index_count = uint32_t(ic);
                            entry->promoted = true;
                            total_gpu_bytes += vbytes + ibytes;
                            gfx::Buffer* vb = geometry::buffer(gfx::BufferKind::Vertex, vbs.page);
                            gfx::Buffer* ib = geometry::buffer(gfx::BufferKind::Index, ibs.page);
                            if (vb && ib) {
                                out_vb = vb;
                                out_vb_off = vbs.offset;
                                out_ib = ib;
                                out_ib_off = ibs.offset;
                                out_icount = entry->index_count;
                                return true;
                            }
                            release_entry_gpu(*entry);
                        } else {
                            geometry::release(gfx::BufferKind::Vertex, vbs, vbytes);
                            entry->promote_failed = true;
                        }
                    } else {
                        entry->promote_failed = true;
                    }
                } else {
                    entry->promote_failed = true;
                }
            }
            return false;
        }
        // Track new candidate (evicting oldest idle entry if full).
        if (entries.size() >= kMaxEntries) {
            size_t oldest_idx = SIZE_MAX;
            int oldest_f = cur_frame;
            for (size_t ei = 0; ei < entries.size(); ++ei) {
                if (entries[ei].last_seen_frame < oldest_f) {
                    oldest_f = entries[ei].last_seen_frame;
                    oldest_idx = ei;
                }
            }
            if (oldest_idx != SIZE_MAX) {
                release_entry_gpu(entries[oldest_idx]);
                entries[oldest_idx] = std::move(entries.back());
                entries.pop_back();
                rebuild_hash();
            }
        }
        if (entries.size() < kMaxEntries) {
            Entry ne;
            ne.hash = h;
            ne.key = key;
            ne.tex = sp->texture;
            ne.last_seen_frame = cur_frame;
            ne.stable_frames = 1;
            const uint16_t idx = uint16_t(entries.size());
            size_t s = size_t(h) & (kHashSlots - 1);
            while (hash_table[s] != kEmptySlot) s = (s + 1) & (kHashSlots - 1);
            hash_table[s] = idx;
            entries.push_back(std::move(ne));
        }
        return false;
    }
};

TiledSlicedSpriteGpuCache g_tiled_sliced_sprites;

void draw_sprite_renderer(const SpriteRenderer* sr, const Matrix4& world, Material* resolved_mat = nullptr,
                          const StencilOverride* pretested_stencil = nullptr,
                          const MaskPlan* preplanned_mask = nullptr,
                          TransformWorldCache* tcache = nullptr,
                          uint32_t world_idx = TransformWorldCache::kInvalid, bool prechecked = false,
                          int prechecked_flip_static = -1) {
    if (!sr || sr->is_destroyed() || !sr->enabled || sr->force_rendering_off) return;
    if (!sr->sprite || sr->sprite->is_destroyed() || !sr->game_object) return;

    Material* mat = resolved_mat ? resolved_mat : sr->active_material_0();
    if (!mat) mat = default_sprite_material();
    if (!mat || mat->is_destroyed() || !mat->shader || mat->shader->is_destroyed() || !mat->shader->data) return;
    if (!prechecked) {
        if (sprite_is_zero_alpha_noop(sr, mat, pretested_stencil)) return;
        if (!material_has_drawable_pass(mat, true)) return;
    }

    // Early mask visibility check before any sliced/tiled mesh build, flip copy, or transient buffer upload.
    StencilOverride local_stencil;
    const StencilOverride* active_stencil = nullptr;
    if (pretested_stencil) {
        if (pretested_stencil->stencil.enabled) active_stencil = pretested_stencil;
    } else if (preplanned_mask) {
        if (!materialize_mask_stencil(*preplanned_mask, local_stencil)) return;
        if (local_stencil.stencil.enabled) active_stencil = &local_stencil;
    } else if (sr->mask_interaction == 1 || sr->mask_interaction == 2) {
        if (!mask_test(sr, local_stencil)) return;
        if (local_stencil.stencil.enabled) active_stencil = &local_stencil;
    }

    const Sprite* sp = sr->sprite;
    const bool fx = sr->flip_x;
    const bool fy = sr->flip_y;

    // Both D3D11 and GXM supply constant (1,1,1,1) for an omitted COLOR attribute; skip building and
    // uploading a per-vertex color stream when the sprite's tint is opaque white.
    const bool white_tint = sr->color.r == 1.0f && sr->color.g == 1.0f && sr->color.b == 1.0f && sr->color.a == 1.0f;

    // Fast path for plain sprites (no MPB, no split alpha, no secondary textures): pass main_tex
    // directly to submit_plain_sprite_draw, avoiding any PropertySheet mutation or lookup.
    // Non-plain sprites route through submit_sprite_draw_with_overrides so compiled PassDrawPlans
    // patch only the overridden uniforms/textures without copying a PropertySheet.
    const PropertySheet* pb = sr->property_block_if_any();
    const bool has_pb = pb && !pb->all().empty();
    Texture* alpha_tex = (sp->alpha_texture && !sp->alpha_texture->is_destroyed()) ? sp->alpha_texture : nullptr;
    Texture* main_tex = (sp->texture && !sp->texture->is_destroyed()) ? static_cast<Texture*>(sp->texture)
                                                                      : static_cast<Texture*>(white_texture());
    SpriteSecondaryTexRef sec_stack[8];
    static std::vector<SpriteSecondaryTexRef> sec_heap;
    const SpriteSecondaryTexRef* sec_ptr = nullptr;
    size_t sec_count = 0;
    if (!sp->secondary_textures.empty()) {
        for (const Sprite::SecondaryTexture& st : sp->secondary_textures) {
            if (st.name.empty() || !st.texture || st.texture->is_destroyed()) continue;
            if (st.prop_id == 0) st.prop_id = property_id(st.name);
            if (sec_count < 8) {
                sec_stack[sec_count++] = {st.prop_id, st.texture};
            } else {
                if (sec_count == 8) sec_heap.assign(sec_stack, sec_stack + 8);
                sec_heap.push_back({st.prop_id, st.texture});
                ++sec_count;
            }
        }
        sec_ptr = (sec_count > 8) ? sec_heap.data() : sec_stack;
    }
    const bool use_plain = !has_pb && !alpha_tex && sec_count == 0;

    auto emit_draw = [&](const gfx::DrawCall& call, const Matrix4& draw_world, bool world_matches_tcache) {
        TransformWorldCache* use_tcache = world_matches_tcache ? tcache : nullptr;
        const uint32_t use_widx = world_matches_tcache ? world_idx : TransformWorldCache::kInvalid;
        if (active_stencil) set_stencil_override(active_stencil);
        if (use_plain) {
            submit_plain_sprite_draw(mat, main_tex, draw_world, call, false, use_tcache, use_widx);
        } else {
            submit_sprite_draw_with_overrides(mat, main_tex, alpha_tex, sec_ptr, sec_count, has_pb ? pb : nullptr,
                                              draw_world, call, false, use_tcache, use_widx);
        }
        if (active_stencil) set_stencil_override(nullptr);
    };

    static std::vector<Vector3> scratch_pos;
    static std::vector<Vector2> scratch_uv;
    static std::vector<uint16_t> scratch_idx;

    // Fast path for static GPU geometry (draw_mode == 0 via Sprite::ensure_gpu_geometry, or static
    // draw_mode == 1/2 via TiledSlicedSpriteGpuCache): bind cached geometry_pool VB (interleaved pos+uv)
    // + IB directly. Unflipped sprites always take this path; flipped sprites (flipX || flipY) also
    // take it by negating columns 0/1 of `world` whenever the material's shader is proven canonical
    // (no Normal/Tangent/WorldToObject/WorldTransformParams reads, vertex only used through
    // ObjectToWorld/MVP), so mirrored winding cancels identically with front_ccw = into_texture ^ neg_det
    // and white-tinted flipped sprites perform zero transient ring writes.
    const bool can_use_static_gpu =
        (!fx && !fy) || (prechecked_flip_static >= 0 ? (prechecked_flip_static != 0)
                                                     : material_allows_cpu_transform_batching(mat, true, true));
    auto emit_static_gpu = [&](gfx::Buffer* vb, uint32_t vb_off, gfx::Buffer* ib, uint32_t ib_off,
                               uint32_t idx_count) -> bool {
        Matrix4 draw_world = world;
        if (fx) {
            draw_world.m[0] = -draw_world.m[0];
            draw_world.m[1] = -draw_world.m[1];
            draw_world.m[2] = -draw_world.m[2];
            draw_world.m[3] = -draw_world.m[3];
        }
        if (fy) {
            draw_world.m[4] = -draw_world.m[4];
            draw_world.m[5] = -draw_world.m[5];
            draw_world.m[6] = -draw_world.m[6];
            draw_world.m[7] = -draw_world.m[7];
        }
        static const gfx::VertexAttrib kWhiteAttribs[2] = {
            {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0},
            {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 2, 0, 12},
        };
        static const gfx::VertexAttrib kTintedAttribs[3] = {
            {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0},
            {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 2, 0, 12},
            {gfx::Semantic::Color, 0, gfx::AttribFormat::Float32, 4, 1, 0},
        };
        gfx::DrawCall call;
        call.streams[0] = {vb, sizeof(SpritePosUv), vb_off};
        call.index_buffer = ib;
        call.index32 = false;
        call.first_index = ib_off / 2;
        call.index_count = idx_count;
        call.topology = gfx::Topology::Triangles;
        const bool same_world = !fx && !fy;
        if (white_tint) {
            gfx::Buffer* white_buf = nullptr;
            uint32_t white_off = 0;
            if (constant_white_color_buffer(white_buf, white_off)) {
                call.streams[1] = {white_buf, 0, white_off};
                call.stream_count = 2;
                call.attribs = kTintedAttribs;
                call.attrib_count = 3;
            } else {
                call.stream_count = 1;
                call.attribs = kWhiteAttribs;
                call.attrib_count = 2;
            }
            call.present_semantics = gfx::DrawCall::kSemanticMaskValid;
            emit_draw(call, draw_world, same_world);
            return true;
        }
        gfx::Buffer* col_buf = nullptr;
        uint32_t col_off = 0;
        if (upload_transient_constant_color(sprite_vertex_color(sr->color), col_buf, col_off)) {
            call.streams[1] = {col_buf, 0, col_off};
            call.stream_count = 2;
            call.attribs = kTintedAttribs;
            call.attrib_count = 3;
            call.present_semantics = gfx::DrawCall::kSemanticMaskValid;
            emit_draw(call, draw_world, same_world);
            return true;
        }
        return false;
    };

    bool scratch_built = false;
    if (sr->draw_mode != 0 && can_use_static_gpu) {
        gfx::Buffer* vb = nullptr;
        gfx::Buffer* ib = nullptr;
        uint32_t vb_off = 0, ib_off = 0, cached_icount = 0;
        if (g_tiled_sliced_sprites.acquire(sp, sr, player::state.frame_count, vb, vb_off, ib, ib_off, cached_icount,
                                           scratch_pos, scratch_uv, scratch_idx, scratch_built)) {
            if (emit_static_gpu(vb, vb_off, ib, ib_off, cached_icount)) return;
        }
    }

    const Vector3* src_pos = nullptr;
    const Vector2* src_uv = nullptr;
    const uint16_t* src_idx = nullptr;
    size_t vcount = 0;
    size_t icount = 0;

    if (sr->draw_mode == 2) {
        if (!scratch_built) {
            build_tiled_mesh(sp, sr->size, sr->tile_mode == 1, sr->adaptive_mode_threshold, scratch_pos, scratch_uv,
                             scratch_idx);
        }
        src_pos = scratch_pos.data();
        src_uv = scratch_uv.data();
        src_idx = scratch_idx.data();
        vcount = scratch_pos.size();
        icount = scratch_idx.size();
    } else if (sr->draw_mode != 0) {
        if (!scratch_built) {
            build_sliced_mesh(sp, sr->size, scratch_pos, scratch_uv, scratch_idx);
        }
        src_pos = scratch_pos.data();
        src_uv = scratch_uv.data();
        src_idx = scratch_idx.data();
        vcount = scratch_pos.size();
        icount = scratch_idx.size();
    } else {
        const Sprite::MeshView dm = sp->draw_mesh();
        if (dm.vertex_count == 0 || dm.index_count == 0) return;
        if (can_use_static_gpu) {
            gfx::Buffer* vb = nullptr;
            gfx::Buffer* ib = nullptr;
            uint32_t vb_off = 0, ib_off = 0;
            if (sp->ensure_gpu_geometry(vb, vb_off, ib, ib_off) &&
                emit_static_gpu(vb, vb_off, ib, ib_off, uint32_t(dm.index_count))) {
                return;
            }
        }
        src_pos = dm.positions;
        src_uv = dm.uvs;
        src_idx = dm.indices;
        vcount = dm.vertex_count;
        icount = dm.index_count;
    }
    if (vcount == 0 || icount == 0) return;

    // Apply flipX / flipY on CPU for sliced/tiled sprites or custom shaders that may inspect object-space
    // positions, normals, tangents, or unity_WorldTransformParams.
    if (fx || fy) {
        if (src_pos != scratch_pos.data()) scratch_pos.assign(src_pos, src_pos + vcount);
        for (Vector3& p : scratch_pos) {
            if (fx) p.x = -p.x;
            if (fy) p.y = -p.y;
        }
        src_pos = scratch_pos.data();
        if (fx != fy) {
            if (src_idx != scratch_idx.data()) scratch_idx.assign(src_idx, src_idx + icount);
            for (size_t i = 0; i + 2 < icount; i += 3) std::swap(scratch_idx[i + 1], scratch_idx[i + 2]);
            src_idx = scratch_idx.data();
        }
    }

    // Transient single-stream interleaved path for flipped, sliced, or tiled sprites (avoids multi-stream vstage copy).
    gfx::Buffer* tvb = nullptr;
    uint32_t tvb_off = 0;
    gfx::Buffer* tib = nullptr;
    uint32_t tib_off = 0;
    bool uploaded = false;
    gfx::DrawCall call;
    call.topology = gfx::Topology::Triangles;
    call.index32 = false;
    call.index_count = uint32_t(icount);
    static const gfx::VertexAttrib kInterleavedWhite[2] = {
        {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0},
        {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 2, 0, 12},
    };
    static const gfx::VertexAttrib kInterleavedColor[3] = {
        {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0},
        {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 2, 0, 12},
        {gfx::Semantic::Color, 0, gfx::AttribFormat::Float32, 4, 0, 20},
    };
    if (white_tint) {
        constexpr size_t kStackV = 64;
        SpritePosUv stack_v[kStackV];
        static std::vector<SpritePosUv> heap_v;
        SpritePosUv* vdst = stack_v;
        if (vcount > kStackV) {
            heap_v.resize(vcount);
            vdst = heap_v.data();
        }
        for (size_t k = 0; k < vcount; ++k) {
            vdst[k].pos = src_pos[k];
            vdst[k].uv = src_uv[k];
        }
        uploaded = upload_transient_bytes(gfx::BufferKind::Vertex, vdst, vcount * sizeof(SpritePosUv), tvb, tvb_off);
        call.streams[0] = {tvb, sizeof(SpritePosUv), tvb_off};
        call.stream_count = 1;
        call.attribs = kInterleavedWhite;
        call.attrib_count = 2;
    } else {
        constexpr size_t kStackV = 64;
        SpriteBatchVert stack_v[kStackV];
        static std::vector<SpriteBatchVert> heap_v;
        SpriteBatchVert* vdst = stack_v;
        if (vcount > kStackV) {
            heap_v.resize(vcount);
            vdst = heap_v.data();
        }
        const Color tint = sprite_vertex_color(sr->color);
        for (size_t k = 0; k < vcount; ++k) {
            vdst[k].pos = src_pos[k];
            vdst[k].uv = src_uv[k];
            vdst[k].col = tint;
        }
        uploaded = upload_transient_bytes(gfx::BufferKind::Vertex, vdst, vcount * sizeof(SpriteBatchVert), tvb, tvb_off);
        call.streams[0] = {tvb, sizeof(SpriteBatchVert), tvb_off};
        call.stream_count = 1;
        call.attribs = kInterleavedColor;
        call.attrib_count = 3;
    }
    if (uploaded && upload_transient_bytes(gfx::BufferKind::Index, src_idx, icount * sizeof(uint16_t), tib, tib_off)) {
        call.index_buffer = tib;
        call.first_index = tib_off / 2;
        call.present_semantics = gfx::DrawCall::kSemanticMaskValid;
        emit_draw(call, world, true);
    }
}

}  // namespace

// Env toggle for extended SpriteRenderer CPU-transform batching (_Flip-prefixed shaders such as
// Sprites/Default and general finite affine/rotated transforms). Default on; RADICAL_SPRITE_BATCH_EXTENDED=0
// restores axis-aligned, non-_Flip sprite batching only.
static int g_sprite_extended_batch_override = -1;
static int g_sprite_static_batch_override = -1;

void set_sprite_extended_batch_for_test(int mode) { g_sprite_extended_batch_override = mode; }

bool sprite_extended_batch_enabled() {
    if (g_sprite_extended_batch_override >= 0) return g_sprite_extended_batch_override != 0;
    static int on = -1;
    if (on < 0) {
        on = env_switch("RADICAL_SPRITE_BATCH_EXTENDED", true);
        if (!on) RLOG("render", "extended sprite batching off (RADICAL_SPRITE_BATCH_EXTENDED=0)");
    }
    return on != 0;
}

void set_sprite_static_batch_for_test(int mode) { g_sprite_static_batch_override = mode; }

bool sprite_static_batch_enabled() {
    if (g_sprite_static_batch_override >= 0) return g_sprite_static_batch_override != 0;
    static int on = -1;
    if (on < 0) {
        on = env_switch("RADICAL_SPRITE_STATIC_BATCH", true);
        if (!on) RLOG("render", "static sprite batch cache off (RADICAL_SPRITE_STATIC_BATCH=0)");
    }
    return on != 0;
}

namespace {

using SpriteMatrix = TransformWorldCache::SpriteMatrix;

// Cache only facts about the world matrix. A dense mesh or a change to extended batching
// can require an exact transform after an affine one was allowed, or the reverse.
struct BatchTransform {
    const Matrix4& world;
    SpriteMatrix& kind;

    bool exact() const {
        if (kind == SpriteMatrix::Unknown)
            kind = is_cpu_exact_matrix(world) ? SpriteMatrix::Exact : SpriteMatrix::NotExact;
        return kind == SpriteMatrix::Exact;
    }

    bool affine() const {
        if (exact()) return true;
        if (kind == SpriteMatrix::NotExact)
            kind = is_cpu_affine_matrix(world) ? SpriteMatrix::Affine : SpriteMatrix::Invalid;
        return kind == SpriteMatrix::Affine;
    }
};

SpriteBatchKey sprite_batch_key_impl(const SpriteRenderer* sr, BatchTransform transform, bool allow_high_vertex,
                                     Material* resolved_mat = nullptr, bool allow_masked = false,
                                     int ext_batch_override = -1, Texture* cached_white_tex = nullptr) {
    SpriteBatchKey k;
    if (!sr || sr->is_destroyed() || !sr->enabled || sr->force_rendering_off) return k;
    if (!allow_masked && (sr->mask_interaction == 1 || sr->mask_interaction == 2)) return k;
    const Sprite* sp = sr->sprite;
    if (!sp || sp->is_destroyed() || !sr->game_object || !sp->secondary_textures.empty()) return k;
    const bool high_vert = (sr->draw_mode == 0 && sp->draw_mesh().vertex_count > kMaxSpriteBatchVertices);
    if (high_vert && !allow_high_vertex) return k;
    if (const PropertySheet* pb = sr->property_block_if_any(); pb && !pb->all().empty()) return k;
    // High-vertex static sprites require an exact axis-aligned matrix so CPU-baked positions are
    // bit-identical to single-draw GPU vertex transforms (no rotated FMA rounding drift on dense meshes).
    const bool ext_on = ext_batch_override >= 0 ? (ext_batch_override != 0) : sprite_extended_batch_enabled();
    const bool exact_only = high_vert || !ext_on;
    const bool eligible = exact_only ? transform.exact() : transform.affine();
    if (!eligible) return k;
    Material* mat = resolved_mat ? resolved_mat : sr->active_material_0();
    if (!mat) mat = default_sprite_material();
    if (!mat || mat->is_destroyed() || !mat->shader || mat->shader->is_destroyed() || !mat->shader->data) return k;
    if (sr->color.a == 0.0f && sprite_is_zero_alpha_noop(sr, mat)) return k;
    k.mat = mat;
    k.main_tex = (sp->texture && !sp->texture->is_destroyed())
                     ? static_cast<Texture*>(sp->texture)
                     : (cached_white_tex ? cached_white_tex : static_cast<Texture*>(white_texture()));
    k.alpha_tex = (sp->alpha_texture && !sp->alpha_texture->is_destroyed()) ? sp->alpha_texture : nullptr;
    k.ok = true;
    return k;
}

}  // namespace

// Helper for CPU-transform dynamic batching of consecutive plain SpriteRenderers sharing
// material, textures, and stencil state, whose shader passes satisfy canonical_object_transform
// (optionally with a leading UnityFlipSprite _Flip multiply) and whose transforms are finite affine.
SpriteBatchKey sprite_batch_key(const SpriteRenderer* sr, const Matrix4& world) {
    SpriteMatrix kind = SpriteMatrix::Unknown;
    return sprite_batch_key_impl(sr, {world, kind}, false);
}

namespace {

inline bool sprite_positions_finite(const Sprite* sp) {
    if (sp->simplified_quad) return true;
    const size_t n = sp->positions.size();
    if (sp->gpu_geo_.finite_state != 0 && sp->gpu_geo_.finite_count == uint32_t(n)) {
        return sp->gpu_geo_.finite_state == 1;
    }
    bool ok = true;
    const Vector3* p = sp->positions.data();
    for (size_t k = 0; k < n; ++k) {
        if (!std::isfinite(p[k].x) || !std::isfinite(p[k].y) || !std::isfinite(p[k].z)) {
            ok = false;
            break;
        }
    }
    sp->gpu_geo_.finite_count = uint32_t(n);
    sp->gpu_geo_.finite_state = ok ? 1 : 2;
    return ok;
}

inline Vector3 transform_affine_ordered(const Matrix4& world, float px, float py, float pz, const uint8_t order[3]) {
    const float p[3] = {px, py, pz};
    const int i0 = order[0], i1 = order[1], i2 = order[2];
    const float c0 = p[i0], c1 = p[i1], c2 = p[i2];
    const float wx = ((world.at(0, i0) * c0 + world.at(0, i1) * c1) + world.at(0, i2) * c2) + world.at(0, 3);
    const float wy = ((world.at(1, i0) * c0 + world.at(1, i1) * c1) + world.at(1, i2) * c2) + world.at(1, 3);
    const float wz = ((world.at(2, i0) * c0 + world.at(2, i1) * c1) + world.at(2, i2) * c2) + world.at(2, 3);
    return {wx, wy, wz};
}

}  // namespace

bool append_sprite_to_batch(const SpriteRenderer* sr, const Matrix4& world, std::vector<Vector3>& out_pos,
                            std::vector<Vector2>& out_uv, std::vector<Color>& out_col, std::vector<uint16_t>& out_idx,
                            const uint8_t order[3]) {
    const Sprite* sp = sr->sprite;
    static std::vector<Vector3> tmp_pos;
    static std::vector<Vector2> tmp_uv;
    static std::vector<uint16_t> tmp_idx;
    const Vector3* src_pos = nullptr;
    const Vector2* src_uv = nullptr;
    const uint16_t* src_idx = nullptr;
    size_t vcount = 0;
    size_t icount = 0;
    if (sr->draw_mode == 2) {
        build_tiled_mesh(sp, sr->size, sr->tile_mode == 1, sr->adaptive_mode_threshold, tmp_pos, tmp_uv, tmp_idx);
        src_pos = tmp_pos.data();
        src_uv = tmp_uv.data();
        src_idx = tmp_idx.data();
        vcount = tmp_pos.size();
        icount = tmp_idx.size();
    } else if (sr->draw_mode != 0) {
        build_sliced_mesh(sp, sr->size, tmp_pos, tmp_uv, tmp_idx);
        src_pos = tmp_pos.data();
        src_uv = tmp_uv.data();
        src_idx = tmp_idx.data();
        vcount = tmp_pos.size();
        icount = tmp_idx.size();
    } else {
        const Sprite::MeshView dm = sp->draw_mesh();
        if (dm.vertex_count == 0 || dm.index_count == 0) return true;
        src_pos = dm.positions;
        src_uv = dm.uvs;
        src_idx = dm.indices;
        vcount = dm.vertex_count;
        icount = dm.index_count;
    }
    if (vcount == 0 || icount == 0) return true;
    if (vcount > kMaxSpriteBatchVertices) return false;
    if (out_pos.size() + vcount > 65535u) return false;
    for (size_t k = 0; k < vcount; ++k) {
        if (!std::isfinite(src_pos[k].x) || !std::isfinite(src_pos[k].y) || !std::isfinite(src_pos[k].z)) return false;
    }
    const uint32_t base = uint32_t(out_pos.size());
    const bool fx = sr->flip_x, fy = sr->flip_y;
    out_pos.reserve(out_pos.size() + vcount);
    if (is_cpu_exact_matrix(world)) {
        const float sx = world.at(0, 0), sy = world.at(1, 1), sz = world.at(2, 2);
        const float tx = world.at(0, 3), ty = world.at(1, 3), tz = world.at(2, 3);
        for (size_t k = 0; k < vcount; ++k) {
            const float px = fx ? -src_pos[k].x : src_pos[k].x;
            const float py = fy ? -src_pos[k].y : src_pos[k].y;
            out_pos.push_back({px * sx + tx, py * sy + ty, src_pos[k].z * sz + tz});
        }
    } else {
        static const uint8_t kDefaultOrder[3] = {1, 0, 2};
        const uint8_t* ord = order ? order : kDefaultOrder;
        for (size_t k = 0; k < vcount; ++k) {
            const float px = fx ? -src_pos[k].x : src_pos[k].x;
            const float py = fy ? -src_pos[k].y : src_pos[k].y;
            out_pos.push_back(transform_affine_ordered(world, px, py, src_pos[k].z, ord));
        }
    }
    out_uv.insert(out_uv.end(), src_uv, src_uv + vcount);
    out_col.insert(out_col.end(), vcount, sprite_vertex_color(sr->color));
    out_idx.reserve(out_idx.size() + icount);
    if (fx != fy) {
        for (size_t k = 0; k + 2 < icount; k += 3) {
            out_idx.push_back(uint16_t(base + src_idx[k]));
            out_idx.push_back(uint16_t(base + src_idx[k + 2]));
            out_idx.push_back(uint16_t(base + src_idx[k + 1]));
        }
    } else {
        for (size_t k = 0; k < icount; ++k) out_idx.push_back(uint16_t(base + src_idx[k]));
    }
    return true;
}

namespace {

inline bool is_white_color(const Color& c) {
    return c.r == 1.0f && c.g == 1.0f && c.b == 1.0f && c.a == 1.0f;
}

enum class SpriteBatchVertexLayout : uint8_t { WhitePosUv, UniformColorPosUv, PerVertColor };

// A moving batch may contain many copies of the same tiled or sliced sprite. Keep one mesh
// per mode while building the batch. Only vector capacity survives the next batch boundary.
struct GeneratedSpriteMesh {
    std::vector<Vector3> pos;
    std::vector<Vector2> uv;
    std::vector<uint16_t> idx;
    const Sprite* sprite = nullptr;
    Vector2 size{};
    bool adaptive = false;
    float threshold = 0;
    bool finite = false;

    Sprite::MeshView resolve(const SpriteRenderer* sr) {
        const bool tiled = sr->draw_mode == 2;
        const bool adapt = tiled && sr->tile_mode == 1;
        if (sprite != sr->sprite || !float_bits_equal(size.x, sr->size.x) || !float_bits_equal(size.y, sr->size.y) ||
            adaptive != adapt || (adapt && !float_bits_equal(threshold, sr->adaptive_mode_threshold))) {
            sprite = sr->sprite;
            size = sr->size;
            adaptive = adapt;
            threshold = sr->adaptive_mode_threshold;
            if (tiled) build_tiled_mesh(sprite, size, adaptive, threshold, pos, uv, idx);
            else build_sliced_mesh(sprite, size, pos, uv, idx);
            finite = std::all_of(pos.begin(), pos.end(), [](Vector3 p) {
                return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
            });
        }
        return {pos.data(), uv.data(), idx.data(), uint32_t(pos.size()), uint32_t(idx.size())};
    }
};

#if defined(__arm__) && defined(__ARM_NEON)
// Four arbitrary corners, including tight quads. Preserve the shader's multiply/add order
// and write XYZ directly into the interleaved stream without a temporary position array.
template <typename VertT>
inline void transform_sprite_quad(VertT* dst, const Vector3* src, const Matrix4& m, bool exact,
                                  const uint8_t order[3], bool fx, bool fy) {
    float32x4x3_t p = vld3q_f32(&src[0].x);
    if (fx) p.val[0] = vnegq_f32(p.val[0]);
    if (fy) p.val[1] = vnegq_f32(p.val[1]);
    float32x4_t x, y, z;
    if (exact) {
        x = vaddq_f32(vmulq_n_f32(p.val[0], m.at(0, 0)), vdupq_n_f32(m.at(0, 3)));
        y = vaddq_f32(vmulq_n_f32(p.val[1], m.at(1, 1)), vdupq_n_f32(m.at(1, 3)));
        z = vaddq_f32(vmulq_n_f32(p.val[2], m.at(2, 2)), vdupq_n_f32(m.at(2, 3)));
    } else {
        const int a = order[0], b = order[1], c = order[2];
        const auto pa = p.val[a], pb = p.val[b], pc = p.val[c];
        auto row = [&](int r) {
            const auto ab = vaddq_f32(vmulq_n_f32(pa, m.at(r, a)), vmulq_n_f32(pb, m.at(r, b)));
            return vaddq_f32(vaddq_f32(ab, vmulq_n_f32(pc, m.at(r, c))), vdupq_n_f32(m.at(r, 3)));
        };
        x = row(0);
        y = row(1);
        z = row(2);
    }
    const float32x2x3_t lo = {{vget_low_f32(x), vget_low_f32(y), vget_low_f32(z)}};
    const float32x2x3_t hi = {{vget_high_f32(x), vget_high_f32(y), vget_high_f32(z)}};
    vst3_lane_f32(&dst[0].pos.x, lo, 0);
    vst3_lane_f32(&dst[1].pos.x, lo, 1);
    vst3_lane_f32(&dst[2].pos.x, hi, 0);
    vst3_lane_f32(&dst[3].pos.x, hi, 1);
}
#endif

template <typename VertT, typename WriteColorFn>
bool append_sprite_vertices_and_indices(const SpriteRenderer* sr, BatchTransform transform, const uint8_t order[3],
                                        size_t max_verts_per_sprite, std::vector<VertT>& out_verts,
                                        std::vector<uint16_t>& out_idx, WriteColorFn&& write_col) {
    static GeneratedSpriteMesh sliced, tiled;
    if (out_verts.empty()) sliced.sprite = tiled.sprite = nullptr;
    Sprite::MeshView mesh;
    bool finite_ok;
    if (sr->draw_mode == 0) {
        mesh = sr->sprite->draw_mesh();
        finite_ok = sprite_positions_finite(sr->sprite);
    } else {
        auto& scratch = sr->draw_mode == 2 ? tiled : sliced;
        mesh = scratch.resolve(sr);
        finite_ok = scratch.finite;
    }
    const Vector3* src_pos = mesh.positions;
    const Vector2* src_uv = mesh.uvs;
    const uint16_t* src_idx = mesh.indices;
    const size_t vcount = mesh.vertex_count, icount = mesh.index_count;
    if (vcount == 0 || icount == 0) return true;
    if (vcount > max_verts_per_sprite) return false;
    if (out_verts.size() + vcount > 65535u) return false;
    if (!finite_ok) return false;

    const uint32_t base = uint32_t(out_verts.size());
    const bool fx = sr->flip_x, fy = sr->flip_y;
    const Color tint = sprite_vertex_color(sr->color);
    out_verts.resize(base + vcount);
    VertT* dst = out_verts.data() + base;
    const Matrix4& world = transform.world;
    const bool exact = transform.exact();
#if defined(__arm__) && defined(__ARM_NEON)
    if ((vcount & 3u) == 0) {
        for (size_t k = 0; k < vcount; k += 4) {
            transform_sprite_quad(dst + k, src_pos + k, world, exact, order, fx, fy);
            for (size_t j = k; j < k + 4; ++j) {
                dst[j].uv = src_uv[j];
                write_col(dst[j], tint);
            }
        }
    } else
#endif
    if (exact) {
        const float sx = world.at(0, 0), sy = world.at(1, 1), sz = world.at(2, 2);
        const float tx = world.at(0, 3), ty = world.at(1, 3), tz = world.at(2, 3);
        const float esx = fx ? -sx : sx;
        const float esy = fy ? -sy : sy;
        for (size_t k = 0; k < vcount; ++k) {
            dst[k].pos = {src_pos[k].x * esx + tx, src_pos[k].y * esy + ty, src_pos[k].z * sz + tz};
            dst[k].uv = src_uv[k];
            write_col(dst[k], tint);
        }
    } else {
        const int i0 = order[0], i1 = order[1], i2 = order[2];
        const float m00 = world.at(0, i0), m01 = world.at(0, i1), m02 = world.at(0, i2), tx = world.at(0, 3);
        const float m10 = world.at(1, i0), m11 = world.at(1, i1), m12 = world.at(1, i2), ty = world.at(1, 3);
        const float m20 = world.at(2, i0), m21 = world.at(2, i1), m22 = world.at(2, i2), tz = world.at(2, 3);
        for (size_t k = 0; k < vcount; ++k) {
            const float p[3] = {fx ? -src_pos[k].x : src_pos[k].x, fy ? -src_pos[k].y : src_pos[k].y, src_pos[k].z};
            const float c0 = p[i0], c1 = p[i1], c2 = p[i2];
            dst[k].pos = {
                ((m00 * c0 + m01 * c1) + m02 * c2) + tx,
                ((m10 * c0 + m11 * c1) + m12 * c2) + ty,
                ((m20 * c0 + m21 * c1) + m22 * c2) + tz,
            };
            dst[k].uv = src_uv[k];
            write_col(dst[k], tint);
        }
    }
    const size_t idx_base = out_idx.size();
    out_idx.resize(idx_base + icount);
    uint16_t* idst = out_idx.data() + idx_base;
    if (fx != fy) {
        for (size_t k = 0; k + 2 < icount; k += 3) {
            idst[k] = uint16_t(base + src_idx[k]);
            idst[k + 1] = uint16_t(base + src_idx[k + 2]);
            idst[k + 2] = uint16_t(base + src_idx[k + 1]);
        }
    } else {
        for (size_t k = 0; k < icount; ++k) idst[k] = uint16_t(base + src_idx[k]);
    }
    return true;
}

bool append_sprite_to_interleaved_batch(const SpriteRenderer* sr, BatchTransform transform, const uint8_t order[3],
                                        size_t max_verts_per_sprite, std::vector<SpriteBatchVert>& out_verts,
                                        std::vector<uint16_t>& out_idx) {
    return append_sprite_vertices_and_indices(sr, transform, order, max_verts_per_sprite, out_verts, out_idx,
                                              [](SpriteBatchVert& v, const Color& c) { v.col = c; });
}

bool append_sprite_to_pos_uv_batch(const SpriteRenderer* sr, BatchTransform transform, const uint8_t order[3],
                                   size_t max_verts_per_sprite, std::vector<SpritePosUv>& out_verts,
                                   std::vector<uint16_t>& out_idx) {
    return append_sprite_vertices_and_indices(sr, transform, order, max_verts_per_sprite, out_verts, out_idx,
                                              [](SpritePosUv&, const Color&) {});
}

bool submit_sprite_batch_buffers(const SpriteBatchKey& key, SpriteBatchVertexLayout layout, const Color& uniform_color,
                                 gfx::Buffer* vb, uint32_t vb_off, gfx::Buffer* ib, uint32_t ib_off,
                                 uint32_t index_count, const StencilOverride* stencil_ovr = nullptr) {
    if (!vb || !ib || index_count == 0) return false;
    static const gfx::VertexAttrib kWhiteAttribs[2] = {
        {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0},
        {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 2, 0, 12},
    };
    static const gfx::VertexAttrib kTintedAttribs[3] = {
        {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0},
        {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 2, 0, 12},
        {gfx::Semantic::Color, 0, gfx::AttribFormat::Float32, 4, 1, 0},
    };
    static const gfx::VertexAttrib kBatchAttribs[3] = {
        {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0},
        {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 2, 0, 12},
        {gfx::Semantic::Color, 0, gfx::AttribFormat::Float32, 4, 0, 20},
    };
    gfx::DrawCall call;
    call.index_buffer = ib;
    call.index32 = false;
    call.first_index = ib_off / 2;
    call.index_count = index_count;
    call.topology = gfx::Topology::Triangles;
    call.present_semantics = gfx::DrawCall::kSemanticMaskValid;

    if (layout == SpriteBatchVertexLayout::WhitePosUv) {
        call.streams[0] = {vb, sizeof(SpritePosUv), vb_off};
        gfx::Buffer* white_buf = nullptr;
        uint32_t white_off = 0;
        if (constant_white_color_buffer(white_buf, white_off)) {
            call.streams[1] = {white_buf, 0, white_off};
            call.stream_count = 2;
            call.attribs = kTintedAttribs;
            call.attrib_count = 3;
        } else {
            call.stream_count = 1;
            call.attribs = kWhiteAttribs;
            call.attrib_count = 2;
        }
    } else if (layout == SpriteBatchVertexLayout::UniformColorPosUv) {
        gfx::Buffer* col_buf = nullptr;
        uint32_t col_off = 0;
        if (!upload_transient_constant_color(sprite_vertex_color(uniform_color), col_buf, col_off)) return false;
        call.streams[0] = {vb, sizeof(SpritePosUv), vb_off};
        call.streams[1] = {col_buf, 0, col_off};
        call.stream_count = 2;
        call.attribs = kTintedAttribs;
        call.attrib_count = 3;
    } else {
        call.streams[0] = {vb, sizeof(SpriteBatchVert), vb_off};
        call.stream_count = 1;
        call.attribs = kBatchAttribs;
        call.attrib_count = 3;
    }

    const bool has_stencil = stencil_ovr && stencil_ovr->stencil.enabled;
    if (has_stencil) set_stencil_override(stencil_ovr);
    if (!key.alpha_tex) {
        submit_plain_sprite_draw(key.mat, key.main_tex, Matrix4::identity(), call, true);
    } else {
        submit_sprite_draw_with_overrides(key.mat, key.main_tex, key.alpha_tex, nullptr, 0, nullptr,
                                          Matrix4::identity(), call, true);
    }
    if (has_stencil) set_stencil_override(nullptr);
    return true;
}

void submit_sprite_batch(const SpriteBatchKey& key, const std::vector<SpriteBatchVert>& verts,
                         const std::vector<uint16_t>& idx, const StencilOverride* stencil_ovr = nullptr) {
    if (verts.empty() || idx.empty()) return;
    gfx::Buffer* vb = nullptr;
    gfx::Buffer* ib = nullptr;
    uint32_t vb_off = 0, ib_off = 0;
    if (!upload_transient_bytes(gfx::BufferKind::Vertex, verts.data(), verts.size() * sizeof(SpriteBatchVert), vb, vb_off) ||
        !upload_transient_bytes(gfx::BufferKind::Index, idx.data(), idx.size() * sizeof(uint16_t), ib, ib_off)) {
        return;
    }
    submit_sprite_batch_buffers(key, SpriteBatchVertexLayout::PerVertColor, {1, 1, 1, 1}, vb, vb_off, ib, ib_off,
                                uint32_t(idx.size()), stencil_ovr);
}

void submit_sprite_pos_uv_batch(const SpriteBatchKey& key, SpriteBatchVertexLayout layout, const Color& uniform_color,
                                const std::vector<SpritePosUv>& verts, const std::vector<uint16_t>& idx,
                                const StencilOverride* stencil_ovr = nullptr) {
    if (verts.empty() || idx.empty()) return;
    gfx::Buffer* vb = nullptr;
    gfx::Buffer* ib = nullptr;
    uint32_t vb_off = 0, ib_off = 0;
    if (!upload_transient_bytes(gfx::BufferKind::Vertex, verts.data(), verts.size() * sizeof(SpritePosUv), vb, vb_off) ||
        !upload_transient_bytes(gfx::BufferKind::Index, idx.data(), idx.size() * sizeof(uint16_t), ib, ib_off)) {
        return;
    }
    submit_sprite_batch_buffers(key, layout, uniform_color, vb, vb_off, ib, ib_off, uint32_t(idx.size()), stencil_ovr);
}

// Persistent GPU cache for consecutive static SpriteRenderer runs (including axis-aligned high-vertex runs
// above kMaxSpriteBatchVertices once unchanged across consecutive frames). Backed by geometry_pool with a
// strict total byte budget and idle eviction so moving sprites stay on the transient/single-draw paths.
struct StaticSpriteBatchCache {
    static constexpr size_t kMaxTotalBytes = 1024u << 10;
    // Cap per-chunk VB/IB below geometry_pool::kDedicated (256 KiB) so promoted static runs share
    // pooled pages instead of creating dedicated GPU buffers (separate kernel memblocks on Vita).
    static constexpr size_t kMaxChunkVbBytes = 240u << 10;
    static constexpr size_t kMaxSingleBatchBytes = 320u << 10;
    static constexpr size_t kMaxEntries = 256;
    static constexpr size_t kHashSlots = 512;
    static constexpr uint16_t kEmptySlot = 0xffffu;
    static constexpr int kIdleFrames = 15;
    static constexpr uint8_t kMoveCooldownThreshold = 3;
    static constexpr int kMoveCooldownFrames = 4;

    struct Member {
        int32_t sr_id = 0;
        uint32_t sr_creation = 0;
        const Sprite* sp = nullptr;
        uint32_t sp_creation = 0;
        uint32_t sp_geo_ver = 0;
        uint32_t world_ver = 0;
        int32_t draw_mode = 0;
        int32_t tile_mode = 0;
        Vector2 size{0, 0};
        float adaptive_threshold = 0.0f;
        Color color{1, 1, 1, 1};
        bool flip_x = false;
        bool flip_y = false;
    };

    struct Entry {
        uint64_t run_hash = 0;
        const Material* mat = nullptr;
        uint32_t mat_creation = 0;
        const Texture* main_tex = nullptr;
        uint32_t main_tex_creation = 0;
        const Texture* alpha_tex = nullptr;
        uint32_t alpha_tex_creation = 0;
        uint8_t xform_order[3] = {1, 0, 2};
        bool has_non_simple = false;
        bool extended_batch = false;
        bool hit_chunk_cap = false;
        uint32_t run_verts = 0;
        uint32_t run_indices = 0;
        uint64_t tex_state_gen = 0;
        int last_seen_frame = -1;
        uint32_t stable_frames = 0;
        uint8_t change_streak = 0;
        int next_check_frame = -1;
        std::vector<Member> members;

        SpriteBatchVertexLayout layout = SpriteBatchVertexLayout::PerVertColor;
        Color uniform_color{1, 1, 1, 1};
        geometry::Span vb;
        geometry::Span ib;
        uint32_t vb_bytes = 0;
        uint32_t ib_bytes = 0;
        uint32_t index_count = 0;
        bool promoted = false;
        bool promote_failed = false;
    };

    const gfx::Device* dev = nullptr;
    uint64_t pool_gen = 0;
    uint32_t tcache_epoch = 0;
    size_t total_gpu_bytes = 0;
    int last_prune_frame = -1;
    std::vector<Entry> entries;
    uint16_t hash_table[kHashSlots];
    uint16_t first_sr_table[kHashSlots];

    StaticSpriteBatchCache() {
        std::fill_n(hash_table, kHashSlots, kEmptySlot);
        std::fill_n(first_sr_table, kHashSlots, kEmptySlot);
    }

    static size_t first_sr_slot(int32_t sr_id) {
        return size_t(hash_mix(14695981039346656037ull, uint64_t(uint32_t(sr_id)))) & (kHashSlots - 1);
    }

    void rebuild_hash() {
        std::fill_n(hash_table, kHashSlots, kEmptySlot);
        std::fill_n(first_sr_table, kHashSlots, kEmptySlot);
        for (uint16_t idx = 0; idx < uint16_t(entries.size()); ++idx) {
            size_t s = size_t(entries[idx].run_hash) & (kHashSlots - 1);
            while (hash_table[s] != kEmptySlot) s = (s + 1) & (kHashSlots - 1);
            hash_table[s] = idx;
            if (!entries[idx].members.empty()) {
                size_t fs = first_sr_slot(entries[idx].members[0].sr_id);
                while (first_sr_table[fs] != kEmptySlot) fs = (fs + 1) & (kHashSlots - 1);
                first_sr_table[fs] = idx;
            }
        }
    }

    void insert_entry(Entry&& ne) {
        const uint16_t idx = uint16_t(entries.size());
        size_t s = size_t(ne.run_hash) & (kHashSlots - 1);
        while (hash_table[s] != kEmptySlot) s = (s + 1) & (kHashSlots - 1);
        hash_table[s] = idx;
        if (!ne.members.empty()) {
            size_t fs = first_sr_slot(ne.members[0].sr_id);
            while (first_sr_table[fs] != kEmptySlot) fs = (fs + 1) & (kHashSlots - 1);
            first_sr_table[fs] = idx;
        }
        entries.push_back(std::move(ne));
    }

    void erase_entry(size_t idx) {
        release_entry_gpu(entries[idx]);
        entries[idx] = std::move(entries.back());
        entries.pop_back();
        rebuild_hash();
    }

    void release_entry_gpu(Entry& e) {
        if (e.vb.valid()) {
            geometry::release(gfx::BufferKind::Vertex, e.vb, e.vb_bytes);
            e.vb = {};
        }
        if (e.ib.valid()) {
            geometry::release(gfx::BufferKind::Index, e.ib, e.ib_bytes);
            e.ib = {};
        }
        const size_t freed = size_t(e.vb_bytes) + size_t(e.ib_bytes);
        total_gpu_bytes = (freed <= total_gpu_bytes) ? (total_gpu_bytes - freed) : 0;
        e.vb_bytes = 0;
        e.ib_bytes = 0;
        e.index_count = 0;
        e.promoted = false;
    }

    void clear() {
        for (Entry& e : entries) release_entry_gpu(e);
        entries.clear();
        std::fill_n(hash_table, kHashSlots, kEmptySlot);
        std::fill_n(first_sr_table, kHashSlots, kEmptySlot);
        total_gpu_bytes = 0;
        dev = nullptr;
        pool_gen = 0;
        tcache_epoch = 0;
        last_prune_frame = -1;
    }

    void sync_context(const gfx::Device* cur_dev, uint32_t cur_epoch, int cur_frame) {
        const uint64_t cur_pgen = geometry::pool_generation();
        if (dev != cur_dev || pool_gen != cur_pgen || tcache_epoch != cur_epoch) {
            clear();
            dev = cur_dev;
            pool_gen = cur_pgen;
            tcache_epoch = cur_epoch;
        }
        if (cur_frame != last_prune_frame && (cur_frame < last_prune_frame || cur_frame - last_prune_frame >= 10)) {
            last_prune_frame = cur_frame;
            bool removed = false;
            for (size_t i = 0; i < entries.size();) {
                if (cur_frame - entries[i].last_seen_frame > kIdleFrames) {
                    release_entry_gpu(entries[i]);
                    entries[i] = std::move(entries.back());
                    entries.pop_back();
                    removed = true;
                } else {
                    ++i;
                }
            }
            if (removed) rebuild_hash();
        }
    }

    // Every entry with a member whose sprite `gone` says is retired.
    template <typename Gone>
    void evict_matching_sprites(const Gone& gone) {
        if (entries.empty()) return;
        bool removed = false;
        for (size_t i = 0; i < entries.size();) {
            bool hit = false;
            for (const Member& m : entries[i].members) {
                if (gone(m.sp)) {
                    hit = true;
                    break;
                }
            }
            if (hit) {
                release_entry_gpu(entries[i]);
                entries[i] = std::move(entries.back());
                entries.pop_back();
                removed = true;
            } else {
                ++i;
            }
        }
        if (removed) rebuild_hash();
    }

    void evict_matching_texture(const Texture* t) {
        if (!t || entries.empty()) return;
        bool removed = false;
        for (size_t i = 0; i < entries.size();) {
            if (entries[i].main_tex == t || entries[i].alpha_tex == t) {
                release_entry_gpu(entries[i]);
                entries[i] = std::move(entries.back());
                entries.pop_back();
                removed = true;
            } else {
                ++i;
            }
        }
        if (removed) rebuild_hash();
    }

    template <typename TexGone, typename MatGone, typename SpriteGone>
    void evict_matching_assets(bool check_tex, const TexGone& tex_gone, bool check_mat, const MatGone& mat_gone,
                               bool check_sp, const SpriteGone& sprite_gone) {
        if (entries.empty()) return;
        bool removed = false;
        for (size_t i = 0; i < entries.size();) {
            bool hit = (check_mat && mat_gone(entries[i].mat)) ||
                       (check_tex && (tex_gone(entries[i].main_tex) || tex_gone(entries[i].alpha_tex)));
            if (!hit && check_sp) {
                for (const Member& m : entries[i].members) {
                    if (sprite_gone(m.sp)) {
                        hit = true;
                        break;
                    }
                }
            }
            if (hit) {
                release_entry_gpu(entries[i]);
                entries[i] = std::move(entries.back());
                entries.pop_back();
                removed = true;
            } else {
                ++i;
            }
        }
        if (removed) rebuild_hash();
    }

    void evict_matching_material(const Material* m) {
        if (!m || entries.empty()) return;
        bool removed = false;
        for (size_t i = 0; i < entries.size();) {
            if (entries[i].mat == m) {
                release_entry_gpu(entries[i]);
                entries[i] = std::move(entries.back());
                entries.pop_back();
                removed = true;
            } else {
                ++i;
            }
        }
        if (removed) rebuild_hash();
    }

    bool make_room_for(size_t need_bytes, int cur_frame, const Entry* keep) {
        if (need_bytes > kMaxSingleBatchBytes || need_bytes > kMaxTotalBytes) return false;
        while (total_gpu_bytes + need_bytes > kMaxTotalBytes) {
            Entry* victim = nullptr;
            for (Entry& e : entries) {
                if (&e == keep || !e.promoted || e.last_seen_frame == cur_frame) continue;
                if (!victim || e.last_seen_frame < victim->last_seen_frame) victim = &e;
            }
            if (!victim) return false;
            release_entry_gpu(*victim);
            victim->stable_frames = 0;
        }
        return true;
    }

    static uint64_t hash_mix(uint64_t h, uint64_t v) {
        h ^= v;
        return h * 1099511628211ull;
    }

    static Member snapshot_member(const SpriteRenderer* sr, uint32_t world_ver) {
        const Sprite* sp = sr->sprite;
        Member m;
        m.sr_id = sr->instance_id;
        m.sr_creation = sr->creation;
        m.sp = sp;
        m.sp_creation = sp->creation;
        m.sp_geo_ver = sp->gpu_geo_.geo_ver;
        m.world_ver = world_ver;
        m.draw_mode = sr->draw_mode;
        m.tile_mode = sr->tile_mode;
        m.size = sr->size;
        m.adaptive_threshold = sr->adaptive_mode_threshold;
        m.color = sr->color;
        m.flip_x = sr->flip_x;
        m.flip_y = sr->flip_y;
        return m;
    }

    static bool member_equals(const Member& a, const SpriteRenderer* sr, uint32_t world_ver) {
        const Sprite* sp = sr->sprite;
        return a.sr_id == sr->instance_id && a.sr_creation == sr->creation && a.sp == sp &&
               a.sp_creation == sp->creation && a.sp_geo_ver == sp->gpu_geo_.geo_ver &&
               a.world_ver == world_ver && a.draw_mode == sr->draw_mode && a.tile_mode == sr->tile_mode &&
               float_bits_equal(a.size.x, sr->size.x) && float_bits_equal(a.size.y, sr->size.y) &&
               float_bits_equal(a.adaptive_threshold, sr->adaptive_mode_threshold) &&
               color_bits_equal(a.color, sr->color) && a.flip_x == sr->flip_x && a.flip_y == sr->flip_y;
    }
};

StaticSpriteBatchCache g_static_sprite_batches;

// Bounded per-renderer persistent GPU VB cache for SkinnedMeshRenderers whose bone poses stay
// unchanged across frames (slow-mo, idle/ragdoll, paused, far characters, or 30 Hz animation).
// Uses BufferUsage::Dynamic + write_buffer(buf, 0, ...) so GxmDevice always keeps persistent
// memory (`b->mem`, retiring in-flight memory by fence) and never aliases transient_mem_, while
// D3D11Device maps with WRITE_DISCARD. Continuously moving renderers stay on the transient ring.
struct SkinnedVBCache {
    static constexpr size_t kMaxTotalBytes = 4 * 1024 * 1024;   // 4 MiB total persistent budget
    static constexpr size_t kMaxSingleBytes = 512 * 1024;       // 512 KiB max per renderer
    static constexpr int kIdleFrames = 16;                      // release persistent VB after 16 unseen frames
    static constexpr uint8_t kDemoteChanges = 4;                // demote back to ring after 4 consecutive changing frames

    std::vector<const SkinnedMeshRenderer*> entries;
    size_t total_bytes = 0;
    const gfx::Device* dev = nullptr;
    int last_prune_frame = -1;

    void detach(const SkinnedMeshRenderer* skin) {
        if (!skin) return;
        auto& c = skin->skin_cache_;
        if (c.persistent_bytes > 0) {
            total_bytes = (c.persistent_bytes <= total_bytes) ? (total_bytes - c.persistent_bytes) : 0;
            c.persistent_bytes = 0;
        }
        c.persistent_buf.reset();
        c.persistent_stride = 0;
        c.persistent_last_frame = -1;
        c.consecutive_changes = 0;
        const int32_t slot = c.cache_slot;
        c.cache_slot = -1;
        if (slot >= 0 && size_t(slot) < entries.size() && entries[size_t(slot)] == skin) {
            const SkinnedMeshRenderer* moved = entries.back();
            entries[size_t(slot)] = moved;
            entries.pop_back();
            if (moved != skin) moved->skin_cache_.cache_slot = slot;
        }
    }

    void clear() {
        while (!entries.empty()) {
            const SkinnedMeshRenderer* skin = entries.back();
            entries.pop_back();
            auto& c = skin->skin_cache_;
            c.persistent_buf.reset();
            c.persistent_bytes = 0;
            c.persistent_stride = 0;
            c.persistent_last_frame = -1;
            c.consecutive_changes = 0;
            c.cache_slot = -1;
            c.has_poses = false;
            c.stream = {};
        }
        total_bytes = 0;
        dev = nullptr;
        last_prune_frame = -1;
    }

    void sync_context(const gfx::Device* cur_dev, int cur_frame) {
        if (dev != cur_dev) {
            clear();
            dev = cur_dev;
        }
        if (cur_frame != last_prune_frame && (cur_frame < last_prune_frame || cur_frame - last_prune_frame >= 8)) {
            last_prune_frame = cur_frame;
            for (size_t i = entries.size(); i-- > 0;) {
                const SkinnedMeshRenderer* e = entries[i];
                const int last = e->skin_cache_.persistent_last_frame;
                if (cur_frame < last || cur_frame - last > kIdleFrames) detach(e);
            }
        }
    }

    bool make_room(size_t need_bytes, int cur_frame, const SkinnedMeshRenderer* keep) {
        if (need_bytes == 0 || need_bytes > kMaxSingleBytes || need_bytes > kMaxTotalBytes) return false;
        while (total_bytes + need_bytes > kMaxTotalBytes) {
            const SkinnedMeshRenderer* victim = nullptr;
            for (const SkinnedMeshRenderer* e : entries) {
                if (e == keep || e->skin_cache_.persistent_last_frame == cur_frame) continue;
                if (!victim || e->skin_cache_.persistent_last_frame < victim->skin_cache_.persistent_last_frame) {
                    victim = e;
                }
            }
            if (!victim) return false;
            detach(victim);
        }
        return true;
    }

    void attach(const SkinnedMeshRenderer* skin, std::unique_ptr<gfx::Buffer> buf, size_t bytes, uint32_t stride,
                int cur_frame) {
        detach(skin);
        auto& c = skin->skin_cache_;
        c.persistent_buf = std::move(buf);
        c.persistent_bytes = bytes;
        c.persistent_stride = stride;
        c.persistent_last_frame = cur_frame;
        c.consecutive_changes = 0;
        c.cache_slot = int32_t(entries.size());
        entries.push_back(skin);
        total_bytes += bytes;
    }
};

SkinnedVBCache g_skinned_vb_cache;

}  // namespace

void SkinnedMeshRenderer::release_skin_cache() const {
    g_skinned_vb_cache.detach(this);
    forget_skinned_renderer_cache(this);
    auto& c = skin_cache_;
    c.dev = nullptr;
    c.mesh = nullptr;
    c.mesh_rev = 0;
    c.frame = -1;
    c.transform_gen = 0;
    c.ring_epoch = 0;
    c.bone_count = 0;
    c.bone_hash = 0;
    c.stream = {};
    c.has_poses = false;
    c.poses.poses.clear();
    c.poses.valid.clear();
    c.world_stamp.clear();
    c.gpu_palette_mesh = nullptr;
    c.gpu_palette_mesh_rev = 0;
    c.gpu_palette_bone_count = 0;
    c.gpu_palette_bone_hash = 0;
    c.gpu_palette_tgen = 0;
    c.gpu_palette_stamp.clear();
    c.gpu_palette_rows.clear();
    c.gpu_palette_needs_scaled = false;
    c.gpu_palette_valid = false;
}

void clear_static_sprite_batches() {
    g_static_sprite_batches.clear();
    g_tiled_sliced_sprites.clear();
}

namespace {

struct PendingSkin : SkinPoseJob {
    bool same_mesh, promote;
    uint32_t stride;
    size_t bytes;
    gfx::VertexStream stream;
};

// Both the scene pass and individual draws use the same cache tests. A miss with a
// non-null pending.skin needs pose evaluation. Copy world before bone lookups grow tcache.
bool prepare_skin(const SkinnedMeshRenderer* skin, Matrix4 world, gfx::VertexStream& out_stream,
                  TransformWorldCache* tcache, uint32_t world_idx, PendingSkin& pending) {
    pending.skin = nullptr;
    if (!skin || skin->is_destroyed()) return false;
    Mesh* mesh = skin->active_mesh();
    if (!mesh || mesh->submesh_count() <= 0 || mesh->bind_poses().empty()) return false;
    gfx::Device* dev = device();
    if (!dev) return false;

    const int cur_frame = frame_number();
    const uint64_t cur_tgen = transform_change_generation();
    const uint64_t cur_ring_ep = g_ring[0].epoch;
    const uint64_t mesh_rev = mesh->revision();
    g_skinned_vb_cache.sync_context(dev, cur_frame);

    const uint64_t bhash = skin->bone_ids_hash();

    auto& c = skin->skin_cache_;
    if (c.dev != dev) {
        g_skinned_vb_cache.detach(skin);
        c.has_poses = false;
        c.world_stamp.clear();
        c.stream = {};
    }

    // Fast path 1: same frame, same global transform generation, same mesh/bones/world -> O(1) hit.
    if (c.dev == dev && c.mesh == mesh && c.mesh_rev == mesh_rev && c.frame == cur_frame &&
        c.transform_gen == cur_tgen && c.bone_count == skin->bone_ids.size() && c.bone_hash == bhash &&
        std::memcmp(c.world.m, world.m, sizeof(world.m)) == 0) {
        if (c.persistent_buf) {
            c.persistent_last_frame = cur_frame;
            out_stream = {c.persistent_buf.get(), c.persistent_stride, 0};
            return true;
        }
        if (c.ring_epoch == cur_ring_ep && c.stream.buffer != nullptr) {
            out_stream = c.stream;
            return true;
        }
    }

    const uint32_t root_wver =
        (tcache && world_idx != TransformWorldCache::kInvalid &&
         !std::memcmp(world.m, tcache->world_at(world_idx).m, sizeof(world.m))) ? tcache->world_ver_at(world_idx) : 0u;
    const bool same_mesh = (c.dev == dev && c.mesh == mesh && c.mesh_rev == mesh_rev);

    // Fast path 1b: local rigs check only contributing transform versions.
    // World-space fallback also needs the original root world version.
    if (same_mesh && c.has_poses && c.bone_count == skin->bone_ids.size() && c.bone_hash == bhash &&
        (c.persistent_buf || (c.ring_epoch == cur_ring_ep && c.stream.buffer != nullptr)) &&
        check_skin_bones_unchanged(*mesh, *skin, bhash, root_wver, tcache, c.world_stamp)) {
        if (c.persistent_buf) {
            static profile::Counter* const c_pose_hit = profile::counter("skin: pose_cache_hit");
            if (profile::enabled()) {
                profile::Scope sc(c_pose_hit);
            }
            c.frame = cur_frame;
            c.transform_gen = cur_tgen;
            c.world = world;
            c.persistent_last_frame = cur_frame;
            c.consecutive_changes = 0;
            out_stream = {c.persistent_buf.get(), c.persistent_stride, 0};
            return true;
        }
        c.frame = cur_frame;
        c.transform_gen = cur_tgen;
        c.world = world;
        out_stream = c.stream;
        return true;
    }

    const uint32_t stride = skin_stride(*mesh);
    if (mesh->vertex_count() <= 0 || size_t(mesh->vertex_count()) > (SIZE_MAX - 15) / stride) return false;
    pending.stride = stride;
    pending.bytes = size_t(mesh->vertex_count()) * stride;
    pending.skin = skin;
    pending.mesh = mesh;
    pending.world = world;
    pending.same_mesh = same_mesh;
    pending.root_world_ver = root_wver;
    pending.previous = same_mesh && c.has_poses ? &c.poses : nullptr;
    pending.can_reuse = c.persistent_buf || (c.ring_epoch == cur_ring_ep && c.stream.buffer);
    return false;
}

// Workers have joined. Only the render thread publishes cache hits or reserves streams.
bool reuse_pose(PendingSkin& pending, gfx::VertexStream& out_stream) {
    const auto* skin = pending.skin;
    auto& c = skin->skin_cache_;
    const auto& world = pending.world;
    const uint64_t bhash = skin->bone_ids_hash();
    const int cur_frame = frame_number();
    const uint64_t cur_tgen = transform_change_generation();
    const uint64_t cur_ring_ep = g_ring[0].epoch;
    auto& cur_stamp = pending.stamp;
    const bool pose_unchanged = pending.unchanged;

    // Fast path 2: cross-frame pose hit on persistent GPU VB (0 CPU skinning, 0 GPU upload).
    if (pose_unchanged && c.persistent_buf) {
        static profile::Counter* const c_pose_hit = profile::counter("skin: pose_cache_hit");
        if (profile::enabled()) {
            profile::Scope sc(c_pose_hit);
        }
        c.frame = cur_frame;
        c.transform_gen = cur_tgen;
        c.bone_count = skin->bone_ids.size();
        c.bone_hash = bhash;
        c.world = world;
        std::swap(c.world_stamp, cur_stamp);
        c.persistent_last_frame = cur_frame;
        c.consecutive_changes = 0;
        out_stream = {c.persistent_buf.get(), c.persistent_stride, 0};
        return true;
    }

    // Fast path 2b: same transient ring epoch (same frame, e.g. unrelated transform_gen bump or
    // rigid root+bones motion) -> reuse the already-skinned ring slice.
    if (pose_unchanged && !c.persistent_buf && c.ring_epoch == cur_ring_ep && c.stream.buffer != nullptr) {
        c.frame = cur_frame;
        c.transform_gen = cur_tgen;
        c.bone_count = skin->bone_ids.size();
        c.bone_hash = bhash;
        c.world = world;
        std::swap(c.world_stamp, cur_stamp);
        out_stream = c.stream;
        return true;
    }

    // Rebuilding a discarded slice in the same frame says nothing about motion.
    pending.promote = pose_unchanged && c.frame != cur_frame;
    pending.stream = {};
    return false;
}

bool finish_skin(PendingSkin& pending, const uint8_t* data, gfx::VertexStream& out_stream,
                 std::unique_ptr<gfx::Buffer>* large) {
    const auto* skin = pending.skin;
    auto& c = skin->skin_cache_;
    auto* dev = device();
    const int cur_frame = frame_number();
    const size_t bytes = pending.bytes;
    const uint32_t stride = pending.stride;
    auto update_meta = [&]() {
        c.dev = dev;
        c.mesh = pending.mesh;
        c.mesh_rev = pending.mesh->revision();
        c.frame = cur_frame;
        c.transform_gen = transform_change_generation();
        c.bone_count = skin->bone_ids.size();
        c.bone_hash = skin->bone_ids_hash();
        c.world = pending.world;
        std::swap(c.world_stamp, pending.stamp);
        // Anchor epsilon comparisons to the pose that produced these vertices.
        std::swap(c.poses, pending.poses);
        c.has_poses = true;
    };

    // Case A: pose just repeated across frames -> promote into a persistent Dynamic GPU VB.
    if (pending.promote && !c.persistent_buf && g_skinned_vb_cache.make_room(bytes, cur_frame, skin)) {
        auto buf = dev->create_buffer(gfx::BufferKind::Vertex, bytes, data, gfx::BufferUsage::Dynamic);
        if (buf) {
            g_skinned_vb_cache.attach(skin, std::move(buf), bytes, stride, cur_frame);
            c.stream = {};
            c.ring_epoch = 0;
            update_meta();
            out_stream = {c.persistent_buf.get(), stride, 0};
            return true;
        }
    }

    // Case B: already owns a persistent VB and pose changed -> update via write_buffer(0) while
    // intermittent, or demote back to transient ring after sustained per-frame motion.
    if (c.persistent_buf) {
        if (cur_frame != c.persistent_last_frame && c.consecutive_changes < 255) ++c.consecutive_changes;
        if (pending.same_mesh && c.persistent_bytes == bytes && c.persistent_stride == stride &&
            c.consecutive_changes < SkinnedVBCache::kDemoteChanges &&
            dev->write_buffer(c.persistent_buf.get(), 0, data, bytes)) {
            c.persistent_last_frame = cur_frame;
            c.stream = {};
            c.ring_epoch = 0;
            update_meta();
            out_stream = {c.persistent_buf.get(), stride, 0};
            return true;
        }
        g_skinned_vb_cache.detach(skin);
    }

    // Only staged promotions, updates and demotions can reach here without a reservation.
    out_stream = pending.stream;
    out_stream.stride = stride;
    if (!out_stream.buffer &&
        (!reserve_transient_bytes(gfx::BufferKind::Vertex, bytes, large != nullptr, out_stream.buffer, out_stream.offset) ||
         !dev->write_buffer(out_stream.buffer, out_stream.offset, data, bytes))) {
        if (!large) return false;  // Leave the miss to the draw, which owns the large-buffer lifetime.
        *large = dev->create_buffer(gfx::BufferKind::Vertex, bytes, data, gfx::BufferUsage::Static);
        if (!*large) return false;
        out_stream = {large->get(), stride, 0};
        c.stream = {};
        c.ring_epoch = 0;
    } else {
        c.ring_epoch = g_ring[0].epoch;
        c.stream = out_stream;
    }
    update_meta();
    return true;
}

// One reservation and map for all transient jobs. A prepass may never roll the ring,
// including during persistent cache demotion. Individual draws can safely start a new
// epoch because subsequent draws recheck their cached streams before binding them.
bool submit_skins(PendingSkin* pending, size_t count, gfx::VertexStream& stream, TransformWorldCache* tcache,
                  std::unique_ptr<gfx::Buffer>* large = nullptr) {
    static std::vector<SkinPoseJob*> poses;
    poses.resize(count);
    for (size_t i = 0; i < count; ++i) poses[i] = &pending[i];
    prepare_skin_poses(poses.data(), count, tcache);
    static profile::Counter* const counter = profile::counter("skin: cpu_skin_vertices");
    std::optional<profile::Scope> scope;
    if (profile::enabled()) scope.emplace(counter);
    auto* dev = device();
    static std::vector<SkinJob> jobs;
    static std::vector<uint8_t> scratch;
    const auto& space = g_ring[0].space;
    const size_t ring_limit = large ? space.capacity() : space.contiguous_free();
    size_t ring_bytes = 0, staged = 0, accepted = 0;
    for (size_t i = 0; i < count; ++i) {
        auto& p = pending[i];
        if (!p.success) continue;
        if (reuse_pose(p, stream)) {
            if (large) return true;
            continue;
        }
        if (p.promote || p.skin->skin_cache_.persistent_buf || p.bytes > space.capacity()) {
            if (!large && p.bytes > space.capacity() - staged) continue;
            staged += p.bytes;
        } else {
            const size_t aligned = (p.bytes + 15) & ~size_t(15);
            if (aligned > ring_limit - ring_bytes) continue;
            p.stream = {nullptr, p.stride, uint32_t(ring_bytes)};
            ring_bytes += aligned;
        }
        // Keep later jobs that fit, leaving skipped renderers for their draws.
        if (accepted != i) std::swap(pending[accepted], p);
        ++accepted;
    }
    if (!accepted) return false;
    count = accepted;
    jobs.resize(count);
    gfx::Buffer* buf = nullptr;
    uint32_t base = 0;
    if (ring_bytes && !reserve_transient_bytes(gfx::BufferKind::Vertex, ring_bytes, large != nullptr, buf, base)) {
        if (!large) return false;
        staged = pending->bytes;
        ring_bytes = 0;
    }
    if (scratch.size() < staged) scratch.resize(staged);
    uint8_t* mapped = buf ? dev->map_ring_write(buf, base, ring_bytes) : nullptr;
    if (buf && !mapped && scratch.size() < staged + ring_bytes) scratch.resize(staged + ring_bytes);
    size_t cursor = 0;
    for (size_t i = 0; i < count; ++i) {
        auto& p = pending[i];
        uint8_t* dst;
        if (buf && p.stream.stride) {
            dst = (mapped ? mapped : scratch.data() + staged) + p.stream.offset;
            p.stream.buffer = buf;
            p.stream.offset += base;
        } else {
            dst = scratch.data() + cursor;
            cursor += p.bytes;
        }
        jobs[i] = {p.mesh, &p.poses, dst, false, &p.normals};
    }
    // Shadow and depth passes can be the first user of a large mesh too.
    skin_vertex_batch(jobs.data(), count, true);
    if (mapped) {
        dev->unmap_ring_write(buf, ring_bytes);
    } else if (buf && !dev->write_buffer(buf, base, scratch.data() + staged, ring_bytes)) {
        if (!large) return false;
        pending->stream = {};
    }

    bool ok = true;
    for (size_t i = 0; i < count; ++i) {
        auto& p = pending[i];
        // Never use a mapped pointer after unmapping. Transient jobs only publish the stream.
        if (!jobs[i].success || !finish_skin(p, p.stream.buffer ? nullptr : jobs[i].output, stream, large)) ok = false;
    }
    return ok;
}

}  // namespace

bool detail::skin_mesh_renderer_once(const SkinnedMeshRenderer* skin, const Matrix4& world,
                                     gfx::VertexStream& out_stream, std::unique_ptr<gfx::Buffer>& out_large_buffer,
                                     TransformWorldCache* tcache, uint32_t world_idx) {
    static PendingSkin pending;
    if (prepare_skin(skin, world, out_stream, tcache, world_idx, pending)) return true;
    return pending.skin && submit_skins(&pending, 1, out_stream, tcache, &out_large_buffer);
}

namespace {

bool gpu_skin_candidate(const SkinnedMeshRenderer& skin, Mesh& mesh) {
    const auto bones = mesh.bind_poses().size();
    if (!gpu_skin_enabled() || !bones || bones > 256 || skin.bone_ids.size() < bones ||
        !device() || !device()->supports_uniform_buffers()) return false;
    for (size_t i = 0; i < skin.shared_material_count(); ++i)
        if (material_may_skin(skin.active_material(i), bones)) return mesh.prepare_gpu_skin();
    return false;
}

// One per renderer submission. Bind the compact stream only for actual palette
// programs. A mixed-pass material can request the CPU stream lazily, once.
struct SkinDraw final : gfx::VertexSource {
    const SkinnedMeshRenderer* renderer = nullptr;
    const Matrix4* world = nullptr;
    TransformWorldCache* cache = nullptr;
    uint32_t world_idx = TransformWorldCache::kInvalid;
    gfx::VertexStream cpu;
    std::unique_ptr<gfx::Buffer>* large = nullptr;
    gfx::VertexAttrib attributes[18];
    gfx::UniformBufferBinding palette{};
    bool needs_scaled = false;
    const Mesh* mesh = nullptr;
    const SkinBonePoses* poses = nullptr;
    mutable std::optional<gfx::UniformBufferBinding> palettes[2];

    static bool vs_reads_normal(const gfx::Program* vs) {
        bool has_pos = false, has_normal = false;
        for (const auto& input : vs->inputs) {
            if (input.semantic == gfx::Semantic::Position) has_pos = true;
            else if (input.semantic == gfx::Semantic::Normal) has_normal = true;
        }
        return has_normal || !has_pos;
    }

    bool uses_gpu_skin(gfx::Program* vs) const {
        const size_t n = palette.data ? (palette.size / 48) : (poses ? poses->poses.size() : 0);
        if (!supports_gpu_skin(vs, n, true)) return false;
        const bool need_normals = vs_reads_normal(vs);
        if (palette.data) return !need_normals || !needs_scaled || vs->uniform_buffer(0)->name == "u_SkinBonesScaled";
        if (!mesh || !poses) return false;
        auto& slot = palettes[need_normals];
        if (!slot) {
            static std::vector<Vector4> scratch[2];
            auto& rows = scratch[need_normals];
            slot.emplace();
            if (pack_skin_palette(*mesh, *poses, rows, need_normals)) {
                *slot = {gfx::Stage::Vertex, 0, rows.data(), rows.size() * sizeof(Vector4)};
                if (need_normals) palettes[0] = slot;
            }
        }
        return slot->data != nullptr;
    }

    bool same_position_path(gfx::Program* a, gfx::Program* b) const override {
        return uses_gpu_skin(a) == uses_gpu_skin(b);
    }

    bool resolve(gfx::Program* vs, gfx::DrawCall& call) override {
        if (uses_gpu_skin(vs)) {
            if (palette.data) {
                call.uniform_buffers = &palette;
            } else {
                call.uniform_buffers = &*palettes[vs_reads_normal(vs)];
            }
            return true;
        }
        if (!cpu.buffer && !skin_mesh_renderer_once(renderer, *world, cpu, *large, cache, world_idx)) return false;
        // Replace the compact stream with deformed position/normal/tangent.
        // Keep the other channels, including the lighting pass's stride-zero defaults.
        int stream = -1;
        for (int i = 0; i < call.attrib_count; ++i)
            if (call.attribs[i].semantic == gfx::Semantic::BlendIndices) stream = call.attribs[i].stream;
        if (stream < 0 || stream >= call.stream_count || call.attrib_count > 18) return false;
        call.streams[stream] = cpu;
        int n = 0;
        for (int i = 0; i < call.attrib_count; ++i) {
            auto a = call.attribs[i];
            if (a.semantic == gfx::Semantic::BlendWeight || a.semantic == gfx::Semantic::BlendIndices) continue;
            if (a.semantic <= gfx::Semantic::Tangent && call.streams[a.stream].stride) {
                constexpr uint16_t offsets[] = {offsetof(SkinnedVertex, position), offsetof(SkinnedVertex, normal),
                                                offsetof(SkinnedVertex, tangent)};
                a.stream = uint8_t(stream);
                a.format = gfx::AttribFormat::Float32;
                a.dim = a.semantic == gfx::Semantic::Tangent ? 4 : 3;
                a.offset = offsets[int(a.semantic)];
            }
            attributes[n++] = a;
        }
        call.attribs = attributes;
        call.attrib_count = n;
        return true;
    }
};

}  // namespace

void detail::preskin_visible_skinned_meshes(const std::vector<Drawable>& list, TransformWorldCache& tcache) {
    if (tcache.invalidated_in_pass) return;
    static profile::Counter* const c_preskin = profile::counter("render: preskin");
    std::optional<profile::Scope> sc_preskin;
    if (profile::enabled()) sc_preskin.emplace(c_preskin);
    static std::vector<PendingSkin> pending;
    static std::vector<SkinPoseJob> gpu_pending;
    static std::vector<SkinPoseJob*> gpu_ptrs;
    static const bool allow_scaled = env_switch("RADICAL_GPU_SKIN_SCALED", true);
    static uint64_t pass = 0;
    ++pass;
    const uint64_t cur_tgen = transform_change_generation();
    size_t count = 0;
    size_t gpu_count = 0;
    gfx::VertexStream ignored{};
    for (const Drawable& d : list) {
        if (d.kind != Drawable::MeshR) continue;
        const auto* skin = fast_object_cast<SkinnedMeshRenderer>(d.obj);
        if (!skin || skin->is_destroyed() || !skin->enabled || skin->force_rendering_off || !skin->game_object ||
            skin->skin_cache_.preskin_pass == pass) continue;
        skin->skin_cache_.preskin_pass = pass;
        Mesh* mesh = skin->active_mesh();
        if (!mesh || mesh->bind_poses().empty() || mesh->submesh_count() <= 0) continue;
        const Matrix4 world = tcache.mesh_world_at(d.world_idx);
        Matrix4 rigid_world;
        if (try_rigid_single_bone_world(*mesh, *skin, world, rigid_world, &tcache)) continue;
        if (gpu_skin_candidate(*skin, *mesh)) {
            auto& c = skin->skin_cache_;
            const uint64_t mesh_rev = mesh->revision();
            const uint64_t bhash = skin->bone_ids_hash();
            const uint32_t root_wver =
                (d.world_idx != TransformWorldCache::kInvalid &&
                 !std::memcmp(world.m, tcache.world_at(d.world_idx).m, sizeof(world.m)))
                    ? tcache.world_ver_at(d.world_idx)
                    : 0u;
            const bool same_meta = c.gpu_palette_valid && c.gpu_palette_mesh == mesh &&
                                   c.gpu_palette_mesh_rev == mesh_rev &&
                                   c.gpu_palette_bone_count == skin->bone_ids.size() &&
                                   c.gpu_palette_bone_hash == bhash;
            if (same_meta &&
                ((c.gpu_palette_tgen == cur_tgen &&
                  std::memcmp(c.gpu_palette_world.m, world.m, sizeof(world.m)) == 0) ||
                 check_skin_bones_unchanged(*mesh, *skin, bhash, root_wver, &tcache, c.gpu_palette_stamp))) {
                c.gpu_palette_tgen = cur_tgen;
                c.gpu_palette_world = world;
                continue;
            }
            if (gpu_count == gpu_pending.size()) gpu_pending.emplace_back();
            auto& j = gpu_pending[gpu_count++];
            j.skin = skin;
            j.mesh = mesh;
            j.world = world;
            j.root_world_ver = root_wver;
            j.previous = nullptr;
            j.can_reuse = false;
            j.unchanged = false;
            j.success = false;
            j.skip_normals = true;
            j.pack_palette = true;
            j.allow_scaled_palette = allow_scaled;
            j.palette_ok = false;
            j.palette_needs_scaled = false;
            j.palette_rows = &c.gpu_palette_rows;
            continue;
        }
        if (count == pending.size()) pending.emplace_back();
        prepare_skin(skin, world, ignored, &tcache, d.world_idx, pending[count]);
        if (pending[count].skin) ++count;
    }
    if (gpu_count) {
        gpu_ptrs.resize(gpu_count);
        for (size_t i = 0; i < gpu_count; ++i) gpu_ptrs[i] = &gpu_pending[i];
        prepare_skin_poses(gpu_ptrs.data(), gpu_count, &tcache);
        for (size_t i = 0; i < gpu_count; ++i) {
            auto& j = gpu_pending[i];
            auto& c = j.skin->skin_cache_;
            if (j.success && j.palette_ok) {
                c.gpu_palette_mesh = j.mesh;
                c.gpu_palette_mesh_rev = j.mesh->revision();
                c.gpu_palette_bone_count = j.skin->bone_ids.size();
                c.gpu_palette_bone_hash = j.skin->bone_ids_hash();
                c.gpu_palette_tgen = cur_tgen;
                c.gpu_palette_world = j.world;
                std::swap(c.gpu_palette_stamp, j.stamp);
                c.gpu_palette_needs_scaled = j.palette_needs_scaled;
                c.gpu_palette_valid = true;
            } else {
                c.gpu_palette_valid = false;
            }
        }
    }
    if (count) submit_skins(pending.data(), count, ignored, &tcache);
}

void detail::draw_mesh_renderer_shadow(const Renderer* mr, const Matrix4& world, const Matrix4* world_inv,
                                       const float* precomputed_det3, int casting_mode,
                                       const gfx::VertexStream* preskinned) {
    if (!mr || mr->is_destroyed() || !mr->enabled || mr->force_rendering_off || !mr->game_object) return;
    const auto* rigid = fast_object_cast<MeshRenderer>(mr);
    const auto* skin = rigid ? nullptr : static_cast<const SkinnedMeshRenderer*>(mr);
    Mesh* mesh = rigid ? rigid->active_mesh() : skin->active_mesh();
    if (!mesh || mesh->submesh_count() <= 0) return;
    const gfx::VertexStream* stream = preskinned;
    gfx::VertexStream deformed;
    std::unique_ptr<gfx::Buffer> large_buffer;
    Matrix4 effective_world = world;
    const Matrix4* draw_world = &world;
    const Matrix4* draw_inv = world_inv;
    const float* draw_det3 = precomputed_det3;
    if (!stream && skin && !mesh->bind_poses().empty()) {
        if (try_rigid_single_bone_world(*mesh, *skin, world, effective_world)) {
            draw_world = &effective_world;
            draw_inv = nullptr;
            draw_det3 = nullptr;
        } else {
            if (!skin_mesh_renderer_once(skin, world, deformed, large_buffer)) return;
            stream = &deformed;
        }
    }
    const int first = rigid && rigid->batch_count ? rigid->first_submesh : 0;
    const int count = rigid && rigid->batch_count ? rigid->batch_count : mesh->submesh_count();
    const PropertySheet* mpb = mr->property_block_if_any();
    for (int s = 0; s < count; s++) {
        Material* mat = mr->active_material(size_t(s));
        if (!mat && mr->shared_material_count() > 0) mat = mr->active_material(0);
        if (!mat) continue;
        const PropertySheet* sub_mpb = mr->property_block_for_material(s);
        const PropertySheet* eff_mpb = sub_mpb ? (sub_mpb->empty() ? nullptr : sub_mpb) : mpb;
        submit_mesh_shadow_draw(mesh, first + s, *draw_world, draw_inv, draw_det3, mat, eff_mpb, casting_mode, stream);
    }
}

void detail::draw_mesh_renderer_depth(const Renderer* mr, const Matrix4& world, TransformWorldCache* tcache,
                                      uint32_t world_idx) {
    if (!mr || mr->is_destroyed() || mr->destroying || !mr->enabled || mr->force_rendering_off || !mr->game_object ||
        mr->game_object->is_destroyed() || mr->game_object->destroying || !mr->game_object->active_in_hierarchy())
        return;
    const auto* rigid = fast_object_cast<MeshRenderer>(mr);
    const auto* skin = rigid ? nullptr : static_cast<const SkinnedMeshRenderer*>(mr);
    Mesh* mesh = rigid ? rigid->active_mesh() : skin->active_mesh();
    if (!mesh || mesh->submesh_count() <= 0) return;
    const int first = rigid && rigid->batch_count ? rigid->first_submesh : 0;
    const int count = rigid && rigid->batch_count ? rigid->batch_count : mesh->submesh_count();
    bool any_opaque_caster = false;
    for (int s = 0; s < count; ++s) {
        Material* mat = mr->active_material(size_t(s));
        if (!mat && mr->shared_material_count() > 0) mat = mr->active_material(0);
        if (material_has_opaque_shadow_caster(mat)) {
            any_opaque_caster = true;
            break;
        }
    }
    if (!any_opaque_caster) return;
    const gfx::VertexStream* stream = nullptr;
    gfx::VertexStream deformed;
    std::unique_ptr<gfx::Buffer> large_buffer;
    Matrix4 effective_world = world;
    const Matrix4* draw_world = &world;
    if (skin && !mesh->bind_poses().empty()) {
        TransformWorldCache* skin_tcache = (tcache && !tcache->invalidated_in_pass) ? tcache : nullptr;
        const uint32_t skin_widx = skin_tcache ? world_idx : TransformWorldCache::kInvalid;
        if (try_rigid_single_bone_world(*mesh, *skin, world, effective_world, skin_tcache)) {
            draw_world = &effective_world;
        } else {
            if (!skin_mesh_renderer_once(skin, world, deformed, large_buffer, skin_tcache, skin_widx)) return;
            stream = &deformed;
        }
    }
    const PropertySheet* mpb = mr->property_block_if_any();
    for (int s = 0; s < count; ++s) {
        Material* mat = mr->active_material(size_t(s));
        if (!mat && mr->shared_material_count() > 0) mat = mr->active_material(0);
        if (!mat) continue;
        const PropertySheet* sub_mpb = mr->property_block_for_material(s);
        const PropertySheet* eff_mpb = sub_mpb ? (sub_mpb->empty() ? nullptr : sub_mpb) : mpb;
        submit_camera_depth_draw(mesh, first + s, *draw_world, nullptr, mat, eff_mpb, stream);
    }
}

static void draw_mesh_queue(MeshCall& mc, const Renderer* mr, const Matrix4& world, TransformWorldCache* tcache,
                            uint32_t world_idx, std::optional<uint32_t> queue) {
    if (!mr || mr->is_destroyed() || !mr->enabled || mr->force_rendering_off || !mr->game_object) return;
    const auto* rigid = fast_object_cast<MeshRenderer>(mr);
    const auto* skin = rigid ? nullptr : static_cast<const SkinnedMeshRenderer*>(mr);
    Mesh* mesh = nullptr;
    if (rigid) {
        const auto& cc = rigid->cull_cache;
        if (cc.valid && cc.mesh && cc.mesh_cull_epoch == mesh_cull_epoch()) {
            mesh = const_cast<Mesh*>(cc.mesh);
        } else {
            mesh = rigid->active_mesh();
        }
    } else {
        mesh = skin->active_mesh();
    }
    if (!mesh || mesh->submesh_count() <= 0) return;
    const gfx::VertexStream* stream = nullptr;
    gfx::VertexStream deformed;
    std::unique_ptr<gfx::Buffer> large_buffer;
    Matrix4 effective_world;
    const bool has_skin_poses = (skin && !mesh->bind_poses().empty());
    bool used_rigid_bone_world = false;
    std::optional<SkinDraw> gpu;
    const uint32_t pre_skin_wver =
        (tcache && world_idx != TransformWorldCache::kInvalid) ? tcache->world_ver_at(world_idx) : 0u;
    if (has_skin_poses) {
        effective_world = world;
        TransformWorldCache* skin_tcache = (tcache && !tcache->invalidated_in_pass) ? tcache : nullptr;
        const uint32_t skin_widx = skin_tcache ? world_idx : TransformWorldCache::kInvalid;
        if (try_rigid_single_bone_world(*mesh, *skin, effective_world, effective_world, skin_tcache)) {
            used_rigid_bone_world = true;
        } else {
            if (gpu_skin_candidate(*skin, *mesh)) {
                auto& c = skin->skin_cache_;
                const uint64_t cur_tgen = transform_change_generation();
                const uint64_t mesh_rev = mesh->revision();
                const uint64_t bhash = skin->bone_ids_hash();
                const uint32_t root_wver =
                    (skin_tcache && skin_widx != TransformWorldCache::kInvalid &&
                     !std::memcmp(effective_world.m, skin_tcache->world_at(skin_widx).m, sizeof(effective_world.m)))
                        ? pre_skin_wver
                        : 0u;
                const bool same_meta = c.gpu_palette_valid && c.gpu_palette_mesh == mesh &&
                                       c.gpu_palette_mesh_rev == mesh_rev &&
                                       c.gpu_palette_bone_count == skin->bone_ids.size() &&
                                       c.gpu_palette_bone_hash == bhash;
                bool palette_ready = same_meta &&
                                     ((c.gpu_palette_tgen == cur_tgen &&
                                       std::memcmp(c.gpu_palette_world.m, effective_world.m, sizeof(effective_world.m)) ==
                                           0) ||
                                      check_skin_bones_unchanged(*mesh, *skin, bhash, root_wver, skin_tcache,
                                                                 c.gpu_palette_stamp));
                if (palette_ready) {
                    c.gpu_palette_tgen = cur_tgen;
                    c.gpu_palette_world = effective_world;
                    auto& source = gpu.emplace();
                    source.needs_scaled = c.gpu_palette_needs_scaled;
                    source.renderer = skin;
                    source.world = &effective_world;
                    source.cache = skin_tcache;
                    source.world_idx = skin_widx;
                    source.large = &large_buffer;
                    source.palette = {gfx::Stage::Vertex, 0, c.gpu_palette_rows.data(),
                                      c.gpu_palette_rows.size() * sizeof(Vector4)};
                } else {
                    static SkinBonePoses poses;
                    static const bool allow_scaled = env_switch("RADICAL_GPU_SKIN_SCALED", true);
                    bool needs_scaled = false;
                    SkinBoneWorldStamp stamp;
                    if (compute_skin_bone_poses(*mesh, *skin, effective_world, poses, skin_tcache, bhash,
                                                root_wver, skin_tcache ? &stamp : nullptr)) {
                        if (pack_skin_palette(*mesh, poses, c.gpu_palette_rows, true,
                                              allow_scaled ? &needs_scaled : nullptr)) {
                            c.gpu_palette_mesh = mesh;
                            c.gpu_palette_mesh_rev = mesh_rev;
                            c.gpu_palette_bone_count = skin->bone_ids.size();
                            c.gpu_palette_bone_hash = bhash;
                            c.gpu_palette_tgen = cur_tgen;
                            c.gpu_palette_world = effective_world;
                            std::swap(c.gpu_palette_stamp, stamp);
                            c.gpu_palette_needs_scaled = needs_scaled;
                            c.gpu_palette_valid = true;
                            auto& source = gpu.emplace();
                            source.needs_scaled = c.gpu_palette_needs_scaled;
                            source.renderer = skin;
                            source.world = &effective_world;
                            source.cache = skin_tcache;
                            source.world_idx = skin_widx;
                            source.large = &large_buffer;
                            source.palette = {gfx::Stage::Vertex, 0, c.gpu_palette_rows.data(),
                                              c.gpu_palette_rows.size() * sizeof(Vector4)};
                        } else {
                            c.gpu_palette_valid = false;
                            // Non-uniform or sheared poses still use GPU skinning on passes that do not read NORMAL.
                            auto& source = gpu.emplace();
                            source.renderer = skin;
                            source.world = &effective_world;
                            source.cache = skin_tcache;
                            source.world_idx = skin_widx;
                            source.large = &large_buffer;
                            source.mesh = mesh;
                            source.poses = &poses;
                        }
                    } else {
                        c.gpu_palette_valid = false;
                    }
                }
            }
            if (!gpu) {
                if (!skin_mesh_renderer_once(skin, effective_world, deformed, large_buffer, skin_tcache, skin_widx)) return;
                stream = &deformed;
            }
        }
    }
    const int first = rigid && rigid->batch_count ? rigid->first_submesh : 0;
    const int count = rigid && rigid->batch_count ? rigid->batch_count : mesh->submesh_count();
    const PropertySheet* mpb = mr->property_block_if_any();
    const bool inv_valid =
        !used_rigid_bone_world &&
        (!tcache || world_idx == TransformWorldCache::kInvalid || tcache->world_ver_at(world_idx) == pre_skin_wver);
    TransformWorldCache* inv_tcache = inv_valid ? tcache : nullptr;
    const uint32_t inv_idx = inv_valid ? world_idx : TransformWorldCache::kInvalid;
    for (int s = 0; s < count; s++) {
        Material* mat = mr->active_material(size_t(s));
        if (!mat && mr->shared_material_count() > 0) mat = mr->active_material(0);
        if (!mat || (queue && uint32_t(mat->queue()) != *queue)) continue;
        const PropertySheet* sub_mpb = mr->property_block_for_material(s);
        const PropertySheet* eff_mpb = sub_mpb ? (sub_mpb->empty() ? nullptr : sub_mpb) : mpb;
        detail::submit_mesh_draw_cached(mc, mesh, first + s, has_skin_poses ? effective_world : world, mat, eff_mpb,
                                        nullptr, stream, inv_tcache, inv_idx, gpu ? &*gpu : nullptr);
    }
    // `large_buffer` is local to this draw; flush any pending deferred passes that reference it.
    if (large_buffer) {
        flush_opaque_forward_add_fast();
        flush_legacy_prepass_fast();
    }
}

void detail::draw_mesh_renderer(const Renderer* mr, const Matrix4& world, TransformWorldCache* tcache,
                                uint32_t world_idx) {
    MeshCall mc;
    draw_mesh_queue(mc, mr, world, tcache, world_idx, std::nullopt);
}

namespace {

bool sprite_shape_cache_enabled() {
    static const bool on = env_switch("RADICAL_SHAPE_CACHE", true);
    return on;
}

// A SpriteShapeRenderer's segments (sprite.h), as Unity lays them out: segment i's vertices follow the earlier
// segments' (its first vertex is the sum of their vertexCount) and its indices follow theirs, counted from its own
// first vertex. Each draws only its own vertex range: the fill with material 0 and the fill texture, the others with
// material 1 (0 when it has one) and their sprite's texture. A segment whose ranges don't fit the buffers, or with an
// index past its vertices, is skipped (logged once).
void draw_sprite_shape_renderer(const SpriteShapeRenderer* ss, const Matrix4& world) {
    if (!ss || ss->is_destroyed() || !ss->enabled || ss->force_rendering_off || !ss->game_object) return;
    if (ss->segments.empty() || ss->positions.empty() || ss->uv0.size() < ss->positions.size()) return;
    Material* shape_mat0 = ss->active_material_0();
    if (!shape_mat0) shape_mat0 = default_sprite_material();
    const bool mat0_drawable = material_has_drawable_pass(shape_mat0, true);
    bool mat1_drawable = mat0_drawable;
    if (ss->shared_material_count() >= 2) {
        Material* shape_mat1 = ss->active_material(1);
        if (!shape_mat1) shape_mat1 = default_sprite_material();
        mat1_drawable = material_has_drawable_pass(shape_mat1, true);
    }
    if (!mat0_drawable && !mat1_drawable) return;
    static std::vector<Color> scratch_col;
    static PropertySheet overrides;

    MaskPlan mask_plan;
    if (!plan_mask_test(ss, mask_plan)) return;
    StencilOverride masked_stencil;
    bool mask_materialized = false;
    bool mask_ok = true;
    auto ensure_mask_materialized = [&]() -> bool {
        if (!mask_materialized) {
            mask_ok = materialize_mask_stencil(mask_plan, masked_stencil);
            mask_materialized = true;
        }
        return mask_ok;
    };

    // Fast path for Prepare()-committed shapes: bind cached geometry_pool VB + IB directly with zero
    // per-frame index validation, vertex staging, or transient geometry copies.
    if (ss->prepared && sprite_shape_cache_enabled()) {
        gfx::Buffer* vb = nullptr;
        gfx::Buffer* ib = nullptr;
        uint32_t vb_off = 0, ib_off = 0;
        if (ss->ensure_gpu_geometry(vb, vb_off, ib, ib_off)) {
            if (ss->gpu_geo_.segments.empty()) return;
            // Materialize dynamic masks BEFORE any transient vertex ring upload (upload_transient_constant_color)
            // because transient mask draws/clears can roll over and replace the transient ring buffer.
            if (!ensure_mask_materialized()) return;
            const bool has_colors = ss->gpu_geo_.has_colors;
            const bool white_tint = !has_colors && ss->color.r == 1.0f && ss->color.g == 1.0f &&
                                    ss->color.b == 1.0f && ss->color.a == 1.0f;
            gfx::Buffer* col_buf = nullptr;
            uint32_t col_off = 0;
            bool use_const_color = false;
            bool color_ok = true;
            if (!has_colors) {
                if (white_tint) {
                    use_const_color = constant_white_color_buffer(col_buf, col_off);
                } else {
                    color_ok = upload_transient_constant_color(ss->color, col_buf, col_off);
                    use_const_color = color_ok;
                }
            }
            if (color_ok) {
                static const gfx::VertexAttrib kWhiteAttribs[2] = {
                    {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0},
                    {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 2, 0, 12},
                };
                static const gfx::VertexAttrib kTintedAttribs[3] = {
                    {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0},
                    {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 2, 0, 12},
                    {gfx::Semantic::Color, 0, gfx::AttribFormat::Float32, 4, 1, 0},
                };
                static const gfx::VertexAttrib kInterleavedColor[3] = {
                    {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0},
                    {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 2, 0, 12},
                    {gfx::Semantic::Color, 0, gfx::AttribFormat::Float32, 4, 0, 20},
                };
                const PropertySheet* pb = ss->property_block_if_any();
                const bool has_pb = pb && !pb->all().empty();
                for (const SpriteShapeRenderer::CachedSegment& seg : ss->gpu_geo_.segments) {
                    const bool fill = seg.geom_index == 0;
                    const bool use_mat0 = fill || ss->shared_material_count() < 2;
                    if (!(use_mat0 ? mat0_drawable : mat1_drawable)) continue;
                    Material* mat = use_mat0 ? ss->active_material_0() : ss->active_material(1);
                    if (!mat) mat = default_sprite_material();
                    if (!mat) continue;
                    Texture* tex = nullptr;
                    if (fill) {
                        if (ss->fill_texture && !ss->fill_texture->is_destroyed()) tex = ss->fill_texture;
                    } else if (seg.sprite_index >= 0 && size_t(seg.sprite_index) < ss->sprites.size()) {
                        const Sprite* sp = ss->sprites[size_t(seg.sprite_index)];
                        if (sp && !sp->is_destroyed() && sp->texture && !sp->texture->is_destroyed()) tex = sp->texture;
                    }
                    Texture* main_tex = tex ? tex : static_cast<Texture*>(white_texture());
                    gfx::DrawCall call;
                    if (has_colors) {
                        call.streams[0] = {vb, sizeof(SpriteBatchVert), vb_off + seg.vb_byte_offset};
                        call.stream_count = 1;
                        call.attribs = kInterleavedColor;
                        call.attrib_count = 3;
                    } else if (use_const_color) {
                        call.streams[0] = {vb, sizeof(SpritePosUv), vb_off + seg.vb_byte_offset};
                        call.streams[1] = {col_buf, 0, col_off};
                        call.stream_count = 2;
                        call.attribs = kTintedAttribs;
                        call.attrib_count = 3;
                    } else {
                        call.streams[0] = {vb, sizeof(SpritePosUv), vb_off + seg.vb_byte_offset};
                        call.stream_count = 1;
                        call.attribs = kWhiteAttribs;
                        call.attrib_count = 2;
                    }
                    call.index_buffer = ib;
                    call.index32 = false;
                    call.first_index = ib_off / 2 + seg.first_index;
                    call.index_count = seg.index_count;
                    call.topology = gfx::Topology::Triangles;
                    call.present_semantics = gfx::DrawCall::kSemanticMaskValid;

                    if (masked_stencil.stencil.enabled) set_stencil_override(&masked_stencil);
                    if (!has_pb) {
                        submit_plain_sprite_draw(mat, main_tex, world, call);
                    } else {
                        submit_sprite_draw_with_overrides(mat, main_tex, nullptr, nullptr, 0, pb, world, call);
                    }
                    if (masked_stencil.stencil.enabled) set_stencil_override(nullptr);
                }
                return;
            }
        }
    }
    size_t first_index = 0, first_vertex = 0;
    for (const SpriteShapeRenderer::Segment& seg : ss->segments) {
        const size_t count = size_t(std::max(0, seg.index_count)), vcount = size_t(std::max(0, seg.vertex_count));
        const size_t base = first_vertex, at = first_index;
        if (!count || !vcount) {
            if (count <= ss->indices.size() - std::min(at, ss->indices.size())) first_index += count;
            else first_index = ss->indices.size();
            if (vcount <= ss->positions.size() - std::min(base, ss->positions.size())) first_vertex += vcount;
            else first_vertex = ss->positions.size();
            continue;
        }
        if (at > ss->indices.size() || count > ss->indices.size() - at ||
            base > ss->positions.size() || vcount > ss->positions.size() - base) {
            RWARN_ONCE("sprite", "SpriteShapeRenderer '%s': a segment runs past its buffers (%zu+%zu of %zu vertices, %zu+%zu of %zu "
                       "indices): not drawn", ss->game_object->name.c_str(), base, vcount, ss->positions.size(), at, count,
                       ss->indices.size());
            break;
        }
        first_index = at + count;
        first_vertex = base + vcount;
        const uint16_t* idx = ss->indices.data() + at;
        uint16_t top = 0;
        for (size_t i = 0; i < count; i++) top = std::max(top, idx[i]);
        if (top >= vcount) {
            RWARN_ONCE("sprite", "SpriteShapeRenderer '%s': a segment's index %u is past its %zu vertices: not drawn",
                       ss->game_object->name.c_str(), unsigned(top), vcount);
            continue;
        }
        const bool fill = seg.geom_index == 0;
        const bool use_mat0 = fill || ss->shared_material_count() < 2;
        if (!(use_mat0 ? mat0_drawable : mat1_drawable)) continue;
        Material* mat = ss->active_material(use_mat0 ? 0 : 1);
        if (!mat) mat = default_sprite_material();
        if (!mat) continue;
        Texture* tex = nullptr;
        if (fill) {
            if (ss->fill_texture && !ss->fill_texture->is_destroyed()) tex = ss->fill_texture;
        } else if (seg.sprite_index >= 0 && size_t(seg.sprite_index) < ss->sprites.size()) {
            const Sprite* sp = ss->sprites[size_t(seg.sprite_index)];
            if (sp && !sp->is_destroyed() && sp->texture && !sp->texture->is_destroyed()) tex = sp->texture;
        }
        const bool white_shape = !ss->has_colors && ss->color.r == 1.0f && ss->color.g == 1.0f &&
                                 ss->color.b == 1.0f && ss->color.a == 1.0f;
        if (!white_shape) {
            scratch_col.resize(vcount);
            if (!ss->has_colors) {
                std::fill_n(scratch_col.data(), vcount, ss->color);
            } else {
                const float inv255 = 1.0f / 255.0f;
                for (size_t i = 0; i < vcount; i++) {
                    Color c = ss->color;
                    if (base + i < ss->colors.size()) {
                        const SpriteShapeRenderer::Rgba8& v = ss->colors[base + i];
                        c = {c.r * (v.r * inv255), c.g * (v.g * inv255), c.b * (v.b * inv255), c.a * (v.a * inv255)};
                    }
                    scratch_col[i] = c;
                }
            }
        }
        TransientStream streams[3];
        streams[0].attrib = {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0};
        streams[0].data = ss->positions.data() + base;
        streams[0].stride = sizeof(Vector3);
        streams[0].vertex_count = uint32_t(vcount);
        streams[1].attrib = {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 2, 1, 0};
        streams[1].data = ss->uv0.data() + base;
        streams[1].stride = sizeof(Vector2);
        streams[1].vertex_count = uint32_t(vcount);
        int stream_count = 2;
        if (!white_shape) {
            streams[2].attrib = {gfx::Semantic::Color, 0, gfx::AttribFormat::Float32, 4, 2, 0};
            streams[2].data = scratch_col.data();
            streams[2].stride = sizeof(Color);
            streams[2].vertex_count = uint32_t(vcount);
            stream_count = 3;
        }
        if (const PropertySheet* pb = ss->property_block_if_any()) overrides = *pb;
        else overrides.clear();
        if (!overrides.find(prop_main_tex()))
            overrides.set_texture(prop_main_tex(), tex ? tex : static_cast<Texture*>(white_texture()));
        if (!overrides.find(prop_renderer_color())) {
            const float one[4] = {1.0f, 1.0f, 1.0f, 1.0f};
            overrides.set_vector(prop_renderer_color(), one);
        }
        if (!overrides.find(prop_flip())) {
            const float one[4] = {1.0f, 1.0f, 1.0f, 1.0f};
            overrides.set_vector(prop_flip(), one);
        }
        if (!overrides.find(prop_enable_ext_alpha())) overrides.set_float(prop_enable_ext_alpha(), 0.0f);
        TransientDraw draw;
        draw.material = mat;
        draw.override_props = &overrides;
        draw.world = world;
        draw.streams = streams;
        draw.stream_count = stream_count;
        draw.indices = idx;
        draw.index_count = uint32_t(count);
        draw.index32 = false;
        draw.topology = gfx::Topology::Triangles;
        draw.camera_pass_only = true;
        if (!ensure_mask_materialized()) return;
        if (masked_stencil.stencil.enabled) set_stencil_override(&masked_stencil);
        submit_transient_draw(draw);
        if (masked_stencil.stencil.enabled) set_stencil_override(nullptr);
    }
}

}  // namespace

namespace {

// A LineRenderer's or TrailRenderer's strip (render/line.h), in world space, with its material and property block.
void draw_strip(const Renderer* lr, const LineGeometry& geo) {
    if (geo.indices.empty()) return;
    Material* mat = lr->active_material(0);
    if (!mat) mat = default_sprite_material();
    if (!mat) return;
    static PropertySheet overrides;
    if (const PropertySheet* pb = lr->property_block_if_any()) overrides = *pb;
    else overrides.clear();
    // The material's own _MainTex draws (textured lines); _RendererColor and _Flip only when nothing sets them.
    const float one[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    if (!overrides.find(prop_renderer_color()) && !mat->props.find(prop_renderer_color()))
        overrides.set_vector(prop_renderer_color(), one);
    if (!overrides.find(prop_flip()) && !mat->props.find(prop_flip())) overrides.set_vector(prop_flip(), one);
    const uint32_t vcount = uint32_t(geo.positions.size());
    TransientStream streams[3];
    streams[0].attrib = {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0};
    streams[0].data = geo.positions.data();
    streams[0].stride = sizeof(Vector3);
    streams[0].vertex_count = vcount;
    streams[1].attrib = {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 2, 1, 0};
    streams[1].data = geo.uv.data();
    streams[1].stride = sizeof(Vector2);
    streams[1].vertex_count = vcount;
    streams[2].attrib = {gfx::Semantic::Color, 0, gfx::AttribFormat::Float32, 4, 2, 0};
    streams[2].data = geo.colors.data();
    streams[2].stride = sizeof(Color);
    streams[2].vertex_count = vcount;
    TransientDraw draw;
    draw.material = mat;
    draw.override_props = &overrides;
    draw.world = Matrix4::identity();
    draw.streams = streams;
    draw.stream_count = 3;
    draw.indices = geo.indices.data();
    draw.index_count = uint32_t(geo.indices.size());
    draw.index32 = false;
    draw.topology = gfx::Topology::Triangles;
    draw.camera_pass_only = true;
    with_mask_test(lr, [&] { submit_transient_draw(draw); });
}

void draw_line_renderer(const LineRenderer* lr, const Vector3& cam_forward) {
    Material* mat = lr->active_material(0);
    if (!mat) mat = default_sprite_material();
    if (!material_has_drawable_pass(mat, true)) return;
    static LineGeometry geo;
    if (build_line_geometry(lr, cam_forward, geo)) draw_strip(lr, geo);
}

void draw_trail_renderer(TrailRenderer* tr, const Vector3& cam_forward) {
    Material* mat = tr->active_material(0);
    if (!mat) mat = default_sprite_material();
    if (!material_has_drawable_pass(mat, true)) {
        if (tr && tr->game_object) tr->update();
        return;
    }
    static LineGeometry geo;
    if (build_trail_geometry(tr, cam_forward, geo)) draw_strip(tr, geo);
}

Material* strip_batch_material(const Renderer* r) {
    if (!r || r->property_block_if_any() != nullptr || r->has_nonempty_material_property_blocks()) return nullptr;
    if (r->mask_interaction == 1 || r->mask_interaction == 2) return nullptr;
    Material* mat = r->active_material(0);
    if (!mat) mat = default_sprite_material();
    return mat;
}

bool append_strip_geometry(LineGeometry& dst, const LineGeometry& src) {
    if (src.indices.empty()) return true;
    const size_t base = dst.positions.size();
    if (base + src.positions.size() > 65535u) return false;
    dst.positions.insert(dst.positions.end(), src.positions.begin(), src.positions.end());
    dst.uv.insert(dst.uv.end(), src.uv.begin(), src.uv.end());
    dst.colors.insert(dst.colors.end(), src.colors.begin(), src.colors.end());
    const size_t old_i = dst.indices.size();
    dst.indices.resize(old_i + src.indices.size());
    const uint16_t b = uint16_t(base);
    for (size_t k = 0; k < src.indices.size(); ++k) dst.indices[old_i + k] = uint16_t(src.indices[k] + b);
    return true;
}

}  // namespace

SpriteShapeRenderer::~SpriteShapeRenderer() {
    begin_destroy();
    release_gpu_geometry();
}

void SpriteShapeRenderer::on_retire() {
    release_gpu_geometry();
    Renderer::on_retire();
}

void SpriteShapeRenderer::release_gpu_geometry() const {
    if (gpu_geo_.vb.valid()) {
        geometry::release(gfx::BufferKind::Vertex, gpu_geo_.vb, gpu_geo_.vb_bytes);
        gpu_geo_.vb = {};
    }
    if (gpu_geo_.ib.valid()) {
        geometry::release(gfx::BufferKind::Index, gpu_geo_.ib, gpu_geo_.ib_bytes);
        gpu_geo_.ib = {};
    }
    gpu_geo_.vb_bytes = 0;
    gpu_geo_.ib_bytes = 0;
    gpu_geo_.dev = nullptr;
    gpu_geo_.segments.clear();
    gpu_geo_.baked_color = {1, 1, 1, 1};
    gpu_geo_.has_colors = false;
    gpu_geo_.ready = false;
    gpu_geo_.attempted = false;
}

void SpriteShapeRenderer::invalidate_gpu_geometry() {
    release_gpu_geometry();
    prepared = false;
}

bool SpriteShapeRenderer::ensure_gpu_geometry(gfx::Buffer*& vb_out, uint32_t& vb_off, gfx::Buffer*& ib_out,
                                              uint32_t& ib_off) const {
    gfx::Device* dev = device();
    if (!dev) return false;
    if (gpu_geo_.dev && gpu_geo_.dev != dev) release_gpu_geometry();
    if (gpu_geo_.ready && (!gpu_geo_.has_colors || std::memcmp(&gpu_geo_.baked_color, &color, sizeof(Color)) == 0)) {
        if (gpu_geo_.segments.empty()) {
            vb_out = ib_out = nullptr;
            vb_off = ib_off = 0;
            return true;
        }
        if (gpu_geo_.vb.valid() && gpu_geo_.ib.valid()) {
            vb_out = geometry::buffer(gfx::BufferKind::Vertex, gpu_geo_.vb);
            ib_out = geometry::buffer(gfx::BufferKind::Index, gpu_geo_.ib);
            if (vb_out && ib_out) {
                vb_off = gpu_geo_.vb.offset;
                ib_off = gpu_geo_.ib.offset;
                return true;
            }
        }
        release_gpu_geometry();
    } else if (gpu_geo_.ready) {
        release_gpu_geometry();
    }
    if (gpu_geo_.attempted) return false;
    if (segments.empty() || positions.empty() || uv0.size() < positions.size()) return false;

    gpu_geo_.dev = dev;
    gpu_geo_.attempted = true;

    static std::vector<uint8_t> vb_stage;
    static std::vector<uint16_t> ib_stage;
    vb_stage.clear();
    ib_stage.clear();
    std::vector<CachedSegment> cached_segs;
    cached_segs.reserve(segments.size());

    size_t first_index = 0, first_vertex = 0;
    for (const Segment& seg : segments) {
        const size_t count = size_t(std::max(0, seg.index_count));
        const size_t vcount = size_t(std::max(0, seg.vertex_count));
        const size_t base = first_vertex, at = first_index;
        if (!count || !vcount) {
            if (count <= indices.size() - std::min(at, indices.size())) first_index += count;
            else first_index = indices.size();
            if (vcount <= positions.size() - std::min(base, positions.size())) first_vertex += vcount;
            else first_vertex = positions.size();
            continue;
        }
        if (at > indices.size() || count > indices.size() - at ||
            base > positions.size() || vcount > positions.size() - base) {
            RWARN_ONCE("sprite", "SpriteShapeRenderer '%s': a segment runs past its buffers (%zu+%zu of %zu vertices, %zu+%zu of %zu "
                       "indices): not drawn", game_object ? game_object->name.c_str() : "?", base, vcount, positions.size(), at, count,
                       indices.size());
            break;
        }
        first_index = at + count;
        first_vertex = base + vcount;
        const uint16_t* idx = indices.data() + at;
        uint16_t top = 0;
        for (size_t i = 0; i < count; i++) top = std::max(top, idx[i]);
        if (top >= vcount) {
            RWARN_ONCE("sprite", "SpriteShapeRenderer '%s': a segment's index %u is past its %zu vertices: not drawn",
                       game_object ? game_object->name.c_str() : "?", unsigned(top), vcount);
            continue;
        }

        const size_t vb_byte_off = (vb_stage.size() + 15u) & ~size_t(15u);
        const size_t vstride = has_colors ? sizeof(SpriteBatchVert) : sizeof(SpritePosUv);
        if (vb_byte_off > UINT32_MAX || vcount > (size_t(UINT32_MAX) - vb_byte_off) / vstride ||
            ib_stage.size() > UINT32_MAX || count > size_t(UINT32_MAX) - ib_stage.size()) {
            return false;
        }
        vb_stage.resize(vb_byte_off + vcount * vstride, 0);
        if (!has_colors) {
            auto* dst = reinterpret_cast<SpritePosUv*>(vb_stage.data() + vb_byte_off);
            for (size_t i = 0; i < vcount; i++) {
                dst[i].pos = positions[base + i];
                dst[i].uv = uv0[base + i];
            }
        } else {
            auto* dst = reinterpret_cast<SpriteBatchVert*>(vb_stage.data() + vb_byte_off);
            const float inv255 = 1.0f / 255.0f;
            for (size_t i = 0; i < vcount; i++) {
                dst[i].pos = positions[base + i];
                dst[i].uv = uv0[base + i];
                Color c = color;
                if (base + i < colors.size()) {
                    const Rgba8& v = colors[base + i];
                    c = {c.r * (v.r * inv255), c.g * (v.g * inv255), c.b * (v.b * inv255), c.a * (v.a * inv255)};
                }
                dst[i].col = c;
            }
        }

        CachedSegment cs;
        cs.vb_byte_offset = uint32_t(vb_byte_off);
        cs.first_index = uint32_t(ib_stage.size());
        cs.index_count = uint32_t(count);
        cs.geom_index = seg.geom_index;
        cs.sprite_index = seg.sprite_index;
        cached_segs.push_back(cs);

        ib_stage.insert(ib_stage.end(), idx, idx + count);
    }

    if (cached_segs.empty()) {
        gpu_geo_.segments.clear();
        gpu_geo_.has_colors = has_colors;
        gpu_geo_.baked_color = color;
        gpu_geo_.ready = true;
        vb_out = ib_out = nullptr;
        vb_off = ib_off = 0;
        return true;
    }

    const size_t vb_bytes = vb_stage.size();
    const size_t ib_bytes = ib_stage.size() * sizeof(uint16_t);
    if (vb_bytes > UINT32_MAX || ib_bytes > UINT32_MAX) return false;

    geometry::Span vb_span, ib_span;
    if (!geometry::alloc(gfx::BufferKind::Vertex, vb_stage.data(), vb_bytes, vb_span)) return false;
    if (!geometry::alloc(gfx::BufferKind::Index, ib_stage.data(), ib_bytes, ib_span)) {
        geometry::release(gfx::BufferKind::Vertex, vb_span, vb_bytes);
        return false;
    }

    gpu_geo_.vb = vb_span;
    gpu_geo_.ib = ib_span;
    gpu_geo_.vb_bytes = uint32_t(vb_bytes);
    gpu_geo_.ib_bytes = uint32_t(ib_bytes);
    gpu_geo_.segments = std::move(cached_segs);
    gpu_geo_.has_colors = has_colors;
    gpu_geo_.baked_color = color;
    gpu_geo_.ready = true;
    vb_out = geometry::buffer(gfx::BufferKind::Vertex, vb_span.page);
    ib_out = geometry::buffer(gfx::BufferKind::Index, ib_span.page);
    vb_off = vb_span.offset;
    ib_off = ib_span.offset;
    return vb_out && ib_out;
}

void SpriteShapeRenderer::set_mesh_data_count(int vertex_count, int index_count, uint32_t channel_mask) {
    invalidate_gpu_geometry();
    const size_t vc = size_t(std::max(0, vertex_count)), ic = size_t(std::max(0, index_count));
    indices.resize(ic);
    positions.resize(vc);
    uv0.resize(vc);
    has_colors = (channel_mask >> 3) & 1u;  // VertexAttribute.Color
    colors.resize(has_colors ? vc : 0);
    normals.resize((channel_mask >> 1) & 1u ? vc : 0);
    tangents.resize((channel_mask >> 2) & 1u ? vc : 0);
}

// Unified local bounds (SetLocalAABB / GetBounds()); else the vertices the segments use.
void SpriteShapeRenderer::compute_local_bounds(Vector3& center, Vector3& extents) const {
    if (has_bounds) {
        center = bounds[0];
        extents = bounds[1];
        return;
    }
    size_t used = 0;
    for (const Segment& seg : segments) {
        const size_t vc = size_t(std::max(0, seg.vertex_count));
        used += std::min(vc, positions.size() - used);
    }
    if (!used) {
        center = extents = {0, 0, 0};
        return;
    }
    Vector3 lo = positions[0], hi = positions[0];
    for (size_t i = 0; i < used; i++) {
        const Vector3& p = positions[i];
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    }
    center = {(lo.x + hi.x) / 2, (lo.y + hi.y) / 2, (lo.z + hi.z) / 2};
    extents = {(hi.x - lo.x) / 2, (hi.y - lo.y) / 2, (hi.z - lo.z) / 2};
}

namespace {

// Draws a camera's sorted list in order (draw_scene_list), batching runs of compatible neighbours: sprites (CPU-
// transformed, or cached static batches), lines, trails, particle systems, and the tiles of one tilemap.
struct SceneDraw {
    Camera* cam;
    std::vector<Drawable>& list;
    TransformWorldCache& tcache;
    const Vector3& fwd;
    bool allow_static_batch;
    int cur_frame;
    std::vector<uint32_t>& run_tiles;
    std::vector<const particles::ParticleSystemRenderer*>& run_particles;
    std::vector<SpriteBatchVert>& batch_verts;
    std::vector<SpritePosUv>& batch_pos_uv;
    std::vector<uint16_t>& batch_idx;
    bool draw_prefetch;
    bool ext_batch = false;
    Material* default_mat = nullptr;
    Texture* white_tex = nullptr;
    // 1-entry material capability cache valid for the duration of this draw_scene_list pass
    // (no materials, shaders, keywords, or lights mutate mid-pass).
    Material* cached_mat = nullptr;
    bool cached_has_drawable_pass = false;
    bool cached_cpu_batch_plain_checked = false;
    bool cached_allows_cpu_batch_plain = false;
    bool cached_cpu_batch_ext_checked = false;
    bool cached_allows_cpu_batch_ext = false;
    uint8_t cached_xform_order[3] = {1, 0, 2};
    size_t pf_obj = 0, pf_ref = 0;

    Material* resolve_default_mat() {
        if (!default_mat) default_mat = default_sprite_material();
        return default_mat;
    }

    Texture* resolve_white_tex() {
        if (!white_tex) white_tex = white_texture();
        return white_tex;
    }

    void ensure_mat_cache(Material* mat) {
        if (cached_mat == mat) return;
        cached_mat = mat;
        cached_has_drawable_pass = material_has_drawable_pass(mat, true);
        cached_cpu_batch_plain_checked = false;
        cached_cpu_batch_ext_checked = false;
    }

    bool mat_has_drawable_pass(Material* mat) {
        ensure_mat_cache(mat);
        return cached_has_drawable_pass;
    }

    bool mat_allows_cpu_batch(Material* mat, bool flip_is_identity, uint8_t out_order[3] = nullptr) {
        ensure_mat_cache(mat);
        if (flip_is_identity) {
            if (!cached_cpu_batch_ext_checked) {
                cached_cpu_batch_ext_checked = true;
                cached_allows_cpu_batch_ext =
                    material_allows_cpu_transform_batching(mat, true, true, cached_xform_order);
            }
            if (cached_allows_cpu_batch_ext && out_order) std::memcpy(out_order, cached_xform_order, 3);
            return cached_allows_cpu_batch_ext;
        }
        if (!cached_cpu_batch_plain_checked) {
            cached_cpu_batch_plain_checked = true;
            cached_allows_cpu_batch_plain =
                material_allows_cpu_transform_batching(mat, true, false, cached_xform_order);
        }
        if (cached_allows_cpu_batch_plain && out_order) std::memcpy(out_order, cached_xform_order, 3);
        return cached_allows_cpu_batch_plain;
    }

    BatchTransform batch_transform(size_t i) const {
        const uint32_t slot = list[i].world_idx;
        return {tcache.world_at(slot), tcache.hot[slot].sprite_matrix};
    }

    SpriteBatchVertexLayout classify_run_layout(size_t lo, size_t hi, Color& out_color);
    void draw_dynamic_sprite_run(const SpriteBatchKey& k0, const uint8_t xform_order[3], size_t lo, size_t hi,
                                 const StencilOverride* stencil_ovr, bool has_high_vertices = false,
                                 std::optional<bool> uniform = std::nullopt);
    // Draws sprites [i, end) from their cached static batch when it is promoted, promoting it once it held still;
    // false when the caller draws them (dynamic batching).
    bool try_draw_promoted_static_run(SpriteRenderer* sr0, Material* mat0, const MaskPlan& plan0, size_t& i);
    bool draw_static_sprite_run(const SpriteBatchKey& k0, const uint8_t xform_order[3], size_t i, size_t end,
                                bool run_non_simple, bool run_has_high_vert, bool hit_chunk_cap, uint32_t run_verts,
                                uint32_t run_indices, uint64_t member_hash, const StencilOverride* stencil_ovr);
    bool promote_static_sprite_run(StaticSpriteBatchCache::Entry* entry, const SpriteBatchKey& k0,
                                   const uint8_t xform_order[3], size_t i, size_t end,
                                   const StencilOverride* stencil_ovr);
    void track_static_sprite_run(uint64_t h, const SpriteBatchKey& k0, const uint8_t xform_order[3], size_t i,
                                 size_t rcount, bool run_non_simple, bool hit_chunk_cap, uint32_t run_verts,
                                 uint32_t run_indices, uint64_t ts_gen);
    void pf_upto(size_t x);

    // Each draws the item at `i`, or a run of items starting there; `i` is left at the run's last item.
    void draw_sprite_item(size_t& i);
    void draw_line_item(size_t& i);
    void draw_trail_item(size_t& i);
    void draw_particle_item(size_t& i);
    void draw_tilemap_item(size_t& i);
};

SpriteBatchVertexLayout SceneDraw::classify_run_layout(size_t lo, size_t hi, Color& out_color) {
    const Color c0 = static_cast<SpriteRenderer*>(list[lo].obj)->color;
    out_color = c0;
    bool all_same = true;
    for (size_t k = lo + 1; k < hi; ++k) {
        if (!color_bits_equal(static_cast<SpriteRenderer*>(list[k].obj)->color, c0)) {
            all_same = false;
            break;
        }
    }
    if (!all_same) return SpriteBatchVertexLayout::PerVertColor;
    return is_white_color(c0) ? SpriteBatchVertexLayout::WhitePosUv : SpriteBatchVertexLayout::UniformColorPosUv;
}

void SceneDraw::draw_dynamic_sprite_run(const SpriteBatchKey& k0, const uint8_t xform_order[3], size_t lo, size_t hi,
                                        const StencilOverride* stencil_ovr, bool has_high_vertices,
                                        std::optional<bool> uniform) {
    for (size_t p = lo; p < hi;) {
        auto* srp = static_cast<SpriteRenderer*>(list[p].obj);
        if (has_high_vertices && srp->draw_mode == 0 &&
            srp->sprite->draw_mesh().vertex_count > kMaxSpriteBatchVertices) {
            const int flip_ok = (srp->flip_x || srp->flip_y) ? int(mat_allows_cpu_batch(k0.mat, true)) : -1;
            draw_sprite_renderer(srp, tcache.world_at(list[p].world_idx), k0.mat, stencil_ovr, nullptr, &tcache,
                                 list[p].world_idx, false, flip_ok);
            ++p;
            continue;
        }
        size_t sub_end = has_high_vertices ? p + 1 : hi;
        while (sub_end < hi) {
            auto* srn = static_cast<SpriteRenderer*>(list[sub_end].obj);
            if (srn->draw_mode == 0 && srn->sprite->draw_mesh().vertex_count > kMaxSpriteBatchVertices) break;
            ++sub_end;
        }
        if (sub_end == p + 1) {
            const int flip_ok = (srp->flip_x || srp->flip_y) ? int(mat_allows_cpu_batch(k0.mat, true)) : -1;
            draw_sprite_renderer(srp, tcache.world_at(list[p].world_idx), k0.mat, stencil_ovr, nullptr, &tcache,
                                 list[p].world_idx, false, flip_ok);
            ++p;
            continue;
        }
        // The compatibility scan already classified the whole run. Reclassify only split runs
        // (high vertex count, failed append) and lit batches that did not inspect tint.
        Color uniform_col = srp->color;
        SpriteBatchVertexLayout layout;
        if (uniform && p == lo && sub_end == hi) {
            layout = !*uniform ? SpriteBatchVertexLayout::PerVertColor
                     : is_white_color(uniform_col) ? SpriteBatchVertexLayout::WhitePosUv
                                                   : SpriteBatchVertexLayout::UniformColorPosUv;
        } else {
            layout = classify_run_layout(p, sub_end, uniform_col);
        }
        size_t built_end = p;
        if (layout != SpriteBatchVertexLayout::PerVertColor) {
            batch_pos_uv.clear();
            batch_idx.clear();
            while (built_end < sub_end) {
                auto* srn = static_cast<SpriteRenderer*>(list[built_end].obj);
                if (!append_sprite_to_pos_uv_batch(srn, batch_transform(built_end), xform_order,
                                                   kMaxSpriteBatchVertices, batch_pos_uv, batch_idx))
                    break;
                ++built_end;
            }
            if (built_end > p + 1) {
                submit_sprite_pos_uv_batch(k0, layout, uniform_col, batch_pos_uv, batch_idx, stencil_ovr);
                p = built_end;
                continue;
            }
        } else {
            batch_verts.clear();
            batch_idx.clear();
            while (built_end < sub_end) {
                auto* srn = static_cast<SpriteRenderer*>(list[built_end].obj);
                if (!append_sprite_to_interleaved_batch(srn, batch_transform(built_end), xform_order,
                                                        kMaxSpriteBatchVertices, batch_verts, batch_idx))
                    break;
                ++built_end;
            }
            if (built_end > p + 1) {
                submit_sprite_batch(k0, batch_verts, batch_idx, stencil_ovr);
                p = built_end;
                continue;
            }
        }
        const int flip_ok = (srp->flip_x || srp->flip_y) ? int(mat_allows_cpu_batch(k0.mat, true)) : -1;
        draw_sprite_renderer(srp, tcache.world_at(list[p].world_idx), k0.mat, stencil_ovr, nullptr, &tcache,
                             list[p].world_idx, false, flip_ok);
        ++p;
    }
}

bool SceneDraw::try_draw_promoted_static_run(SpriteRenderer* sr0, Material* mat0, const MaskPlan& plan0, size_t& i) {
    if (g_static_sprite_batches.entries.empty()) return false;
    size_t slot = StaticSpriteBatchCache::first_sr_slot(sr0->instance_id);
    uint16_t ei = g_static_sprite_batches.first_sr_table[slot];
    if (ei == StaticSpriteBatchCache::kEmptySlot) return false;

    const size_t n_list = list.size();
    uint8_t cur_order[3] = {1, 0, 2};
    bool order_checked = false;
    bool order_ok = false;

    do {
        auto& e = g_static_sprite_batches.entries[ei];
        slot = (slot + 1) & (StaticSpriteBatchCache::kHashSlots - 1);
        ei = g_static_sprite_batches.first_sr_table[slot];
        if (!e.promoted || e.members.empty()) continue;
        if (e.members[0].sr_id != sr0->instance_id || e.members[0].sr_creation != sr0->creation) continue;
        if (e.mat != mat0 || e.mat_creation != mat0->creation) continue;
        if (e.extended_batch != ext_batch) continue;
        const size_t rcount = e.members.size();
        if (rcount < 2 || i + rcount > n_list) continue;
        if (e.has_non_simple && e.tex_state_gen != texture_state_generation()) continue;

        if (!order_checked) {
            order_checked = true;
            order_ok = mat_allows_cpu_batch(mat0, ext_batch, cur_order);
        }
        if (!order_ok || e.xform_order[0] != cur_order[0] || e.xform_order[1] != cur_order[1] ||
            e.xform_order[2] != cur_order[2]) {
            continue;
        }

        // Validate boundary so a newly-compatible sprite appended right after the run never gets split
        // differently from the full lookahead.
        if (i + rcount < n_list && list[i + rcount].kind == Drawable::SpriteR) {
            auto* sr_after = static_cast<SpriteRenderer*>(list[i + rcount].obj);
            if (sr_after && sr_after->sprite &&
                (sr_after->sprite->texture == sr0->sprite->texture || !sr_after->sprite->texture ||
                 !sr0->sprite->texture)) {
                Material* ma = sr_after->active_material_0();
                if (!ma) ma = resolve_default_mat();
                const bool ma_compat =
                    (ma == mat0) ||
                    (material_draw_equiv_id(mat0) != 0u && material_draw_equiv_id(ma) == material_draw_equiv_id(mat0));
                if (ma_compat) {
                    if (!e.hit_chunk_cap) continue;
                    // Verify the chunk/vertex cap still stops at i + rcount.
                    const Sprite::MeshView dma = sr_after->sprite->draw_mesh();
                    const size_t sv = (sr_after->draw_mode == 0) ? dma.vertex_count : 0;
                    const size_t si = (sr_after->draw_mode == 0) ? dma.index_count : 0;
                    const bool next_uniform =
                        (e.layout != SpriteBatchVertexLayout::PerVertColor) &&
                        color_bits_equal(sr0->color, sr_after->color);
                    const size_t next_stride = next_uniform ? sizeof(SpritePosUv) : sizeof(SpriteBatchVert);
                    const bool still_capped =
                        (size_t(e.run_verts) + sv > 65535u) ||
                        ((ma == mat0) &&
                         ((size_t(e.run_verts) + sv) * next_stride > StaticSpriteBatchCache::kMaxChunkVbBytes ||
                          (size_t(e.run_indices) + si) * sizeof(uint16_t) > StaticSpriteBatchCache::kMaxChunkVbBytes));
                    if (!still_capped) continue;
                }
            }
        }

        if (!e.main_tex || e.main_tex->is_destroyed() || e.main_tex->creation != e.main_tex_creation) continue;
        if (e.alpha_tex && (e.alpha_tex->is_destroyed() || e.alpha_tex->creation != e.alpha_tex_creation)) continue;
        Texture* const wt = resolve_white_tex();
        const bool main_is_white = (e.main_tex == wt);

        bool all_match = true;
        MaskPlan plann;
        for (size_t r = 0; r < rcount; ++r) {
            if (r >= 2) pf_upto(i + r);
            const Drawable& dr = list[i + r];
            if (dr.kind != Drawable::SpriteR) {
                all_match = false;
                break;
            }
            auto* sr = static_cast<SpriteRenderer*>(dr.obj);
            const auto& m = e.members[r];
            if (sr->instance_id != m.sr_id || sr->creation != m.sr_creation || sr->is_destroyed() || !sr->enabled ||
                sr->force_rendering_off || !sr->game_object) {
                all_match = false;
                break;
            }
            const Sprite* sp = sr->sprite;
            if (sp != m.sp || !sp || sp->is_destroyed() || sp->creation != m.sp_creation ||
                sp->gpu_geo_.geo_ver != m.sp_geo_ver || !sp->secondary_textures.empty()) {
                all_match = false;
                break;
            }
            if (tcache.world_ver_at(dr.world_idx) != m.world_ver || sr->draw_mode != m.draw_mode ||
                !color_bits_equal(m.color, sr->color) || sr->flip_x != m.flip_x || sr->flip_y != m.flip_y) {
                all_match = false;
                break;
            }
            if (sr->draw_mode != 0 &&
                (sr->tile_mode != m.tile_mode || !float_bits_equal(m.size.x, sr->size.x) ||
                 !float_bits_equal(m.size.y, sr->size.y) ||
                 !float_bits_equal(m.adaptive_threshold, sr->adaptive_mode_threshold))) {
                all_match = false;
                break;
            }
            if (const PropertySheet* pb = sr->property_block_if_any(); pb && !pb->all().empty()) {
                all_match = false;
                break;
            }
            Texture* stex = (sp->texture && !sp->texture->is_destroyed()) ? static_cast<Texture*>(sp->texture) : nullptr;
            if (stex ? (stex != e.main_tex) : !main_is_white) {
                all_match = false;
                break;
            }
            Texture* atex = (sp->alpha_texture && !sp->alpha_texture->is_destroyed()) ? sp->alpha_texture : nullptr;
            if (atex != e.alpha_tex) {
                all_match = false;
                break;
            }
            if (r > 0) {
                Material* matn = sr->active_material_0();
                if (!matn) matn = resolve_default_mat();
                if (matn != mat0) {
                    all_match = false;
                    break;
                }
                if (sr->color.a == 0.0f && sprite_is_zero_alpha_noop(sr, mat0)) {
                    all_match = false;
                    break;
                }
                if (plan0.tested || sr->mask_interaction == 1 || sr->mask_interaction == 2) {
                    if (!plan_mask_test(sr, plann) || !mask_plans_batch_compatible(plan0, plann)) {
                        all_match = false;
                        break;
                    }
                }
            }
        }
        if (!all_match) continue;

        if (e.last_seen_frame != cur_frame) {
            e.change_streak = 0;
            e.next_check_frame = -1;
            e.last_seen_frame = cur_frame;
            if (e.stable_frames < 0xffffffffu) ++e.stable_frames;
        }
        StencilOverride st0;
        if (!materialize_mask_stencil(plan0, st0)) {
            i = i + rcount - 1;
            return true;
        }
        const StencilOverride* stencil_ovr = st0.stencil.enabled ? &st0 : nullptr;
        gfx::Buffer* vb = geometry::buffer(gfx::BufferKind::Vertex, e.vb.page);
        gfx::Buffer* ib = geometry::buffer(gfx::BufferKind::Index, e.ib.page);
        if (vb && ib) {
            SpriteBatchKey k0;
            k0.ok = true;
            k0.mat = mat0;
            k0.main_tex = (sr0->sprite->texture && !sr0->sprite->texture->is_destroyed())
                              ? static_cast<Texture*>(sr0->sprite->texture)
                              : wt;
            k0.alpha_tex = (sr0->sprite->alpha_texture && !sr0->sprite->alpha_texture->is_destroyed())
                               ? sr0->sprite->alpha_texture
                               : nullptr;
            if (submit_sprite_batch_buffers(k0, e.layout, e.uniform_color, vb, e.vb.offset, ib, e.ib.offset,
                                            e.index_count, stencil_ovr)) {
                i = i + rcount - 1;
                return true;
            }
        } else {
            g_static_sprite_batches.release_entry_gpu(e);
        }
        return false;
    } while (ei != StaticSpriteBatchCache::kEmptySlot);
    return false;
}

bool SceneDraw::draw_static_sprite_run(const SpriteBatchKey& k0, const uint8_t xform_order[3], size_t i, size_t end,
                                       bool run_non_simple, bool run_has_high_vert, bool hit_chunk_cap,
                                       uint32_t run_verts, uint32_t run_indices, uint64_t h,
                                       const StencilOverride* stencil_ovr) {
    bool handled = false;
    h = StaticSpriteBatchCache::hash_mix(
        h, uint64_t(uint32_t(k0.mat->instance_id)));
    h = StaticSpriteBatchCache::hash_mix(
        h, uint64_t(uint32_t(k0.main_tex->instance_id)));
    h = StaticSpriteBatchCache::hash_mix(
        h, k0.alpha_tex ? uint64_t(uint32_t(k0.alpha_tex->instance_id)) : 0ull);
    h = StaticSpriteBatchCache::hash_mix(
        h, uint64_t(xform_order[0]) | (uint64_t(xform_order[1]) << 8) |
               (uint64_t(xform_order[2]) << 16));
    const size_t rcount = end - i;
    h = StaticSpriteBatchCache::hash_mix(h, uint64_t(rcount));

    StaticSpriteBatchCache::Entry* entry = nullptr;
    size_t slot = size_t(h) & (StaticSpriteBatchCache::kHashSlots - 1);
    while (g_static_sprite_batches.hash_table[slot] !=
           StaticSpriteBatchCache::kEmptySlot) {
        auto& e = g_static_sprite_batches
                      .entries[g_static_sprite_batches.hash_table[slot]];
        if (e.run_hash == h && e.mat == k0.mat &&
            e.mat_creation == k0.mat->creation && e.main_tex == k0.main_tex &&
            e.main_tex_creation == k0.main_tex->creation &&
            e.alpha_tex == k0.alpha_tex &&
            (!k0.alpha_tex || e.alpha_tex_creation == k0.alpha_tex->creation) &&
            e.xform_order[0] == xform_order[0] &&
            e.xform_order[1] == xform_order[1] &&
            e.xform_order[2] == xform_order[2] && e.members.size() == rcount) {
            bool id_match = true;
            for (size_t r = 0; r < rcount; ++r) {
                auto* sr = static_cast<SpriteRenderer*>(list[i + r].obj);
                if (e.members[r].sr_id != sr->instance_id ||
                    e.members[r].sr_creation != sr->creation) {
                    id_match = false;
                    break;
                }
            }
            if (id_match) {
                entry = &e;
                break;
            }
        }
        slot = (slot + 1) & (StaticSpriteBatchCache::kHashSlots - 1);
    }

    const uint64_t ts_gen = run_non_simple ? texture_state_generation() : 0;
    if (entry) {
        if (cur_frame < entry->last_seen_frame) entry->next_check_frame = -1;
        if (!entry->promoted && entry->next_check_frame > cur_frame) {
            // Continuously moving run in cooldown: skip member checks/re-snapshot.
            entry->last_seen_frame = cur_frame;
        } else if (!entry->promoted && entry->next_check_frame >= 0) {
            // Cooldown expired: take a fresh baseline snapshot for next frame.
            entry->has_non_simple = run_non_simple;
            entry->tex_state_gen = ts_gen;
            entry->last_seen_frame = cur_frame;
            entry->stable_frames = 1;
            entry->next_check_frame = -1;
            entry->promote_failed = false;
            for (size_t r = 0; r < rcount; ++r) {
                const Drawable& dr = list[i + r];
                entry->members[r] = StaticSpriteBatchCache::snapshot_member(
                    static_cast<SpriteRenderer*>(dr.obj),
                    tcache.world_ver_at(dr.world_idx));
            }
        } else {
            bool unchanged =
                (!run_non_simple || entry->tex_state_gen == ts_gen);
            if (unchanged) {
                for (size_t r = 0; r < rcount; ++r) {
                    const Drawable& dr = list[i + r];
                    auto* sr = static_cast<SpriteRenderer*>(dr.obj);
                    if (!StaticSpriteBatchCache::member_equals(
                            entry->members[r], sr,
                            tcache.world_ver_at(dr.world_idx))) {
                        unchanged = false;
                        break;
                    }
                }
            }
            if (unchanged) {
                entry->extended_batch = ext_batch;
                entry->hit_chunk_cap = hit_chunk_cap;
                entry->run_verts = run_verts;
                entry->run_indices = run_indices;
                if (entry->last_seen_frame != cur_frame) {
                    entry->change_streak = 0;
                    entry->next_check_frame = -1;
                    entry->last_seen_frame = cur_frame;
                    if (entry->stable_frames < 0xffffffffu)
                        ++entry->stable_frames;
                }
                if (entry->promoted) {
                    gfx::Buffer* vb = geometry::buffer(gfx::BufferKind::Vertex,
                                                       entry->vb.page);
                    gfx::Buffer* ib = geometry::buffer(gfx::BufferKind::Index,
                                                       entry->ib.page);
                    if (vb && ib &&
                        submit_sprite_batch_buffers(
                            k0, entry->layout, entry->uniform_color, vb,
                            entry->vb.offset, ib, entry->ib.offset,
                            entry->index_count, stencil_ovr)) {
                        handled = true;
                    } else if (!vb || !ib) {
                        g_static_sprite_batches.release_entry_gpu(*entry);
                    }
                } else if (entry->stable_frames >=
                               (run_has_high_vert ? 4u : 2u) &&
                           !entry->promote_failed) {
                    handled = promote_static_sprite_run(entry, k0, xform_order, i, end, stencil_ovr);
                }
            } else {
                // At least one member changed: release cached GPU spans.
                g_static_sprite_batches.release_entry_gpu(*entry);
                entry->has_non_simple = run_non_simple;
                entry->tex_state_gen = ts_gen;
                entry->last_seen_frame = cur_frame;
                entry->stable_frames = 1;
                entry->promote_failed = false;
                if (entry->change_streak < 255) ++entry->change_streak;
                if (entry->change_streak >=
                    StaticSpriteBatchCache::kMoveCooldownThreshold) {
                    entry->next_check_frame =
                        cur_frame + StaticSpriteBatchCache::kMoveCooldownFrames;
                } else {
                    for (size_t r = 0; r < rcount; ++r) {
                        const Drawable& dr = list[i + r];
                        entry->members[r] =
                            StaticSpriteBatchCache::snapshot_member(
                                static_cast<SpriteRenderer*>(dr.obj),
                                tcache.world_ver_at(dr.world_idx));
                    }
                }
            }
        }
    } else {
        track_static_sprite_run(h, k0, xform_order, i, rcount, run_non_simple, hit_chunk_cap, run_verts, run_indices,
                                ts_gen);
    }
    return handled;
}

bool SceneDraw::promote_static_sprite_run(StaticSpriteBatchCache::Entry* entry, const SpriteBatchKey& k0,
                                          const uint8_t xform_order[3], size_t i, size_t end,
                                          const StencilOverride* stencil_ovr) {
    bool handled = false;
    Color ucol{1, 1, 1, 1};
    const SpriteBatchVertexLayout layout =
        classify_run_layout(i, end, ucol);
    bool built_ok = true;
    const void* vdata = nullptr;
    size_t vbytes = 0;
    batch_idx.clear();
    if (layout != SpriteBatchVertexLayout::PerVertColor) {
        batch_pos_uv.clear();
        for (size_t r = i; r < end; ++r) {
            auto* sr = static_cast<SpriteRenderer*>(list[r].obj);
            if (!append_sprite_to_pos_uv_batch(sr, batch_transform(r), xform_order, 65535u, batch_pos_uv,
                                               batch_idx)) {
                built_ok = false;
                break;
            }
        }
        vdata = batch_pos_uv.data();
        vbytes = batch_pos_uv.size() * sizeof(SpritePosUv);
    } else {
        batch_verts.clear();
        for (size_t r = i; r < end; ++r) {
            auto* sr = static_cast<SpriteRenderer*>(list[r].obj);
            if (!append_sprite_to_interleaved_batch(sr, batch_transform(r), xform_order, 65535u, batch_verts,
                                                    batch_idx)) {
                built_ok = false;
                break;
            }
        }
        vdata = batch_verts.data();
        vbytes = batch_verts.size() * sizeof(SpriteBatchVert);
    }
    const size_t ibytes = batch_idx.size() * sizeof(uint16_t);
    if (built_ok && vbytes > 0 && ibytes > 0 &&
        g_static_sprite_batches.make_room_for(
            vbytes + ibytes, cur_frame, entry)) {
        geometry::Span vbs, ibs;
        if (geometry::alloc(gfx::BufferKind::Vertex, vdata,
                            vbytes, vbs)) {
            if (geometry::alloc(gfx::BufferKind::Index,
                                batch_idx.data(), ibytes,
                                ibs)) {
                entry->layout = layout;
                entry->uniform_color = ucol;
                entry->vb = vbs;
                entry->ib = ibs;
                entry->vb_bytes = uint32_t(vbytes);
                entry->ib_bytes = uint32_t(ibytes);
                entry->index_count = uint32_t(batch_idx.size());
                entry->promoted = true;
                g_static_sprite_batches.total_gpu_bytes +=
                    vbytes + ibytes;
                gfx::Buffer* vb = geometry::buffer(
                    gfx::BufferKind::Vertex, vbs.page);
                gfx::Buffer* ib = geometry::buffer(
                    gfx::BufferKind::Index, ibs.page);
                if (vb && ib &&
                    submit_sprite_batch_buffers(
                        k0, layout, ucol, vb, vbs.offset, ib,
                        ibs.offset, entry->index_count,
                        stencil_ovr)) {
                    handled = true;
                }
            } else {
                geometry::release(gfx::BufferKind::Vertex, vbs,
                                  vbytes);
                entry->promote_failed = true;
            }
        } else {
            entry->promote_failed = true;
        }
    } else {
        entry->promote_failed = true;
    }
    return handled;
}

void SceneDraw::track_static_sprite_run(uint64_t h, const SpriteBatchKey& k0, const uint8_t xform_order[3], size_t i,
                                        size_t rcount, bool run_non_simple, bool hit_chunk_cap, uint32_t run_verts,
                                        uint32_t run_indices, uint64_t ts_gen) {
    // Track new static batch candidate if capacity allows (or evict oldest
    // idle).
    if (g_static_sprite_batches.entries.size() >=
        StaticSpriteBatchCache::kMaxEntries) {
        size_t oldest_idx = SIZE_MAX;
        int oldest_f = cur_frame;
        for (size_t ei = 0; ei < g_static_sprite_batches.entries.size();
             ++ei) {
            const auto& e = g_static_sprite_batches.entries[ei];
            if (e.last_seen_frame < oldest_f) {
                oldest_f = e.last_seen_frame;
                oldest_idx = ei;
            }
        }
        if (oldest_idx != SIZE_MAX) {
            g_static_sprite_batches.erase_entry(oldest_idx);
        }
    }
    if (g_static_sprite_batches.entries.size() <
        StaticSpriteBatchCache::kMaxEntries) {
        StaticSpriteBatchCache::Entry ne;
        ne.run_hash = h;
        ne.mat = k0.mat;
        ne.mat_creation = k0.mat->creation;
        ne.main_tex = k0.main_tex;
        ne.main_tex_creation = k0.main_tex->creation;
        ne.alpha_tex = k0.alpha_tex;
        ne.alpha_tex_creation = k0.alpha_tex ? k0.alpha_tex->creation : 0;
        std::memcpy(ne.xform_order, xform_order, 3);
        ne.has_non_simple = run_non_simple;
        ne.extended_batch = ext_batch;
        ne.hit_chunk_cap = hit_chunk_cap;
        ne.run_verts = run_verts;
        ne.run_indices = run_indices;
        ne.tex_state_gen = ts_gen;
        ne.last_seen_frame = cur_frame;
        ne.stable_frames = 1;
        ne.members.reserve(rcount);
        for (size_t r = 0; r < rcount; ++r) {
            const Drawable& dr = list[i + r];
            ne.members.push_back(StaticSpriteBatchCache::snapshot_member(
                static_cast<SpriteRenderer*>(dr.obj),
                tcache.world_ver_at(dr.world_idx)));
        }
        g_static_sprite_batches.insert_entry(std::move(ne));
    }
}

void SceneDraw::pf_upto(size_t x) {
    constexpr size_t kDrawAheadObj = 8, kDrawAheadRef = 4;
    if (!draw_prefetch) return;
    const size_t n_list = list.size();
    for (const size_t lim = std::min(n_list, x + kDrawAheadObj); pf_obj < lim; ++pf_obj) {
        const Drawable& d = list[pf_obj];
        if (d.kind != Drawable::SpriteR) continue;
        const char* b = reinterpret_cast<const char*>(d.obj);
        const char* e = reinterpret_cast<const char*>(&static_cast<const SpriteRenderer*>(d.obj)->cull_cache);
        for (const char* p = b; p < e; p += 32) __builtin_prefetch(p, 0, 0);
        const char* w = reinterpret_cast<const char*>(&tcache.world_at(d.world_idx));
        __builtin_prefetch(w, 0, 0);
        __builtin_prefetch(w + 32, 0, 0);
        __builtin_prefetch(&tcache.hot[d.world_idx].world_ver, 0, 0);
    }
    for (const size_t lim = std::min(n_list, x + kDrawAheadRef); pf_ref < lim; ++pf_ref) {
        const Drawable& d = list[pf_ref];
        if (d.kind != Drawable::SpriteR) continue;
        const auto* r = static_cast<const SpriteRenderer*>(d.obj);
        if (const Sprite* sp = r->sprite) {
            __builtin_prefetch(sp, 0, 0);
            __builtin_prefetch(&sp->texture, 0, 0);
            __builtin_prefetch(&sp->positions, 0, 0);
            __builtin_prefetch(&sp->gpu_geo_, 0, 0);
        }
        if (const Material* pm = r->primary_shared_material_) __builtin_prefetch(pm, 0, 0);
    }
}

inline bool is_xy_planar_affine(BatchTransform transform) {
    const Matrix4& m = transform.world;
    return transform.affine() && m.at(0, 2) == 0.0f && m.at(1, 2) == 0.0f && m.at(2, 0) == 0.0f &&
           m.at(2, 1) == 0.0f && m.at(2, 2) > 0.0f;
}

void SceneDraw::draw_sprite_item(size_t& i) {
    const Drawable& d = list[i];
    auto* sr0 = static_cast<SpriteRenderer*>(d.obj);
    Material* mat0 = sr0->active_material_0();
    if (!mat0) mat0 = resolve_default_mat();
    if (sprite_is_zero_alpha_noop(sr0, mat0)) return;
    if (!mat_has_drawable_pass(mat0)) return;
    // Pure read-only mask planning: NEVER mutate the dynamic stencil bit cache during batch lookahead.
    MaskPlan plan0;
    if (!plan_mask_test(sr0, plan0)) return;
    if (mat0 && sr0->sprite && i + 1 < list.size() && list[i + 1].kind == Drawable::SpriteR) {
        if (allow_static_batch && try_draw_promoted_static_run(sr0, mat0, plan0, i)) return;
        auto* sr1 = static_cast<SpriteRenderer*>(list[i + 1].obj);
        // Fast reject on texture mismatch before running mask-plan checks or full material equivalence
        // (most consecutive sprites in unbatched crowds use different character/effect atlases).
        const bool tex_compat = sr1->sprite &&
                                (sr0->sprite->texture == sr1->sprite->texture || !sr0->sprite->texture ||
                                 !sr1->sprite->texture);
        MaskPlan plan1;
        const bool sr1_vis = tex_compat && plan_mask_test(sr1, plan1);
        Material* mat1 = sr1_vis ? sr1->active_material_0() : nullptr;
        if (sr1_vis && !mat1) mat1 = resolve_default_mat();
        const bool mat01_same_ptr = (mat1 == mat0);
        std::optional<uint32_t> equiv;
        auto first_equiv = [&] {
            if (!equiv) equiv = material_draw_equiv_id(mat0);
            return *equiv;
        };
        const bool mat01_equiv =
            sr1_vis && (mat01_same_ptr || (first_equiv() != 0u && first_equiv() == material_draw_equiv_id(mat1)));
        uint8_t xform_order[3] = {1, 0, 2};
        if (mat01_equiv && mask_plans_batch_compatible(plan0, plan1) &&
            mat_allows_cpu_batch(mat0, ext_batch, xform_order)) {
            const bool allow_static_pair = allow_static_batch && mat01_same_ptr;
            Texture* const wt = resolve_white_tex();
            const SpriteBatchKey k0 = sprite_batch_key_impl(sr0, batch_transform(i),
                                                            allow_static_pair, mat0, true, int(ext_batch), wt);
            if (k0.ok) {
                const SpriteBatchKey k1 = sprite_batch_key_impl(
                    sr1, batch_transform(i + 1), allow_static_pair, mat1, true, int(ext_batch), wt);
                if (k1.ok && k1.main_tex == k0.main_tex &&
                    k1.alpha_tex == k0.alpha_tex) {
                    // Scan maximal consecutive compatible run (capping total simple vertices at 65535,
                    // and chunking static-eligible runs below geometry_pool::kDedicated so promoted
                    // high-vertex runs share pooled GPU pages instead of allocating dedicated buffers).
                    const Sprite::MeshView dm0 = sr0->sprite->draw_mesh();
                    const Sprite::MeshView dm1 = sr1->sprite->draw_mesh();
                    const size_t sv0 = (sr0->draw_mode == 0) ? dm0.vertex_count : 0;
                    const size_t sv1 = (sr1->draw_mode == 0) ? dm1.vertex_count : 0;
                    const size_t si0 = (sr0->draw_mode == 0) ? dm0.index_count : 0;
                    const size_t si1 = (sr1->draw_mode == 0) ? dm1.index_count : 0;
                    size_t run_verts = sv0 + sv1;
                    size_t run_indices = si0 + si1;
                    const Color c0 = sr0->color;
                    bool run_uniform_color = color_bits_equal(c0, sr1->color);
                    bool run_non_simple = (sr0->draw_mode != 0 || sr1->draw_mode != 0);
                    bool run_has_high_vert =
                        (sv0 > kMaxSpriteBatchVertices) || (sv1 > kMaxSpriteBatchVertices);
                    bool run_same_mat_ptr = mat01_same_ptr;
                    const size_t pair_stride =
                        run_uniform_color ? sizeof(SpritePosUv) : sizeof(SpriteBatchVert);
                    const bool pair_too_large =
                        allow_static_pair && run_has_high_vert &&
                        (run_verts * pair_stride > StaticSpriteBatchCache::kMaxChunkVbBytes ||
                         run_indices * sizeof(uint16_t) > StaticSpriteBatchCache::kMaxChunkVbBytes);
                    if (!pair_too_large && run_verts <= 65535u) {
                        // Hash IDs while each renderer is hot. Lookup still verifies every ID and creation.
                        uint64_t member_hash = 14695981039346656037ull;
                        if (allow_static_pair) {
                            member_hash = StaticSpriteBatchCache::hash_mix(member_hash, uint32_t(sr0->instance_id));
                            member_hash = StaticSpriteBatchCache::hash_mix(member_hash, uint32_t(sr1->instance_id));
                        }
                        size_t end = i + 2;
                        bool hit_chunk_cap = false;
                        MaskPlan plann;
                        while (end < list.size() && list[end].kind == Drawable::SpriteR) {
                            pf_upto(end);
                            auto* sr = static_cast<SpriteRenderer*>(list[end].obj);
                            if (plan0.tested || sr->mask_interaction == 1 || sr->mask_interaction == 2) {
                                if (!plan_mask_test(sr, plann) || !mask_plans_batch_compatible(plan0, plann)) break;
                            }
                            Material* matn = sr->active_material_0();
                            if (!matn) matn = resolve_default_mat();
                            const bool next_same_mat_ptr = run_same_mat_ptr && (matn == k0.mat);
                            if (matn != k0.mat) {
                                // Keep high-vertex static runs strictly pointer-equal so StaticSpriteBatchCache
                                // remains eligible for them rather than demoting to unbatched dynamic draws.
                                const uint32_t k0_eq = first_equiv();
                                if (run_has_high_vert || k0_eq == 0u || material_draw_equiv_id(matn) != k0_eq) break;
                            }
                            const bool allow_static_next = allow_static_batch && next_same_mat_ptr;
                            const SpriteBatchKey kn = sprite_batch_key_impl(
                                sr, batch_transform(end), allow_static_next, matn, true, int(ext_batch), wt);
                            if (!kn.ok || kn.main_tex != k0.main_tex || kn.alpha_tex != k0.alpha_tex)
                                break;
                            const Sprite::MeshView dmn = sr->sprite->draw_mesh();
                            const size_t sv = (sr->draw_mode == 0) ? dmn.vertex_count : 0;
                            const size_t si = (sr->draw_mode == 0) ? dmn.index_count : 0;
                            if (run_verts + sv > 65535u) {
                                hit_chunk_cap = true;
                                break;
                            }
                            const bool next_uniform =
                                run_uniform_color && color_bits_equal(c0, sr->color);
                            const size_t next_stride =
                                next_uniform ? sizeof(SpritePosUv) : sizeof(SpriteBatchVert);
                            if (allow_static_next &&
                                ((run_verts + sv) * next_stride >
                                     StaticSpriteBatchCache::kMaxChunkVbBytes ||
                                 (run_indices + si) * sizeof(uint16_t) >
                                     StaticSpriteBatchCache::kMaxChunkVbBytes)) {
                                hit_chunk_cap = true;
                                break;
                            }
                            run_verts += sv;
                            run_indices += si;
                            run_uniform_color = next_uniform;
                            run_same_mat_ptr = next_same_mat_ptr;
                            if (allow_static_next)
                                member_hash = StaticSpriteBatchCache::hash_mix(member_hash, uint32_t(sr->instance_id));
                            if (sv > kMaxSpriteBatchVertices) run_has_high_vert = true;
                            if (sr->draw_mode != 0) run_non_simple = true;
                            ++end;
                        }

                        StencilOverride st0;
                        if (!materialize_mask_stencil(plan0, st0)) {
                            i = end - 1;
                            return;
                        }
                        const StencilOverride* stencil_ovr = st0.stencil.enabled ? &st0 : nullptr;

                        bool handled = false;
                        if (allow_static_batch && run_same_mat_ptr && run_verts <= 65535u) {
                            handled = draw_static_sprite_run(k0, xform_order, i, end, run_non_simple,
                                                             run_has_high_vert, hit_chunk_cap, uint32_t(run_verts),
                                                             uint32_t(run_indices), member_hash, stencil_ovr);
                        }

                        if (!handled) {
                            draw_dynamic_sprite_run(k0, xform_order, i, end, stencil_ovr,
                                                    run_has_high_vert, run_uniform_color);
                        }
                        i = end - 1;
                        return;
                    }
                }
            }
        } else if (mat01_equiv && mask_plans_batch_compatible(plan0, plan1) &&
                   sr0->sprite && sr1->sprite &&
                   (sr0->sprite->texture == sr1->sprite->texture || !sr0->sprite->texture ||
                    !sr1->sprite->texture)) {
            OnePassLightMode lit_mode = OnePassLightMode::Off;
            if (material_allows_onepass_lit_sprite_batching(mat0, lit_mode)) {
                const BatchTransform w0 = batch_transform(i);
                const BatchTransform w1 = batch_transform(i + 1);
                if (is_xy_planar_affine(w0) && is_xy_planar_affine(w1)) {
                    Texture* const wt = resolve_white_tex();
                    const SpriteBatchKey k0 =
                        sprite_batch_key_impl(sr0, w0, false, mat0, true, int(ext_batch), wt);
                    const SpriteBatchKey k1 =
                        k0.ok ? sprite_batch_key_impl(sr1, w1, false, mat1, true, int(ext_batch), wt)
                              : SpriteBatchKey{};
                    if (k0.ok && k1.ok && k1.main_tex == k0.main_tex &&
                        k1.alpha_tex == k0.alpha_tex) {
                        LightTarget lt0;
                        lt0.renderer = sr0;
                        ScopedLightTarget slt0(&lt0);
                        const ObjectLights ol0 = object_lights(lit_mode);
                        if (ol0.add_count == 0 && ol0.base) {
                            const LightBlock* base0 = ol0.base;
                            const uint64_t ver0 = base0->version;
                            const bool vl0 = ol0.vertex_lights;
                            lt0.renderer = sr1;
                            const ObjectLights ol1 = object_lights(lit_mode);
                            if (ol1.add_count == 0 && ol1.base == base0 && ol1.base->version == ver0 &&
                                ol1.vertex_lights == vl0) {
                                const size_t sv0 = (sr0->draw_mode == 0) ? sr0->sprite->draw_mesh().vertex_count : 0;
                                const size_t sv1 = (sr1->draw_mode == 0) ? sr1->sprite->draw_mesh().vertex_count : 0;
                                size_t run_verts = sv0 + sv1;
                                if (run_verts <= 65535u) {
                                    size_t end = i + 2;
                                    MaskPlan plann;
                                    while (end < list.size() && list[end].kind == Drawable::SpriteR) {
                                        pf_upto(end);
                                        auto* sr = static_cast<SpriteRenderer*>(list[end].obj);
                                        if (!plan_mask_test(sr, plann) || !mask_plans_batch_compatible(plan0, plann))
                                            break;
                                        Material* matn = sr->active_material_0();
                                        if (!matn) matn = resolve_default_mat();
                                        if (matn != k0.mat) {
                                            const uint32_t k0_eq = first_equiv();
                                            if (k0_eq == 0u || material_draw_equiv_id(matn) != k0_eq) break;
                                        }
                                        const BatchTransform wn = batch_transform(end);
                                        if (!is_xy_planar_affine(wn)) break;
                                        const SpriteBatchKey kn =
                                            sprite_batch_key_impl(sr, wn, false, matn, true, int(ext_batch), wt);
                                        if (!kn.ok || kn.main_tex != k0.main_tex || kn.alpha_tex != k0.alpha_tex) break;
                                        const size_t sv = (sr->draw_mode == 0) ? sr->sprite->draw_mesh().vertex_count : 0;
                                        if (run_verts + sv > 65535u) break;
                                        lt0.renderer = sr;
                                        const ObjectLights oln = object_lights(lit_mode);
                                        if (oln.add_count != 0 || oln.base != base0 || oln.base->version != ver0 ||
                                            oln.vertex_lights != vl0)
                                            break;
                                        run_verts += sv;
                                        ++end;
                                    }
                                    lt0.renderer = sr0;
                                    StencilOverride st0;
                                    if (!materialize_mask_stencil(plan0, st0)) {
                                        i = end - 1;
                                        return;
                                    }
                                    const StencilOverride* stencil_ovr = st0.stencil.enabled ? &st0 : nullptr;
                                    static constexpr uint8_t kLitOrder[3] = {0, 1, 2};
                                    draw_dynamic_sprite_run(k0, kLitOrder, i, end, stencil_ovr);
                                    i = end - 1;
                                    return;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    const int flip_ok = (sr0->flip_x || sr0->flip_y) ? int(mat_allows_cpu_batch(mat0, true)) : -1;
    draw_sprite_renderer(sr0, tcache.world_at(d.world_idx), mat0, nullptr, &plan0, &tcache, d.world_idx, true, flip_ok);
}

void SceneDraw::draw_line_item(size_t& i) {
    const Drawable& d = list[i];
    auto* lr0 = static_cast<LineRenderer*>(d.obj);
    Material* mat0 = strip_batch_material(lr0);
    if (mat0 && i + 1 < list.size() && list[i + 1].kind == Drawable::LineR &&
        strip_batch_material(static_cast<LineRenderer*>(list[i + 1].obj)) == mat0 &&
        material_allows_geometry_batching(mat0, nullptr, true)) {
        static LineGeometry batch, one;
        batch.positions.clear();
        batch.uv.clear();
        batch.colors.clear();
        batch.indices.clear();
        size_t end = i;
        while (end < list.size() && list[end].kind == Drawable::LineR) {
            auto* lr = static_cast<LineRenderer*>(list[end].obj);
            if (end > i && strip_batch_material(lr) != mat0) break;
            if (build_line_geometry(lr, fwd, one) && !append_strip_geometry(batch, one)) break;
            ++end;
        }
        if (end > i) {
            if (!batch.indices.empty()) draw_strip(lr0, batch);
            i = end - 1;
            return;
        }
    }
    draw_line_renderer(lr0, fwd);
}

void SceneDraw::draw_trail_item(size_t& i) {
    const Drawable& d = list[i];
    auto* tr0 = static_cast<TrailRenderer*>(d.obj);
    Material* mat0 = strip_batch_material(tr0);
    if (mat0 && i + 1 < list.size() && list[i + 1].kind == Drawable::TrailR &&
        strip_batch_material(static_cast<TrailRenderer*>(list[i + 1].obj)) == mat0 &&
        material_allows_geometry_batching(mat0, nullptr, true)) {
        static LineGeometry batch, one;
        batch.positions.clear();
        batch.uv.clear();
        batch.colors.clear();
        batch.indices.clear();
        size_t end = i;
        while (end < list.size() && list[end].kind == Drawable::TrailR) {
            auto* tr = static_cast<TrailRenderer*>(list[end].obj);
            if (end > i && strip_batch_material(tr) != mat0) break;
            if (build_trail_geometry(tr, fwd, one) && !append_strip_geometry(batch, one)) break;
            ++end;
        }
        if (end > i) {
            if (!batch.indices.empty()) draw_strip(tr0, batch);
            i = end - 1;
            return;
        }
    }
    draw_trail_renderer(tr0, fwd);
}

void SceneDraw::draw_particle_item(size_t& i) {
    const Drawable& d = list[i];
    auto* pr0 = static_cast<particles::ParticleSystemRenderer*>(d.obj);
    // Pure read-only mask planning: NEVER mutate the dynamic stencil bit cache during batch lookahead.
    MaskPlan plan0;
    if (!plan_mask_test(pr0, plan0)) return;
    if (i + 1 < list.size() && list[i + 1].kind == Drawable::ParticleR) {
        const particles::ParticleBatchKey k0 = particles::particle_batch_key(pr0);
        if (k0.ok && material_allows_geometry_batching(k0.mat, nullptr, true)) {
            MaskPlan plann;
            auto mask_matches = [&](const particles::ParticleSystemRenderer* pr) {
                return plan_mask_test(pr, plann) && mask_plans_batch_compatible(plan0, plann);
            };
            auto* pr1 = static_cast<particles::ParticleSystemRenderer*>(list[i + 1].obj);
            const particles::ParticleBatchKey k1 = particles::particle_batch_key(pr1);
            if (k1.ok && k1.mat == k0.mat && k1.override_tex == k0.override_tex &&
                k1.mask_interaction == k0.mask_interaction && mask_matches(pr1)) {
                run_particles.clear();
                run_particles.push_back(pr0);
                run_particles.push_back(pr1);
                size_t end = i + 2;
                while (end < list.size() && list[end].kind == Drawable::ParticleR) {
                    auto* pr = static_cast<particles::ParticleSystemRenderer*>(list[end].obj);
                    const particles::ParticleBatchKey kn = particles::particle_batch_key(pr);
                    if (!kn.ok || kn.mat != k0.mat || kn.override_tex != k0.override_tex ||
                        kn.mask_interaction != k0.mask_interaction || !mask_matches(pr))
                        break;
                    run_particles.push_back(pr);
                    ++end;
                }
                StencilOverride m0;
                if (!materialize_mask_stencil(plan0, m0)) {
                    run_particles.clear();
                    i = end - 1;
                    return;
                }
                if (m0.stencil.enabled) set_stencil_override(&m0);
                particles::draw_renderer_batch(run_particles.data(), run_particles.size(), &k0);
                if (m0.stencil.enabled) set_stencil_override(nullptr);
                run_particles.clear();
                i = end - 1;
                return;
            }
        }
    }
    StencilOverride m0;
    if (!materialize_mask_stencil(plan0, m0)) return;
    if (m0.stencil.enabled) set_stencil_override(&m0);
    particles::draw_renderer(pr0);
    if (m0.stencil.enabled) set_stencil_override(nullptr);
}

void SceneDraw::draw_tilemap_item(size_t& i) {
    const Drawable& d = list[i];
    auto* r = static_cast<TilemapRenderer*>(d.obj);
    if (d.sub == Tilemap::kNone) {
        with_mask_test(r, [&] { draw_tilemap(cam, r, nullptr, 0); });
        return;
    }
    // Individual mode: the tiles of one renderer that sort next to each other draw together.
    run_tiles.clear();
    run_tiles.push_back(d.sub);
    while (i + 1 < list.size() && list[i + 1].kind == Drawable::TilemapR && list[i + 1].obj == d.obj &&
           list[i + 1].sub != Tilemap::kNone)
        run_tiles.push_back(list[++i].sub);
    with_mask_test(r, [&] { draw_tilemap(cam, r, run_tiles.data(), run_tiles.size()); });
}

bool mesh_static_coalesce_enabled() {
    static const bool on = env_switch("RADICAL_MESH_STATIC_COALESCE", true);
    return on;
}

struct StaticMeshBatchKey {
    Mesh* mesh = nullptr;
    Material* mat = nullptr;
    uint32_t mat_equiv_id = 0;
    int32_t lm_index = -1;
    int32_t layer = 0;
    uint32_t rendering_layer_mask = 0;
    uint32_t world_key = TransformWorldCache::kInvalid;
    bool receive_shadows = false;
    bool operator==(const StaticMeshBatchKey& o) const {
        return mesh == o.mesh && mat_equiv_id == o.mat_equiv_id && lm_index == o.lm_index && layer == o.layer &&
               rendering_layer_mask == o.rendering_layer_mask && world_key == o.world_key &&
               receive_shadows == o.receive_shadows;
    }
};

struct StaticMeshBatchKeyHash {
    size_t operator()(const StaticMeshBatchKey& k) const {
        uint64_t h = uintptr_t(k.mesh) * 11400714819323198485ull;
        h ^= uint64_t(k.mat_equiv_id) * 14029467366897019727ull;
        h ^= (uint64_t(uint32_t(k.lm_index)) << 32) | uint64_t(uint32_t(k.layer));
        h ^= uint64_t(k.rendering_layer_mask) * 2654435761ull ^ (uint64_t(k.world_key) * 2246822519ull) ^
             (k.receive_shadows ? 1ull : 0ull);
        h ^= h >> 33;
        return size_t(h);
    }
};

struct StaticMeshRun {
    uint32_t sub_first = 0;
    uint32_t sub_count = 0;
    Mesh* mesh = nullptr;
    Material* mat = nullptr;
    uint32_t world_idx = TransformWorldCache::kInvalid;
    const Renderer* rep_renderer = nullptr;
};

struct StaticMeshRunGroup {
    uint32_t end = 0;
    uint32_t run_first = 0;
    uint32_t run_count = 0;
};

struct StaticMeshRunTable {
    struct Slot {
        uint32_t gen = 0;
        uint32_t group_id = 0;
    };
    std::vector<Slot> index;
    std::vector<StaticMeshRunGroup> groups;
    std::vector<StaticMeshRun> runs;
    std::vector<int> submeshes;
    uint32_t gen = 0;

    void reset() {
        groups.clear();
        runs.clear();
        submeshes.clear();
        if (++gen == 0) {
            std::fill(index.begin(), index.end(), Slot{});
            gen = 1;
        }
    }
    void ensure_size(size_t n) {
        if (index.size() < n) index.resize(n);
    }
    void set_group(size_t pos, const StaticMeshRunGroup& g) {
        const uint32_t id = uint32_t(groups.size());
        groups.push_back(g);
        index[pos] = {gen, id};
    }
    const StaticMeshRunGroup* find(size_t pos) const {
        if (pos < index.size() && index[pos].gen == gen) return &groups[index[pos].group_id];
        return nullptr;
    }
};

// Flat reusable workspace for grouping opaque static-batched meshes (single- and multi-submesh,
// identity and shared non-identity batch roots) with zero per-frame allocations.
struct StaticMeshGroupScratch {
    struct HashSlot {
        uint32_t gen = 0;
        uint32_t bid = 0;
    };
    struct BucketMeta {
        StaticMeshBatchKey key;
        const Renderer* rep = nullptr;
        int32_t head = -1;
        int32_t tail = -1;
        uint32_t count = 0;
        int last_sub = INT_MIN;
        bool sorted = true;
        bool has_multi_owner = false;
    };
    struct SubNode {
        int submesh = 0;
        int32_t next = -1;
    };
    std::vector<HashSlot> table;
    uint32_t table_gen = 0;
    bool has_last = false;
    StaticMeshBatchKey last_key{};
    uint32_t last_bid = 0;
    std::vector<BucketMeta> buckets;
    std::vector<SubNode> sub_nodes;
    std::vector<int32_t> item_bucket;  // -1: pass-through, >=0: single-submesh bid, -2: multi-submesh absorbed
    std::vector<int> sub_sort;
    std::vector<Material*> tmp_mats;
    std::vector<uint32_t> tmp_equivs;
    std::vector<Drawable> out;

    void reset_table(size_t max_entries) {
        has_last = false;
        size_t cap = 64;
        while (cap < max_entries * 2) cap <<= 1;
        if (table.size() < cap) {
            table.assign(cap, HashSlot{});
            table_gen = 1;
        } else if (++table_gen == 0) {
            std::fill(table.begin(), table.end(), HashSlot{});
            table_gen = 1;
        }
    }

    void ensure_capacity_for_insert() {
        if ((buckets.size() + 1) * 2 < table.size()) return;
        const size_t new_cap = table.size() * 2;
        table.assign(new_cap, HashSlot{});
        table_gen = 1;
        const size_t mask = new_cap - 1;
        for (uint32_t bid = 0; bid < uint32_t(buckets.size()); ++bid) {
            size_t slot = StaticMeshBatchKeyHash{}(buckets[bid].key) & mask;
            while (table[slot].gen == table_gen) slot = (slot + 1) & mask;
            table[slot] = {table_gen, bid};
        }
    }

    uint32_t find_or_insert(const StaticMeshBatchKey& key, const Renderer* rep) {
        if (has_last && last_key == key) return last_bid;
        ensure_capacity_for_insert();
        const size_t mask = table.size() - 1;
        size_t slot = StaticMeshBatchKeyHash{}(key) & mask;
        for (;;) {
            HashSlot& hs = table[slot];
            if (hs.gen != table_gen) {
                const uint32_t bid = uint32_t(buckets.size());
                buckets.push_back({key, rep, -1, -1, 0, INT_MIN, true, false});
                hs.gen = table_gen;
                hs.bid = bid;
                has_last = true;
                last_key = key;
                last_bid = bid;
                return bid;
            }
            if (buckets[hs.bid].key == key) {
                has_last = true;
                last_key = key;
                last_bid = hs.bid;
                return hs.bid;
            }
            slot = (slot + 1) & mask;
        }
    }

    uint32_t add_submesh(const StaticMeshBatchKey& key, const Renderer* rep, int submesh, bool multi_owner,
                         bool& became_multi) {
        const uint32_t bid = find_or_insert(key, rep);
        const int32_t nid = int32_t(sub_nodes.size());
        sub_nodes.push_back({submesh, -1});
        BucketMeta& b = buckets[bid];
        if (multi_owner) b.has_multi_owner = true;
        if (b.head < 0) {
            b.head = b.tail = nid;
            b.last_sub = submesh;
        } else {
            sub_nodes[size_t(b.tail)].next = nid;
            b.tail = nid;
            if (submesh < b.last_sub) b.sorted = false;
            b.last_sub = submesh;
        }
        if (++b.count >= 2) became_multi = true;
        return bid;
    }
};

void group_opaque_static_meshes(std::vector<Drawable>& list, size_t lo, size_t hi, size_t opaque_end,
                                int seg_q, bool is_deferred_cam, bool seg_is_deferred,
                                const TransformWorldCache& tcache, bool use_fast, bool use_shared,
                                StaticMeshRunTable& static_runs) {
    const size_t n = hi - lo;
    if (n < 2) return;
    static StaticMeshGroupScratch shared_ws;
    StaticMeshGroupScratch own_ws;
    StaticMeshGroupScratch& ws = use_shared ? shared_ws : own_ws;
    ws.reset_table(n);
    ws.buckets.clear();
    ws.sub_nodes.clear();
    ws.item_bucket.assign(n, -1);

    Material* last_coal_mat = nullptr;
    bool last_coal_ok = false;
    uint32_t last_coal_equiv = 0;
    auto check_coal_equiv = [&](Material* m, uint32_t& out_equiv) -> bool {
        if (m == last_coal_mat) {
            out_equiv = last_coal_equiv;
            return last_coal_ok;
        }
        last_coal_mat = m;
        last_coal_ok = material_is_opaque_coalesceable(m);
        last_coal_equiv = last_coal_ok ? material_draw_equiv_id(m) : 0u;
        out_equiv = last_coal_equiv;
        return last_coal_ok && last_coal_equiv != 0u;
    };
    const Material* last_leg_mat = nullptr;
    bool last_leg_ok = false;
    auto is_leg = [&](const Material* m) -> bool {
        if (m == last_leg_mat) return last_leg_ok;
        last_leg_mat = m;
        last_leg_ok = material_uses_legacy_prepass(m);
        return last_leg_ok;
    };

    bool any_multi = false;
    const bool allow_multi_sub = !draw_log::g_on;
    for (size_t i = 0; i < n; ++i) {
        const Drawable& d = list[lo + i];
        if (d.transparent || d.kind != Drawable::MeshR || d.split_queue) continue;
        const auto* rigid = fast_object_cast<MeshRenderer>(static_cast<const Renderer*>(d.obj));
        if (!rigid || rigid->batch_count == 0 || rigid->is_destroyed() || !rigid->enabled ||
            rigid->force_rendering_off || !rigid->game_object)
            continue;
        if ((rigid->property_block_if_any() && !rigid->property_block_if_any()->all().empty()) ||
            rigid->has_nonempty_material_property_blocks())
            continue;
        Mesh* mesh = (use_fast && rigid->cull_cache.valid && rigid->cull_cache.mesh)
                         ? const_cast<Mesh*>(rigid->cull_cache.mesh)
                         : rigid->active_mesh();
        if (!mesh || mesh->is_destroyed() || rigid->first_submesh + rigid->batch_count > mesh->submesh_count())
            continue;
        const uint32_t world_key = tcache.is_identity_at(d.world_idx) ? TransformWorldCache::kInvalid : d.world_idx;
        const int raw_lm = rigid->lightmap().index;
        StaticMeshBatchKey key;
        key.mesh = mesh;
        key.lm_index = (raw_lm >= 0 && raw_lm < 0xFFFE) ? raw_lm : -1;
        key.layer = rigid->game_object->layer;
        key.rendering_layer_mask = rigid->rendering_layer_mask;
        key.world_key = world_key;
        key.receive_shadows = rigid->receive_shadows;

        if (rigid->batch_count == 1) {
            Material* mat = rigid->active_material_0();
            uint32_t eq = 0;
            if (!mat || !check_coal_equiv(mat, eq)) continue;
            key.mat = mat;
            key.mat_equiv_id = eq;
            ws.item_bucket[i] = int32_t(ws.add_submesh(key, rigid, rigid->first_submesh, false, any_multi));
            continue;
        }
        if (!allow_multi_sub) continue;
        const int bc = rigid->batch_count;
        Material* stack_mats[16];
        uint32_t stack_equivs[16];
        Material** sub_mats = stack_mats;
        uint32_t* sub_equivs = stack_equivs;
        if (bc > 16) {
            ws.tmp_mats.resize(size_t(bc));
            ws.tmp_equivs.resize(size_t(bc));
            sub_mats = ws.tmp_mats.data();
            sub_equivs = ws.tmp_equivs.data();
        }
        Material* fallback_mat = rigid->shared_material_count() > 0 ? rigid->active_material_0() : nullptr;
        bool all_ok = true;
        for (int s = 0; s < bc; ++s) {
            Material* ms = rigid->active_material(size_t(s));
            if (!ms) ms = fallback_mat;
            sub_mats[s] = ms;
            sub_equivs[s] = 0u;
            if (!ms) continue;
            uint32_t eq = 0;
            if (ms->queue() != seg_q || !check_coal_equiv(ms, eq) ||
                (is_deferred_cam && is_leg(ms) != seg_is_deferred)) {
                all_ok = false;
                break;
            }
            sub_equivs[s] = eq;
        }
        if (!all_ok) continue;
        ws.item_bucket[i] = -2;
        for (int s = 0; s < bc; ++s) {
            Material* ms = sub_mats[s];
            if (!ms) continue;
            key.mat = ms;
            key.mat_equiv_id = sub_equivs[s];
            ws.add_submesh(key, rigid, rigid->first_submesh + s, true, any_multi);
        }
    }
    if (!any_multi) return;

    auto is_absorbed = [&](size_t i) -> bool {
        const int32_t ib = ws.item_bucket[i];
        return ib == -2 || (ib >= 0 && ws.buckets[size_t(ib)].count >= 2);
    };
    ws.out.clear();
    ws.out.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        if (!is_absorbed(i)) ws.out.push_back(list[lo + i]);
    }
    const size_t absorbed_start = lo + ws.out.size();
    for (size_t i = 0; i < n; ++i) {
        if (is_absorbed(i)) ws.out.push_back(list[lo + i]);
    }
    if (absorbed_start >= hi) return;

    const uint32_t run_first = uint32_t(static_runs.runs.size());
    for (const auto& b : ws.buckets) {
        if (b.count < 2 && !b.has_multi_owner) continue;
        ws.sub_sort.clear();
        for (int32_t cur = b.head; cur >= 0; cur = ws.sub_nodes[size_t(cur)].next) {
            ws.sub_sort.push_back(ws.sub_nodes[size_t(cur)].submesh);
        }
        if (!b.sorted && ws.sub_sort.size() > 1) std::sort(ws.sub_sort.begin(), ws.sub_sort.end());
        const uint32_t sub_first = uint32_t(static_runs.submeshes.size());
        static_runs.submeshes.insert(static_runs.submeshes.end(), ws.sub_sort.begin(), ws.sub_sort.end());
        static_runs.runs.push_back(
            {sub_first, uint32_t(ws.sub_sort.size()), b.key.mesh, b.key.mat, b.key.world_key, b.rep});
    }
    const uint32_t run_count = uint32_t(static_runs.runs.size()) - run_first;
    static_runs.ensure_size(opaque_end);
    static_runs.set_group(absorbed_start, {uint32_t(hi), run_first, run_count});
    std::copy(ws.out.begin(), ws.out.end(), list.begin() + ptrdiff_t(lo));
}

// Unity-style 3D dynamic mesh batching for contiguous compatible small non-skinned MeshRenderers:
// collapses adjacent small meshes (pickups, shattered shards, projectiles, props; <= 300 vertices,
// <= 900 vertex attributes) sharing the same material, vertex layout, and lighting/deferred state
// into a single world-space ring draw with Matrix4::identity().
constexpr uint32_t kMaxDynamicBatch3DBatchVerts = 8192;
constexpr uint32_t kMaxDynamicBatch3DBatchIndices = 65535;

bool dynamic_mesh_same_layout(const Mesh* a, const Mesh* b) {
    for (int ch = 0; ch < Mesh::kChannels; ++ch) {
        const MeshBlob *x = a->channel(ch), *y = b->channel(ch);
        const bool hx = (x && x->size > 0);
        const bool hy = (y && y->size > 0);
        if (hx != hy) return false;
        if (hx && (x->format != y->format || x->dim != y->dim)) return false;
    }
    return true;
}

// Exact ForwardLit lighting tuple for a dynamic/instanced mesh. Two meshes with identical
// (layer, rendering_layer_mask, receive_shadows, MeshLightSig) emit bit-identical ForwardBase
// (ambient / directional / vertex lights / SH) and ordered ForwardAdd passes.
struct MeshLightSig {
    static constexpr uint32_t kMaxInlineAdd = 16;
    const LightBlock* base = nullptr;
    uint64_t base_ver = 0;
    uint64_t hash = 0;
    uint32_t add_count = 0;
    uint32_t add_idx[kMaxInlineAdd]{};
    uint8_t mode = 0;  // 0 = unlit, 1 = lit without local lights, 2 = lit with exact ObjectLights
    bool vertex_lights = false;

    bool operator==(const MeshLightSig& o) const {
        if (mode != o.mode) return false;
        if (mode < 2) return true;
        if (hash != o.hash || base != o.base || base_ver != o.base_ver || vertex_lights != o.vertex_lights ||
            add_count != o.add_count)
            return false;
        for (uint32_t i = 0; i < add_count; ++i)
            if (add_idx[i] != o.add_idx[i]) return false;
        return true;
    }
};

uint64_t dynamic_mesh_layout_hash(const Mesh* m) {
    uint64_t h = 14695981039346656037ull;
    for (int ch = 0; ch < Mesh::kChannels; ++ch) {
        const MeshBlob* b = m->channel(ch);
        const uint64_t v = (b && b->size > 0) ? ((uint64_t(ch + 1) << 16) | (uint64_t(uint8_t(b->format)) << 8) |
                                                 uint64_t(b->dim))
                                              : 0ull;
        h ^= v;
        h *= 1099511628211ull;
    }
    return h;
}

bool dynamic_mesh_group_enabled() {
#ifdef __vita__
    static const bool on = env_switch("RADICAL_DYNAMIC_MESH_GROUP", false);
#else
    static const bool on = env_switch("RADICAL_DYNAMIC_MESH_GROUP", true);
#endif
    return on;
}

bool dynamic_mesh_item_eligible(const Drawable& d, const TransformWorldCache& tcache, bool use_fast,
                                LightTarget& light_target, const MeshRenderer*& out_mr, const Mesh*& out_mesh,
                                Material*& out_mat, uint8_t& out_mat_flags, uint32_t& out_vc, uint32_t& out_ic,
                                Matrix4& out_world, bool& out_neg_det, MeshLightSig& out_light_sig,
                                bool instancing = false) {
    // The batched submission draws every submesh. A split renderer owns
    // only the submeshes matching this entry's render queue.
    if (d.kind != Drawable::MeshR || d.split_queue) return false;
    const auto* rigid = fast_object_cast<MeshRenderer>(static_cast<const Renderer*>(d.obj));
    if (!rigid || rigid->batch_count != 0 || rigid->is_destroyed() || !rigid->enabled ||
        rigid->force_rendering_off || !rigid->game_object)
        return false;
    if ((rigid->property_block_if_any() && !rigid->property_block_if_any()->all().empty()) ||
        rigid->has_nonempty_material_property_blocks())
        return false;
    const int raw_lm = rigid->lightmap().index;
    if (raw_lm >= 0 && raw_lm < 0xFFFE) return false;
    Mesh* mesh = (use_fast && rigid->cull_cache.valid && rigid->cull_cache.mesh &&
                  rigid->cull_cache.mesh_cull_epoch == mesh_cull_epoch())
                     ? const_cast<Mesh*>(rigid->cull_cache.mesh)
                     : rigid->active_mesh();
    if (!mesh || mesh->is_destroyed()) return false;
    const uint32_t ic = instancing ? 0 : mesh->dynamic_batch_index_count();
    if (!instancing && !ic) return false;
    Material* mat = rigid->active_material_0();
    if (!mat) return false;
    OnePassLightMode op_mode = OnePassLightMode::Off;
    uint8_t mflags = material_dynamic_batch_3d_flags(mat, &op_mode);
    if ((mflags & kDynBatch3dAllowed) == 0) return false;
    bool all_inst_add_rows = !(mflags & kDynBatch3dForwardLit) || ((mflags & kInstanceForwardAddRows) != 0);
    if (instancing) {
        if (!(mflags & kInstanceRows) || !material_is_opaque_coalesceable(mat) || mesh->submesh_count() < 1)
            return false;
        // A drawable owns all its submeshes. Preflight every pass before changing submission order.
        for (int s = 1; s < mesh->submesh_count(); ++s) {
            Material* other = rigid->active_material(size_t(s));
            if (!other || other == mat) continue;  // Missing slots use material 0.
            OnePassLightMode other_op = OnePassLightMode::Off;
            const uint8_t flags = material_dynamic_batch_3d_flags(other, &other_op);
            if (!(flags & kInstanceRows) || !material_is_opaque_coalesceable(other)) return false;
            if (flags & kDynBatch3dForwardLit) {
                if (!(flags & kInstanceForwardAddRows)) all_inst_add_rows = false;
                if (mflags & kDynBatch3dForwardLit) {
                    if (other_op != op_mode) all_inst_add_rows = false;
                } else {
                    op_mode = other_op;
                }
            }
            mflags |= flags;
        }
        if (!all_inst_add_rows) mflags &= ~kInstanceForwardAddRows;
    }
    const bool neg_det = tcache.neg_det_at(d.world_idx);
    if (instancing && neg_det) return false;
    const Matrix4& world = tcache.mesh_world_at(d.world_idx);
    if (!cpu_affine_matrix(world)) return false;
    const float det = matrix_det3(world);
    if (instancing ? (det <= 1e-12f) : (std::fabs(det) <= 1e-12f)) return false;
    MeshLightSig lsig;
    if ((mflags & kDynBatch3dForwardLit) != 0) {
        const int layer = rigid->game_object->layer;
        bool hits_local = false;
        if (layer_has_local_lights(layer)) {
            Vector3 wc, we;
            const auto& cc = rigid->cull_cache;
            if (use_fast && !rigid->has_custom_bounds && cc.valid && cc.has_bounds && !cc.mesh_is_dynamic &&
                cc.mesh_cull_epoch == mesh_cull_epoch() && cc.world_ver == tcache.world_ver_at(d.world_idx)) {
                wc = cc.wc;
                we = cc.we;
            } else {
                Vector3 lc = mesh->center, le = mesh->extents;
                if (rigid->has_custom_bounds) rigid->get_custom_bounds(lc, le);
                transform_aabb(world, lc, le, wc, we);
            }
            hits_local = bounds_hit_local_light(layer, rigid->rendering_layer_mask, wc, we);
        }
        if (!hits_local && !layer_has_directional_add_lights(layer)) {
            lsig.mode = 1;
            lsig.hash = 1;
        } else {
            const Renderer* saved_r = light_target.renderer;
            light_target.renderer = rigid;
            const ObjectLights ol = object_lights(op_mode);
            light_target.renderer = saved_r;
            if (!ol.base || ol.add_count > MeshLightSig::kMaxInlineAdd) return false;
            if (ol.add_count > 0) {
                // Multi-pass ForwardBase + ForwardAdd only commutes across objects on Z-buffered opaque
                // materials (ZTest Equal ensures only the frontmost surface receives ForwardAdd). On
                // blended/transparent meshes, interleaving A.Add after B.Base breaks alpha attenuation.
                if (d.transparent || !material_is_opaque_coalesceable(mat)) return false;
                if (!ol.add_light_index) return false;
            }
            bool has_local_add = false;
            for (uint32_t ai = 0; ai < ol.add_count; ++ai) {
                if (ol.add_kind && ol.add_kind[ai] != AddKind::Directional &&
                    ol.add_kind[ai] != AddKind::DirectionalCookie) {
                    has_local_add = true;
#ifndef __vita__
                    if (ol.add_kind[ai] == AddKind::PointCookie) return false;
                    if (ol.add && ol.add[ai] && ol.add[ai]->shadow_depth && rigid->receive_shadows &&
                        (rigid->rendering_layer_mask & ol.add[ai]->spot_shadow_mask))
                        return false;
#endif
                }
            }
            if (has_local_add) {
                const uint8_t need = instancing ? kInstanceForwardAddRows : kDynBatch3dForwardAddAllowed;
                if ((mflags & need) == 0) return false;
            }
            lsig.mode = 2;
            lsig.base = ol.base;
            lsig.base_ver = ol.base->version;
            lsig.vertex_lights = ol.vertex_lights;
            lsig.add_count = ol.add_count;
            uint64_t h = 14695981039346656037ull;
            h = (h ^ uint64_t(uintptr_t(lsig.base))) * 1099511628211ull;
            h = (h ^ lsig.base_ver) * 1099511628211ull;
            h = (h ^ (uint64_t(lsig.vertex_lights ? 1u : 0u) | (uint64_t(lsig.add_count) << 1))) * 1099511628211ull;
            for (uint32_t ai = 0; ai < ol.add_count; ++ai) {
                lsig.add_idx[ai] = ol.add_light_index[ai];
                h = (h ^ uint64_t(lsig.add_idx[ai] + 1u)) * 1099511628211ull;
            }
            lsig.hash = h;
        }
    }
    out_mr = rigid;
    out_mesh = mesh;
    out_mat = mat;
    out_mat_flags = mflags;
    out_vc = uint32_t(mesh->vertex_count());
    out_ic = ic;
    out_world = world;
    out_neg_det = neg_det;
    out_light_sig = lsig;
    return true;
}

struct DynMeshGroupKey {
    uint64_t mat_key = 0;
    uint64_t geom_key = 0;  // layout hash for CPU-batchable, mesh ptr for instancing-only
    int32_t layer = 0;
    uint32_t rmask = 0;
    bool recv_shadows = false;
    bool neg_det = false;
    bool inst_only = false;
    MeshLightSig light_sig;

    bool operator==(const DynMeshGroupKey& o) const {
        return mat_key == o.mat_key && geom_key == o.geom_key && layer == o.layer && rmask == o.rmask &&
               recv_shadows == o.recv_shadows && neg_det == o.neg_det && inst_only == o.inst_only &&
               light_sig == o.light_sig;
    }
};

struct DynMeshGroupKeyHash {
    size_t operator()(const DynMeshGroupKey& k) const {
        uint64_t h = k.mat_key * 11400714819323198485ull;
        h ^= k.geom_key * 14029467366897019727ull;
        h ^= (uint64_t(uint32_t(k.layer)) << 32) | uint64_t(k.rmask);
        h ^= (k.recv_shadows ? 1ull : 0ull) | (k.neg_det ? 2ull : 0ull) | (k.inst_only ? 4ull : 0ull);
        h ^= k.light_sig.hash * 2654435761ull;
        h ^= h >> 33;
        return size_t(h);
    }
};

struct DynMeshGroupScratch {
    struct HashSlot {
        uint32_t gen = 0;
        uint32_t bid = 0;
    };
    struct Bucket {
        DynMeshGroupKey key;
        int32_t head = -1;
        int32_t tail = -1;
        uint32_t count = 0;
        uint32_t first_idx = 0;
        bool multi_mesh = false;
        const Mesh* first_mesh = nullptr;
    };
    struct Node {
        uint32_t item_idx = 0;
        const Mesh* mesh = nullptr;
        int32_t next = -1;
    };
    std::vector<HashSlot> table;
    uint32_t table_gen = 0;
    std::vector<Bucket> buckets;
    std::vector<Node> nodes;
    struct PreMat {
        uint64_t key = 0;
        uint32_t count = 0;
    };
    std::vector<PreMat> pre_mats;
    std::vector<int32_t> pre_slot;
    std::vector<int32_t> item_bucket;
    std::vector<uint8_t> emitted;
    std::vector<uint32_t> tmp_order;
    std::vector<Drawable> out;

    void reset_table(size_t max_entries) {
        size_t cap = 64;
        while (cap < max_entries * 2) cap <<= 1;
        if (table.size() < cap) {
            table.assign(cap, HashSlot{});
            table_gen = 1;
        } else if (++table_gen == 0) {
            std::fill(table.begin(), table.end(), HashSlot{});
            table_gen = 1;
        }
    }

    uint32_t find_or_insert(const DynMeshGroupKey& key, uint32_t first_idx, const Mesh* mesh) {
        if ((buckets.size() + 1) * 2 >= table.size()) {
            const size_t new_cap = table.size() * 2;
            table.assign(new_cap, HashSlot{});
            table_gen = 1;
            const size_t mask = new_cap - 1;
            for (uint32_t bid = 0; bid < uint32_t(buckets.size()); ++bid) {
                size_t slot = DynMeshGroupKeyHash{}(buckets[bid].key) & mask;
                while (table[slot].gen == table_gen) slot = (slot + 1) & mask;
                table[slot] = {table_gen, bid};
            }
        }
        const size_t mask = table.size() - 1;
        size_t slot = DynMeshGroupKeyHash{}(key) & mask;
        for (;;) {
            HashSlot& hs = table[slot];
            if (hs.gen != table_gen) {
                const uint32_t bid = uint32_t(buckets.size());
                buckets.push_back({key, -1, -1, 0, first_idx, false, mesh});
                hs = {table_gen, bid};
                return bid;
            }
            if (buckets[hs.bid].key == key) return hs.bid;
            slot = (slot + 1) & mask;
        }
    }
};

// Reorders opaque Z-buffered dynamic/instanced MeshRenderers within a contiguous (opaque_group, queue)
// segment so meshes sharing identical (material, layer, rendering_layer_mask, receive_shadows, neg_det,
// layout/mesh, exact ObjectLights tuple) sit adjacent for GPU instancing and 3D dynamic mesh batching.
// Preserves relative order of ungrouped items and emits each multi-item group at its first member's slot.
void group_opaque_dynamic_meshes(std::vector<Drawable>& list, size_t lo, size_t hi, const TransformWorldCache& tcache,
                                 bool use_fast, bool use_shared, bool allow_instances, bool allow_dynamic_batch_3d,
                                 LightTarget& light_target) {
    const size_t n = hi - lo;
    if (n < 2 || (!allow_instances && !allow_dynamic_batch_3d)) return;
    // Non-reentrant pre-pass over `list[lo..hi)`: always safe to reuse one scratch instance
    // even on nested cameras (avoids per-segment heap allocations of 9 scratch vectors).
    (void)use_shared;
    static DynMeshGroupScratch ws;

    // Cheap Pass 1: count candidate material keys so singleton materials skip shader flag,
    // bounds, and ObjectLights lookups completely.
    ws.pre_mats.clear();
    ws.pre_slot.assign(n, -1);
    ws.reset_table(n);
    const size_t pre_mask = ws.table.size() - 1;
    bool any_mat_dup = false;
    for (size_t i = 0; i < n; ++i) {
        const Drawable& d = list[lo + i];
        if (d.transparent || d.kind != Drawable::MeshR || d.split_queue) continue;
        const auto* rigid = fast_object_cast<MeshRenderer>(static_cast<const Renderer*>(d.obj));
        if (!rigid || rigid->batch_count != 0 || rigid->is_destroyed() || !rigid->enabled ||
            rigid->force_rendering_off || !rigid->game_object)
            continue;
        if (!allow_instances) {
            Mesh* m = (use_fast && rigid->cull_cache.valid && rigid->cull_cache.mesh &&
                       rigid->cull_cache.mesh_cull_epoch == mesh_cull_epoch())
                          ? const_cast<Mesh*>(rigid->cull_cache.mesh)
                          : rigid->active_mesh();
            if (!m || m->is_destroyed() || !m->dynamic_batch_index_count()) continue;
        }
        Material* mat = rigid->active_material_0();
        if (!mat) continue;
        const uint32_t eq = material_draw_equiv_id(mat);
        const uint64_t mk = eq ? uint64_t(eq) : (uint64_t(uintptr_t(mat)) | (1ull << 63));
        size_t slot = size_t((mk * 11400714819323198485ull) >> 32) & pre_mask;
        for (;;) {
            auto& hs = ws.table[slot];
            if (hs.gen != ws.table_gen) {
                const uint32_t mid = uint32_t(ws.pre_mats.size());
                ws.pre_mats.push_back({mk, 1u});
                hs = {ws.table_gen, mid};
                ws.pre_slot[i] = int32_t(mid);
                break;
            }
            if (ws.pre_mats[hs.bid].key == mk) {
                if (++ws.pre_mats[hs.bid].count >= 2) any_mat_dup = true;
                ws.pre_slot[i] = int32_t(hs.bid);
                break;
            }
            slot = (slot + 1) & pre_mask;
        }
    }
    if (!any_mat_dup) return;

    ws.reset_table(n);
    ws.buckets.clear();
    ws.nodes.clear();
    ws.item_bucket.assign(n, -1);

    bool any_multi = false;
    for (size_t i = 0; i < n; ++i) {
        const int32_t pslot = ws.pre_slot[i];
        if (pslot < 0 || ws.pre_mats[size_t(pslot)].count < 2) continue;
        const Drawable& d = list[lo + i];
        const MeshRenderer* mr = nullptr;
        const Mesh* mesh = nullptr;
        Material* mat = nullptr;
        uint8_t flags = 0;
        uint32_t vc = 0, ic = 0;
        Matrix4 world;
        bool neg_det = false;
        MeshLightSig lsig;
        bool can_cpu = false;
        bool can_inst = false;
        const auto* pre_mr = fast_object_cast<MeshRenderer>(static_cast<const Renderer*>(d.obj));
        Mesh* pre_mesh = (pre_mr && use_fast && pre_mr->cull_cache.valid && pre_mr->cull_cache.mesh &&
                          pre_mr->cull_cache.mesh_cull_epoch == mesh_cull_epoch())
                             ? const_cast<Mesh*>(pre_mr->cull_cache.mesh)
                             : (pre_mr ? pre_mr->active_mesh() : nullptr);
        const bool has_dic = pre_mesh && !pre_mesh->is_destroyed() && pre_mesh->dynamic_batch_index_count() != 0;
        if (allow_dynamic_batch_3d && has_dic) {
            if (dynamic_mesh_item_eligible(d, tcache, use_fast, light_target, mr, mesh, mat, flags, vc, ic, world,
                                           neg_det, lsig, false) &&
                material_is_opaque_coalesceable(mat)) {
                can_cpu = true;
            }
        } else if (allow_instances) {
            if (dynamic_mesh_item_eligible(d, tcache, use_fast, light_target, mr, mesh, mat, flags, vc, ic, world,
                                           neg_det, lsig, true)) {
                can_inst = true;
            }
        }
        if (!can_cpu && !can_inst) continue;

        DynMeshGroupKey key;
        key.mat_key = ws.pre_mats[size_t(pslot)].key;
        key.geom_key = can_cpu ? dynamic_mesh_layout_hash(mesh) : uint64_t(uintptr_t(mesh));
        key.layer = mr->game_object->layer;
        key.rmask = mr->rendering_layer_mask;
        key.recv_shadows = mr->receive_shadows;
        key.neg_det = neg_det;
        key.inst_only = !can_cpu;
        key.light_sig = lsig;

        const uint32_t bid = ws.find_or_insert(key, uint32_t(i), mesh);
        const int32_t nid = int32_t(ws.nodes.size());
        ws.nodes.push_back({uint32_t(i), mesh, -1});
        auto& b = ws.buckets[bid];
        if (b.head < 0) {
            b.head = b.tail = nid;
        } else {
            ws.nodes[size_t(b.tail)].next = nid;
            b.tail = nid;
            if (mesh != b.first_mesh) b.multi_mesh = true;
        }
        if (++b.count >= 2) any_multi = true;
        ws.item_bucket[i] = int32_t(bid);
    }
    if (!any_multi) return;

    ws.out.clear();
    ws.out.reserve(n);
    ws.emitted.assign(ws.buckets.size(), 0);
    for (size_t i = 0; i < n; ++i) {
        const int32_t bid = ws.item_bucket[i];
        if (bid < 0 || ws.buckets[size_t(bid)].count < 2) {
            ws.out.push_back(list[lo + i]);
            continue;
        }
        if (ws.emitted[size_t(bid)]) continue;
        ws.emitted[size_t(bid)] = 1;
        const auto& b = ws.buckets[size_t(bid)];
        if (allow_instances && b.multi_mesh && !b.key.inst_only) {
            // Sub-group identical Mesh* adjacent within the bucket so GPU instancing merges
            // repeated meshes without CPU vertex transforms while singletons stay contiguous for CPU batching.
            ws.tmp_order.clear();
            for (int32_t cur = b.head; cur >= 0; cur = ws.nodes[size_t(cur)].next)
                ws.tmp_order.push_back(uint32_t(cur));
            std::stable_sort(ws.tmp_order.begin(), ws.tmp_order.end(),
                             [&](uint32_t a, uint32_t b_idx) { return ws.nodes[a].mesh < ws.nodes[b_idx].mesh; });
            for (uint32_t nid : ws.tmp_order) ws.out.push_back(list[lo + ws.nodes[nid].item_idx]);
        } else {
            for (int32_t cur = b.head; cur >= 0; cur = ws.nodes[size_t(cur)].next)
                ws.out.push_back(list[lo + ws.nodes[size_t(cur)].item_idx]);
        }
    }
    std::copy(ws.out.begin(), ws.out.end(), list.begin() + ptrdiff_t(lo));
}

// Preserve the sorted list and legacy depth boundaries. Unlike CPU dynamic batching this
// path reuses the mesh GPU buffers and has no vertex/attribute budget or CPU-data requirement.
size_t try_draw_instanced_meshes(const std::vector<Drawable>& list, size_t start, size_t opaque_end,
                                 const std::vector<uint32_t>& groups, const StaticMeshRunTable& static_runs,
                                 bool has_static_runs, const TransformWorldCache& tcache, bool use_fast,
                                 bool use_shared, LightTarget& light_target, int cur_frame) {
    if (start + 1 >= opaque_end || list[start + 1].kind != Drawable::MeshR) return 0;
    const auto& first = list[start];
    const auto& next = list[start + 1];
    if (next.sub != first.sub || (has_static_runs && static_runs.find(start + 1))) return 0;
    // Reject unlike neighbours before resolving any shader variants on a cold material.
    const auto* r0 = fast_object_cast<MeshRenderer>(static_cast<const Renderer*>(first.obj));
    const auto* r1 = fast_object_cast<MeshRenderer>(static_cast<const Renderer*>(next.obj));
    if (!r0 || !r1 || r0->batch_count || r1->batch_count) return 0;
    const uint64_t mce = mesh_cull_epoch();
    const Mesh* m0_fast = (r0->cull_cache.valid && r0->cull_cache.mesh && r0->cull_cache.mesh_cull_epoch == mce)
                              ? r0->cull_cache.mesh
                              : r0->active_mesh();
    const Mesh* m1_fast = (r1->cull_cache.valid && r1->cull_cache.mesh && r1->cull_cache.mesh_cull_epoch == mce)
                              ? r1->cull_cache.mesh
                              : r1->active_mesh();
    if (!m0_fast || m0_fast != m1_fast) return 0;
    const auto group = [&](size_t i) { return i < groups.size() ? groups[i] : UINT32_MAX; };
    auto compatible_slot = [](Material* a, Material* b) {
        if (a == b) return true;
        const uint32_t id = material_draw_equiv_id(a);
        return id && id == material_draw_equiv_id(b);
    };
    const MeshRenderer* rep = nullptr;
    const Mesh* mesh = nullptr;
    Material* mat = nullptr;
    MeshLightSig lsig0;
    static std::vector<InstanceRows> shared_rows;
    std::vector<InstanceRows> own_rows;
    auto& rows = use_shared ? shared_rows : own_rows;
    rows.clear();
    for (size_t i = start; i < opaque_end && rows.size() < 65535; ++i) {
        const Drawable& item = list[i];
        if (item.kind != Drawable::MeshR || item.sub != first.sub || group(i) != group(start) ||
            (has_static_runs && static_runs.find(i))) break;
        const MeshRenderer* mr;
        const Mesh* m;
        Material* material;
        Matrix4 world;
        uint8_t flags;
        uint32_t vc, ic;
        bool neg_det = false;
        MeshLightSig lsig;
        if (!dynamic_mesh_item_eligible(item, tcache, use_fast, light_target, mr, m, material, flags, vc, ic, world,
                                        neg_det, lsig, true))
            break;
        if (!rep) {
            rep = mr;
            mesh = m;
            mat = material;
            lsig0 = lsig;
        } else {
            if (m != mesh || rep->game_object->layer != mr->game_object->layer ||
                rep->rendering_layer_mask != mr->rendering_layer_mask || rep->receive_shadows != mr->receive_shadows ||
                !(lsig == lsig0) || !compatible_slot(mat, material))
                break;
            bool match = true;
            for (int s = 1; s < mesh->submesh_count(); ++s) {
                Material* a = rep->active_material(size_t(s));
                Material* b = mr->active_material(size_t(s));
                if (!compatible_slot(a ? a : mat, b ? b : material)) {
                    match = false;
                    break;
                }
            }
            if (!match) break;
        }
        rows.push_back(InstanceRows::from_world(world));
    }
    if (rows.size() < 2 || mesh->positions_collapsed()) return 0;
    MeshCall single;
    std::vector<MeshCall> multiple;
    const int n = mesh->submesh_count();
    if (n > 1) multiple.resize(size_t(n));
    MeshCall* calls = n == 1 ? &single : multiple.data();
    size_t count = rows.size();
    for (int s = 0; s < n; ++s) {
        auto& c = calls[s].call;
        if (!const_cast<Mesh*>(mesh)->geometry(s, c, calls[s].attribs, nullptr) ||
            c.topology != gfx::Topology::Triangles || !c.index_count || c.index_count % 3 ||
            c.attrib_count > 13 || c.stream_count >= 14) return 0;
        for (int i = 0; i < c.attrib_count; ++i)
            if (c.attribs[i].semantic == gfx::Semantic::TexCoord && c.attribs[i].index >= 4) return 0;
        count = std::min<size_t>(count, gfx::max_instances(c.index_count));
    }
    gfx::Buffer* vb;
    uint32_t offset;
    if (count < 2 || !upload_transient_bytes(gfx::BufferKind::Vertex, rows.data(), count * sizeof(InstanceRows),
                                             vb, offset)) return 0;
    light_target.renderer = rep;
    for (int s = 0; s < n; ++s) {
        auto& c = calls[s].call;
        gfx::VertexAttrib attrs[16];
        bind_instances(c, attrs, vb, offset, uint32_t(count), false);
        Material* pass_mat = s ? rep->active_material(size_t(s)) : mat;
        submit_mesh_draw_call(c, Matrix4::identity(), pass_mat ? pass_mat : mat);
    }
    render_counters().batches += n;
    render_counters().batched_draws += count * n;
    if (draw_log::g_on)
        for (size_t i = 1; i < count; ++i) draw_log::note("mesh", list[start + i].obj, false, cur_frame);
    return count;
}

size_t try_draw_dynamic_mesh_batch_3d(const std::vector<Drawable>& list, size_t start, size_t opaque_end,
                                      const std::vector<uint32_t>& opaque_groups, const StaticMeshRunTable& static_runs,
                                      bool has_static_runs, const TransformWorldCache& tcache, bool use_fast,
                                      bool use_shared, LightTarget& light_target, int cur_frame) {
    if (start + 1 >= list.size() || list[start + 1].kind != Drawable::MeshR) return 0;
    if (has_static_runs && static_runs.find(start + 1) != nullptr) return 0;

    const bool transp0 = list[start].transparent;
    const uint32_t queue0 = list[start].sub;
    const uint32_t grp0 = (!transp0 && start < opaque_groups.size()) ? opaque_groups[start] : UINT32_MAX;
    // Quick check on item start+1 before populating the batch vector.
    const Drawable& d1 = list[start + 1];
    if (d1.transparent != transp0 || d1.sub != queue0) return 0;
    if (!transp0 && (start + 1 < opaque_groups.size() ? opaque_groups[start + 1] : UINT32_MAX) != grp0) return 0;
    const auto* fast_r0 = fast_object_cast<MeshRenderer>(static_cast<const Renderer*>(list[start].obj));
    const auto* fast_r1 = fast_object_cast<MeshRenderer>(static_cast<const Renderer*>(d1.obj));
    if (!fast_r0 || !fast_r1 || fast_r0->batch_count || fast_r1->batch_count) return 0;

    const MeshRenderer* mr0 = nullptr;
    const Mesh* mesh0 = nullptr;
    Material* mat0 = nullptr;
    uint8_t flags0 = 0;
    uint32_t vc0 = 0, ic0 = 0;
    Matrix4 world0;
    bool neg0 = false;
    MeshLightSig lsig0;
    if (!dynamic_mesh_item_eligible(list[start], tcache, use_fast, light_target, mr0, mesh0, mat0, flags0, vc0, ic0,
                                    world0, neg0, lsig0))
        return 0;

    const int layer0 = mr0->game_object->layer;
    const uint32_t rmask0 = mr0->rendering_layer_mask;
    const bool recv0 = mr0->receive_shadows;
    uint32_t mat0_equiv = 0;
    bool mat0_equiv_computed = false;

    auto same_material = [&](Material* m) -> bool {
        if (m == mat0) return true;
        if (!mat0_equiv_computed) {
            mat0_equiv = material_draw_equiv_id(mat0);
            mat0_equiv_computed = true;
        }
        return mat0_equiv != 0u && material_draw_equiv_id(m) == mat0_equiv;
    };

    const MeshRenderer* mr1 = nullptr;
    const Mesh* mesh1 = nullptr;
    Material* mat1 = nullptr;
    uint8_t flags1 = 0;
    uint32_t vc1 = 0, ic1 = 0;
    Matrix4 world1;
    bool neg1 = false;
    MeshLightSig lsig1;
    if (!dynamic_mesh_item_eligible(d1, tcache, use_fast, light_target, mr1, mesh1, mat1, flags1, vc1, ic1, world1,
                                    neg1, lsig1))
        return 0;
    if (!same_material(mat1) || neg1 != neg0 || mr1->game_object->layer != layer0 ||
        mr1->rendering_layer_mask != rmask0 || mr1->receive_shadows != recv0 || !(lsig1 == lsig0) ||
        (mesh1 != mesh0 && !dynamic_mesh_same_layout(mesh0, mesh1)))
        return 0;
    if (vc0 + vc1 > kMaxDynamicBatch3DBatchVerts || ic0 + ic1 > kMaxDynamicBatch3DBatchIndices) return 0;

    static std::vector<DynamicMeshBatchItem> shared_items;
    std::vector<DynamicMeshBatchItem> own_items;
    auto& batch_items = use_shared ? shared_items : own_items;
    batch_items.clear();
    batch_items.push_back({mesh0, world0, neg0});
    batch_items.push_back({mesh1, world1, neg1});
    uint32_t total_verts = vc0 + vc1;
    uint32_t total_indices = ic0 + ic1;

    const size_t limit = transp0 ? list.size() : opaque_end;
    for (size_t k = start + 2; k < limit; ++k) {
        const Drawable& dk = list[k];
        if (dk.kind != Drawable::MeshR || dk.transparent != transp0 || dk.sub != queue0) break;
        if (has_static_runs && static_runs.find(k) != nullptr) break;
        if (!transp0 && (k < opaque_groups.size() ? opaque_groups[k] : UINT32_MAX) != grp0) break;
        const MeshRenderer* mrk = nullptr;
        const Mesh* meshk = nullptr;
        Material* matk = nullptr;
        uint8_t flagsk = 0;
        uint32_t vck = 0, ick = 0;
        Matrix4 worldk;
        bool negk = false;
        MeshLightSig lsigk;
        if (!dynamic_mesh_item_eligible(dk, tcache, use_fast, light_target, mrk, meshk, matk, flagsk, vck, ick, worldk,
                                        negk, lsigk))
            break;
        if (!same_material(matk) || negk != neg0 || mrk->game_object->layer != layer0 ||
            mrk->rendering_layer_mask != rmask0 || mrk->receive_shadows != recv0 || !(lsigk == lsig0) ||
            (meshk != mesh0 && !dynamic_mesh_same_layout(mesh0, meshk)))
            break;
        if (total_verts + vck > kMaxDynamicBatch3DBatchVerts || total_indices + ick > kMaxDynamicBatch3DBatchIndices)
            break;
        batch_items.push_back({meshk, worldk, negk});
        total_verts += vck;
        total_indices += ick;
    }

    light_target.renderer = mr0;
    if (!draw_dynamic_mesh_batch_3d(batch_items.data(), batch_items.size(), mat0, total_verts, total_indices))
        return 0;
    if (draw_log::g_on) {
        for (size_t k = 1; k < batch_items.size(); ++k) draw_log::note("mesh", list[start + k].obj, false, cur_frame);
    }
    return batch_items.size();
}

}  // namespace

void detail::draw_scene_list(Camera* cam, uint32_t mask, std::vector<Drawable>& list, TransformWorldCache& tcache,
                             const Vector3& fwd, bool use_fast, bool use_shared, bool need_prepass,
                             bool has_opaque_static_batch, uint8_t kind_mask) {
    const bool has_sprites_in_list = (kind_mask & (1u << int(Drawable::SpriteR))) != 0;
    const bool has_meshes_in_list = (kind_mask & (1u << int(Drawable::MeshR))) != 0;
    constexpr uint8_t kMaskableKinds = (1u << int(Drawable::SpriteR)) | (1u << int(Drawable::ParticleR)) |
                                       (1u << int(Drawable::TilemapR)) | (1u << int(Drawable::ShapeR)) |
                                       (1u << int(Drawable::LineR)) | (1u << int(Drawable::TrailR));
    const bool has_maskable_in_list = (kind_mask & kMaskableKinds) != 0;
    struct ScopedMaskState {
        ~ScopedMaskState() {
            g_masks.clear();
            set_reserved_stencil_bits(0);
        }
    } scoped_mask_state;

    // The masks this camera sees, into the stencil (or indexed for dynamic 4-bit LRU materialization when > 4
    // distinct sorting ranges are visible); only when it draws a renderer that interacts with masks. Meanwhile
    // SpriteMask's bits are reserved from other stencil users (uGUI's Mask). Computed from the pre-cull visible
    // list so zero-alpha sprite culling (and RADICAL_DRAW_LOG) never changes camera-level 0xf0 stencil reservation
    // for unrelated draws in the same camera.
    bool masked = false;
    if (has_maskable_in_list) {
        bool has_masks = false;
        if (use_fast) {
            has_masks = !g_active_masks.empty_in_mask(mask);
        } else {
            g_cache_masks.refresh(ClassID::SpriteMask);
            has_masks = !g_cache_masks.empty();
        }
        if (has_masks)
            for (const Drawable& d : list)
                if (d.kind == Drawable::SpriteR || d.kind == Drawable::ParticleR || d.kind == Drawable::TilemapR ||
                    d.kind == Drawable::ShapeR || d.kind == Drawable::LineR || d.kind == Drawable::TrailR) {
                    const int32_t mi = static_cast<Renderer*>(d.obj)->mask_interaction;
                    if (mi == 1 || mi == 2) {
                        masked = true;
                        break;
                    }
                }
    }
    if (masked) {
        static profile::Counter* const c_masks = profile::counter("render: sprite_masks");
        profile::Scope sc_masks(c_masks);
        prepare_sprite_masks(cam, tcache, list);
        if (!g_masks.ranges.empty()) set_reserved_stencil_bits(kSpriteMaskBits);
    }

    // Drop provably no-op zero-alpha SpriteRenderers after cull/visibility bookkeeping (cull_sprites already
    // ran note_culled_in) and camera-level SpriteMask stencil reservation, and before sprite batching/drawing,
    // so invisible sprites neither thrash dynamic stencil mask slots during draws nor split adjacent visible
    // sprite batches. When RADICAL_DRAW_LOG is enabled, defer skipping to draw_sprite_item so draw_log still
    // records every culled drawable in exact draw order.
    if (has_sprites_in_list && !draw_log::g_on && sprite_zero_alpha_cull_enabled()) {
        const Material* last_za_mat = nullptr;
        bool last_za_ok = false;
        size_t w = 0;
        const size_t n_list = list.size();
        for (size_t r = 0; r < n_list; ++r) {
            const Drawable& d = list[r];
            if (d.kind == Drawable::SpriteR) {
                const auto* sr = static_cast<const SpriteRenderer*>(d.obj);
                if (sr->color.a == 0.0f && sprite_has_zero_alpha_candidate(sr)) {
                    const Material* mat = sr->active_material_0();
                    if (!mat) mat = default_sprite_material();
                    bool ok = false;
                    if (mat == last_za_mat) {
                        ok = last_za_ok;
                    } else {
                        last_za_mat = mat;
                        last_za_ok = material_allows_zero_alpha_sprite_cull(mat);
                        ok = last_za_ok;
                    }
                    if (ok) continue;
                }
            }
            if (w != r) list[w] = d;
            ++w;
        }
        if (w != n_list) list.resize(w);
    }
    static profile::Counter* const c_kind[8] = {
        profile::counter("render: scene_sprites"),  profile::counter("render: scene_meshes"),
        profile::counter("render: scene_canvases"), profile::counter("render: scene_particles"),
        profile::counter("render: scene_tilemaps"), profile::counter("render: scene_shapes"),
        profile::counter("render: scene_lines"),    profile::counter("render: scene_trails"),
    };
    static std::vector<uint32_t> run_tiles;
    static std::vector<const particles::ParticleSystemRenderer*> run_particles;
    static std::vector<SpriteBatchVert> batch_verts;
    static std::vector<SpritePosUv> batch_pos_uv;
    static std::vector<uint16_t> batch_idx;
    const bool allow_static_batch = has_sprites_in_list && sprite_static_batch_enabled() && use_fast && use_shared;
    const int cur_frame = player::state.frame_count;
    if (allow_static_batch) {
        g_static_sprite_batches.sync_context(device(), tcache.tcache_epoch, cur_frame);
    }

    // The renderer each draw is for: a lit shader is lit by its layer and bounds (render/lighting.h).
    LightTarget light_target;
    ScopedLightTarget scoped_light_target(&light_target);
    // The sprite batching scan reads each renderer, its sprite, material, world matrix and cache entry: dependent
    // misses on consoles too. Prefetch the sorted list ahead of the scan in two stages, as the cull loop does.
    const bool draw_prefetch = has_sprites_in_list && use_fast && use_shared && scan_prefetch_enabled();
    const bool ext_batch = has_sprites_in_list && sprite_extended_batch_enabled();
    SceneDraw draw{cam,          list,        tcache,     fwd,       allow_static_batch, cur_frame, run_tiles,
                   run_particles, batch_verts, batch_pos_uv, batch_idx, draw_prefetch, ext_batch};
    size_t opaque_end = 0;
    while (opaque_end < list.size() && !list[opaque_end].transparent) ++opaque_end;
    static std::vector<uint32_t> shared_opaque_groups;
    std::vector<uint32_t> own_opaque_groups;
    auto& opaque_groups = use_shared ? shared_opaque_groups : own_opaque_groups;
    opaque_groups.clear();
    static StaticMeshRunTable shared_static_runs;
    StaticMeshRunTable own_static_runs;
    auto& static_runs = use_shared ? shared_static_runs : own_static_runs;
    static_runs.reset();
    const bool is_deferred_cam = (cam->rendering_path == Camera::DeferredLighting && !cam->orthographic);
    const bool split_deferred = is_deferred_cam && need_prepass;
    bool has_deferred_opaque = false;
    uint32_t forward_opaque_bucket = UINT32_MAX;
    const bool allow_instances = has_meshes_in_list && opaque_end > 1 && gpu_instancing_enabled(device()) && !light_target.casting;
    const bool allow_dynamic_batch_3d = has_meshes_in_list && dynamic_batching_3d_enabled();
    const bool allow_static_mesh_coalesce =
        has_meshes_in_list && has_opaque_static_batch && g_masks.ranges.empty() && mesh_static_coalesce_enabled();
    const bool allow_dynamic_mesh_group =
        has_meshes_in_list && opaque_end > 1 && g_masks.ranges.empty() && dynamic_mesh_group_enabled() &&
        (allow_instances || allow_dynamic_batch_3d);
    {
        static profile::Counter* const c_group = profile::counter("render: group_static_meshes");
        std::optional<profile::Scope> sc_group;
        if (profile::enabled() && opaque_end > 1 &&
            (split_deferred || allow_static_mesh_coalesce || allow_dynamic_mesh_group))
            sc_group.emplace(c_group);
        if (split_deferred) {
        // In Legacy Deferred (when prepass targets are active), opaque deferred drawables precede
        // forward-only opaque drawables, grouped by receiver light signature (preserving original
        // order within each group). When no prepass targets are needed (e.g. single-pass PrePassFinal),
        // skip this pass completely so opaque meshes stay contiguous for static-batch coalescing.
        if (opaque_end > 1) {
            const bool any_lights = lighting_matters(1);
            static std::vector<uint64_t> shared_sigs;
            static std::vector<uint32_t> shared_groups;
            static std::vector<uint32_t> shared_offsets;
            static std::vector<Drawable> shared_reordered;
            std::vector<uint64_t> own_sigs;
            std::vector<uint32_t> own_groups;
            std::vector<uint32_t> own_offsets;
            std::vector<Drawable> own_reordered;
            auto& group_sigs = use_shared ? shared_sigs : own_sigs;
            auto& item_group = use_shared ? shared_groups : own_groups;
            auto& offsets = use_shared ? shared_offsets : own_offsets;
            auto& reordered = use_shared ? shared_reordered : own_reordered;
            group_sigs.clear();
            if (!any_lights) group_sigs.push_back(0);
            item_group.resize(opaque_end);
            bool has_deferred = false;
            bool needs_reorder = false;
            uint32_t max_seen = 0;
            bool has_last_sig = false;
            int last_layer = 0;
            uint32_t last_rmask = 0;
            bool last_recv = false;
            uint32_t last_group = 0;
            const Material* last_legacy_mat = nullptr;
            bool last_legacy_ok = false;
            for (size_t i = 0; i < opaque_end; ++i) {
                const Drawable& d = list[i];
                uint32_t g = UINT32_MAX;
                if (d.kind == Drawable::MeshR || d.kind == Drawable::ParticleR) {
                    const auto* r = static_cast<const Renderer*>(d.obj);
                    const Material* m0 = r ? r->active_material_0() : nullptr;
                    bool is_legacy = false;
                    if (m0) {
                        if (m0 != last_legacy_mat) {
                            last_legacy_mat = m0;
                            last_legacy_ok = material_uses_legacy_prepass(m0);
                        }
                        is_legacy = last_legacy_ok;
                    }
                    if (is_legacy) {
                        has_deferred = true;
                        if (!any_lights) {
                            g = 0;
                        } else {
                            const int layer = r->game_object ? r->game_object->layer : 0;
                            const uint32_t rmask = r->rendering_layer_mask;
                            const bool recv = r->receive_shadows;
                            if (has_last_sig && layer == last_layer && rmask == last_rmask && recv == last_recv) {
                                g = last_group;
                            } else {
                                const uint64_t sig = prepass_light_signature(
                                    layer, rmask, recv,
                                    g_legacy_shadow.light, g_legacy_spot_shadow.light,
                                    g_legacy_point_shadows.lights, g_legacy_point_shadows.count);
                                g = uint32_t(group_sigs.size());
                                for (size_t s = 0; s < group_sigs.size(); ++s) {
                                    if (group_sigs[s] == sig) {
                                        g = uint32_t(s);
                                        break;
                                    }
                                }
                                if (g == group_sigs.size()) group_sigs.push_back(sig);
                                has_last_sig = true;
                                last_layer = layer;
                                last_rmask = rmask;
                                last_recv = recv;
                                last_group = g;
                            }
                        }
                    }
                }
                item_group[i] = g;
                if (g < max_seen) needs_reorder = true;
                else max_seen = g;
            }
            has_deferred_opaque = has_deferred;
            if (has_deferred && needs_reorder) {
                const uint32_t forward_bucket = uint32_t(group_sigs.size());
                forward_opaque_bucket = forward_bucket;
                offsets.assign(forward_bucket + 1, 0);
                for (size_t i = 0; i < opaque_end; ++i) {
                    const uint32_t b = item_group[i] == UINT32_MAX ? forward_bucket : item_group[i];
                    item_group[i] = b;
                    offsets[b]++;
                }
                uint32_t pos = 0;
                for (uint32_t& c : offsets) {
                    const uint32_t n = c;
                    c = pos;
                    pos += n;
                }
                reordered.resize(opaque_end);
                opaque_groups.resize(opaque_end);
                for (size_t i = 0; i < opaque_end; ++i) {
                    const uint32_t b = item_group[i];
                    const uint32_t dst = offsets[b]++;
                    reordered[dst] = list[i];
                    opaque_groups[dst] = b;
                }
                std::copy(reordered.begin(), reordered.end(), list.begin());
            } else if (has_deferred) {
                opaque_groups.assign(item_group.begin(), item_group.end());
            }
        }
    }

    // Group opaque non-stencil static-batched MeshRenderers and dynamic/instanced MeshRenderers
    // within each contiguous (deferred_group, queue) MeshR segment.
    if ((allow_static_mesh_coalesce || allow_dynamic_mesh_group) && opaque_end > 1) {
        for (size_t seg = 0; seg < opaque_end; ) {
            if (list[seg].kind != Drawable::MeshR) {
                ++seg;
                continue;
            }
            const uint32_t seg_grp = seg < opaque_groups.size() ? opaque_groups[seg] : UINT32_MAX;
            const int seg_q = int32_t(list[seg].sub);
            size_t end = seg + 1;
            while (end < opaque_end && list[end].kind == Drawable::MeshR &&
                   (end < opaque_groups.size() ? opaque_groups[end] : UINT32_MAX) == seg_grp &&
                   int32_t(list[end].sub) == seg_q) {
                ++end;
            }
            const bool seg_is_deferred = has_deferred_opaque && seg_grp != forward_opaque_bucket;
            if (end - seg >= 2) {
                const size_t prev_groups = static_runs.groups.size();
                if (allow_static_mesh_coalesce) {
                    group_opaque_static_meshes(list, seg, end, opaque_end, seg_q, split_deferred, seg_is_deferred,
                                               tcache, use_fast, use_shared, static_runs);
                }
                if (allow_dynamic_mesh_group) {
                    size_t dyn_end = end;
                    if (static_runs.groups.size() > prev_groups) {
                        // group_opaque_static_meshes placed absorbed static runs at the tail [pos, end).
                        for (size_t pos = seg; pos < end; ++pos) {
                            if (static_runs.find(pos) != nullptr) {
                                dyn_end = pos;
                                break;
                            }
                        }
                    }
                    if (dyn_end - seg >= 2) {
                        group_opaque_dynamic_meshes(list, seg, dyn_end, tcache, use_fast, use_shared, allow_instances,
                                                    allow_dynamic_batch_3d, light_target);
                    }
                }
            }
            seg = end;
        }
    }
    }

    static std::vector<gfx::DrawIndexRange> shared_mesh_runs;
    std::vector<gfx::DrawIndexRange> own_mesh_runs;
    auto& mesh_runs = use_shared ? shared_mesh_runs : own_mesh_runs;
    const bool has_static_runs = !static_runs.groups.empty();
    CameraBlits camera_blits;
    bool before_alpha = cam && !cam->command_buffers.empty();
    ScopedOpaqueForwardAddBatch opaque_fwdadd(false);
    // One scratch per camera invocation, including nested renders. Keep instanced draws separate
    // since they append an instance stream and change instance_count.
    std::optional<MeshCall> mesh_scratch;

    if (has_meshes_in_list && (!use_fast || !g_active_meshes.empty_in_mask(mask)))
        preskin_visible_skinned_meshes(list, tcache);
    for (size_t i = 0; i < list.size(); ) {
        const Drawable::Kind kind = list[i].kind;
        if (kind == Drawable::MeshR && !mesh_scratch) mesh_scratch.emplace();
        if (kind != Drawable::MeshR) opaque_fwdadd.set_active(false);
        if (kind != Drawable::MeshR && kind != Drawable::ParticleR) flush_legacy_prepass_fast();
        profile::Scope sc_kind(c_kind[int(kind)]);
        while (i < list.size() && list[i].kind == kind) {
            if (kind == Drawable::MeshR) opaque_fwdadd.set_active(i < opaque_end);
            if (before_alpha && i >= opaque_end) {
                flush_opaque_forward_add_fast();
                flush_legacy_prepass_fast();
                camera_blits.execute(cam, active_target());
                draw.cached_mat = nullptr;
                before_alpha = false;
            }
            draw.pf_upto(i);
            const Drawable& d = list[i];
            light_target.renderer = d.kind == Drawable::CanvasC ? nullptr : static_cast<const Renderer*>(d.obj);
            if (draw_log::g_on) {  // RADICAL_DRAW_LOG only (render/draw_log.h)
                static const char* const kKind[8] = {"sprite", "mesh",    "canvas", "particles",
                                                     "tilemap", "shape", "line",   "trail"};
                draw_log::note(kKind[int(d.kind)], d.obj, d.kind == Drawable::CanvasC, cur_frame);
            }
            switch (d.kind) {
                case Drawable::SpriteR: draw.draw_sprite_item(i); break;
                case Drawable::MeshR: {
                    MeshCall& mesh_call = *mesh_scratch;
                    if (has_static_runs) {
                    if (const StaticMeshRunGroup* grp = static_runs.find(i); grp && grp->end > i) {
                        const size_t j = grp->end;
                        if (draw_log::g_on) {
                            for (size_t k = i + 1; k < j; ++k) draw_log::note("mesh", list[k].obj, false, cur_frame);
                        }
                        const int* sub_data = static_runs.submeshes.data();
                        for (uint32_t ri = 0; ri < grp->run_count; ++ri) {
                            const StaticMeshRun& run = static_runs.runs[grp->run_first + ri];
                            light_target.renderer = run.rep_renderer;
                            Mesh* run_mesh = run.mesh;
                            Material* run_mat = run.mat;
                            const Matrix4& run_world = tcache.mesh_world_at(run.world_idx);
                            if (run.sub_count == 1) {
                                detail::submit_mesh_draw_cached(mesh_call, run_mesh, sub_data[run.sub_first], run_world, run_mat,
                                                                nullptr, nullptr, nullptr, &tcache, run.world_idx);
                                continue;
                            }
                            MeshCall& base_mc = mesh_call;
                            base_mc.call.vertex_source = nullptr;
                            base_mc.call.uniform_buffers = nullptr;
                            mesh_runs.clear();
                            if (run_mesh->gather_packed_submesh_runs(sub_data + run.sub_first, run.sub_count,
                                                                     base_mc.call, base_mc.attribs, mesh_runs)) {
                                if (!mesh_runs.empty()) {
                                    submit_mesh_draw_runs(run_mesh, base_mc.call, mesh_runs.data(), mesh_runs.size(),
                                                          run_world, run_mat, &tcache, run.world_idx);
                                }
                                continue;
                            }
                            bool have_base = false;
                            for (uint32_t si = 0; si < run.sub_count; ++si) {
                                const int subk = sub_data[run.sub_first + si];
                                gfx::Buffer* ib = nullptr;
                                bool idx32 = false;
                                gfx::Topology topo = gfx::Topology::Triangles;
                                int32_t bv = 0;
                                uint32_t fi = 0, ic = 0;
                                if (!run_mesh->submesh_index_info(subk, ib, idx32, topo, bv, fi, ic)) continue;
                                if (!have_base) {
                                    if (!run_mesh->geometry(subk, base_mc.call, base_mc.attribs, nullptr)) continue;
                                    have_base = true;
                                    mesh_runs.push_back({fi, ic});
                                } else if (ib == base_mc.call.index_buffer && idx32 == base_mc.call.index32 &&
                                           topo == base_mc.call.topology && bv == base_mc.call.base_vertex) {
                                    if (!mesh_runs.empty() &&
                                        mesh_runs.back().first_index + mesh_runs.back().index_count == fi) {
                                        mesh_runs.back().index_count += ic;
                                    } else {
                                        mesh_runs.push_back({fi, ic});
                                    }
                                } else {
                                    submit_mesh_draw_runs(run_mesh, base_mc.call, mesh_runs.data(), mesh_runs.size(),
                                                          run_world, run_mat, &tcache, run.world_idx);
                                    mesh_runs.clear();
                                    base_mc.call.index_buffer = ib;
                                    base_mc.call.index32 = idx32;
                                    base_mc.call.topology = topo;
                                    base_mc.call.base_vertex = bv;
                                    mesh_runs.push_back({fi, ic});
                                }
                            }
                            if (have_base && !mesh_runs.empty()) {
                                submit_mesh_draw_runs(run_mesh, base_mc.call, mesh_runs.data(), mesh_runs.size(),
                                                      run_world, run_mat, &tcache, run.world_idx);
                            }
                        }
                        i = j - 1;
                        break;
                    }
                    }
                    if (allow_instances) {
                        const size_t count = try_draw_instanced_meshes(list, i, opaque_end, opaque_groups, static_runs,
                                                                      has_static_runs, tcache, use_fast, use_shared,
                                                                      light_target, cur_frame);
                        if (count > 1) {
                            i += count - 1;
                            break;
                        }
                    }
                    if (allow_dynamic_batch_3d) {
                        const size_t batched = try_draw_dynamic_mesh_batch_3d(
                            list, i, opaque_end, opaque_groups, static_runs, has_static_runs, tcache, use_fast,
                            use_shared, light_target, cur_frame);
                        if (batched > 1) {
                            i += batched - 1;
                            break;
                        }
                    }
                    draw_mesh_queue(mesh_call, static_cast<Renderer*>(d.obj), tcache.mesh_world_at(d.world_idx), &tcache,
                                    d.world_idx, d.split_queue ? std::optional<uint32_t>(d.sub) : std::nullopt);
                    break;
                }
                case Drawable::ShapeR:
                    draw_sprite_shape_renderer(static_cast<SpriteShapeRenderer*>(d.obj), tcache.world_at(d.world_idx));
                    break;
                case Drawable::LineR: draw.draw_line_item(i); break;
                case Drawable::TrailR: draw.draw_trail_item(i); break;
                case Drawable::CanvasC: draw_canvas_tree(static_cast<Canvas*>(d.obj), false, mask); break;
                case Drawable::ParticleR: draw.draw_particle_item(i); break;
                case Drawable::TilemapR: draw.draw_tilemap_item(i); break;
            }
            i++;
        }
    }
    opaque_fwdadd.set_active(false);
    flush_legacy_prepass_fast();
    if (before_alpha) {
        camera_blits.execute(cam, active_target());
        before_alpha = false;
    }
}

// --- SpriteMask rules -----------------------------------------------------------------------

uint32_t sprite_mask_range_add(std::vector<SpriteMaskRange>& ranges, int64_t back, int64_t front, int32_t group,
                               int32_t owner) {
    for (uint32_t i = 0; i < uint32_t(ranges.size()); ++i) {
        SpriteMaskRange& m = ranges[i];
        if (m.back == back && m.front == front && m.group == group) {
            if (owner && std::find(m.owners.begin(), m.owners.end(), owner) == m.owners.end())
                m.owners.push_back(owner);
            return i;
        }
    }
    static constexpr uint8_t kBits[4] = {0x80, 0x40, 0x20, 0x10};
    const uint32_t idx = uint32_t(ranges.size());
    ranges.emplace_back();
    SpriteMaskRange& r = ranges.back();
    r.back = back;
    r.front = front;
    r.group = group;
    r.bit = (idx < 4) ? kBits[idx] : 0;
    if (owner) r.owners.push_back(owner);
    return idx;
}

uint8_t sprite_mask_range_bit(std::vector<SpriteMaskRange>& ranges, int64_t back, int64_t front, int32_t group,
                              int32_t owner) {
    for (SpriteMaskRange& m : ranges) {
        if (m.back == back && m.front == front && m.group == group) {
            if (owner && std::find(m.owners.begin(), m.owners.end(), owner) == m.owners.end())
                m.owners.push_back(owner);
            return m.bit;
        }
    }
    if (ranges.size() >= 4) return 0;
    const uint32_t idx = sprite_mask_range_add(ranges, back, front, group, owner);
    return ranges[idx].bit;
}

namespace {
inline bool sprite_mask_range_holds(const SpriteMaskRange& m, int64_t key, int32_t group, int32_t game_object) {
    if (m.group != group || key > m.front) return false;
    if (m.back < key) return true;
    return key == m.back && game_object &&
           std::find(m.owners.begin(), m.owners.end(), game_object) != m.owners.end();
}
}  // namespace

void sprite_mask_active_ranges(int64_t key, int32_t group, const std::vector<SpriteMaskRange>& ranges,
                               std::vector<uint32_t>& out, int32_t game_object) {
    out.clear();
    for (uint32_t i = 0; i < uint32_t(ranges.size()); ++i) {
        if (sprite_mask_range_holds(ranges[i], key, group, game_object)) out.push_back(i);
    }
}

bool sprite_mask_stencil_for_bits(int32_t interaction, uint8_t bits, gfx::StencilState* out) {
    *out = gfx::StencilState{};
    if (interaction != 1 && interaction != 2) return true;
    bits = uint8_t(bits & kSpriteMaskBits);
    if (!bits) return interaction == 2;
    out->enabled = true;
    out->ref = 0;
    out->read_mask = bits;
    out->write_mask = 0;
    const uint8_t comp = interaction == 1 ? 6 : 3;  // NotEqual 0: inside a mask; Equal 0: outside every one
    out->front = {comp, 0, 0, 0};
    out->back = out->front;
    return true;
}

bool sprite_mask_stencil(int32_t interaction, int64_t key, int32_t group, const std::vector<SpriteMaskRange>& ranges,
                         gfx::StencilState* out, int32_t game_object) {
    *out = gfx::StencilState{};
    if (interaction != 1 && interaction != 2) return true;
    uint8_t bits = 0;
    for (const SpriteMaskRange& m : ranges) {
        if (sprite_mask_range_holds(m, key, group, game_object)) bits |= m.bit;
    }
    return sprite_mask_stencil_for_bits(interaction, bits, out);
}

// --- reference cleanup ----------------------------------------------------------------------

void forget_texture_in_sprites(const Texture* t) {
    if (!t) return;
    g_static_sprite_batches.evict_matching_texture(t);
    g_tiled_sliced_sprites.evict_matching_texture(t);
    for (Object* o : objects_of_class_raw(ClassID::Sprite)) {
        auto* sp = static_cast<Sprite*>(o);
        bool lost_tex = false;
        if (sp->texture == t) { sp->texture = nullptr; lost_tex = true; }
        if (sp->alpha_texture == t) { sp->alpha_texture = nullptr; lost_tex = true; }
        if (lost_tex && sp->simplified_quad) {
            sp->simplified_quad.reset();
            sp->release_gpu_geometry();
        }
        for (auto& st : sp->secondary_textures)
            if (st.texture == t) st.texture = nullptr;
    }
    for (ClassID cid : {ClassID::SpriteRenderer, ClassID::MeshRenderer, ClassID::SkinnedMeshRenderer, ClassID::SpriteMask,
                        ClassID::ParticleSystemRenderer, ClassID::TilemapRenderer, ClassID::SpriteShapeRenderer,
                        ClassID::LineRenderer, ClassID::TrailRenderer}) {
        for (Object* o : objects_of_class_raw(cid)) {
            static_cast<Renderer*>(o)->forget_property_block_texture(t);
        }
    }
    for (Object* o : objects_of_class_raw(ClassID::SpriteShapeRenderer)) {
        auto* ss = static_cast<SpriteShapeRenderer*>(o);
        if (ss->fill_texture == t) ss->fill_texture = nullptr;
    }
    if (!objects_of_class_raw(ClassID::TilemapRenderer).empty()) invalidate_tilemap_geometry();
}

void forget_material_in_sprites(const Material* m) {
    if (!m) return;
    if (!g_static_sprite_batches.entries.empty()) g_static_sprite_batches.evict_matching_material(m);
    if (m == g_default_sprite_material) g_default_sprite_material = nullptr;
    if (!m->has_multiple_renderers()) {
        if (Renderer* r = m->sole_renderer(); r && !r->is_destroyed()) r->forget_material(m);
        return;
    }
    for (ClassID cid : {ClassID::SpriteRenderer, ClassID::MeshRenderer, ClassID::SkinnedMeshRenderer, ClassID::SpriteMask,
                        ClassID::ParticleSystemRenderer, ClassID::TilemapRenderer, ClassID::SpriteShapeRenderer,
                        ClassID::LineRenderer, ClassID::TrailRenderer}) {
        for (Object* o : objects_of_class_raw(cid)) {
            static_cast<Renderer*>(o)->forget_material(m);
        }
    }
}

void forget_mesh_in_sprites(const Mesh* m) {
    if (!m) return;
    for (Object* o : objects_of_class_raw(ClassID::MeshFilter)) {
        auto* mf = static_cast<MeshFilter*>(o);
        if (mf->shared_mesh == m) mf->shared_mesh = nullptr;
        if (mf->instanced_mesh == m) mf->instanced_mesh = nullptr;
    }
    for (Object* o : objects_of_class_raw(ClassID::SkinnedMeshRenderer)) {
        auto* skin = static_cast<SkinnedMeshRenderer*>(o);
        if (skin->skin_cache_.mesh == m) skin->release_skin_cache();
    }
}

namespace {

int g_sprite_forget_batch = 0;               // open batches (main thread)
std::vector<const Sprite*> g_sprites_to_forget;  // retired while one was open

// Every reference to the sprites in `sorted` (ascending pointers) dropped, in one sweep.
void forget_sprites(const std::vector<const Sprite*>& sorted) {
    if (sorted.empty()) return;
    auto gone = [&sorted](const Sprite* sp) { return sp && std::binary_search(sorted.begin(), sorted.end(), sp); };
    g_static_sprite_batches.evict_matching_sprites(gone);
    g_tiled_sliced_sprites.evict_matching_sprites(gone);
    for (Object* o : objects_of_class_raw(ClassID::SpriteRenderer)) {
        auto* sr = static_cast<SpriteRenderer*>(o);
        if (gone(sr->sprite)) {
            sr->set_sprite(nullptr);
            note_anim_target_write(sr, AnimWriteDomain::Sprite);
        }
    }
    for (Object* o : objects_of_class_raw(ClassID::SpriteMask)) {
        auto* sm = static_cast<SpriteMask*>(o);
        if (gone(sm->sprite)) sm->sprite = nullptr;
    }
    for (Object* o : objects_of_class_raw(ClassID::SpriteShapeRenderer))
        for (Sprite*& slot : static_cast<SpriteShapeRenderer*>(o)->sprites)
            if (gone(slot)) slot = nullptr;
    forget_sprites_in_tilemaps(sorted);
}

}  // namespace

void forget_assets_in_sprites(const std::vector<const Texture*>& textures, const std::vector<const Material*>& materials,
                              const std::vector<const Mesh*>& meshes, const std::vector<const Sprite*>& sprites) {
    if (textures.empty() && materials.empty() && meshes.empty() && sprites.empty()) return;
    auto in_sorted = [](const auto& sorted, auto* p) {
        if (!p || sorted.empty()) return false;
        const std::less<decltype(p)> lt;
        return !lt(p, sorted.front()) && !lt(sorted.back(), p) && std::binary_search(sorted.begin(), sorted.end(), p, lt);
    };
    auto tex_gone = [&](const Texture* t) { return in_sorted(textures, t); };
    auto mat_gone = [&](const Material* m) { return in_sorted(materials, m); };
    auto mesh_gone = [&](const Mesh* m) { return in_sorted(meshes, m); };
    auto sprite_gone = [&](const Sprite* s) { return in_sorted(sprites, s); };

    if (!textures.empty() || !materials.empty() || !sprites.empty()) {
        g_static_sprite_batches.evict_matching_assets(!textures.empty(), tex_gone, !materials.empty(), mat_gone,
                                                      !sprites.empty(), sprite_gone);
        if (!textures.empty() || !sprites.empty()) {
            g_tiled_sliced_sprites.evict_matching_assets(!textures.empty(), tex_gone, !sprites.empty(), sprite_gone);
        }
    }
    if (!materials.empty() && mat_gone(g_default_sprite_material)) g_default_sprite_material = nullptr;

    if (!textures.empty()) {
        for (Object* o : objects_of_class_raw(ClassID::Sprite)) {
            auto* sp = static_cast<Sprite*>(o);
            bool lost_tex = false;
            if (tex_gone(sp->texture)) { sp->texture = nullptr; lost_tex = true; }
            if (tex_gone(sp->alpha_texture)) { sp->alpha_texture = nullptr; lost_tex = true; }
            if (lost_tex && sp->simplified_quad) {
                sp->simplified_quad.reset();
                sp->release_gpu_geometry();
            }
            for (auto& st : sp->secondary_textures)
                if (tex_gone(st.texture)) st.texture = nullptr;
        }
    }

    if (!textures.empty() || !materials.empty() || !sprites.empty()) {
        const bool has_tex = !textures.empty();
        const bool has_mat = !materials.empty();
        const bool has_sp = !sprites.empty();
        for (Object* o : objects_of_class_raw(ClassID::SpriteRenderer)) {
            auto* sr = static_cast<SpriteRenderer*>(o);
            if (has_sp && sprite_gone(sr->sprite)) {
                sr->set_sprite(nullptr);
                note_anim_target_write(sr, AnimWriteDomain::Sprite);
            }
            if (has_mat) sr->forget_materials(materials);
            if (has_tex) sr->forget_property_block_textures(textures);
        }
        for (Object* o : objects_of_class_raw(ClassID::SpriteMask)) {
            auto* sm = static_cast<SpriteMask*>(o);
            if (has_sp && sprite_gone(sm->sprite)) sm->sprite = nullptr;
            if (has_mat) sm->forget_materials(materials);
            if (has_tex) sm->forget_property_block_textures(textures);
        }
        for (Object* o : objects_of_class_raw(ClassID::SpriteShapeRenderer)) {
            auto* ss = static_cast<SpriteShapeRenderer*>(o);
            if (has_sp) {
                for (Sprite*& slot : ss->sprites)
                    if (sprite_gone(slot)) slot = nullptr;
            }
            if (has_tex && tex_gone(ss->fill_texture)) ss->fill_texture = nullptr;
            if (has_mat) ss->forget_materials(materials);
            if (has_tex) ss->forget_property_block_textures(textures);
        }
        if (has_tex || has_mat) {
            for (ClassID cid : {ClassID::MeshRenderer, ClassID::SkinnedMeshRenderer, ClassID::ParticleSystemRenderer,
                                ClassID::TilemapRenderer, ClassID::LineRenderer, ClassID::TrailRenderer}) {
                for (Object* o : objects_of_class_raw(cid)) {
                    auto* r = static_cast<Renderer*>(o);
                    if (has_mat) r->forget_materials(materials);
                    if (has_tex) r->forget_property_block_textures(textures);
                }
            }
        }
    }

    if (!meshes.empty()) {
        for (Object* o : objects_of_class_raw(ClassID::MeshFilter)) {
            auto* mf = static_cast<MeshFilter*>(o);
            if (mesh_gone(mf->shared_mesh)) mf->shared_mesh = nullptr;
            if (mesh_gone(mf->instanced_mesh)) mf->instanced_mesh = nullptr;
        }
        for (Object* o : objects_of_class_raw(ClassID::SkinnedMeshRenderer)) {
            auto* skin = static_cast<SkinnedMeshRenderer*>(o);
            if (mesh_gone(skin->skin_cache_.mesh)) skin->release_skin_cache();
        }
    }

    if (!sprites.empty()) {
        forget_sprites_in_tilemaps(sprites);
    } else if (!textures.empty() && !objects_of_class_raw(ClassID::TilemapRenderer).empty()) {
        invalidate_tilemap_geometry();
    }
}

void forget_sprite_in_renderers(const Sprite* s) {
    if (!s) return;
    if (defer_sprite_forget_in_render_batch(s)) return;
    if (g_sprite_forget_batch > 0) {
        g_sprites_to_forget.push_back(s);
        return;
    }
    forget_sprites({s});
}

void begin_sprite_forget_batch() { g_sprite_forget_batch++; }

void end_sprite_forget_batch() {
    if (g_sprite_forget_batch <= 0 || --g_sprite_forget_batch > 0) return;
    std::vector<const Sprite*> sorted;
    sorted.swap(g_sprites_to_forget);
    std::sort(sorted.begin(), sorted.end());
    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
    forget_sprites(sorted);
}

// --- serialized factories & component makers ------------------------------------------------

namespace {

#define SER_FLD(T, path, kind, m) RADICAL_SER_FIELD_OPT(T, path, kind, m)
#define SER_STRUCT(T, path, m, sub) RADICAL_SER_STRUCT_OPT(T, path, m, sub)
#define SER_ARRAY(T, path, m, ops) RADICAL_SER_ARRAY_OPT(T, path, m, ops)
#define SER_TABLE(var, name, fields) \
    const ser::FieldTable var = {name, fields, static_cast<uint32_t>(sizeof(fields) / sizeof(fields[0]))}

const ser::Field kPPtrElemFields[] = {{"", ser::FieldKind::Struct, 0, &u::PPtr::kFields}};
const ser::FieldTable kPPtrElemTable = {"PPtr", kPPtrElemFields, 1};
const ser::ArrayOps kPPtrVecOps = {&kPPtrElemTable, ser::vec_resize<std::vector<u::PPtr>>,
                                   ser::vec_at<std::vector<u::PPtr>>};

struct Vec4Data {
    float x = 0, y = 0, z = 0, w = 0;
};
const ser::Field kVec4Fields[] = {
    SER_FLD(Vec4Data, "x", F32, x),
    SER_FLD(Vec4Data, "y", F32, y),
    SER_FLD(Vec4Data, "z", F32, z),
    SER_FLD(Vec4Data, "w", F32, w),
};
SER_TABLE(kVec4Table, "Vector4f", kVec4Fields);

struct SecondaryTexData {
    std::string name;
    u::PPtr texture;
};
const ser::Field kSecondaryTexFields[] = {
    SER_FLD(SecondaryTexData, "name", String, name),
    SER_STRUCT(SecondaryTexData, "texture", texture, &u::PPtr::kFields),
};
SER_TABLE(kSecondaryTexTable, "SecondarySpriteTexture", kSecondaryTexFields);
const ser::ArrayOps kSecondaryTexVecOps = {&kSecondaryTexTable, ser::vec_resize<std::vector<SecondaryTexData>>,
                                           ser::vec_at<std::vector<SecondaryTexData>>};

struct SubMeshData {
    uint64_t first_byte = 0;
    uint64_t index_count = ~uint64_t(0);
};
const ser::Field kSubMeshFields[] = {
    SER_FLD(SubMeshData, "firstByte", U64, first_byte),
    SER_FLD(SubMeshData, "indexCount", U64, index_count),
};
SER_TABLE(kSubMeshTable, "SubMesh", kSubMeshFields);
const ser::ArrayOps kSubMeshVecOps = {&kSubMeshTable, ser::vec_resize<std::vector<SubMeshData>>,
                                      ser::vec_at<std::vector<SubMeshData>>};

struct ChannelData {
    uint8_t stream = 0;
    uint8_t offset = 0;
    uint8_t format = 0;
    uint8_t dimension = 0;
};
const ser::Field kChannelFields[] = {
    SER_FLD(ChannelData, "stream", U8, stream),
    SER_FLD(ChannelData, "offset", U8, offset),
    SER_FLD(ChannelData, "format", U8, format),
    SER_FLD(ChannelData, "dimension", U8, dimension),
};
SER_TABLE(kChannelTable, "ChannelInfo", kChannelFields);
const ser::ArrayOps kChannelVecOps = {&kChannelTable, ser::vec_resize<std::vector<ChannelData>>,
                                      ser::vec_at<std::vector<ChannelData>>};

struct SpriteVertexData {
    uint64_t vertex_count = 0;
    std::vector<ChannelData> channels;
    std::vector<uint8_t> data;
};
const ser::Field kSpriteVertexFields[] = {
    SER_FLD(SpriteVertexData, "m_VertexCount", U64, vertex_count),
    SER_ARRAY(SpriteVertexData, "m_Channels", channels, &kChannelVecOps),
    SER_FLD(SpriteVertexData, "m_DataSize", Bytes, data),
};
SER_TABLE(kSpriteVertexTable, "VertexData", kSpriteVertexFields);

// An atlas supplies the texture fields of m_RD, never the sprite's mesh.
struct SpriteTextureData {
    u::PPtr texture;
    u::PPtr alpha_texture;
    std::vector<SecondaryTexData> secondary_textures;
    u::Rect texture_rect{0, 0, 0, 0};
    u::Vector2 texture_rect_offset{0, 0};
    uint32_t settings_raw = 0;
    Vec4Data uv_transform{0, 0, 0, 0};
    float downscale_multiplier = 1.0f;
};

#define SPRITE_TEXTURE_FIELDS(T, path)                                                            \
    SER_STRUCT(T, path "texture", surface.texture, &u::PPtr::kFields),                            \
    SER_STRUCT(T, path "alphaTexture", surface.alpha_texture, &u::PPtr::kFields),                 \
    SER_ARRAY(T, path "secondaryTextures", surface.secondary_textures, &kSecondaryTexVecOps),     \
    SER_STRUCT(T, path "textureRect", surface.texture_rect, &u::Rect::kFields),                   \
    SER_STRUCT(T, path "textureRectOffset", surface.texture_rect_offset, &u::Vector2::kFields),   \
    SER_FLD(T, path "settingsRaw", U32, surface.settings_raw),                                    \
    SER_STRUCT(T, path "uvTransform", surface.uv_transform, &kVec4Table),                       \
    SER_FLD(T, path "downscaleMultiplier", F32, surface.downscale_multiplier)

struct SpriteRDData {
    SpriteTextureData surface;
    std::vector<SubMeshData> sub_meshes;
    std::vector<uint8_t> index_buffer;
    SpriteVertexData vertex_data;
};
const ser::Field kSpriteRDFields[] = {
    SPRITE_TEXTURE_FIELDS(SpriteRDData, ""),
    SER_ARRAY(SpriteRDData, "m_SubMeshes", sub_meshes, &kSubMeshVecOps),
    SER_FLD(SpriteRDData, "m_IndexBuffer", Bytes, index_buffer),
    SER_STRUCT(SpriteRDData, "m_VertexData", vertex_data, &kSpriteVertexTable),
};
SER_TABLE(kSpriteRDTable, "SpriteRenderData", kSpriteRDFields);

struct RenderDataKey {
    uint32_t guid[4]{};
    int64_t local_id = 0;

    bool operator<(const RenderDataKey& other) const {
        return std::tie(guid[0], guid[1], guid[2], guid[3], local_id) <
               std::tie(other.guid[0], other.guid[1], other.guid[2], other.guid[3], other.local_id);
    }
};
const ser::Field kRenderDataKeyFields[] = {
    SER_FLD(RenderDataKey, "first.data[0]", U32, guid[0]),
    SER_FLD(RenderDataKey, "first.data[1]", U32, guid[1]),
    SER_FLD(RenderDataKey, "first.data[2]", U32, guid[2]),
    SER_FLD(RenderDataKey, "first.data[3]", U32, guid[3]),
    SER_FLD(RenderDataKey, "second", I64, local_id),
};
SER_TABLE(kRenderDataKeyTable, "RenderDataKey", kRenderDataKeyFields);

struct SpriteAtlasEntry {
    RenderDataKey key;
    SpriteTextureData surface;
};
const ser::Field kSpriteAtlasEntryFields[] = {
    SER_STRUCT(SpriteAtlasEntry, "first", key, &kRenderDataKeyTable),
    SPRITE_TEXTURE_FIELDS(SpriteAtlasEntry, "second."),
};
#undef SPRITE_TEXTURE_FIELDS
SER_TABLE(kSpriteAtlasEntryTable, "SpriteAtlasEntry", kSpriteAtlasEntryFields);
const ser::ArrayOps kSpriteAtlasEntries = {&kSpriteAtlasEntryTable, ser::vec_resize<std::vector<SpriteAtlasEntry>>,
                                           ser::vec_at<std::vector<SpriteAtlasEntry>>};

struct SpriteAtlasData {
    static constexpr int32_t kClassId = 687078895;
    static const ser::FieldTable kFields;

    // AssetDatabase::get owns the decoded map until file table release or database teardown.
    // Sort once in place so we don't need a second index or rely on Unity's GUID ordering.
    mutable std::vector<SpriteAtlasEntry> entries;
    mutable bool sorted = false;

    const SpriteTextureData* find(const RenderDataKey& key) const {
        if (!sorted) {
            std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
            sorted = true;
        }
        auto it = std::lower_bound(entries.begin(), entries.end(), key,
                                   [](const auto& e, const auto& k) { return e.key < k; });
        return it != entries.end() && !(key < it->key) ? &it->surface : nullptr;
    }
};
const ser::Field kSpriteAtlasFields[] = {
    SER_ARRAY(SpriteAtlasData, "m_RenderDataMap", entries, &kSpriteAtlasEntries),
};
SER_TABLE(SpriteAtlasData::kFields, "SpriteAtlas", kSpriteAtlasFields);

const ser::ArrayOps kSpriteVec2VecOps = {&u::Vector2::kFields, ser::vec_resize<std::vector<u::Vector2>>,
                                         ser::vec_at<std::vector<u::Vector2>>};
const ser::Field kSpritePhysicsShapeElemFields[] = {{"", ser::FieldKind::Array, 0, nullptr, &kSpriteVec2VecOps}};
const ser::FieldTable kSpritePhysicsShapeElemTable = {"PhysicsShape", kSpritePhysicsShapeElemFields, 1};
const ser::ArrayOps kSpritePhysicsShapeVecOps = {
    &kSpritePhysicsShapeElemTable, ser::vec_resize<std::vector<std::vector<u::Vector2>>>,
    ser::vec_at<std::vector<std::vector<u::Vector2>>>};

struct SpriteData {
    std::string name;
    u::Rect rect{0, 0, 0, 0};
    u::Vector2 offset{0, 0};
    Vec4Data border{0, 0, 0, 0};
    float pixels_per_unit = 100.0f;
    u::Vector2 pivot{0.5f, 0.5f};
    uint32_t extrude = 0;
    bool is_polygon = false;
    RenderDataKey render_data_key;
    u::PPtr sprite_atlas;
    SpriteRDData rd;
    std::vector<std::vector<u::Vector2>> physics_shapes;
};
const ser::Field kSpriteFields[] = {
    SER_FLD(SpriteData, "m_Name", String, name),
    SER_STRUCT(SpriteData, "m_Rect", rect, &u::Rect::kFields),
    SER_STRUCT(SpriteData, "m_Offset", offset, &u::Vector2::kFields),
    SER_STRUCT(SpriteData, "m_Border", border, &kVec4Table),
    SER_FLD(SpriteData, "m_PixelsToUnits", F32, pixels_per_unit),
    SER_STRUCT(SpriteData, "m_Pivot", pivot, &u::Vector2::kFields),
    SER_FLD(SpriteData, "m_Extrude", U32, extrude),
    SER_FLD(SpriteData, "m_IsPolygon", Bool, is_polygon),
    SER_STRUCT(SpriteData, "m_RenderDataKey", render_data_key, &kRenderDataKeyTable),
    SER_STRUCT(SpriteData, "m_SpriteAtlas", sprite_atlas, &u::PPtr::kFields),
    SER_STRUCT(SpriteData, "m_RD", rd, &kSpriteRDTable),
    SER_ARRAY(SpriteData, "m_PhysicsShape", physics_shapes, &kSpritePhysicsShapeVecOps),
};
SER_TABLE(kSpriteTable, "Sprite", kSpriteFields);

// Common Renderer fields embedded directly in each staging struct so offsetof stays standard-layout.
#define RENDERER_DATA_MEMBERS                                                                       \
    u::PPtr game_object;                                                                            \
    bool enabled = true;                                                                            \
    int32_t cast_shadows = 1;                                                                       \
    bool receive_shadows = true;                                                                    \
    uint32_t rendering_layer_mask = 1;                                                              \
    int32_t renderer_priority = 0;                                                                  \
    int32_t sorting_layer_id = 0;                                                                   \
    int32_t sorting_order = 0;                                                                      \
    int32_t mask_interaction = 0;                                                                   \
    uint16_t baked_index = 0xffff, realtime_index = 0xffff;                                         \
    Vec4Data baked_st{1, 1, 0, 0}, realtime_st{1, 1, 0, 0};                                         \
    std::vector<u::PPtr> materials

#define RENDERER_FIELD_ENTRIES(T)                                                                   \
    SER_STRUCT(T, "m_GameObject", game_object, &u::PPtr::kFields),                                  \
    SER_FLD(T, "m_Enabled", Bool, enabled),                                                         \
    SER_FLD(T, "m_CastShadows", I32, cast_shadows),                                                 \
    SER_FLD(T, "m_ReceiveShadows", Bool, receive_shadows),                                          \
    SER_FLD(T, "m_RenderingLayerMask", U32, rendering_layer_mask),                                  \
    SER_FLD(T, "m_RendererPriority", I32, renderer_priority),                                       \
    SER_FLD(T, "m_SortingLayerID", I32, sorting_layer_id),                                          \
    SER_FLD(T, "m_SortingOrder", I32, sorting_order),                                               \
    SER_FLD(T, "m_MaskInteraction", I32, mask_interaction),                                         \
    SER_FLD(T, "m_LightmapIndex", U16, baked_index),                                                \
    SER_FLD(T, "m_LightmapIndexDynamic", U16, realtime_index),                                      \
    SER_STRUCT(T, "m_LightmapTilingOffset", baked_st, &kVec4Table),                                 \
    SER_STRUCT(T, "m_LightmapTilingOffsetDynamic", realtime_st, &kVec4Table),                       \
    SER_ARRAY(T, "m_Materials", materials, &kPPtrVecOps)

template <class D>
void apply_renderer_data(Renderer* r, ser::ObjectHandle h, const D& d) {
    r->enabled = d.enabled;
    r->shadow_casting_mode = d.cast_shadows;
    r->receive_shadows = d.receive_shadows;
    r->rendering_layer_mask = d.rendering_layer_mask;
    r->renderer_priority = d.renderer_priority;
    r->sorting_layer_id = d.sorting_layer_id;
    r->sorting_order = d.sorting_order;
    r->mask_interaction = d.mask_interaction;
    const auto& b = d.baked_st;
    const auto& t = d.realtime_st;
    r->set_lightmap({d.baked_index, {b.x, b.y, b.z, b.w}});
    r->set_lightmap({d.realtime_index, {t.x, t.y, t.z, t.w}}, true);
    for (const u::PPtr& mp : d.materials) {
        r->push_shared_material(fast_object_cast<Material>(assets::load(h.file, mp)));
    }
    // Setting game_object here would make GameObject::add_component skip the renderer;
    // loading the GameObject lets it attach its components in m_Component order (assets/scene.cpp).
    assets::attach_game_object(h, d.game_object);
}

struct SpriteRendererData {
    RENDERER_DATA_MEMBERS;
    u::PPtr sprite;
    u::Color color{1, 1, 1, 1};
    bool flip_x = false;
    bool flip_y = false;
    int32_t draw_mode = 0;
    u::Vector2 size{1, 1};
    float adaptive_mode_threshold = 0.5f;
    int32_t tile_mode = 0;
    int32_t sprite_sort_point = 0;
};
const ser::Field kSpriteRendererFields[] = {
    RENDERER_FIELD_ENTRIES(SpriteRendererData),
    SER_STRUCT(SpriteRendererData, "m_Sprite", sprite, &u::PPtr::kFields),
    SER_STRUCT(SpriteRendererData, "m_Color", color, &u::Color::kFields),
    SER_FLD(SpriteRendererData, "m_FlipX", Bool, flip_x),
    SER_FLD(SpriteRendererData, "m_FlipY", Bool, flip_y),
    SER_FLD(SpriteRendererData, "m_DrawMode", I32, draw_mode),
    SER_STRUCT(SpriteRendererData, "m_Size", size, &u::Vector2::kFields),
    SER_FLD(SpriteRendererData, "m_AdaptiveModeThreshold", F32, adaptive_mode_threshold),
    SER_FLD(SpriteRendererData, "m_SpriteTileMode", I32, tile_mode),
    SER_FLD(SpriteRendererData, "m_SpriteSortPoint", I32, sprite_sort_point),
};
SER_TABLE(kSpriteRendererTable, "SpriteRenderer", kSpriteRendererFields);

struct MeshFilterData {
    u::PPtr game_object;
    u::PPtr mesh;
};
const ser::Field kMeshFilterFields[] = {
    SER_STRUCT(MeshFilterData, "m_GameObject", game_object, &u::PPtr::kFields),
    SER_STRUCT(MeshFilterData, "m_Mesh", mesh, &u::PPtr::kFields),
};
SER_TABLE(kMeshFilterTable, "MeshFilter", kMeshFilterFields);

struct MeshRendererData {
    RENDERER_DATA_MEMBERS;
    uint16_t first_submesh = 0, batch_count = 0;
    u::PPtr batch_root;
};
const ser::Field kMeshRendererFields[] = {
    RENDERER_FIELD_ENTRIES(MeshRendererData),
    SER_FLD(MeshRendererData, "m_StaticBatchInfo.firstSubMesh", U16, first_submesh),
    SER_FLD(MeshRendererData, "m_StaticBatchInfo.subMeshCount", U16, batch_count),
    SER_STRUCT(MeshRendererData, "m_StaticBatchRoot", batch_root, &u::PPtr::kFields),
};
SER_TABLE(kMeshRendererTable, "MeshRenderer", kMeshRendererFields);

struct SkinnedMeshRendererData {
    RENDERER_DATA_MEMBERS;
    bool update_when_offscreen = false;
    u::PPtr mesh, root_bone;
    std::vector<u::PPtr> bones;
    u::Vector3 center, extents;
};
const ser::Field kSkinnedMeshRendererFields[] = {
    RENDERER_FIELD_ENTRIES(SkinnedMeshRendererData),
    SER_FLD(SkinnedMeshRendererData, "m_UpdateWhenOffscreen", Bool, update_when_offscreen),
    SER_STRUCT(SkinnedMeshRendererData, "m_Mesh", mesh, &u::PPtr::kFields),
    SER_STRUCT(SkinnedMeshRendererData, "m_RootBone", root_bone, &u::PPtr::kFields),
    SER_ARRAY(SkinnedMeshRendererData, "m_Bones", bones, &kPPtrVecOps),
    SER_STRUCT(SkinnedMeshRendererData, "m_AABB.m_Center", center, &u::Vector3::kFields),
    SER_STRUCT(SkinnedMeshRendererData, "m_AABB.m_Extent", extents, &u::Vector3::kFields),
};
SER_TABLE(kSkinnedMeshRendererTable, "SkinnedMeshRenderer", kSkinnedMeshRendererFields);

struct SpriteShapeRendererData {
    RENDERER_DATA_MEMBERS;
    u::Color color{1, 1, 1, 1};
};
const ser::Field kSpriteShapeRendererFields[] = {
    RENDERER_FIELD_ENTRIES(SpriteShapeRendererData),
    SER_STRUCT(SpriteShapeRendererData, "m_Color", color, &u::Color::kFields),
};
SER_TABLE(kSpriteShapeRendererTable, "SpriteShapeRenderer", kSpriteShapeRendererFields);

struct SpriteMaskData {
    RENDERER_DATA_MEMBERS;
    u::PPtr sprite;
    float alpha_cutoff = 0.2f;
    int32_t front_sorting_layer_id = 0;
    int32_t front_sorting_order = 0;
    int32_t back_sorting_layer_id = 0;
    int32_t back_sorting_order = 0;
    bool is_custom_range_active = false;
    int32_t sprite_sort_point = 0;
    int32_t mask_source = 0;
};
const ser::Field kSpriteMaskFields[] = {
    RENDERER_FIELD_ENTRIES(SpriteMaskData),
    SER_STRUCT(SpriteMaskData, "m_Sprite", sprite, &u::PPtr::kFields),
    SER_FLD(SpriteMaskData, "m_MaskAlphaCutoff", F32, alpha_cutoff),
    SER_FLD(SpriteMaskData, "m_FrontSortingLayerID", I32, front_sorting_layer_id),
    SER_FLD(SpriteMaskData, "m_FrontSortingOrder", I32, front_sorting_order),
    SER_FLD(SpriteMaskData, "m_BackSortingLayerID", I32, back_sorting_layer_id),
    SER_FLD(SpriteMaskData, "m_BackSortingOrder", I32, back_sorting_order),
    SER_FLD(SpriteMaskData, "m_IsCustomRangeActive", Bool, is_custom_range_active),
    SER_FLD(SpriteMaskData, "m_SpriteSortPoint", I32, sprite_sort_point),
    SER_FLD(SpriteMaskData, "m_MaskSource", I32, mask_source),
};
SER_TABLE(kSpriteMaskTable, "SpriteMask", kSpriteMaskFields);

struct SortingGroupData {
    u::PPtr game_object;
    bool enabled = true;
    int32_t sorting_layer_id = 0;
    int32_t sorting_layer = 0;
    int32_t sorting_order = 0;
    bool sort_at_root = false;
    bool sort_3d_as_2d = false;
};
const ser::Field kSortingGroupFields[] = {
    SER_STRUCT(SortingGroupData, "m_GameObject", game_object, &u::PPtr::kFields),
    SER_FLD(SortingGroupData, "m_Enabled", Bool, enabled),
    SER_FLD(SortingGroupData, "m_SortingLayerID", I32, sorting_layer_id),
    SER_FLD(SortingGroupData, "m_SortingLayer", I32, sorting_layer),
    SER_FLD(SortingGroupData, "m_SortingOrder", I32, sorting_order),
    SER_FLD(SortingGroupData, "m_SortAtRoot", Bool, sort_at_root),
    SER_FLD(SortingGroupData, "m_Sort3DAs2D", Bool, sort_3d_as_2d),
};
SER_TABLE(kSortingGroupTable, "SortingGroup", kSortingGroupFields);

int32_t resolve_serialized_sorting_layer_id(int32_t layer_id, int32_t layer_val) {
    if (layer_id != 0 || layer_val == 0) return layer_id;
    const auto& layers = assets::settings().sorting_layers;
    if (layers.empty()) return 0;
    int32_t default_order = 0;
    for (const assets::SortingLayer& sl : layers) {
        if (sl.unique_id == 0) {
            default_order = sl.order;
            break;
        }
    }
    const int32_t target_order = default_order + layer_val;
    for (const assets::SortingLayer& sl : layers) {
        if (sl.order == target_order) return int32_t(sl.unique_id);
    }
    return 0;
}

#undef RENDERER_FIELD_ENTRIES
#undef RENDERER_DATA_MEMBERS
#undef SER_TABLE
#undef SER_ARRAY
#undef SER_STRUCT
#undef SER_FLD

Object* load_sprite(ser::ObjectHandle h) {
    SpriteData d;
    if (!assets::db().load_into(h, kSpriteTable, &d)) return nullptr;

    auto* sp = new Sprite();
    sp->managed_class = render_classes().sprite;
    assets::adopt(h, sp);

    sp->name = std::move(d.name);
    sp->rect = {d.rect.x, d.rect.y, d.rect.width, d.rect.height};
    sp->offset = {d.offset.x, d.offset.y};
    sp->border = {d.border.x, d.border.y, d.border.z, d.border.w};
    sp->pixels_per_unit = d.pixels_per_unit;
    sp->pivot_norm = {d.pivot.x, d.pivot.y};
    sp->extrude = d.extrude;
    sp->is_polygon = d.is_polygon;

    const SpriteRDData& rd = d.rd;
    const SpriteTextureData* surface = &rd.surface;
    auto* texture_file = h.file;
    if (surface->texture.null() && !d.sprite_atlas.null()) {
        const auto atlas = assets::db().resolve(h.file, d.sprite_atlas);
        if (const auto* data = assets::db().get<SpriteAtlasData>(atlas)) {
            const auto* entry = data->find(d.render_data_key);
            if (entry && !entry->texture.null()) {
                surface = entry;
                texture_file = atlas.file;  // All the entry's PPtrs are relative to its own file.
            }
        }
    }
    sp->texture = fast_object_cast<Texture2D>(assets::load(texture_file, surface->texture));
    sp->alpha_texture = fast_object_cast<Texture2D>(assets::load(texture_file, surface->alpha_texture));
    for (const SecondaryTexData& item : surface->secondary_textures) {
        Sprite::SecondaryTexture st;
        st.name = item.name;
        st.texture = fast_object_cast<Texture2D>(assets::load(texture_file, item.texture));
        if (!st.name.empty() && st.texture) sp->secondary_textures.push_back(std::move(st));
    }
    const auto& rect = surface->texture_rect;
    sp->texture_rect = {rect.x, rect.y, rect.width, rect.height};
    sp->texture_rect_offset = {surface->texture_rect_offset.x, surface->texture_rect_offset.y};
    sp->settings_raw = surface->settings_raw;
    const auto& uv = surface->uv_transform;
    sp->uv_transform = {uv.x, uv.y, uv.z, uv.w};
    sp->downscale_multiplier = surface->downscale_multiplier;
    if (!d.physics_shapes.empty()) {
        sp->physics_shapes.reserve(d.physics_shapes.size());
        for (const auto& poly : d.physics_shapes) {
            std::vector<Vector2> out;
            out.reserve(poly.size());
            for (const u::Vector2& pt : poly) out.push_back({pt.x, pt.y});
            sp->physics_shapes.push_back(std::move(out));
        }
    }

    // Decode tight sprite geometry from m_RD.m_VertexData + m_RD.m_IndexBuffer.
    // Untrusted sizes: sprite indices are 16-bit, so more than 65536 vertices can't be addressed (and the
    // stream arithmetic below stays far from wrapping a 32-bit size_t).
    const uint32_t vcount = uint32_t(std::min<uint64_t>(rd.vertex_data.vertex_count, 0x10001u));
    if (vcount > 0 && vcount <= 0x10000u && rd.index_buffer.size() >= 6) {
        struct ChInfo {
            uint8_t stream = 0, offset = 0, format = 0, dim = 0;
        } chs[16];
        const int nch = int(std::min<size_t>(rd.vertex_data.channels.size(), 16));
        for (int i = 0; i < nch; i++) {
            const ChannelData& ci = rd.vertex_data.channels[size_t(i)];
            chs[i].stream = ci.stream;
            chs[i].offset = ci.offset;
            chs[i].format = ci.format;
            chs[i].dim = uint8_t(ci.dimension & 0x0Fu);
        }
        if (!rd.vertex_data.data.empty() && nch > 0 && chs[0].dim >= 2) {
            uint32_t stream_stride[4] = {0, 0, 0, 0};
            for (int i = 0; i < nch; i++) {
                if (chs[i].dim == 0 || chs[i].stream >= 4) continue;
                uint32_t end = uint32_t(chs[i].offset) + uint32_t(vertex_format_bytes(chs[i].format)) * chs[i].dim;
                if (end > stream_stride[chs[i].stream]) stream_stride[chs[i].stream] = end;
            }
            size_t stream_off[4] = {0, 0, 0, 0};
            size_t cur = 0;
            for (int s = 0; s < 4; s++) {
                stream_off[s] = cur;
                if (stream_stride[s] > 0) {
                    cur += size_t(vcount) * stream_stride[s];
                    cur = (cur + 15) & ~size_t(15);  // Unity 16-byte stream alignment
                }
            }
            const uint8_t* bytes = rd.vertex_data.data.data();
            const size_t total = rd.vertex_data.data.size();
            const ChInfo& cpos = chs[0];
            const bool has_uv_ch = (nch > 4 && chs[4].dim >= 2 && chs[4].stream < 4 &&
                                    stream_off[chs[4].stream] + size_t(vcount) * stream_stride[chs[4].stream] <= total);
            if (cpos.stream < 4 && stream_off[cpos.stream] + size_t(vcount) * stream_stride[cpos.stream] <= total) {
                sp->positions.resize(vcount);
                sp->uvs.resize(vcount);
                const size_t p_cs = vertex_format_bytes(cpos.format);
                const size_t uv_cs = has_uv_ch ? vertex_format_bytes(chs[4].format) : 0;
                const float tw = (sp->texture && sp->texture->width > 0) ? float(sp->texture->width) : 1.0f;
                const float th = (sp->texture && sp->texture->height > 0) ? float(sp->texture->height) : 1.0f;
                bool uv_stream_populated = false;
                if (has_uv_ch) {
                    for (uint32_t i = 0; i < vcount; i++) {
                        const uint8_t* up = bytes + stream_off[chs[4].stream] + size_t(i) * stream_stride[chs[4].stream] + chs[4].offset;
                        float u = read_vcomp(chs[4].format, up);
                        float v_coord = read_vcomp(chs[4].format, up + uv_cs);
                        if (u != 0.0f || v_coord != 0.0f) {
                            uv_stream_populated = true;
                            break;
                        }
                    }
                }
                const bool has_uv_transform =
                    std::isfinite(sp->uv_transform.x) && std::isfinite(sp->uv_transform.y) &&
                    std::isfinite(sp->uv_transform.z) && std::isfinite(sp->uv_transform.w) &&
                    (sp->uv_transform.x != 0.0f || sp->uv_transform.z != 0.0f);
                for (uint32_t i = 0; i < vcount; i++) {
                    const uint8_t* pp = bytes + stream_off[cpos.stream] + size_t(i) * stream_stride[cpos.stream] + cpos.offset;
                    float px = read_vcomp(cpos.format, pp);
                    float py = read_vcomp(cpos.format, pp + p_cs);
                    float pz = cpos.dim >= 3 ? read_vcomp(cpos.format, pp + p_cs * 2) : 0.0f;
                    sp->positions[i] = {px, py, pz};
                    if (uv_stream_populated) {
                        const uint8_t* up = bytes + stream_off[chs[4].stream] + size_t(i) * stream_stride[chs[4].stream] + chs[4].offset;
                        sp->uvs[i] = {read_vcomp(chs[4].format, up), read_vcomp(chs[4].format, up + uv_cs)};
                    } else if (has_uv_transform) {
                        sp->uvs[i] = sp->uv_from_local(px, py, tw, th);
                    } else {
                        sp->uvs[i] = {0.0f, 0.0f};
                    }
                }
                // Read 16-bit indices (submesh 0's range if it lies inside the buffer, else the whole buffer).
                // firstByte and indexCount are untrusted: validate them in 64-bit before using either.
                const uint64_t ib_bytes = rd.index_buffer.size();
                uint64_t first_byte = 0;
                uint64_t idx_count = ib_bytes / 2;
                if (!rd.sub_meshes.empty()) {
                    const uint64_t fb = rd.sub_meshes[0].first_byte;
                    const uint64_t sc = rd.sub_meshes[0].index_count == ~uint64_t(0)
                                            ? idx_count
                                            : rd.sub_meshes[0].index_count;
                    if (fb <= ib_bytes && sc <= (ib_bytes - fb) / 2) {
                        first_byte = fb;
                        idx_count = sc;
                    }
                }
                sp->indices.resize(size_t(idx_count));
                if (idx_count > 0)
                    std::memcpy(sp->indices.data(), rd.index_buffer.data() + size_t(first_byte), size_t(idx_count) * 2);
                // An index past the vertex data would read outside the vertex buffer on the GPU.
                for (uint16_t ix : sp->indices) {
                    if (ix >= vcount) {
                        sp->positions.clear();
                        sp->uvs.clear();
                        sp->indices.clear();
                        break;
                    }
                }
            }
        }
    }

    static const uint32_t rect_mesh_over = Sprite::parse_rect_mesh_over(std::getenv("RADICAL_SPRITE_RECT_MESH_OVER"));
    if (sp->positions.empty() || sp->indices.empty()) {
        sp->build_fallback_quad();
    } else {
        sp->recompute_bounds();
        if (rect_mesh_over > 0) sp->simplify_tight_mesh(rect_mesh_over);
    }
    return sp;
}

Object* load_sprite_renderer(ser::ObjectHandle h) {
    SpriteRendererData d;
    if (!assets::db().load_into(h, kSpriteRendererTable, &d)) return nullptr;

    auto* sr = new SpriteRenderer();
    sr->managed_class = render_classes().sprite_renderer;
    assets::adopt(h, sr);

    apply_renderer_data(sr, h, d);
    sr->sprite = fast_object_cast<Sprite>(assets::load(h.file, d.sprite));
    sr->color = {d.color.r, d.color.g, d.color.b, d.color.a};
    sr->flip_x = d.flip_x;
    sr->flip_y = d.flip_y;
    sr->draw_mode = d.draw_mode;
    sr->size = {d.size.x, d.size.y};
    sr->adaptive_mode_threshold = d.adaptive_mode_threshold;
    sr->tile_mode = d.tile_mode;
    sr->sprite_sort_point = d.sprite_sort_point;
    return sr;
}

Object* load_mesh_filter(ser::ObjectHandle h) {
    MeshFilterData d;
    if (!assets::db().load_into(h, kMeshFilterTable, &d)) return nullptr;

    auto* mf = new MeshFilter();
    mf->managed_class = render_classes().mesh_filter;
    assets::adopt(h, mf);

    mf->shared_mesh = fast_object_cast<Mesh>(assets::load(h.file, d.mesh));
    // Attached by its GameObject (see apply_renderer_data).
    assets::attach_game_object(h, d.game_object);
    return mf;
}

Object* load_mesh_renderer(ser::ObjectHandle h) {
    MeshRendererData d;
    if (!assets::db().load_into(h, kMeshRendererTable, &d)) return nullptr;

    auto* mr = new MeshRenderer();
    mr->managed_class = render_classes().mesh_renderer;
    assets::adopt(h, mr);

    apply_renderer_data(mr, h, d);
    mr->first_submesh = d.first_submesh;
    mr->batch_count = d.batch_count;
    if (d.batch_count && !d.batch_root.null()) {
        if (auto* root = fast_object_cast<Transform>(assets::load(h.file, d.batch_root)))
            mr->batch_root_id = root->instance_id;
    }
    return mr;
}

Object* load_skinned_mesh_renderer(ser::ObjectHandle h) {
    SkinnedMeshRendererData d;
    if (!assets::db().load_into(h, kSkinnedMeshRendererTable, &d)) return nullptr;

    auto* skin = new SkinnedMeshRenderer();
    assets::adopt(h, skin);
    apply_renderer_data(skin, h, d);
    skin->update_when_offscreen = d.update_when_offscreen;
    skin->set_custom_bounds({d.center.x, d.center.y, d.center.z}, {d.extents.x, d.extents.y, d.extents.z});
    if (auto* mesh = fast_object_cast<Mesh>(assets::load(h.file, d.mesh))) skin->mesh_id = mesh->instance_id;
    auto bone_id = [&](const u::PPtr& p) {
        auto* t = fast_object_cast<Transform>(assets::load(h.file, p));
        return t ? t->instance_id : 0;
    };
    skin->root_bone_id = bone_id(d.root_bone);
    skin->bone_ids.reserve(d.bones.size());
    for (const auto& p : d.bones) skin->bone_ids.push_back(bone_id(p));
    return skin;
}

// SpriteShapeRenderer: the Renderer's fields and its colour. Its geometry is the SpriteShapeController's to write.
Object* load_sprite_shape_renderer(ser::ObjectHandle h) {
    SpriteShapeRendererData d;
    if (!assets::db().load_into(h, kSpriteShapeRendererTable, &d)) {
        RWARN("sprite", "%s: SpriteShapeRenderer (path id %lld) failed to load",
              h.file ? h.file->name().c_str() : "?", h.info ? (long long)h.info->path_id : 0LL);
        return nullptr;
    }

    auto* ss = new SpriteShapeRenderer();
    ss->managed_class = assets::engine_class(int32_t(ClassID::SpriteShapeRenderer));
    assets::adopt(h, ss);

    apply_renderer_data(ss, h, d);
    ss->color = {d.color.r, d.color.g, d.color.b, d.color.a};
    return ss;
}

Object* load_sprite_mask(ser::ObjectHandle h) {
    SpriteMaskData d;
    if (!assets::db().load_into(h, kSpriteMaskTable, &d)) return nullptr;

    auto* sm = new SpriteMask();
    sm->managed_class = render_classes().sprite_mask;
    assets::adopt(h, sm);

    apply_renderer_data(sm, h, d);
    sm->sprite = fast_object_cast<Sprite>(assets::load(h.file, d.sprite));
    sm->alpha_cutoff = d.alpha_cutoff;
    sm->front_sorting_layer_id = d.front_sorting_layer_id;
    sm->front_sorting_order = d.front_sorting_order;
    sm->back_sorting_layer_id = d.back_sorting_layer_id;
    sm->back_sorting_order = d.back_sorting_order;
    sm->is_custom_range_active = d.is_custom_range_active;
    sm->sprite_sort_point = d.sprite_sort_point;
    sm->mask_source = d.mask_source;
    return sm;
}

Object* load_sorting_group(ser::ObjectHandle h) {
    SortingGroupData d;
    if (!assets::db().load_into(h, kSortingGroupTable, &d)) return nullptr;

    auto* sg = new SortingGroup();
    sg->managed_class = assets::engine_class(int32_t(ClassID::SortingGroup));
    assets::adopt(h, sg);

    sg->enabled = d.enabled;
    sg->sorting_layer_id = resolve_serialized_sorting_layer_id(d.sorting_layer_id, d.sorting_layer);
    sg->sorting_order = d.sorting_order;
    sg->sort_at_root = d.sort_at_root;
    sg->sort_3d_as_2d = d.sort_3d_as_2d;
    assets::attach_game_object(h, d.game_object);
    return sg;
}

}  // namespace

void copy_renderer_fields(const Renderer* src, Renderer* dst) {
    dst->enabled = src->enabled;
    dst->sorting_layer_id = src->sorting_layer_id;
    dst->sorting_order = src->sorting_order;
    dst->renderer_priority = src->renderer_priority;
    dst->rendering_layer_mask = src->rendering_layer_mask;
    dst->mask_interaction = src->mask_interaction;
    dst->force_rendering_off = src->force_rendering_off;
    dst->shadow_casting_mode = src->shadow_casting_mode;
    dst->receive_shadows = src->receive_shadows;
    dst->copy_rare_from(*src);
    if (dst->game_object) sync_active_renderer(dst);
}

namespace {

Component* make_sprite_renderer() {
    auto* sr = new SpriteRenderer();
    sr->managed_class = render_classes().sprite_renderer;
    if (Material* def = default_sprite_material()) sr->push_shared_material(def);
    return sr;
}

Component* clone_sprite_renderer(const Component* src_c) {
    auto* src = static_cast<const SpriteRenderer*>(src_c);
    auto* dst = new SpriteRenderer();
    dst->managed_class = render_classes().sprite_renderer;
    copy_renderer_fields(src, dst);
    dst->sprite = src->sprite;
    dst->color = src->color;
    dst->flip_x = src->flip_x;
    dst->flip_y = src->flip_y;
    dst->draw_mode = src->draw_mode;
    dst->size = src->size;
    dst->adaptive_mode_threshold = src->adaptive_mode_threshold;
    dst->tile_mode = src->tile_mode;
    dst->sprite_sort_point = src->sprite_sort_point;
    return dst;
}

Component* make_mesh_filter() {
    auto* mf = new MeshFilter();
    mf->managed_class = render_classes().mesh_filter;
    return mf;
}

Component* clone_mesh_filter(const Component* src_c) {
    auto* src = static_cast<const MeshFilter*>(src_c);
    auto* dst = new MeshFilter();
    dst->managed_class = render_classes().mesh_filter;
    dst->shared_mesh = src->shared_mesh;
    return dst;
}

Component* make_mesh_renderer() {
    auto* mr = new MeshRenderer();
    mr->managed_class = render_classes().mesh_renderer;
    mr->push_shared_material(nullptr);
    return mr;
}

Component* clone_mesh_renderer(const Component* src_c) {
    auto* src = static_cast<const MeshRenderer*>(src_c);
    auto* dst = new MeshRenderer();
    dst->managed_class = render_classes().mesh_renderer;
    copy_renderer_fields(src, dst);
    dst->first_submesh = src->first_submesh;
    dst->batch_count = src->batch_count;
    dst->batch_root_id = src->batch_root_id;
    return dst;
}

Component* make_skinned_mesh_renderer() {
    auto* skin = new SkinnedMeshRenderer();
    skin->managed_class = assets::engine_class(int32_t(ClassID::SkinnedMeshRenderer));
    skin->push_shared_material(nullptr);
    return skin;
}

Component* clone_skinned_mesh_renderer(const Component* src_c) {
    auto* src = static_cast<const SkinnedMeshRenderer*>(src_c);
    auto* dst = static_cast<SkinnedMeshRenderer*>(make_skinned_mesh_renderer());
    copy_renderer_fields(src, dst);
    dst->mesh_id = src->mesh_id;
    dst->root_bone_id = src->root_bone_id;
    dst->bone_ids = src->bone_ids;
    dst->update_when_offscreen = src->update_when_offscreen;
    return dst;
}

Component* make_sprite_shape_renderer() {
    auto* ss = new SpriteShapeRenderer();
    ss->managed_class = assets::engine_class(int32_t(ClassID::SpriteShapeRenderer));
    return ss;
}

// A copy has the renderer's fields and colour; its geometry is its own controller's to generate (on enable).
Component* clone_sprite_shape_renderer(const Component* src_c) {
    auto* src = static_cast<const SpriteShapeRenderer*>(src_c);
    auto* dst = static_cast<SpriteShapeRenderer*>(make_sprite_shape_renderer());
    copy_renderer_fields(src, dst);
    dst->color = src->color;
    return dst;
}

Component* make_sprite_mask() {
    auto* sm = new SpriteMask();
    sm->managed_class = render_classes().sprite_mask;
    return sm;
}

Component* clone_sprite_mask(const Component* src_c) {
    auto* src = static_cast<const SpriteMask*>(src_c);
    auto* dst = new SpriteMask();
    dst->managed_class = render_classes().sprite_mask;
    copy_renderer_fields(src, dst);
    dst->sprite = src->sprite;
    dst->alpha_cutoff = src->alpha_cutoff;
    dst->front_sorting_layer_id = src->front_sorting_layer_id;
    dst->front_sorting_order = src->front_sorting_order;
    dst->back_sorting_layer_id = src->back_sorting_layer_id;
    dst->back_sorting_order = src->back_sorting_order;
    dst->is_custom_range_active = src->is_custom_range_active;
    dst->sprite_sort_point = src->sprite_sort_point;
    dst->mask_source = src->mask_source;
    return dst;
}

Component* make_sorting_group() {
    auto* sg = new SortingGroup();
    sg->managed_class = assets::engine_class(int32_t(ClassID::SortingGroup));
    return sg;
}

Component* clone_sorting_group(const Component* src_c) {
    auto* src = static_cast<const SortingGroup*>(src_c);
    auto* dst = static_cast<SortingGroup*>(make_sorting_group());
    dst->enabled = src->enabled;
    dst->sorting_layer_id = src->sorting_layer_id;
    dst->sorting_order = src->sorting_order;
    dst->sort_at_root = src->sort_at_root;
    dst->sort_3d_as_2d = src->sort_3d_as_2d;
    return dst;
}

const bool g_registered = []() {
    assets::register_factory(ClassID::Sprite, load_sprite);
    assets::register_factory(ClassID::SpriteRenderer, load_sprite_renderer);
    assets::register_factory(ClassID::MeshFilter, load_mesh_filter);
    assets::register_factory(ClassID::MeshRenderer, load_mesh_renderer);
    assets::register_factory(ClassID::SkinnedMeshRenderer, load_skinned_mesh_renderer);
    assets::register_factory(ClassID::SpriteMask, load_sprite_mask);
    assets::register_factory(ClassID::SpriteShapeRenderer, load_sprite_shape_renderer);
    assets::register_factory(ClassID::SortingGroup, load_sorting_group);
    player::register_component_maker("UnityEngine.SpriteRenderer", make_sprite_renderer, clone_sprite_renderer);
    player::register_component_maker("UnityEngine.MeshFilter", make_mesh_filter, clone_mesh_filter);
    player::register_component_maker("UnityEngine.MeshRenderer", make_mesh_renderer, clone_mesh_renderer);
    player::register_component_maker("UnityEngine.SkinnedMeshRenderer", make_skinned_mesh_renderer,
                                     clone_skinned_mesh_renderer);
    player::register_component_maker("UnityEngine.SpriteMask", make_sprite_mask, clone_sprite_mask);
    player::register_component_maker("UnityEngine.U2D.SpriteShapeRenderer", make_sprite_shape_renderer,
                                     clone_sprite_shape_renderer);
    player::register_component_maker("UnityEngine.Rendering.SortingGroup", make_sorting_group, clone_sorting_group);
    return true;
}();

}  // namespace

}  // namespace radical::render
