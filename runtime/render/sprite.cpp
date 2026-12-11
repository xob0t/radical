#include "render/sprite.h"
#include "render/line.h"

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <limits>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <unordered_map>

#include "assets/assets.h"
#include "assets/settings.h"
#include "core/log.h"
#include "core/profile.h"
#include "particles/particles.h"
#include "player/player.h"
#include "render/lighting.h"
#include "render/material.h"
#include "render/renderer.h"
#include "render/tilemap.h"
#include "render/ui.h"
#include "render/visibility.h"
#include "serialize/classes.h"

namespace radical::render {

namespace {

// A camera's cull took `r` in (visibility.h): the frame stamp isVisible reads, and the visible set's bookkeeping only
// when a game has visibility messages.
inline void note_culled_in(Renderer* r) {
    const detail::VisibilityState& v = detail::g_visibility;
    if (!v.stamp || r->seen_frame == v.frame) return;
    r->seen_frame = v.frame;
    if (v.track && r->visible_slot < 0) [[unlikely]] detail::visibility_entered(r);
}

int32_t prop_main_tex() { static int32_t id = property_id("_MainTex"); return id; }
int32_t prop_alpha_tex() { static int32_t id = property_id("_AlphaTex"); return id; }
int32_t prop_enable_ext_alpha() { static int32_t id = property_id("_EnableExternalAlpha"); return id; }
int32_t prop_renderer_color() { static int32_t id = property_id("_RendererColor"); return id; }
int32_t prop_flip() { static int32_t id = property_id("_Flip"); return id; }

float half_to_float(uint16_t h) {
    uint32_t sign = uint32_t(h >> 15) << 31, exp = (h >> 10) & 31, man = h & 1023, bits;
    if (exp == 0) {
        if (!man) bits = sign;
        else {
            exp = 113;
            while (!(man & 1024)) { man <<= 1; exp--; }
            bits = sign | (exp << 23) | ((man & 1023) << 13);
        }
    } else if (exp == 31) {
        bits = sign | 0x7f800000u | (man << 13);
    } else {
        bits = sign | ((exp + 112) << 23) | (man << 13);
    }
    float f;
    std::memcpy(&f, &bits, 4);
    return f;
}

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
        case 1: { uint16_t v; std::memcpy(&v, p, 2); return half_to_float(v); }
        case 2: return float(p[0]) / 255.0f;
        case 3: return std::max(float(int8_t(p[0])) / 127.0f, -1.0f);
        case 4: { uint16_t v; std::memcpy(&v, p, 2); return float(v) / 65535.0f; }
        case 5: { int16_t v; std::memcpy(&v, p, 2); return std::max(float(v) / 32767.0f, -1.0f); }
        default: return 0.0f;
    }
}

namespace ser = serialize;
namespace u = serialize::unity;

struct SpritePosUv {
    Vector3 pos;
    Vector2 uv;
};
static_assert(sizeof(SpritePosUv) == 20, "SpritePosUv must be tightly packed");

struct SpriteBatchVert {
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
        vb_out = geometry::buffer(gfx::BufferKind::Vertex, gpu_geo_.vb.page);
        ib_out = geometry::buffer(gfx::BufferKind::Index, gpu_geo_.ib.page);
        if (vb_out && ib_out) {
            vb_off = gpu_geo_.vb.offset;
            ib_off = gpu_geo_.ib.offset;
            return true;
        }
        release_gpu_geometry();
    }
    if (gpu_geo_.attempted) return false;
    const size_t vcount = positions.size();
    const size_t icount = indices.size();
    if (vcount == 0 || icount == 0 || uvs.size() < vcount) return false;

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
        dst[i].pos = positions[i];
        dst[i].uv = uvs[i];
    }

    const size_t vb_bytes = vcount * sizeof(SpritePosUv);
    const size_t ib_bytes = icount * sizeof(uint16_t);
    geometry::Span vb_span, ib_span;
    if (!geometry::alloc(gfx::BufferKind::Vertex, dst, vb_bytes, vb_span)) return false;
    if (!geometry::alloc(gfx::BufferKind::Index, indices.data(), ib_bytes, ib_span)) {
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
    forget_sprite_in_renderers(this);
    std::vector<Vector3>().swap(positions);
    std::vector<Vector2>().swap(uvs);
    std::vector<uint16_t>().swap(indices);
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

namespace {
std::atomic<uint64_t> g_sprite_bounds_epoch{1};
}  // namespace

void Sprite::build_fallback_quad() {
    release_gpu_geometry();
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
    uvs = {
        {uv.x, uv.y},
        {uv.x, uv.w},
        {uv.z, uv.w},
        {uv.z, uv.y},
    };
    indices = {0, 1, 2, 0, 2, 3};
    recompute_bounds();
}

void Sprite::recompute_bounds() {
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
    for (const Vector3& p : positions) {
        lo.x = std::min(lo.x, p.x); lo.y = std::min(lo.y, p.y); lo.z = std::min(lo.z, p.z);
        hi.x = std::max(hi.x, p.x); hi.y = std::max(hi.y, p.y); hi.z = std::max(hi.z, p.z);
    }
    bounds_center = {(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f};
    bounds_extents = {(hi.x - lo.x) * 0.5f, (hi.y - lo.y) * 0.5f, std::max((hi.z - lo.z) * 0.5f, 0.1f)};
    if (++bounds_ver == 0) bounds_ver = 1;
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
    remove_active_renderer(this);
}

Renderer::Rare& Renderer::ensure_rare() {
    if (!rare_) rare_ = std::make_unique<Rare>();
    return *rare_;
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

Material* Renderer::get_or_clone_material(size_t index) {
    if (rare_ && index < rare_->instanced_materials.size() && rare_->instanced_materials[index] &&
        !rare_->instanced_materials[index]->is_destroyed())
        return rare_->instanced_materials[index];
    Material* src = shared_material(index);
    if (!src) return nullptr;
    auto* clone = new Material();
    clone->name = src->name + " (Instance)";
    clone->managed_class = render_classes().material;
    clone->shader = src->shader;
    clone->props = src->props;
    clone->keywords = src->keywords;
    clone->touch_keywords();
    clone->render_queue = src->render_queue;
    auto& inst = ensure_rare().instanced_materials;
    if (inst.size() <= index) inst.resize(index + 1, nullptr);
    inst[index] = clone;
    return clone;
}

void Renderer::push_shared_material(Material* m) {
    if (!has_primary_shared_) {
        primary_shared_material_ = m;
        has_primary_shared_ = true;
    } else {
        ensure_rare().extra_shared.push_back(m);
    }
}

void Renderer::set_shared_material(size_t index, Material* m) {
    if (index == 0) {
        primary_shared_material_ = m;
        has_primary_shared_ = true;
    } else {
        if (!has_primary_shared_) {
            primary_shared_material_ = nullptr;
            has_primary_shared_ = true;
        }
        auto& extra = ensure_rare().extra_shared;
        if (extra.size() < index) extra.resize(index, nullptr);
        extra[index - 1] = m;
    }
    if (rare_ && index < rare_->instanced_materials.size()) rare_->instanced_materials[index] = nullptr;
}

void Renderer::set_material(size_t index, Material* m) {
    auto& inst = ensure_rare().instanced_materials;
    if (inst.size() <= index) inst.resize(index + 1, nullptr);
    inst[index] = m;
    if (index == 0) {
        if (!has_primary_shared_ || !primary_shared_material_) {
            primary_shared_material_ = m;
            has_primary_shared_ = true;
        }
    } else {
        if (!has_primary_shared_) {
            primary_shared_material_ = nullptr;
            has_primary_shared_ = true;
        }
        auto& extra = ensure_rare().extra_shared;
        if (extra.size() < index) extra.resize(index, nullptr);
        if (!extra[index - 1]) extra[index - 1] = m;
    }
}

void Renderer::set_shared_materials(const std::vector<Material*>& mats) {
    if (mats.empty()) {
        primary_shared_material_ = nullptr;
        has_primary_shared_ = false;
        if (rare_) {
            rare_->extra_shared.clear();
            rare_->instanced_materials.clear();
        }
        return;
    }
    primary_shared_material_ = mats[0];
    has_primary_shared_ = true;
    if (mats.size() > 1) {
        ensure_rare().extra_shared.assign(mats.begin() + 1, mats.end());
    } else if (rare_) {
        rare_->extra_shared.clear();
    }
    if (rare_) rare_->instanced_materials.clear();
}

void Renderer::clear_materials() {
    primary_shared_material_ = nullptr;
    has_primary_shared_ = false;
    if (rare_) {
        rare_->extra_shared.clear();
        rare_->instanced_materials.clear();
    }
}

void Renderer::forget_material(const Material* m) {
    if (primary_shared_material_ == m) primary_shared_material_ = nullptr;
    if (!rare_) return;
    for (Material*& slot : rare_->extra_shared)
        if (slot == m) slot = nullptr;
    for (Material*& slot : rare_->instanced_materials)
        if (slot == m) slot = nullptr;
}

PropertySheet& Renderer::edit_property_block() {
    has_property_block = true;
    return ensure_rare().property_block;
}

void Renderer::clear_property_block() {
    has_property_block = false;
    if (rare_) rare_->property_block.clear();
}

void Renderer::forget_property_block_texture(const Texture* t) {
    if (rare_) rare_->property_block.forget_texture(t);
}

void Renderer::set_custom_bounds(Vector3 center, Vector3 extents) {
    has_custom_bounds = true;
    Rare& r = ensure_rare();
    r.custom_bounds_center = center;
    r.custom_bounds_extents = extents;
}

bool Renderer::get_custom_bounds(Vector3& center, Vector3& extents) const {
    if (!has_custom_bounds || !rare_) return false;
    center = rare_->custom_bounds_center;
    extents = rare_->custom_bounds_extents;
    return true;
}

void Renderer::copy_rare_from(const Renderer& src) {
    primary_shared_material_ = src.primary_shared_material_;
    has_primary_shared_ = src.has_primary_shared_;
    has_property_block = src.has_property_block;
    has_custom_bounds = src.has_custom_bounds;
    if (src.rare_) {
        const Rare& sr = *src.rare_;
        if (!sr.extra_shared.empty() || src.has_property_block || src.has_custom_bounds) {
            Rare& dr = ensure_rare();
            dr.extra_shared = sr.extra_shared;
            if (src.has_property_block) dr.property_block = sr.property_block;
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
}

void Renderer::compute_local_bounds(Vector3& center, Vector3& extents) const {
    if (get_custom_bounds(center, extents)) return;
    center = extents = {0, 0, 0};
}

namespace {

void transform_aabb(const Matrix4& m, const Vector3& lc, const Vector3& le, Vector3& center, Vector3& extents) {
    center = m.point(lc);
    extents = {
        std::fabs(m.m[0]) * le.x + std::fabs(m.m[4]) * le.y + std::fabs(m.m[8]) * le.z,
        std::fabs(m.m[1]) * le.x + std::fabs(m.m[5]) * le.y + std::fabs(m.m[9]) * le.z,
        std::fabs(m.m[2]) * le.x + std::fabs(m.m[6]) * le.y + std::fabs(m.m[10]) * le.z,
    };
}

bool frustum_culling_enabled() {
    static int on = -1;
    if (on < 0) {
        const char* e = std::getenv("RADICAL_FRUSTUM_CULL");
        on = !(e && std::strcmp(e, "0") == 0);
        if (!on) RLOG("render", "camera frustum culling off (RADICAL_FRUSTUM_CULL=0)");
    }
    return on != 0;
}

bool cull_cache_enabled() {
    static int on = -1;
    if (on < 0) {
        const char* e = std::getenv("RADICAL_CULL_CACHE");
        on = !(e && std::strcmp(e, "0") == 0);
        if (!on) RLOG("render", "cull/sort cache off (RADICAL_CULL_CACHE=0)");
    }
    return on != 0;
}

struct Frustum {
    struct Plane {
        float a, b, c, d;
        float ax, ay, az;  // |a|, |b|, |c|
    };
    Plane planes[6];
    // Axis-aligned orthographic fast path (6 muls instead of 36, bit-identical for finite AABBs).
    float sx = 0, asx = 0, d0 = 0, d1 = 0;
    float sy = 0, asy = 0, d2 = 0, d3 = 0;
    float sz = 0, asz = 0, d4 = 0, d5 = 0;
    bool valid = false;
    bool ortho_axis_aligned = false;

    static Frustum from_vp(const Matrix4& vp) {
        Frustum f;
        auto make_plane = [](float a, float b, float c, float d) {
            return Plane{a, b, c, d, std::fabs(a), std::fabs(b), std::fabs(c)};
        };
        const float r0[4] = {vp.at(0, 0), vp.at(0, 1), vp.at(0, 2), vp.at(0, 3)};
        const float r1[4] = {vp.at(1, 0), vp.at(1, 1), vp.at(1, 2), vp.at(1, 3)};
        const float r2[4] = {vp.at(2, 0), vp.at(2, 1), vp.at(2, 2), vp.at(2, 3)};
        const float r3[4] = {vp.at(3, 0), vp.at(3, 1), vp.at(3, 2), vp.at(3, 3)};
        f.planes[0] = make_plane(r3[0] + r0[0], r3[1] + r0[1], r3[2] + r0[2], r3[3] + r0[3]);
        f.planes[1] = make_plane(r3[0] - r0[0], r3[1] - r0[1], r3[2] - r0[2], r3[3] - r0[3]);
        f.planes[2] = make_plane(r3[0] + r1[0], r3[1] + r1[1], r3[2] + r1[2], r3[3] + r1[3]);
        f.planes[3] = make_plane(r3[0] - r1[0], r3[1] - r1[1], r3[2] - r1[2], r3[3] - r1[3]);
        f.planes[4] = make_plane(r3[0] + r2[0], r3[1] + r2[1], r3[2] + r2[2], r3[3] + r2[3]);
        f.planes[5] = make_plane(r3[0] - r2[0], r3[1] - r2[1], r3[2] - r2[2], r3[3] - r2[3]);
        f.valid = true;
        for (const Plane& p : f.planes) {
            if (!std::isfinite(p.a) || !std::isfinite(p.b) || !std::isfinite(p.c) || !std::isfinite(p.d) ||
                (p.ax == 0.0f && p.ay == 0.0f && p.az == 0.0f && p.d == 0.0f)) {
                f.valid = false;
                break;
            }
        }
        if (f.valid && r3[0] == 0.0f && r3[1] == 0.0f && r3[2] == 0.0f && r3[3] == 1.0f &&
            r0[1] == 0.0f && r0[2] == 0.0f && r1[0] == 0.0f && r1[2] == 0.0f && r2[0] == 0.0f && r2[1] == 0.0f) {
            f.ortho_axis_aligned = true;
            f.sx = r0[0];
            f.asx = std::fabs(r0[0]);
            f.d0 = 1.0f + r0[3];
            f.d1 = 1.0f - r0[3];
            f.sy = r1[1];
            f.asy = std::fabs(r1[1]);
            f.d2 = 1.0f + r1[3];
            f.d3 = 1.0f - r1[3];
            f.sz = r2[2];
            f.asz = std::fabs(r2[2]);
            f.d4 = 1.0f + r2[3];
            f.d5 = 1.0f - r2[3];
        }
        return f;
    }

    bool intersects_aabb(const Vector3& c, const Vector3& e) const {
        if (!valid) return true;
        if (ortho_axis_aligned) {
            const float cx = sx * c.x, ex = asx * e.x;
            if ((cx + d0) + ex < 0.0f || (-cx + d1) + ex < 0.0f) return false;
            const float cy = sy * c.y, ey = asy * e.y;
            if ((cy + d2) + ey < 0.0f || (-cy + d3) + ey < 0.0f) return false;
            const float cz = sz * c.z, ez = asz * e.z;
            if ((cz + d4) + ez < 0.0f || (-cz + d5) + ez < 0.0f) return false;
            return true;
        }
        for (const Plane& p : planes) {
            const float dist = p.a * c.x + p.b * c.y + p.c * c.z + p.d;
            const float radius = p.ax * e.x + p.ay * e.y + p.az * e.z;
            if (dist + radius < 0.0f) return false;
        }
        return true;
    }

    // True only when `pt` is strictly inside all 6 clip planes (with a small margin to avoid boundary rounding
    // differences vs intersects_aabb on full bounds). Any convex AABB containing `pt` is guaranteed visible.
    bool contains_point_strict(const Vector3& pt) const {
        if (!valid) return true;
        constexpr float kEps = 1e-4f;
        if (ortho_axis_aligned) {
            const float cx = sx * pt.x;
            if (cx + d0 <= kEps || -cx + d1 <= kEps) return false;
            const float cy = sy * pt.y;
            if (cy + d2 <= kEps || -cy + d3 <= kEps) return false;
            const float cz = sz * pt.z;
            if (cz + d4 <= kEps || -cz + d5 <= kEps) return false;
            return true;
        }
        for (const Plane& p : planes) {
            if (p.a * pt.x + p.b * pt.y + p.c * pt.z + p.d <= kEps) return false;
        }
        return true;
    }
};

// Scene renderers of one ClassID bucketed by Unity layer (0..31), excluding persistent prefab assets.
// Rebuilt only when objects of that class are created/destroyed or any GameObject's layer changes.
struct CachedLayerList {
    uint64_t class_gen = ~uint64_t(0);
    uint64_t layer_gen = ~uint64_t(0);
    uint32_t non_empty_mask = 0;
    std::vector<Component*> by_layer[32];
    std::vector<Component*> unattached;  // had null game_object when built (rare: tests/deferred attach)

    void refresh(ClassID id) {
        const uint64_t cg = class_generation(id);
        const uint64_t lg = layer_generation();
        if (class_gen == cg && layer_gen == lg) return;
        for (int i = 0; i < 32; i++) by_layer[i].clear();
        unattached.clear();
        non_empty_mask = 0;
        const auto snap = objects_of_class_raw(id);
        for (Object* o : snap) {
            if (!o || o->persistent_asset) continue;
            auto* c = static_cast<Component*>(o);
            GameObject* go = c->game_object;
            if (!go) {
                unattached.push_back(c);
                continue;
            }
            if (go->persistent_asset) continue;
            const int layer = go->layer & 31;
            by_layer[layer].push_back(c);
            non_empty_mask |= (1u << layer);
        }
        class_gen = cg;
        layer_gen = lg;
    }

    bool empty() const { return non_empty_mask == 0 && unattached.empty(); }

    template <class F>
    void for_each_in_mask(uint32_t mask, F&& fn) const {
        uint32_t m = mask & non_empty_mask;
        while (m) {
            const int layer = __builtin_ctz(m);
            m &= m - 1;
            for (Component* c : by_layer[layer]) {
                if (c->persistent_asset) continue;
                GameObject* go = c->game_object;
                if (!go || go->persistent_asset) continue;
                fn(c);
            }
        }
        for (Component* c : unattached) {
            if (c->persistent_asset) continue;
            GameObject* go = c->game_object;
            if (!go || go->persistent_asset) continue;
            if (!((mask >> (go->layer & 31)) & 1u)) continue;
            fn(c);
        }
    }
};

// O(1)-maintained layer buckets of active, non-prefab scene Renderers of one ClassID.
// Updated via hooks on GameObject activity flips, component attach/unlink, and Renderer teardown.
struct ActiveRendererTable {
    std::mutex mutex;
    std::vector<Renderer*> by_layer[32];
    std::atomic<uint32_t> non_empty_mask{0};
    std::atomic<uint64_t> synced_layer_gen{0};

    void remove_locked(Renderer* r) {
        if (!r || r->active_slot < 0) return;
        const int layer = r->active_layer;
        auto& bucket = by_layer[layer];
        const size_t idx = size_t(r->active_slot);
        Renderer* last = bucket.back();
        bucket[idx] = last;
        last->active_slot = int32_t(idx);
        bucket.pop_back();
        if (bucket.empty()) non_empty_mask.store(non_empty_mask.load(std::memory_order_relaxed) & ~(1u << layer), std::memory_order_release);
        r->active_slot = -1;
        r->active_layer = -1;
    }

    void sync_locked(Renderer* r) {
        if (!r) return;
        GameObject* go = r->game_object;
        const bool want = !r->is_destroyed() && !r->persistent_asset && go && !go->is_destroyed() &&
                          !go->persistent_asset && go->active_in_hierarchy();
        if (!want) {
            remove_locked(r);
            return;
        }
        const int layer = go->layer & 31;
        if (r->active_slot >= 0) {
            if (r->active_layer == layer) return;
            remove_locked(r);
        }
        auto& bucket = by_layer[layer];
        r->active_slot = int32_t(bucket.size());
        r->active_layer = int8_t(layer);
        bucket.push_back(r);
        non_empty_mask.store(non_empty_mask.load(std::memory_order_relaxed) | (1u << layer), std::memory_order_release);
    }

    void sync_layers_locked() {
        const uint64_t lg = layer_generation();
        if (synced_layer_gen.load(std::memory_order_relaxed) == lg) return;
        uint32_t m = non_empty_mask.load(std::memory_order_relaxed);
        while (m) {
            const int layer = __builtin_ctz(m);
            m &= m - 1;
            auto& bucket = by_layer[layer];
            for (size_t i = 0; i < bucket.size();) {
                Renderer* r = bucket[i];
                GameObject* go = r->game_object;
                if (!go || r->is_destroyed() || go->is_destroyed() || r->persistent_asset || go->persistent_asset ||
                    !go->active_in_hierarchy()) {
                    remove_locked(r);
                    continue;
                }
                const int target = go->layer & 31;
                if (target != layer) {
                    remove_locked(r);
                    auto& dst = by_layer[target];
                    r->active_slot = int32_t(dst.size());
                    r->active_layer = int8_t(target);
                    dst.push_back(r);
                    non_empty_mask.store(non_empty_mask.load(std::memory_order_relaxed) | (1u << target),
                                         std::memory_order_release);
                    continue;
                }
                i++;
            }
        }
        synced_layer_gen.store(lg, std::memory_order_release);
    }

    bool empty() const { return non_empty_mask.load(std::memory_order_acquire) == 0; }

    bool empty_in_mask(uint32_t mask) const {
        const uint32_t m = non_empty_mask.load(std::memory_order_acquire);
        if (m == 0) return true;
        return synced_layer_gen.load(std::memory_order_acquire) == layer_generation() && (m & mask) == 0;
    }

    void collect_in_mask(uint32_t mask, std::vector<Renderer*>& out) {
        out.clear();
        if (empty_in_mask(mask)) return;
        std::lock_guard<std::mutex> lock(mutex);
        sync_layers_locked();
        uint32_t m = mask & non_empty_mask.load(std::memory_order_relaxed);
        while (m) {
            const int layer = __builtin_ctz(m);
            m &= m - 1;
            const auto& bucket = by_layer[layer];
            out.insert(out.end(), bucket.begin(), bucket.end());
        }
    }
};

ActiveRendererTable g_active_sprites;
ActiveRendererTable g_active_meshes;
ActiveRendererTable g_active_shapes;
ActiveRendererTable g_active_lines;
ActiveRendererTable g_active_trails;
ActiveRendererTable g_active_masks;
ActiveRendererTable g_active_tilemaps;

ActiveRendererTable* active_table_for(ClassID id) {
    switch (id) {
        case ClassID::SpriteRenderer:      return &g_active_sprites;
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
        std::lock_guard<std::mutex> lock(tbl->mutex);
        tbl->remove_locked(r);
    }
}

void on_game_object_activity_changed(GameObject* go) {
    if (!go || !go->has_activity_observer(GameObject::kObserverSpriteRenderer | GameObject::kObserverSceneRenderer))
        return;
    for (Component* c : go->components) {
        if (!c) continue;
        if (ActiveRendererTable* tbl = active_table_for(c->class_id)) {
            std::lock_guard<std::mutex> lock(tbl->mutex);
            tbl->sync_locked(static_cast<Renderer*>(c));
        }
    }
}

void on_component_attached_or_unlinked(Component* c) {
    if (!c) return;
    if (ActiveRendererTable* tbl = active_table_for(c->class_id)) {
        std::lock_guard<std::mutex> lock(tbl->mutex);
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

CachedLayerList g_cache_meshes;
ClassCache<Object> g_cache_canvases(ClassID::Canvas);
ClassCache<Object> g_cache_tilemaps(ClassID::TilemapRenderer);
CachedLayerList g_cache_shapes;
CachedLayerList g_cache_lines;
CachedLayerList g_cache_trails;
CachedLayerList g_cache_masks;

}  // namespace

void Renderer::compute_world_bounds(Vector3& center, Vector3& extents) const {
    Vector3 lc, le;
    compute_local_bounds(lc, le);
    Transform* t = game_object ? game_object->transform() : nullptr;
    if (!t) {
        center = lc;
        extents = le;
        return;
    }
    transform_aabb(transform_local_to_world(t), lc, le, center, extents);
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

void MeshRenderer::compute_local_bounds(Vector3& center, Vector3& extents) const {
    if (get_custom_bounds(center, extents)) return;
    if (game_object) {
        for (Component* c : game_object->components) {
            if (c && !c->is_destroyed() && c->class_id == ClassID::MeshFilter) {
                if (Mesh* m = static_cast<MeshFilter*>(c)->active_mesh()) {
                    center = m->center;
                    extents = m->extents;
                    return;
                }
            }
        }
    }
    center = extents = {0, 0, 0};
}

void SpriteMask::compute_local_bounds(Vector3& center, Vector3& extents) const {
    if (sprite && !sprite->is_destroyed()) {
        center = sprite->bounds_center;
        extents = sprite->bounds_extents;
    } else {
        center = extents = {0, 0, 0};
    }
}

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
// Before a camera draws its scene, the SpriteMasks it sees write their shapes (alpha above the mask's cutoff) into
// the stencil's top four bits, one bit per sorting range (sprite.h). A renderer with a mask interaction then tests
// the bits of its ranges: VisibleInsideMask draws where one is set, VisibleOutsideMask where none is. Only a camera
// that draws a mask-interacting renderer and sees a mask does any of this.
std::vector<SpriteMaskRange> g_mask_ranges;  // this camera's, while it draws

int64_t sorting_key(int32_t layer_id, int32_t order) {
    return (int64_t(assets::sorting_layer_order(uint32_t(layer_id))) << 32) + int64_t(order);
}

// The nearest SortingGroup at or above `go` (instance id), 0 for none. SortingGroup isn't modeled: its serialized
// components are placeholders that remember class 210.
int32_t sorting_group_of(const GameObject* go) {
    for (Transform* t = go ? go->transform() : nullptr; t; t = t->parent) {
        if (!t->game_object) continue;
        for (Component* c : t->game_object->components)
            if (c && c->class_id == ClassID::Placeholder && static_cast<Placeholder*>(c)->serialized_class_id == 210 &&
                !c->is_destroyed())
                return c->instance_id;
    }
    return 0;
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

void draw_sprite_mask(const SpriteMask* sm, const Sprite* sp, const Matrix4& world, uint8_t bit) {
    if (sp->positions.empty() || sp->indices.empty()) return;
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
    write.stencil.ref = bit;
    write.stencil.read_mask = 0xff;
    write.stencil.write_mask = bit;
    write.stencil.front = {8, 2, 0, 0};  // Always; Replace on pass
    write.stencil.back = write.stencil.front;
    write.color_off = true;
    Material* mat = sm->active_material(0);
    gfx::Buffer* vb = nullptr;
    gfx::Buffer* ib = nullptr;
    uint32_t vb_off = 0, ib_off = 0;
    if (sp->ensure_gpu_geometry(vb, vb_off, ib, ib_off)) {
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
        if (mat && !mat->is_destroyed() && submit_cached(mat)) return;
        if (Material* fallback = default_sprite_material(); fallback && fallback != mat) submit_cached(fallback);
        return;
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
    // The mask's own material (Sprites/Mask: clip(alpha - _Cutoff)); where it doesn't draw (missing, or no
    // program for this device), the default sprite material, which masks the sprite's whole mesh.
    if (mat && !mat->is_destroyed() && submit_with(draw, mat, write)) return;
    if (Material* fallback = default_sprite_material(); fallback && fallback != mat) submit_with(draw, fallback, write);
}

// Clears SpriteMask's stencil bits over the whole target, leaving the others: a camera that doesn't clear its
// stencil keeps what earlier draws wrote there, and last frame's masks.
void clear_sprite_mask_bits(Camera* cam) {
    Material* mat = default_sprite_material();
    if (!mat) return;
    // The camera's view volume at its middle depth, in world space: four corners of the NDC square at z = 0.
    const Matrix4 inv = (camera_projection(cam) * camera_world_to_camera(cam)).inverse();
    static Vector3 corners[4];
    static const float ndc[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
    for (int i = 0; i < 4; i++) {
        float v[4];
        for (int r = 0; r < 4; r++) v[r] = inv.at(r, 0) * ndc[i][0] + inv.at(r, 1) * ndc[i][1] + inv.at(r, 3);
        const float w = v[3] != 0 ? v[3] : 1;
        corners[i] = {v[0] / w, v[1] / w, v[2] / w};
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
    StencilOverride clear;
    clear.stencil.enabled = true;
    clear.stencil.ref = 0;
    clear.stencil.read_mask = 0xff;
    clear.stencil.write_mask = kSpriteMaskBits;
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
    submit_with(draw, mat, clear);
}

// Persistent transform world-matrix cache across frames and cameras.
// Validates local TRS + parent world_ver at most once per frame/pass (`pass_stamp`), avoiding matrix
// math for static transforms while staying exact even when Transform fields are mutated directly.
// Uses dense direct-indexed storage (via Transform::render_world_slot on the shared cache) with
// hot/cold split so culled static sprites never pull 64B Matrix4 values into cache, and shares
// validated entries across cameras within the same render_frame() when no Transform changed.
struct TransformWorldCache {
    static constexpr uint32_t kInvalid = ~uint32_t(0);
    struct HotEntry {
        // The transform's version when its world matrix was last made (Transform::transform_version: every local
        // pose write bumps it), checked when a new pass validates the entry.
        uint64_t tver = 0;
        const Transform* key = nullptr;
        const Transform* parent = nullptr;
        uint32_t creation = 0;
        uint32_t checked_stamp = 0;
        uint32_t world_ver = 0;
        uint32_t parent_ver = 0;
        uint32_t parent_slot = kInvalid;
    };
    static_assert(sizeof(void*) != 4 || sizeof(HotEntry) <= 40, "HotEntry: one 32-byte line and a word on ARMv7");
    std::vector<HotEntry> hot;
    std::vector<Matrix4> worlds;      // cold: parallel to `hot`, untouched on static culled hits
    std::vector<uint32_t> free_slots; // recycled in-place by sweep_stale() so live indices never move
    std::unordered_map<const Transform*, uint32_t> fallback_slots;  // only used by nested non-shared cache
    bool use_inline_slots = false;
    uint32_t pass_stamp = 1;
    uint32_t next_world_ver = 1;
    uint32_t tcache_epoch = 1;
    int64_t last_frame_stamp = 0;
    uint64_t last_transform_gen = 0;

    explicit TransformWorldCache(bool inline_slots = false) : use_inline_slots(inline_slots) {}

    void reset_all() {
        hot.clear();
        worlds.clear();
        free_slots.clear();
        fallback_slots.clear();
        last_frame_stamp = 0;
        last_transform_gen = 0;
        if (++pass_stamp == 0) pass_stamp = 1;
        if (++tcache_epoch == 0) tcache_epoch = 1;
    }

    void sweep_stale() {
        const uint32_t n = uint32_t(hot.size());
        for (uint32_t i = 0; i < n; ++i) {
            HotEntry& e = hot[i];
            if (e.key && (pass_stamp - e.checked_stamp > 256u)) {
                if (!use_inline_slots) fallback_slots.erase(e.key);
                e.key = nullptr;
                e.parent = nullptr;
                e.creation = 0;
                e.world_ver = 0;
                e.checked_stamp = 0;
                e.parent_slot = kInvalid;
                free_slots.push_back(i);
            }
        }
    }

    void begin_pass(bool persistent, int64_t frame_stamp) {
        if (!persistent) {
            reset_all();
            return;
        }
        const uint64_t tgen = transform_change_generation();
        if (frame_stamp > 0 && frame_stamp == last_frame_stamp && tgen == last_transform_gen) {
            return;  // same render_frame() and no Transform changed between cameras: keep pass_stamp
        }
        last_frame_stamp = frame_stamp;
        last_transform_gen = tgen;
        if (++pass_stamp == 0) {
            reset_all();
            return;
        }
        if (hot.size() > 4096u && (pass_stamp & 255u) == 0u) sweep_stale();
    }

    uint32_t lookup_slot(const Transform* t) const {
        if (use_inline_slots) {
            const uint32_t s = t->render_world_slot;
            if (s < hot.size() && hot[s].key == t && hot[s].creation == t->creation) return s;
            return kInvalid;
        }
        auto it = fallback_slots.find(t);
        if (it != fallback_slots.end()) {
            const uint32_t s = it->second;
            if (s < hot.size() && hot[s].key == t && hot[s].creation == t->creation) return s;
        }
        return kInvalid;
    }

    uint32_t alloc_slot(const Transform* t) {
        uint32_t idx;
        if (!free_slots.empty()) {
            idx = free_slots.back();
            free_slots.pop_back();
            hot[idx] = HotEntry{};
        } else {
            idx = uint32_t(hot.size());
            hot.emplace_back();
            worlds.emplace_back();
        }
        HotEntry& e = hot[idx];
        e.key = t;
        e.creation = t->creation;
        if (use_inline_slots) t->render_world_slot = idx;
        else fallback_slots[t] = idx;
        return idx;
    }

    uint32_t bump_ver() {
        uint32_t v = ++next_world_ver;
        if (v == 0) v = ++next_world_ver;
        return v;
    }

    uint32_t update_slot(uint32_t idx, const Transform* t, uint32_t parent_idx) {
        HotEntry& e = hot[idx];
        const Transform* p = t->parent;
        const uint32_t pver = (parent_idx != kInvalid) ? hot[parent_idx].world_ver : 0u;
        const bool is_rt = (t->class_id == ClassID::RectTransform);
        // Unchanged: the same parent, whose world matrix is the same, and no write of the local pose since (a
        // RectTransform's matrix also follows its layout, so it is always made again).
        if (!is_rt && e.world_ver != 0u && e.parent == p && (!p || e.parent_ver == pver) &&
            e.tver == t->transform_version) {
            e.parent_slot = parent_idx;
            e.checked_stamp = pass_stamp;
            return idx;
        }
        const Matrix4 new_world =
            (parent_idx != kInvalid) ? compose_transform_local(worlds[parent_idx], t) : transform_local_matrix(t);
        const bool same_mat =
            (e.world_ver != 0u && std::memcmp(worlds[idx].m, new_world.m, sizeof(new_world.m)) == 0);
        e.parent = p;
        e.parent_ver = pver;
        e.parent_slot = parent_idx;
        e.tver = t->transform_version;
        if (!same_mat) {
            worlds[idx] = new_world;
            e.world_ver = bump_ver();
        }
        e.checked_stamp = pass_stamp;
        return idx;
    }

    uint32_t resolve_idx_walk(const Transform* t, uint32_t hit, const Transform* p, uint32_t ps) {
        // General path: walk ancestors up to root or first ancestor already validated in this pass.
        // Record each ancestor's slot during the walk so the bottom-up update avoids a second lookup_slot().
        struct ChainNode {
            const Transform* t;
            uint32_t slot;
        };
        ChainNode small[64];
        std::vector<ChainNode> big;
        ChainNode* chain = small;
        size_t n = 0;
        small[n++] = {t, hit};
        small[n++] = {p, ps};
        uint32_t base_idx = kInvalid;
        uint32_t prev_slot = ps;
        for (const Transform* cur = p->parent; cur; cur = cur->parent) {
            uint32_t ci = kInvalid;
            if (prev_slot != kInvalid) {
                const uint32_t ps_cached = hot[prev_slot].parent_slot;
                if (ps_cached < hot.size() && hot[ps_cached].key == cur && hot[ps_cached].creation == cur->creation) {
                    ci = ps_cached;
                }
            }
            if (ci == kInvalid) ci = lookup_slot(cur);
            if (ci != kInvalid && hot[ci].checked_stamp == pass_stamp) {
                base_idx = ci;
                break;
            }
            if (n == 64) {
                big.assign(small, small + 64);
                big.push_back({cur, ci});
                chain = big.data();
                n = big.size();
            } else if (!big.empty()) {
                big.push_back({cur, ci});
                chain = big.data();
                n = big.size();
            } else {
                small[n++] = {cur, ci};
            }
            prev_slot = ci;
        }
        uint32_t parent_idx = base_idx;
        for (size_t i = n; i-- > 0;) {
            uint32_t ni = chain[i].slot;
            if (ni == kInvalid) ni = alloc_slot(chain[i].t);
            parent_idx = update_slot(ni, chain[i].t, parent_idx);
        }
        return parent_idx;
    }

    uint32_t resolve_idx_slow(const Transform* t, uint32_t hit) {
        // Fast path 2: root transform (no parent chain).
        const Transform* p = t->parent;
        if (!p) {
            if (hit == kInvalid) hit = alloc_slot(t);
            return update_slot(hit, t, kInvalid);
        }
        // Fast path 3a: cached parent slot already validated in this pass (avoids chasing Transform* p).
        if (hit != kInvalid) {
            const uint32_t ps_cached = hot[hit].parent_slot;
            if (ps_cached < hot.size() && hot[ps_cached].key == p && hot[ps_cached].creation == p->creation &&
                hot[ps_cached].checked_stamp == pass_stamp) {
                return update_slot(hit, t, ps_cached);
            }
        }
        // Fast path 3b: parent validated in this pass via its own slot.
        const uint32_t ps = lookup_slot(p);
        if (ps != kInvalid && hot[ps].checked_stamp == pass_stamp) {
            if (hit == kInvalid) hit = alloc_slot(t);
            return update_slot(hit, t, ps);
        }
        return resolve_idx_walk(t, hit, p, ps);
    }

    uint32_t resolve_idx(const Transform* t) {
        // Fast path 1: already validated in this camera pass (or earlier camera in same frame).
        const uint32_t hit = lookup_slot(t);
        if (hit != kInvalid && hot[hit].checked_stamp == pass_stamp) return hit;
        return resolve_idx_slow(t, hit);
    }

    // Starts loading the hot entry of `t` (inline slots only), for loops that know their next transforms early.
    void prefetch_entry(const Transform* t) const {
        if (!use_inline_slots) return;
        const uint32_t s = t->render_world_slot;
        if (s < hot.size()) {
            __builtin_prefetch(&hot[s], 0, 0);
            __builtin_prefetch(reinterpret_cast<const char*>(&hot[s]) + 32, 0, 0);
        }
    }

    // The slot of `t` (created as `creation`), taken as validated this pass without checking it: for a caller that
    // knows `t`'s world matrix hasn't changed since the slot last held it (core/object.h, the transform rounds).
    // kInvalid when the slot isn't `t`'s any more.
    uint32_t adopt_unchanged(const Transform* t, uint32_t creation) {
        const uint32_t s = t->render_world_slot;
        if (!use_inline_slots || s >= hot.size()) return kInvalid;
        HotEntry& e = hot[s];
        if (e.key != t || e.creation != creation || e.world_ver == 0u) return kInvalid;
        e.checked_stamp = pass_stamp;
        return s;
    }

    const Matrix4& world_at(uint32_t idx) const { return worlds[idx]; }
    uint32_t world_ver_at(uint32_t idx) const { return hot[idx].world_ver; }

    Matrix4 world_of(const Transform* t) {
        if (!t) return Matrix4::identity();
        return worlds[resolve_idx(t)];
    }
};

// The masks `cam` sees, into the stencil; g_mask_ranges says which bit each range got.
void draw_sprite_masks(Camera* cam, TransformWorldCache& tcache) {
    g_mask_ranges.clear();
    const bool use_fast = cull_cache_enabled();
    if (use_fast) {
        if (g_active_masks.empty_in_mask(cam->culling_mask)) return;
    } else {
        g_cache_masks.refresh(ClassID::SpriteMask);
        if (g_cache_masks.empty()) return;
    }
    struct Seen {
        const SpriteMask* mask;
        const Sprite* sprite;
        Matrix4 world;
    };
    const bool ortho_cull = cam->orthographic && cam->game_object && cam->game_object->transform();
    Vector3 cam_pos{0, 0, 0};
    float hh = 0.0f, hw = 0.0f;
    if (ortho_cull) {
        cam_pos = cam->game_object->transform()->position();
        hh = cam->orthographic_size;
        hw = hh * camera_aspect(cam);
    }
    std::vector<Seen> seen;
    auto visit_mask = [&](Component* comp) {
        auto* sm = static_cast<SpriteMask*>(comp);
        if (!sm || sm->is_destroyed() || !sm->enabled || sm->force_rendering_off) return;
        if (!sm->game_object || sm->game_object->is_destroyed() || sm->game_object->persistent_asset) return;
        if (!player::active_in_hierarchy(sm->game_object)) return;
        const Sprite* sp = mask_sprite(sm);
        if (!sp || sp->positions.empty() || sp->indices.empty()) return;
        Transform* t = sm->game_object->transform();
        if (!t) return;
        const Matrix4 world = tcache.world_of(t);
        if (ortho_cull) {
            Vector3 lc, le, wc, we;
            sm->compute_local_bounds(lc, le);
            transform_aabb(world, lc, le, wc, we);
            if (std::fabs(wc.x - cam_pos.x) > hw + we.x || std::fabs(wc.y - cam_pos.y) > hh + we.y) return;
        }
        seen.push_back({sm, sp, world});
    };
    if (use_fast) {
        static std::vector<Renderer*> active_masks;
        g_active_masks.collect_in_mask(cam->culling_mask, active_masks);
        for (Renderer* r : active_masks) visit_mask(r);
    } else {
        g_cache_masks.for_each_in_mask(cam->culling_mask, visit_mask);
    }
    if (seen.empty()) return;
    // A camera that cleared its stencil starts at zero; one that didn't (Don't Clear) gets SpriteMask's bits cleared.
    if (cam->clear_flags == 4) clear_sprite_mask_bits(cam);
    bool dropped = false;
    for (const Seen& m : seen) {
        int64_t back = INT64_MIN, front = INT64_MAX;
        if (m.mask->is_custom_range_active) {
            back = sorting_key(m.mask->back_sorting_layer_id, m.mask->back_sorting_order);
            front = sorting_key(m.mask->front_sorting_layer_id, m.mask->front_sorting_order);
        }
        const uint8_t bit = sprite_mask_range_bit(g_mask_ranges, back, front, sorting_group_of(m.mask->game_object),
                                                  m.mask->game_object->instance_id);
        if (!bit) {
            dropped = true;
            continue;
        }
        draw_sprite_mask(m.mask, m.sprite, m.world, bit);
    }
    if (dropped) {
        RWARN_ONCE("render", "more than four SpriteMask sorting ranges on one camera: the masks of the others aren't drawn");
    }
}

inline bool stencil_state_equal(const gfx::StencilState& a, const gfx::StencilState& b) {
    if (a.enabled != b.enabled) return false;
    if (!a.enabled) return true;
    return a.ref == b.ref && a.read_mask == b.read_mask && a.write_mask == b.write_mask &&
           a.front.comp == b.front.comp && a.front.pass == b.front.pass && a.front.fail == b.front.fail &&
           a.front.zfail == b.front.zfail && a.back.comp == b.back.comp && a.back.pass == b.back.pass &&
           a.back.fail == b.back.fail && a.back.zfail == b.back.zfail;
}

bool mask_test(const Renderer* r, StencilOverride& out) {
    if (r->mask_interaction != 1 && r->mask_interaction != 2) {
        out.stencil = gfx::StencilState{};
        return true;
    }
    if (g_mask_ranges.empty()) {
        out.stencil = gfx::StencilState{};
        return r->mask_interaction == 2;
    }
    return sprite_mask_stencil(r->mask_interaction, sorting_key(r->sorting_layer_id, r->sorting_order),
                               sorting_group_of(r->game_object), g_mask_ranges, &out.stencil,
                               r->game_object ? r->game_object->instance_id : 0);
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

void draw_sprite_renderer(const SpriteRenderer* sr, const Matrix4& world, Material* resolved_mat = nullptr,
                          const StencilOverride* pretested_stencil = nullptr) {
    if (!sr || sr->is_destroyed() || !sr->enabled || sr->force_rendering_off) return;
    if (!sr->sprite || sr->sprite->is_destroyed() || !sr->game_object) return;

    Material* mat = resolved_mat ? resolved_mat : sr->active_material_0();
    if (!mat) mat = default_sprite_material();
    if (!mat || mat->is_destroyed() || !mat->shader || mat->shader->is_destroyed() || !mat->shader->data) return;

    // Early mask visibility check before any sliced/tiled mesh build, flip copy, or transient buffer upload.
    StencilOverride local_stencil;
    const StencilOverride* active_stencil = nullptr;
    if (pretested_stencil) {
        if (pretested_stencil->stencil.enabled) active_stencil = pretested_stencil;
    } else if (sr->mask_interaction == 1 || sr->mask_interaction == 2) {
        if (!mask_test(sr, local_stencil)) return;
        if (local_stencil.stencil.enabled) active_stencil = &local_stencil;
    }

    const Sprite* sp = sr->sprite;
    static std::vector<Vector3> scratch_pos;
    static std::vector<Vector2> scratch_uv;
    static std::vector<uint16_t> scratch_idx;

    const Vector3* src_pos = nullptr;
    const Vector2* src_uv = nullptr;
    const uint16_t* src_idx = nullptr;
    size_t vcount = 0;
    size_t icount = 0;

    if (sr->draw_mode == 2) {
        build_tiled_mesh(sp, sr->size, sr->tile_mode == 1, sr->adaptive_mode_threshold, scratch_pos, scratch_uv,
                         scratch_idx);
        src_pos = scratch_pos.data();
        src_uv = scratch_uv.data();
        src_idx = scratch_idx.data();
        vcount = scratch_pos.size();
        icount = scratch_idx.size();
    } else if (sr->draw_mode != 0) {
        build_sliced_mesh(sp, sr->size, scratch_pos, scratch_uv, scratch_idx);
        src_pos = scratch_pos.data();
        src_uv = scratch_uv.data();
        src_idx = scratch_idx.data();
        vcount = scratch_pos.size();
        icount = scratch_idx.size();
    } else {
        if (sp->positions.empty() || sp->indices.empty()) return;
        src_pos = sp->positions.data();
        src_uv = sp->uvs.data();
        src_idx = sp->indices.data();
        vcount = sp->positions.size();
        icount = sp->indices.size();
    }
    if (vcount == 0 || icount == 0) return;

    // Apply flipX / flipY on CPU so both Sprites/Default and custom shaders honor flip consistently.
    const bool fx = sr->flip_x;
    const bool fy = sr->flip_y;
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

    auto emit_draw = [&](const gfx::DrawCall& call) {
        if (active_stencil) set_stencil_override(active_stencil);
        if (use_plain) {
            submit_plain_sprite_draw(mat, main_tex, world, call);
        } else {
            submit_sprite_draw_with_overrides(mat, main_tex, alpha_tex, sec_ptr, sec_count, has_pb ? pb : nullptr,
                                              world, call);
        }
        if (active_stencil) set_stencil_override(nullptr);
    };

    // Fast path for static unflipped sprites (draw_mode == 0, !flipX && !flipY): bind cached
    // geometry_pool VB (interleaved pos+uv) + IB directly. White-tinted sprites do zero transient
    // ring writes; tinted sprites bind a single stride-0 constant Color from the frame's vertex ring.
    if (sr->draw_mode == 0 && !fx && !fy) {
        gfx::Buffer* vb = nullptr;
        gfx::Buffer* ib = nullptr;
        uint32_t vb_off = 0, ib_off = 0;
        if (sp->ensure_gpu_geometry(vb, vb_off, ib, ib_off)) {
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
            call.index_count = uint32_t(icount);
            call.topology = gfx::Topology::Triangles;
            if (white_tint) {
                call.stream_count = 1;
                call.attribs = kWhiteAttribs;
                call.attrib_count = 2;
                emit_draw(call);
                return;
            }
            gfx::Buffer* col_buf = nullptr;
            uint32_t col_off = 0;
            if (upload_transient_constant_color(sr->color, col_buf, col_off)) {
                call.streams[1] = {col_buf, 0, col_off};
                call.stream_count = 2;
                call.attribs = kTintedAttribs;
                call.attrib_count = 3;
                emit_draw(call);
                return;
            }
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
        for (size_t k = 0; k < vcount; ++k) {
            vdst[k].pos = src_pos[k];
            vdst[k].uv = src_uv[k];
            vdst[k].col = sr->color;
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
        emit_draw(call);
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
        const char* e = std::getenv("RADICAL_SPRITE_BATCH_EXTENDED");
        on = !(e && std::strcmp(e, "0") == 0);
        if (!on) RLOG("render", "extended sprite batching off (RADICAL_SPRITE_BATCH_EXTENDED=0)");
    }
    return on != 0;
}

void set_sprite_static_batch_for_test(int mode) { g_sprite_static_batch_override = mode; }

bool sprite_static_batch_enabled() {
    if (g_sprite_static_batch_override >= 0) return g_sprite_static_batch_override != 0;
    static int on = -1;
    if (on < 0) {
        const char* e = std::getenv("RADICAL_SPRITE_STATIC_BATCH");
        on = !(e && std::strcmp(e, "0") == 0);
        if (!on) RLOG("render", "static sprite batch cache off (RADICAL_SPRITE_STATIC_BATCH=0)");
    }
    return on != 0;
}

// RADICAL_SPRITE_WORLD_SKIP=0 turns off the cull's skip of the transform cache for sprites whose transform hasn't
// moved (render_camera_scene_components), for A/B runs.
static int g_sprite_world_skip_override = -1;

void set_sprite_world_skip_for_test(int mode) { g_sprite_world_skip_override = mode; }

bool sprite_world_skip_enabled() {
    if (g_sprite_world_skip_override >= 0) return g_sprite_world_skip_override != 0;
    static int on = -1;
    if (on < 0) {
        const char* e = std::getenv("RADICAL_SPRITE_WORLD_SKIP");
        on = !(e && std::strcmp(e, "0") == 0);
        if (!on) RLOG("render", "sprite cull transform skip off (RADICAL_SPRITE_WORLD_SKIP=0)");
    }
    return on != 0;
}

namespace {

SpriteBatchKey sprite_batch_key_impl(const SpriteRenderer* sr, const Matrix4& world, bool allow_high_vertex,
                                     Material* resolved_mat = nullptr, bool allow_masked = false) {
    SpriteBatchKey k;
    if (!sr || sr->is_destroyed() || !sr->enabled || sr->force_rendering_off) return k;
    if (!allow_masked && (sr->mask_interaction == 1 || sr->mask_interaction == 2)) return k;
    const Sprite* sp = sr->sprite;
    if (!sp || sp->is_destroyed() || !sr->game_object || !sp->secondary_textures.empty()) return k;
    const bool high_vert = (sr->draw_mode == 0 && sp->positions.size() > kMaxSpriteBatchVertices);
    if (high_vert && !allow_high_vertex) return k;
    if (const PropertySheet* pb = sr->property_block_if_any(); pb && !pb->all().empty()) return k;
    // High-vertex static sprites require an exact axis-aligned matrix so CPU-baked positions are
    // bit-identical to single-draw GPU vertex transforms (no rotated FMA rounding drift on dense meshes).
    const bool ok_mat = (!high_vert && sprite_extended_batch_enabled()) ? is_cpu_affine_matrix(world)
                                                                        : is_cpu_exact_matrix(world);
    if (!ok_mat) return k;
    Material* mat = resolved_mat ? resolved_mat : sr->active_material_0();
    if (!mat) mat = default_sprite_material();
    if (!mat || mat->is_destroyed() || !mat->shader || mat->shader->is_destroyed() || !mat->shader->data) return k;
    k.mat = mat;
    k.main_tex = (sp->texture && !sp->texture->is_destroyed()) ? static_cast<Texture*>(sp->texture)
                                                              : static_cast<Texture*>(white_texture());
    k.alpha_tex = (sp->alpha_texture && !sp->alpha_texture->is_destroyed()) ? sp->alpha_texture : nullptr;
    k.ok = true;
    return k;
}

}  // namespace

// Helper for CPU-transform dynamic batching of consecutive plain SpriteRenderers sharing
// material, textures, and stencil state, whose shader passes satisfy canonical_object_transform
// (optionally with a leading UnityFlipSprite _Flip multiply) and whose transforms are finite affine.
SpriteBatchKey sprite_batch_key(const SpriteRenderer* sr, const Matrix4& world) {
    return sprite_batch_key_impl(sr, world, false);
}

namespace {

inline bool sprite_positions_finite(const Sprite* sp) {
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
        if (sp->positions.empty() || sp->indices.empty()) return true;
        src_pos = sp->positions.data();
        src_uv = sp->uvs.data();
        src_idx = sp->indices.data();
        vcount = sp->positions.size();
        icount = sp->indices.size();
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
    out_col.insert(out_col.end(), vcount, sr->color);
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

inline bool color_bits_equal(const Color& a, const Color& b) {
    return std::memcmp(&a, &b, sizeof(Color)) == 0;
}

inline bool is_white_color(const Color& c) {
    return c.r == 1.0f && c.g == 1.0f && c.b == 1.0f && c.a == 1.0f;
}

inline bool float_bits_equal(float a, float b) {
    return std::memcmp(&a, &b, sizeof(float)) == 0;
}

enum class SpriteBatchVertexLayout : uint8_t { WhitePosUv, UniformColorPosUv, PerVertColor };

bool resolve_sprite_mesh(const SpriteRenderer* sr, std::vector<Vector3>& tmp_pos, std::vector<Vector2>& tmp_uv,
                         std::vector<uint16_t>& tmp_idx, const Vector3*& src_pos, const Vector2*& src_uv,
                         const uint16_t*& src_idx, size_t& vcount, size_t& icount, bool& finite_ok) {
    const Sprite* sp = sr->sprite;
    if (sr->draw_mode == 2) {
        build_tiled_mesh(sp, sr->size, sr->tile_mode == 1, sr->adaptive_mode_threshold, tmp_pos, tmp_uv, tmp_idx);
        src_pos = tmp_pos.data();
        src_uv = tmp_uv.data();
        src_idx = tmp_idx.data();
        vcount = tmp_pos.size();
        icount = tmp_idx.size();
        finite_ok = true;
        for (size_t k = 0; k < vcount; ++k) {
            if (!std::isfinite(src_pos[k].x) || !std::isfinite(src_pos[k].y) || !std::isfinite(src_pos[k].z)) {
                finite_ok = false;
                break;
            }
        }
    } else if (sr->draw_mode != 0) {
        build_sliced_mesh(sp, sr->size, tmp_pos, tmp_uv, tmp_idx);
        src_pos = tmp_pos.data();
        src_uv = tmp_uv.data();
        src_idx = tmp_idx.data();
        vcount = tmp_pos.size();
        icount = tmp_idx.size();
        finite_ok = true;
        for (size_t k = 0; k < vcount; ++k) {
            if (!std::isfinite(src_pos[k].x) || !std::isfinite(src_pos[k].y) || !std::isfinite(src_pos[k].z)) {
                finite_ok = false;
                break;
            }
        }
    } else {
        if (sp->positions.empty() || sp->indices.empty()) {
            vcount = 0;
            icount = 0;
            finite_ok = true;
            return true;
        }
        src_pos = sp->positions.data();
        src_uv = sp->uvs.data();
        src_idx = sp->indices.data();
        vcount = sp->positions.size();
        icount = sp->indices.size();
        finite_ok = sprite_positions_finite(sp);
    }
    return true;
}

template <typename VertT, typename WriteColorFn>
bool append_sprite_vertices_and_indices(const SpriteRenderer* sr, const Matrix4& world, const uint8_t order[3],
                                        size_t max_verts_per_sprite, std::vector<VertT>& out_verts,
                                        std::vector<uint16_t>& out_idx, WriteColorFn&& write_col) {
    static std::vector<Vector3> tmp_pos;
    static std::vector<Vector2> tmp_uv;
    static std::vector<uint16_t> tmp_idx;
    const Vector3* src_pos = nullptr;
    const Vector2* src_uv = nullptr;
    const uint16_t* src_idx = nullptr;
    size_t vcount = 0;
    size_t icount = 0;
    bool finite_ok = true;
    resolve_sprite_mesh(sr, tmp_pos, tmp_uv, tmp_idx, src_pos, src_uv, src_idx, vcount, icount, finite_ok);
    if (vcount == 0 || icount == 0) return true;
    if (vcount > max_verts_per_sprite) return false;
    if (out_verts.size() + vcount > 65535u) return false;
    if (!finite_ok) return false;

    const uint32_t base = uint32_t(out_verts.size());
    const bool fx = sr->flip_x, fy = sr->flip_y;
    out_verts.resize(base + vcount);
    VertT* dst = out_verts.data() + base;
    if (is_cpu_exact_matrix(world)) {
        const float sx = world.at(0, 0), sy = world.at(1, 1), sz = world.at(2, 2);
        const float tx = world.at(0, 3), ty = world.at(1, 3), tz = world.at(2, 3);
        const float esx = fx ? -sx : sx;
        const float esy = fy ? -sy : sy;
        for (size_t k = 0; k < vcount; ++k) {
            dst[k].pos = {src_pos[k].x * esx + tx, src_pos[k].y * esy + ty, src_pos[k].z * sz + tz};
            dst[k].uv = src_uv[k];
            write_col(dst[k], sr->color);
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
            write_col(dst[k], sr->color);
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

bool append_sprite_to_interleaved_batch(const SpriteRenderer* sr, const Matrix4& world, const uint8_t order[3],
                                        size_t max_verts_per_sprite, std::vector<SpriteBatchVert>& out_verts,
                                        std::vector<uint16_t>& out_idx) {
    return append_sprite_vertices_and_indices(sr, world, order, max_verts_per_sprite, out_verts, out_idx,
                                              [](SpriteBatchVert& v, const Color& c) { v.col = c; });
}

bool append_sprite_to_pos_uv_batch(const SpriteRenderer* sr, const Matrix4& world, const uint8_t order[3],
                                   size_t max_verts_per_sprite, std::vector<SpritePosUv>& out_verts,
                                   std::vector<uint16_t>& out_idx) {
    return append_sprite_vertices_and_indices(sr, world, order, max_verts_per_sprite, out_verts, out_idx,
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

    if (layout == SpriteBatchVertexLayout::WhitePosUv) {
        call.streams[0] = {vb, sizeof(SpritePosUv), vb_off};
        call.stream_count = 1;
        call.attribs = kWhiteAttribs;
        call.attrib_count = 2;
    } else if (layout == SpriteBatchVertexLayout::UniformColorPosUv) {
        gfx::Buffer* col_buf = nullptr;
        uint32_t col_off = 0;
        if (!upload_transient_constant_color(uniform_color, col_buf, col_off)) return false;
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
    static constexpr size_t kMaxEntries = 128;
    static constexpr size_t kHashSlots = 256;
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
        uint32_t sp_vcount = 0;
        uint32_t sp_icount = 0;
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
    uint32_t tcache_epoch = 0;
    size_t total_gpu_bytes = 0;
    int last_prune_frame = -1;
    std::vector<Entry> entries;
    uint16_t hash_table[kHashSlots];

    StaticSpriteBatchCache() { std::fill_n(hash_table, kHashSlots, kEmptySlot); }

    void rebuild_hash() {
        std::fill_n(hash_table, kHashSlots, kEmptySlot);
        for (uint16_t idx = 0; idx < uint16_t(entries.size()); ++idx) {
            size_t s = size_t(entries[idx].run_hash) & (kHashSlots - 1);
            while (hash_table[s] != kEmptySlot) s = (s + 1) & (kHashSlots - 1);
            hash_table[s] = idx;
        }
    }

    void insert_entry(Entry&& ne) {
        const uint16_t idx = uint16_t(entries.size());
        size_t s = size_t(ne.run_hash) & (kHashSlots - 1);
        while (hash_table[s] != kEmptySlot) s = (s + 1) & (kHashSlots - 1);
        hash_table[s] = idx;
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
        total_gpu_bytes = 0;
        dev = nullptr;
        tcache_epoch = 0;
        last_prune_frame = -1;
    }

    void sync_context(const gfx::Device* cur_dev, uint32_t cur_epoch, int cur_frame) {
        if (dev != cur_dev || tcache_epoch != cur_epoch) {
            clear();
            dev = cur_dev;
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

    void evict_matching_sprite(const Sprite* s) {
        if (!s || entries.empty()) return;
        bool removed = false;
        for (size_t i = 0; i < entries.size();) {
            bool hit = false;
            for (const Member& m : entries[i].members) {
                if (m.sp == s) {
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
        m.sp_vcount = uint32_t(sp->positions.size());
        m.sp_icount = uint32_t(sp->indices.size());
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
               a.sp_vcount == uint32_t(sp->positions.size()) && a.sp_icount == uint32_t(sp->indices.size()) &&
               a.world_ver == world_ver && a.draw_mode == sr->draw_mode && a.tile_mode == sr->tile_mode &&
               float_bits_equal(a.size.x, sr->size.x) && float_bits_equal(a.size.y, sr->size.y) &&
               float_bits_equal(a.adaptive_threshold, sr->adaptive_mode_threshold) &&
               color_bits_equal(a.color, sr->color) && a.flip_x == sr->flip_x && a.flip_y == sr->flip_y;
    }
};

StaticSpriteBatchCache g_static_sprite_batches;

}  // namespace

void clear_static_sprite_batches() { g_static_sprite_batches.clear(); }

namespace {

void draw_mesh_renderer(const MeshRenderer* mr, const Matrix4& world) {
    if (!mr || mr->is_destroyed() || !mr->enabled || mr->force_rendering_off || !mr->game_object) return;
    Mesh* mesh = nullptr;
    for (Component* c : mr->game_object->components) {
        if (c && !c->is_destroyed() && c->class_id == ClassID::MeshFilter) {
            mesh = static_cast<MeshFilter*>(c)->active_mesh();
            break;
        }
    }
    if (!mesh || mesh->submesh_count() <= 0) return;
    const PropertySheet* mpb = mr->property_block_if_any();
    for (int s = 0; s < mesh->submesh_count(); s++) {
        Material* mat = mr->active_material(size_t(s));
        if (!mat && mr->shared_material_count() > 0) mat = mr->active_material(0);
        if (!mat) continue;
        submit_mesh_draw(mesh, s, world, mat, mpb);
    }
}

bool sprite_shape_cache_enabled() {
    static const bool on = []() {
        const char* v = std::getenv("RADICAL_SHAPE_CACHE");
        if (!v || !*v) return true;
        return std::strcmp(v, "0") != 0 && std::strcmp(v, "off") != 0 && std::strcmp(v, "false") != 0;
    }();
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
    static std::vector<Color> scratch_col;
    static PropertySheet overrides;

    // Fast path for Prepare()-committed shapes: bind cached geometry_pool VB + IB directly with zero
    // per-frame index validation, vertex staging, or transient geometry copies.
    if (ss->prepared && sprite_shape_cache_enabled()) {
        StencilOverride masked_stencil;
        const bool masked = ss->mask_interaction == 1 || ss->mask_interaction == 2;
        if (masked && !mask_test(ss, masked_stencil)) return;
        gfx::Buffer* vb = nullptr;
        gfx::Buffer* ib = nullptr;
        uint32_t vb_off = 0, ib_off = 0;
        if (ss->ensure_gpu_geometry(vb, vb_off, ib, ib_off)) {
            if (ss->gpu_geo_.segments.empty()) return;
            const bool has_colors = ss->gpu_geo_.has_colors;
            const bool white_tint = !has_colors && ss->color.r == 1.0f && ss->color.g == 1.0f &&
                                    ss->color.b == 1.0f && ss->color.a == 1.0f;
            gfx::Buffer* col_buf = nullptr;
            uint32_t col_off = 0;
            bool color_ok = true;
            if (!has_colors && !white_tint) {
                color_ok = upload_transient_constant_color(ss->color, col_buf, col_off);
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
                    Material* mat = (fill || ss->shared_material_count() < 2) ? ss->active_material_0()
                                                                              : ss->active_material(1);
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
                    } else if (white_tint) {
                        call.streams[0] = {vb, sizeof(SpritePosUv), vb_off + seg.vb_byte_offset};
                        call.stream_count = 1;
                        call.attribs = kWhiteAttribs;
                        call.attrib_count = 2;
                    } else {
                        call.streams[0] = {vb, sizeof(SpritePosUv), vb_off + seg.vb_byte_offset};
                        call.streams[1] = {col_buf, 0, col_off};
                        call.stream_count = 2;
                        call.attribs = kTintedAttribs;
                        call.attrib_count = 3;
                    }
                    call.index_buffer = ib;
                    call.index32 = false;
                    call.first_index = ib_off / 2 + seg.first_index;
                    call.index_count = seg.index_count;
                    call.topology = gfx::Topology::Triangles;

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
        Material* mat = ss->active_material(fill || ss->shared_material_count() < 2 ? 0 : 1);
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
        with_mask_test(ss, [&] { submit_transient_draw(draw); });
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
    static LineGeometry geo;
    if (build_line_geometry(lr, cam_forward, geo)) draw_strip(lr, geo);
}

void draw_trail_renderer(TrailRenderer* tr, const Vector3& cam_forward) {
    static LineGeometry geo;
    if (build_trail_geometry(tr, cam_forward, geo)) draw_strip(tr, geo);
}

Material* strip_batch_material(const Renderer* r) {
    if (!r || r->property_block_if_any() != nullptr) return nullptr;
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
            vb_out = geometry::buffer(gfx::BufferKind::Vertex, gpu_geo_.vb.page);
            ib_out = geometry::buffer(gfx::BufferKind::Index, gpu_geo_.ib.page);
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

inline uint32_t float_order_key(float f) {
    if (f == 0.0f) f = 0.0f;  // canonicalize -0.0f == +0.0f so float == matches uint32 ==
    uint32_t u = 0;
    std::memcpy(&u, &f, sizeof(u));
    const uint32_t mask = (u & 0x80000000u) ? 0xffffffffu : 0x80000000u;
    return u ^ mask;
}

inline float order_key_to_float(uint32_t dk) {
    const uint32_t mask = (dk & 0x80000000u) ? 0x80000000u : 0xffffffffu;
    const uint32_t u = dk ^ mask;
    float f = 0.0f;
    std::memcpy(&f, &u, sizeof(f));
    return f;
}

inline bool pack_primary_sort_key(bool transparent, int32_t sl_order, int32_t sort_order, int32_t queue,
                                  uint64_t& out) {
    if (queue < -(1 << 21) || queue >= (1 << 21)) return false;
    const uint64_t q = uint64_t(int64_t(queue) + (1LL << 21));  // 22 bits
    if (!transparent) {
        out = q << 41;  // bit 63 = 0 (opaque < transparent), bits 62..41 = queue ASC
        return true;
    }
    if (sl_order < -32768 || sl_order > 32767 || sort_order < -32768 || sort_order > 32767) return false;
    const uint64_t sl = uint64_t(int64_t(sl_order) + 32768);    // 16 bits
    const uint64_t so = uint64_t(int64_t(sort_order) + 32768);  // 16 bits
    out = (uint64_t(1) << 63) | (sl << 47) | (so << 31) | (q << 9);
    return true;
}

struct SortKey {
    uint64_t key0 = 0;
    uint64_t key1 = 0;
    uint32_t idx = 0;
};

inline bool sort_key_less(const SortKey& a, const SortKey& b) {
    if (a.key0 != b.key0) return a.key0 < b.key0;
    if (a.key1 != b.key1) return a.key1 < b.key1;
    return a.idx < b.idx;
}

// Produces the sorted permutation `perm` of `keys` (0..n-1) without copying `keys` on steady-order frames.
void sort_keys_incremental(std::vector<SortKey>& keys, std::vector<uint32_t>& perm) {
    const size_t n = keys.size();
    if (n <= 1) {
        perm.resize(n);
        if (n == 1) perm[0] = 0;
        return;
    }
    if (perm.size() == n) {
        size_t inversions = 0;
        bool valid_perm = true;
        uint32_t prev_src = 0;
        for (size_t k = 0; k < n; k++) {
            const uint32_t src = perm[k];
            if (src >= n) {
                valid_perm = false;
                break;
            }
            if (k > 0 && sort_key_less(keys[src], keys[prev_src])) {
                if (++inversions > 8) {
                    valid_perm = false;
                    break;
                }
            }
            prev_src = src;
        }
        if (valid_perm) {
            if (inversions == 0) return;
            // Nearly sorted (<= 8 inversions): O(N) insertion sort on 4-byte indices preserves unique total order.
            for (size_t k = 1; k < n; k++) {
                const uint32_t cur = perm[k];
                const SortKey& cur_k = keys[cur];
                if (sort_key_less(cur_k, keys[perm[k - 1]])) {
                    size_t j = k;
                    while (j > 0 && sort_key_less(cur_k, keys[perm[j - 1]])) {
                        perm[j] = perm[j - 1];
                        j--;
                    }
                    perm[j] = cur;
                }
            }
            return;
        }
    }
    if (!std::is_sorted(keys.begin(), keys.end(), sort_key_less)) {
        std::sort(keys.begin(), keys.end(), sort_key_less);
    }
    perm.resize(n);
    for (size_t k = 0; k < n; k++) perm[k] = keys[k].idx;
}

template <class FullT, class Cmp>
void sort_full_incremental(std::vector<FullT>& full, std::vector<uint32_t>& perm, Cmp&& cmp) {
    const size_t n = full.size();
    if (n <= 1) {
        perm.resize(n);
        if (n == 1) perm[0] = 0;
        return;
    }
    if (perm.size() == n) {
        size_t inversions = 0;
        bool valid_perm = true;
        uint32_t prev_src = 0;
        for (size_t k = 0; k < n; k++) {
            const uint32_t src = perm[k];
            if (src >= n) {
                valid_perm = false;
                break;
            }
            if (k > 0 && cmp(full[src], full[prev_src])) {
                if (++inversions > 8) {
                    valid_perm = false;
                    break;
                }
            }
            prev_src = src;
        }
        if (valid_perm) {
            if (inversions == 0) return;
            for (size_t k = 1; k < n; k++) {
                const uint32_t cur = perm[k];
                const FullT& cur_v = full[cur];
                if (cmp(cur_v, full[perm[k - 1]])) {
                    size_t j = k;
                    while (j > 0 && cmp(cur_v, full[perm[j - 1]])) {
                        perm[j] = perm[j - 1];
                        j--;
                    }
                    perm[j] = cur;
                }
            }
            return;
        }
    }
    if (!std::is_sorted(full.begin(), full.end(), cmp)) {
        std::sort(full.begin(), full.end(), cmp);
    }
    perm.resize(n);
    for (size_t k = 0; k < n; k++) perm[k] = full[k].idx;
}

}  // namespace

namespace {
// RADICAL_CULL_PREFETCH=0 turns off the staged prefetching of the sprite cull and batching scans (for A/B runs).
bool scan_prefetch_enabled() {
    static int on = -1;
    if (on < 0) {
        const char* e = std::getenv("RADICAL_CULL_PREFETCH");
        on = !(e && std::strcmp(e, "0") == 0);
        if (!on) RLOG("render", "sprite scan prefetching off (RADICAL_CULL_PREFETCH=0)");
    }
    return on != 0;
}

}  // namespace

void render_camera_scene_components(Camera* cam, int64_t particle_bounds_stamp,
                                    const std::function<bool()>* after_cull) {
    // The caller's pre-draw work runs exactly once: after the cull below, or on the way out when there is nothing to
    // cull (it then draws nothing more here).
    struct AfterCull {
        const std::function<bool()>* fn;
        bool done = false;
        ~AfterCull() {
            if (!done && fn) (*fn)();
        }
    } after{after_cull};
    visibility_note_render();
    // A new round of transform changes: what moves from here on is stamped with it.
    const uint32_t world_round = begin_transform_change_round();
    if (!cam || cam->is_destroyed() || cam->culling_mask == 0) return;
    const uint32_t mask = cam->culling_mask;
    const bool use_fast = cull_cache_enabled();
    const auto& nonempty_particles = particles::nonempty_systems();
    bool have_canvases = false;
    bool have_tilemaps = false;
    if (use_fast) {
        have_canvases = has_active_canvases_in_mask(mask);
        have_tilemaps = !g_active_tilemaps.empty_in_mask(mask);
        // O(1) lock-free early-out when nothing active matches this camera's culling mask.
        if (g_active_sprites.empty_in_mask(mask) && g_active_meshes.empty_in_mask(mask) && !have_canvases &&
            nonempty_particles.empty() && !have_tilemaps && g_active_shapes.empty_in_mask(mask) &&
            g_active_lines.empty_in_mask(mask) && g_active_trails.empty_in_mask(mask))
            return;
    } else {
        g_cache_meshes.refresh(ClassID::MeshRenderer);
        const auto canvases_snap = g_cache_canvases.get();
        have_canvases = !canvases_snap->empty();
        const auto tilemaps_snap = g_cache_tilemaps.get();
        have_tilemaps = !tilemaps_snap->empty();
        g_cache_shapes.refresh(ClassID::SpriteShapeRenderer);
        g_cache_lines.refresh(ClassID::LineRenderer);
        g_cache_trails.refresh(ClassID::TrailRenderer);
        if (g_active_sprites.empty() && g_cache_meshes.empty() && !have_canvases && nonempty_particles.empty() &&
            !have_tilemaps && g_cache_shapes.empty() && g_cache_lines.empty() && g_cache_trails.empty())
            return;
    }

    struct Drawable {
        enum Kind : uint8_t { SpriteR, MeshR, CanvasC, ParticleR, TilemapR, ShapeR, LineR, TrailR } kind = SpriteR;
        Object* obj = nullptr;
        uint32_t world_idx = 0;  // index into `tcache.worlds` / `tcache.hot` for SpriteR / MeshR / ShapeR
        uint32_t sub = 0;        // TilemapR: the tile (Individual mode), or Tilemap::kNone for the whole renderer
    };

    struct FullSortItem {
        uint32_t idx = 0;
        int32_t sorting_layer_order = 0;
        int32_t sorting_order = 0;
        int32_t queue = 3000;
        float dist = 0.0f;
        uint32_t tie = 0;
        bool transparent = true;
    };

    // From the camera itself, not the GL state: the cull runs before the caller binds the camera's target and matrices.
    const Matrix4 view_mat = camera_world_to_camera(cam);
    const Matrix4 proj_mat = camera_projection(cam);
    const Matrix4 vp_mat = proj_mat * view_mat;
    const Frustum frustum = frustum_culling_enabled() ? Frustum::from_vp(vp_mat) : Frustum{};

    Vector3 cam_pos{0, 0, 0}, fwd{0, 0, 1};
    if (Transform* ct = cam->game_object ? cam->game_object->transform() : nullptr) {
        cam_pos = ct->position();
        fwd = rotate(ct->rotation(), Vector3{0, 0, 1});
    }
    const bool ortho_z_fwd = cam->orthographic && fwd.x == 0.0f && fwd.y == 0.0f && fwd.z == 1.0f;
    auto distance_of = [&](const Vector3& wp) -> float {
        if (ortho_z_fwd) return wp.z - cam_pos.z;
        Vector3 d{wp.x - cam_pos.x, wp.y - cam_pos.y, wp.z - cam_pos.z};
        return cam->orthographic ? (d.x * fwd.x + d.y * fwd.y + d.z * fwd.z)
                                 : std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
    };

    // Kept between calls (no allocation per camera once grown); a nested call gets its own.
    static profile::Counter* const c_cull_sort = profile::counter("render: cull_and_sort");
    std::optional<profile::Scope> sc_cull;
    if (profile::enabled()) sc_cull.emplace(c_cull_sort);
    static std::vector<Drawable> shared_raw_items;
    static std::vector<Drawable> shared_list;
    static std::vector<SortKey> shared_sort_keys;
    static std::vector<FullSortItem> shared_full_sort;
    static TransformWorldCache shared_tcache(true);
    static std::unordered_map<int32_t, std::vector<uint32_t>> shared_cam_perms;
    static bool shared_busy = false;
    std::vector<Drawable> own_raw_items;
    std::vector<Drawable> own_list;
    std::vector<SortKey> own_sort_keys;
    std::vector<FullSortItem> own_full_sort;
    std::vector<uint32_t> own_perm;
    TransformWorldCache own_tcache(false);
    const bool use_shared = !shared_busy;
    std::vector<Drawable>& raw_items = use_shared ? shared_raw_items : own_raw_items;
    std::vector<Drawable>& list = use_shared ? shared_list : own_list;
    std::vector<SortKey>& sort_keys = use_shared ? shared_sort_keys : own_sort_keys;
    std::vector<FullSortItem>& full_sort = use_shared ? shared_full_sort : own_full_sort;
    TransformWorldCache& tcache = use_shared ? shared_tcache : own_tcache;
    struct Release {
        bool active;
        ~Release() {
            if (active) shared_busy = false;
        }
    } release{use_shared};
    shared_busy = true;
    raw_items.clear();
    list.clear();
    sort_keys.clear();
    full_sort.clear();
    tcache.begin_pass(use_fast && use_shared, particle_bounds_stamp);
    const uint32_t sl_gen = assets::sorting_layers_generation();
    const uint64_t gy_epoch = graveyard_flush_epoch();
    const uint64_t sb_epoch = g_sprite_bounds_epoch.load(std::memory_order_relaxed);
    bool all_keys_packed = use_fast;

    uint32_t last_sl_id = 0;
    int32_t last_sl_order = assets::sorting_layer_order(0);
    auto sorting_layer_order_cached = [&](uint32_t id) -> int32_t {
        if (id == last_sl_id) return last_sl_order;
        last_sl_id = id;
        last_sl_order = assets::sorting_layer_order(id);
        return last_sl_order;
    };

    auto unpack_keys_to_full = [&]() {
        full_sort.clear();
        full_sort.reserve(sort_keys.size() + 1);
        for (const SortKey& sk : sort_keys) {
            FullSortItem f;
            f.idx = sk.idx;
            f.transparent = (sk.key0 >> 63) != 0;
            if (!f.transparent) {
                f.queue = int32_t(int64_t((sk.key0 >> 41) & 0x3fffffull) - (1LL << 21));
            } else {
                f.sorting_layer_order = int32_t(int64_t((sk.key0 >> 47) & 0xffffull) - 32768);
                f.sorting_order = int32_t(int64_t((sk.key0 >> 31) & 0xffffull) - 32768);
                f.queue = int32_t(int64_t((sk.key0 >> 9) & 0x3fffffull) - (1LL << 21));
            }
            uint32_t dk = uint32_t(sk.key1 >> 32);
            if (f.transparent) dk = ~dk;
            f.dist = order_key_to_float(dk);
            f.tie = uint32_t(sk.key1);
            full_sort.push_back(f);
        }
    };

    auto push_drawable = [&](Drawable::Kind kind, Object* obj, uint32_t world_idx, uint32_t sub, bool transparent,
                             int32_t sl_order, int32_t sort_order, int32_t queue, float dist, uint32_t tie) {
        if (kind != Drawable::CanvasC) note_culled_in(static_cast<Renderer*>(obj));
        if (std::isnan(dist)) dist = std::numeric_limits<float>::infinity();
        const uint32_t idx = uint32_t(raw_items.size());
        raw_items.push_back({kind, obj, world_idx, sub});
        if (all_keys_packed) {
            uint64_t k0 = 0;
            if (pack_primary_sort_key(transparent, sl_order, sort_order, queue, k0)) {
                const uint32_t dk = float_order_key(dist);
                const uint64_t k1 = (uint64_t(transparent ? ~dk : dk) << 32) | uint64_t(tie);
                sort_keys.push_back({k0, k1, idx});
                return;
            }
            all_keys_packed = false;
            unpack_keys_to_full();
        }
        full_sort.push_back({idx, sl_order, sort_order, queue, dist, tie, transparent});
    };

    static std::vector<Renderer*> scratch_renderers;
    std::vector<Renderer*> own_renderers;
    std::vector<Renderer*>& active_buf = use_shared ? scratch_renderers : own_renderers;

    g_active_sprites.collect_in_mask(mask, active_buf);
    const size_t n_sp = active_buf.size();
    const bool world_skip = use_fast && use_shared && sprite_world_skip_enabled();
    Renderer* const* sp_data = active_buf.data();
    // On consoles this loop is bound by memory latency: each sprite is several dependent cache misses (the renderer
    // and its cull cache, its transform, the transform's cache entry, its material). Prefetch in stages: a renderer's
    // lines kAheadObj sprites ahead; its transform and material, read from those lines, kAheadRef ahead; the
    // transform's cache entry, read from the transform, one ahead. Only addresses the loop goes on to touch are
    // loaded, and a transform is dereferenced only under the graveyard-epoch guard the loop itself uses.
    constexpr size_t kAheadObj = 8, kAheadRef = 4;
    const bool prefetch = use_fast && scan_prefetch_enabled();
    auto prefetch_renderer = [](const SpriteRenderer* r) {
        const char* b = reinterpret_cast<const char*>(r);
        const char* e = reinterpret_cast<const char*>(&r->cull_cache.flip_bits);
        for (const char* p = b; p <= e; p += 32) __builtin_prefetch(p, 0, 0);
    };
    if (prefetch)
        for (size_t k = 0; k < std::min(n_sp, kAheadObj); ++k)
            prefetch_renderer(static_cast<const SpriteRenderer*>(sp_data[k]));
    for (size_t si = 0; si < n_sp; ++si) {
        if (prefetch) {
            if (si + kAheadObj < n_sp) prefetch_renderer(static_cast<const SpriteRenderer*>(sp_data[si + kAheadObj]));
            if (si + kAheadRef < n_sp) {
                const auto* r = static_cast<const SpriteRenderer*>(sp_data[si + kAheadRef]);
                if (const Transform* pt = r->cull_cache.transform) {  // the address only: a prefetch never faults
                    __builtin_prefetch(pt, 0, 0);
                    __builtin_prefetch(reinterpret_cast<const char*>(pt) + 32, 0, 0);
                    __builtin_prefetch(reinterpret_cast<const char*>(pt) + 64, 0, 0);
                }
                if (const Material* pm = r->primary_shared_material_) {
                    __builtin_prefetch(pm, 0, 0);
                    __builtin_prefetch(&pm->render_queue, 0, 0);
                }
            }
            if (si + 1 < n_sp) {
                const auto* r = static_cast<const SpriteRenderer*>(sp_data[si + 1]);
                const Transform* pt = r->cull_cache.transform;
                if (pt && r->cull_cache.graveyard_epoch == gy_epoch) tcache.prefetch_entry(pt);
            }
        } else if (si + 2 < n_sp) {
            __builtin_prefetch(sp_data[si + 2], 0, 0);
        }
        auto* sr = static_cast<SpriteRenderer*>(sp_data[si]);
        if (!sr->enabled || sr->force_rendering_off) continue;
        const Sprite* sp = sr->sprite;
        if (!sp) continue;
        GameObject* go = sr->game_object;
        if (!go) continue;
        SpriteRenderer::CullCache& cc = sr->cull_cache;
        const bool fast_epoch = use_fast && cc.graveyard_epoch == gy_epoch;
        Transform* t = nullptr;
        if (fast_epoch && cc.transform && cc.transform->game_object == go) {
            // ActiveRendererTable keeps sr out when sr/go is destroyed, inactive, or persistent,
            // and Sprite::on_retire() clears sr->sprite; gy_epoch guards pointer reuse.
            t = const_cast<Transform*>(cc.transform);
        } else {
            if (sr->is_destroyed() || sr->persistent_asset || sp->is_destroyed() || !go->active_in_hierarchy() ||
                go->is_destroyed() || go->persistent_asset)
                continue;
            t = go->transform();
            if (!t) continue;
        }

        // A transform whose world hasn't moved since this sprite last checked it through the cache (neither it nor an
        // ancestor changed since that round) keeps its cache slot: taken as is, without the cache's validation of the
        // chain (its slots, versions and parents).
        uint32_t tslot = TransformWorldCache::kInvalid;
        if (world_skip && cc.world_round != 0 && cc.transform == t && !cc.chain_rect) {
            const uint32_t since = cc.world_round;
            bool moved = false;
            for (const Transform* a = t; a; a = a->parent)
                if (a->world_change_round >= since) {
                    moved = true;
                    break;
                }
            if (!moved) tslot = tcache.adopt_unchanged(t, cc.transform_creation);
        }
        if (tslot == TransformWorldCache::kInvalid) {
            tslot = tcache.resolve_idx(t);
            if (world_skip) {
                bool rect = false;
                for (const Transform* a = t; a && !rect; a = a->parent) rect = a->class_id == ClassID::RectTransform;
                cc.chain_rect = rect;
                cc.world_round = world_round;
            }
        }
        const uint32_t wver = tcache.world_ver_at(tslot);
        Vector3 wc, we, pivot_wp;
        bool has_extents = false;
        if (use_fast) {
            const uint8_t flip_bits = uint8_t((sr->flip_x ? 1u : 0u) | (sr->flip_y ? 2u : 0u));
            const bool sprite_unchanged =
                (cc.sprite == sp) &&
                ((fast_epoch && cc.sprite_bounds_epoch == sb_epoch) ||
                 (cc.sprite_creation == sp->creation && cc.sprite_bounds_ver == sp->bounds_ver));
            if (!sr->has_custom_bounds && cc.world_ver == wver && cc.transform == t &&
                (fast_epoch || cc.transform_creation == t->creation) && sprite_unchanged &&
                cc.draw_mode == sr->draw_mode && cc.flip_bits == flip_bits &&
                (sr->draw_mode == 0 || (cc.cached_size.x == sr->size.x && cc.cached_size.y == sr->size.y))) {
                wc = cc.wc;
                we = cc.we;
                pivot_wp = cc.pivot_wp;
                has_extents = cc.has_extents;
                // Validated this pass (the slow checks above when the graveyard moved, the sprite by its creation and
                // bounds version when the bounds epoch moved): stamp the epochs, so the next pass takes the fast path
                // again. Without this only a bounds recompute stamped them, and once anything was destroyed (most
                // frames of a fight) every sprite whose bounds held still re-ran the slow checks on every pass.
                // Written only when they moved: an unchanged sprite's cache line stays clean.
                if (cc.graveyard_epoch != gy_epoch) cc.graveyard_epoch = gy_epoch;
                if (cc.sprite_bounds_epoch != sb_epoch) cc.sprite_bounds_epoch = sb_epoch;
            } else {
                if (sp->is_destroyed()) continue;
                Vector3 lc, le;
                if (sr->has_custom_bounds) {
                    sr->get_custom_bounds(lc, le);
                } else if (sr->draw_mode == 0) {
                    lc = sp->bounds_center;
                    le = sp->bounds_extents;
                    if (sr->flip_x) lc.x = -lc.x;
                    if (sr->flip_y) lc.y = -lc.y;
                } else {
                    const float w = std::max(0.0f, sr->size.x);
                    const float h = std::max(0.0f, sr->size.y);
                    lc = {(0.5f - sp->pivot_norm.x) * w, (0.5f - sp->pivot_norm.y) * h, 0.0f};
                    le = {w * 0.5f, h * 0.5f, 0.1f};
                    if (sr->flip_x) lc.x = -lc.x;
                    if (sr->flip_y) lc.y = -lc.y;
                }
                if (cc.world_ver == wver && cc.transform == t && cc.transform_creation == t->creation &&
                    cc.lc.x == lc.x && cc.lc.y == lc.y && cc.lc.z == lc.z && cc.le.x == le.x && cc.le.y == le.y &&
                    cc.le.z == le.z) {
                    wc = cc.wc;
                    we = cc.we;
                    pivot_wp = cc.pivot_wp;
                    has_extents = cc.has_extents;
                } else {
                    const Matrix4& wm = tcache.world_at(tslot);
                    transform_aabb(wm, lc, le, wc, we);
                    pivot_wp = {wm.m[12], wm.m[13], wm.m[14]};
                    has_extents = (le.x > 0.0f || le.y > 0.0f || le.z > 0.0f);
                    cc.transform = t;
                    cc.transform_creation = t->creation;
                    cc.world_ver = wver;
                    cc.lc = lc;
                    cc.le = le;
                    cc.wc = wc;
                    cc.we = we;
                    cc.pivot_wp = pivot_wp;
                    cc.has_extents = has_extents;
                }
                cc.graveyard_epoch = gy_epoch;
                if (!sr->has_custom_bounds) {
                    cc.sprite = sp;
                    cc.sprite_creation = sp->creation;
                    cc.sprite_bounds_ver = sp->bounds_ver;
                    cc.sprite_bounds_epoch = sb_epoch;
                    cc.draw_mode = sr->draw_mode;
                    cc.flip_bits = flip_bits;
                    cc.cached_size = sr->size;
                } else {
                    cc.sprite = nullptr;
                }
            }
        } else {
            Vector3 lc, le;
            sr->compute_local_bounds(lc, le);
            const Matrix4& wm = tcache.world_at(tslot);
            transform_aabb(wm, lc, le, wc, we);
            pivot_wp = {wm.m[12], wm.m[13], wm.m[14]};
            has_extents = (le.x > 0.0f || le.y > 0.0f || le.z > 0.0f);
        }
        if (has_extents && !frustum.intersects_aabb(wc, we)) continue;
        Material* mat = sr->active_material_0();
        if (!mat) mat = default_sprite_material();
        const int q = mat ? mat->queue() : 3000;
        const Vector3& wp = (sr->sprite_sort_point == 0) ? wc : pivot_wp;
        int32_t sl_order;
        if (use_fast && cc.sl_gen == sl_gen && cc.sl_id == sr->sorting_layer_id) {
            sl_order = cc.sl_order;
        } else {
            sl_order = sorting_layer_order_cached(uint32_t(sr->sorting_layer_id));
            if (use_fast) {
                cc.sl_id = sr->sorting_layer_id;
                cc.sl_gen = sl_gen;
                cc.sl_order = sl_order;
            }
        }
        push_drawable(Drawable::SpriteR, sr, tslot, 0, q > 2500, sl_order, sr->sorting_order, q, distance_of(wp),
                      sr->creation);
    }

    auto visit_mesh = [&](Component* comp) {
        auto* mr = static_cast<MeshRenderer*>(comp);
        if (!mr->enabled || mr->force_rendering_off || mr->is_destroyed()) return;
        GameObject* go = mr->game_object;
        if (!go || !go->active_in_hierarchy() || go->is_destroyed()) return;
        Transform* t = go->transform();
        if (!t) return;
        const uint32_t tslot = tcache.resolve_idx(t);
        const Matrix4& world = tcache.world_at(tslot);
        Vector3 lc, le, wc, we;
        mr->compute_local_bounds(lc, le);
        transform_aabb(world, lc, le, wc, we);
        if ((le.x > 0.0f || le.y > 0.0f || le.z > 0.0f) && !frustum.intersects_aabb(wc, we)) return;
        Material* mat = mr->active_material_0();
        const int q = mat ? mat->queue() : 2000;
        push_drawable(Drawable::MeshR, mr, tslot, 0, q > 2500, sorting_layer_order_cached(uint32_t(mr->sorting_layer_id)),
                      mr->sorting_order, q, distance_of(wc), mr->creation);
    };
    if (use_fast) {
        g_active_meshes.collect_in_mask(mask, active_buf);
        for (Renderer* r : active_buf) visit_mesh(r);
    } else {
        g_cache_meshes.for_each_in_mask(mask, visit_mesh);
    }

    auto visit_shape = [&](Component* comp) {
        auto* ss = static_cast<SpriteShapeRenderer*>(comp);
        if (!ss->enabled || ss->force_rendering_off || ss->segments.empty() || ss->is_destroyed()) return;
        GameObject* go = ss->game_object;
        if (!go || !go->active_in_hierarchy() || go->is_destroyed()) return;
        Transform* t = go->transform();
        if (!t) return;
        const uint32_t tslot = tcache.resolve_idx(t);
        const Matrix4& world = tcache.world_at(tslot);
        Vector3 lc, le, wc, we;
        ss->compute_local_bounds(lc, le);
        transform_aabb(world, lc, le, wc, we);
        if ((le.x > 0.0f || le.y > 0.0f || le.z > 0.0f) && !frustum.intersects_aabb(wc, we)) return;
        Material* mat = ss->active_material_0();
        if (!mat) mat = default_sprite_material();
        const int q = mat ? mat->queue() : 3000;
        push_drawable(Drawable::ShapeR, ss, tslot, 0, q > 2500,
                      sorting_layer_order_cached(uint32_t(ss->sorting_layer_id)), ss->sorting_order, q,
                      distance_of(wc), ss->creation);
    };
    if (use_fast) {
        g_active_shapes.collect_in_mask(mask, active_buf);
        for (Renderer* r : active_buf) visit_shape(r);
    } else {
        g_cache_shapes.for_each_in_mask(mask, visit_shape);
    }

    auto visit_line = [&](Component* comp) {
        auto* lr = static_cast<LineRenderer*>(comp);
        if (!lr->enabled || lr->force_rendering_off || lr->positions.size() < 2 || lr->is_destroyed()) return;
        GameObject* go = lr->game_object;
        if (!go || !go->active_in_hierarchy() || go->is_destroyed()) return;
        if (frustum.valid) {
            Vector3 bc, be;
            if (line_world_bounds(lr, bc, be) && !frustum.intersects_aabb(bc, be)) return;
        }
        Material* mat = lr->active_material_0();
        const int q = mat ? mat->queue() : 3000;
        const Vector3 wp = line_world_center(lr);
        push_drawable(Drawable::LineR, lr, 0, 0, q > 2500, sorting_layer_order_cached(uint32_t(lr->sorting_layer_id)),
                      lr->sorting_order, q, distance_of(wp), lr->creation);
    };
    if (use_fast) {
        g_active_lines.collect_in_mask(mask, active_buf);
        for (Renderer* r : active_buf) visit_line(r);
    } else {
        g_cache_lines.for_each_in_mask(mask, visit_line);
    }

    auto visit_trail = [&](Component* comp) {
        auto* tr = static_cast<TrailRenderer*>(comp);
        if (!tr->enabled || tr->force_rendering_off || tr->points.empty() || tr->is_destroyed()) return;
        GameObject* go = tr->game_object;
        if (!go || !go->active_in_hierarchy() || go->is_destroyed()) return;
        Transform* t = go->transform();
        if (!t) return;
        if (frustum.valid) {
            Vector3 bc, be;
            if (trail_world_bounds(tr, bc, be) && !frustum.intersects_aabb(bc, be)) return;
        }
        Material* mat = tr->active_material_0();
        const int q = mat ? mat->queue() : 3000;
        const Vector3 wp = use_fast ? ((!t->parent && t->class_id != ClassID::RectTransform) ? t->local_position : [&]() {
                                           const Matrix4& w = tcache.world_at(tcache.resolve_idx(t));
                                           return Vector3{w.m[12], w.m[13], w.m[14]};
                                       }())
                                    : t->position();
        push_drawable(Drawable::TrailR, tr, 0, 0, q > 2500, sorting_layer_order_cached(uint32_t(tr->sorting_layer_id)),
                      tr->sorting_order, q, distance_of(wp), tr->creation);
    };
    if (use_fast) {
        g_active_trails.collect_in_mask(mask, active_buf);
        for (Renderer* r : active_buf) visit_trail(r);
    } else {
        g_cache_trails.for_each_in_mask(mask, visit_trail);
    }

    for (particles::ParticleSystem* ps : nonempty_particles) {
        if (!ps || ps->is_destroyed() || ps->particles.empty()) continue;
        GameObject* go = ps->game_object;
        if (!go || go->is_destroyed() || go->persistent_asset) continue;
        if (!((mask >> (go->layer & 31)) & 1u)) continue;
        if (!go->active_in_hierarchy()) continue;
        auto* pr = particles::renderer_of(ps);
        if (!pr || pr->is_destroyed() || !pr->enabled || pr->force_rendering_off || pr->render_mode == 5 ||
            pr->persistent_asset)
            continue;
        Material* mat = pr->active_material_0();
        if (!mat || !material_has_drawable_pass(mat, true)) continue;
        if (frustum.valid) {
            bool known_visible = false;
            if (use_fast) {
                Vector3 samples[3];
                int n_samples = 0;
                if (particles::renderer_sample_world_points(pr, samples, n_samples, particle_bounds_stamp)) {
                    for (int si = 0; si < n_samples; ++si) {
                        if (frustum.contains_point_strict(samples[si])) {
                            known_visible = true;
                            break;
                        }
                    }
                }
            }
            if (!known_visible) {
                Vector3 bc, be;
                if (particles::renderer_world_bounds(pr, bc, be, particle_bounds_stamp) &&
                    !frustum.intersects_aabb(bc, be))
                    continue;
            }
        }
        const int q = mat->queue();
        Vector3 sort_pos{0, 0, 0};
        if (use_fast) {
            if (Transform* pt = go->transform()) {
                if (!pt->parent && pt->class_id != ClassID::RectTransform) {
                    sort_pos = pt->local_position;
                } else {
                    const Matrix4& pw = tcache.world_at(tcache.resolve_idx(pt));
                    sort_pos = {pw.m[12], pw.m[13], pw.m[14]};
                }
            }
        } else {
            sort_pos = particles::renderer_sort_position(pr);
        }
        // Sorting Fudge: lower values draw the system later (in front) among transparent renderers.
        push_drawable(Drawable::ParticleR, pr, 0, 0, q > 2500,
                      sorting_layer_order_cached(uint32_t(pr->sorting_layer_id)), pr->sorting_order, q,
                      distance_of(sort_pos) + pr->sorting_fudge, pr->creation);
    }

    if (have_canvases) {
        static std::vector<Canvas*> scratch_canvases;
        std::vector<Canvas*> own_canvases;
        std::vector<Canvas*>& cam_canvases = use_shared ? scratch_canvases : own_canvases;
        canvases_for_camera(cam, cam_canvases);
        for (Canvas* c : cam_canvases) {
            Vector3 wp{0, 0, 0};
            if (c->game_object && c->game_object->transform()) wp = c->game_object->transform()->position();
            push_drawable(Drawable::CanvasC, c, 0, 0, true,
                          sorting_layer_order_cached(uint32_t(c->effective_sorting_layer_id())),
                          c->effective_sorting_order(), 3000, distance_of(wp), c->creation);
        }
    }

    if (have_tilemaps) {
        static std::vector<TilemapItem> items;
        items.clear();
        if (use_fast) {
            g_active_tilemaps.collect_in_mask(mask, active_buf);
            if (!active_buf.empty()) collect_tilemap_items(cam, vp_mat, active_buf, items);
        } else {
            collect_tilemap_items(cam, items);
        }
        for (const TilemapItem& it : items) {
            push_drawable(Drawable::TilemapR, it.renderer, 0, it.tile, it.queue > 2500,
                          sorting_layer_order_cached(uint32_t(it.renderer->sorting_layer_id)),
                          it.renderer->sorting_order, it.queue, distance_of(it.world_pos), it.renderer->creation);
        }
    }

    if (raw_items.empty()) return;

    auto cmp_full = [](const FullSortItem& a, const FullSortItem& b) {
        if (a.transparent != b.transparent) return !a.transparent;
        if (!a.transparent) {
            if (a.queue != b.queue) return a.queue < b.queue;
            if (a.dist != b.dist) return a.dist < b.dist;
            if (a.tie != b.tie) return a.tie < b.tie;
            return a.idx < b.idx;
        }
        if (a.sorting_layer_order != b.sorting_layer_order) return a.sorting_layer_order < b.sorting_layer_order;
        if (a.sorting_order != b.sorting_order) return a.sorting_order < b.sorting_order;
        if (a.queue != b.queue) return a.queue < b.queue;
        if (a.dist != b.dist) return a.dist > b.dist;
        if (a.tie != b.tie) return a.tie < b.tie;
        return a.idx < b.idx;
    };

    const size_t n = raw_items.size();
    std::vector<uint32_t>* perm_ptr = &own_perm;
    if (use_fast && use_shared) {
        if (shared_cam_perms.size() > 64) shared_cam_perms.clear();
        perm_ptr = &shared_cam_perms[cam->instance_id];
    }
    if (use_fast && all_keys_packed) {
        sort_keys_incremental(sort_keys, *perm_ptr);
    } else if (use_fast) {
        sort_full_incremental(full_sort, *perm_ptr, cmp_full);
    } else {
        std::sort(full_sort.begin(), full_sort.end(), cmp_full);
        perm_ptr->resize(n);
        for (size_t k = 0; k < n; k++) (*perm_ptr)[k] = full_sort[k].idx;
    }
    list.resize(n);
    const std::vector<uint32_t>& perm = *perm_ptr;
    for (size_t k = 0; k < n; k++) list[k] = raw_items[perm[k]];
    sc_cull.reset();

    // The cull is over: OnBecameVisible for what it took in, then the caller's pre-draw work (OnPreRender, ...), as
    // Unity orders them. Scripts that ran may have turned off or destroyed renderers on the list: not drawn then.
    {
        const uint64_t off_before = visibility_off_events();
        visibility_after_cull();
        after.done = true;
        if (after_cull && !(*after_cull)()) return;
        if (cam->is_destroyed()) return;
        if (visibility_off_events() != off_before) {
            list.erase(std::remove_if(list.begin(), list.end(),
                                      [](const Drawable& d) {
                                          if (d.kind == Drawable::CanvasC) return d.obj->is_destroyed();
                                          auto* r = static_cast<const Renderer*>(d.obj);
                                          return r->is_destroyed() || r->destroying || !r->enabled || !r->game_object ||
                                                 r->game_object->is_destroyed() ||
                                                 !r->game_object->active_in_hierarchy();
                                      }),
                       list.end());
            if (list.empty()) return;
        }
    }

    // The masks this camera sees, into the stencil, before anything they mask; only when it draws a renderer
    // that interacts with masks. Meanwhile SpriteMask's bits are reserved from other stencil users (uGUI's Mask).
    bool masked = false;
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
    if (masked) {
        static profile::Counter* const c_masks = profile::counter("render: sprite_masks");
        profile::Scope sc_masks(c_masks);
        draw_sprite_masks(cam, tcache);
        if (!g_mask_ranges.empty()) set_reserved_stencil_bits(kSpriteMaskBits);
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
    const bool allow_static_batch = sprite_static_batch_enabled() && use_fast && use_shared;
    const int cur_frame = player::state.frame_count;
    if (allow_static_batch) {
        g_static_sprite_batches.sync_context(device(), tcache.tcache_epoch, cur_frame);
    }

    auto classify_run_layout = [&](size_t lo, size_t hi, Color& out_color) -> SpriteBatchVertexLayout {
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
    };

    auto draw_dynamic_sprite_run = [&](const SpriteBatchKey& k0, const uint8_t xform_order[3], size_t lo, size_t hi,
                                       const StencilOverride* stencil_ovr) {
        for (size_t p = lo; p < hi;) {
            auto* srp = static_cast<SpriteRenderer*>(list[p].obj);
            if (srp->draw_mode == 0 && srp->sprite->positions.size() > kMaxSpriteBatchVertices) {
                draw_sprite_renderer(srp, tcache.world_at(list[p].world_idx), k0.mat, stencil_ovr);
                ++p;
                continue;
            }
            size_t sub_end = p + 1;
            while (sub_end < hi) {
                auto* srn = static_cast<SpriteRenderer*>(list[sub_end].obj);
                if (srn->draw_mode == 0 && srn->sprite->positions.size() > kMaxSpriteBatchVertices) break;
                ++sub_end;
            }
            if (sub_end == p + 1) {
                draw_sprite_renderer(srp, tcache.world_at(list[p].world_idx), k0.mat, stencil_ovr);
                ++p;
                continue;
            }
            Color uniform_col{1, 1, 1, 1};
            const SpriteBatchVertexLayout layout = classify_run_layout(p, sub_end, uniform_col);
            size_t built_end = p;
            if (layout != SpriteBatchVertexLayout::PerVertColor) {
                batch_pos_uv.clear();
                batch_idx.clear();
                while (built_end < sub_end) {
                    auto* srn = static_cast<SpriteRenderer*>(list[built_end].obj);
                    if (!append_sprite_to_pos_uv_batch(srn, tcache.world_at(list[built_end].world_idx), xform_order,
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
                    if (!append_sprite_to_interleaved_batch(srn, tcache.world_at(list[built_end].world_idx), xform_order,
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
            draw_sprite_renderer(srp, tcache.world_at(list[p].world_idx), k0.mat, stencil_ovr);
            ++p;
        }
    };

    // The renderer each draw is for: a lit shader is lit by its layer and bounds (render/lighting.h).
    LightTarget light_target;
    ScopedLightTarget scoped_light_target(&light_target);
    // The sprite batching scan reads each renderer, its sprite, material, world matrix and cache entry: dependent
    // misses on consoles too. Prefetch the sorted list ahead of the scan in two stages, as the cull loop does.
    constexpr size_t kDrawAheadObj = 8, kDrawAheadRef = 4;
    const bool draw_prefetch = use_fast && use_shared && scan_prefetch_enabled();
    size_t pf_obj = 0, pf_ref = 0;
    auto pf_upto = [&](size_t x) {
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
    };
    for (size_t i = 0; i < list.size(); ) {
        const Drawable::Kind kind = list[i].kind;
        profile::Scope sc_kind(c_kind[int(kind)]);
        while (i < list.size() && list[i].kind == kind) {
            pf_upto(i);
            const Drawable& d = list[i];
            light_target.renderer = d.kind == Drawable::CanvasC ? nullptr : static_cast<const Renderer*>(d.obj);
            switch (d.kind) {
                case Drawable::SpriteR: {
                    auto* sr0 = static_cast<SpriteRenderer*>(d.obj);
                    StencilOverride st0;
                    if (sr0->mask_interaction == 1 || sr0->mask_interaction == 2) {
                        if (!mask_test(sr0, st0)) break;
                    }
                    const StencilOverride* stencil_ovr = st0.stencil.enabled ? &st0 : nullptr;
                    Material* mat0 = sr0->active_material_0();
                    if (!mat0) mat0 = default_sprite_material();
                    if (mat0 && i + 1 < list.size() && list[i + 1].kind == Drawable::SpriteR) {
                        auto* sr1 = static_cast<SpriteRenderer*>(list[i + 1].obj);
                        StencilOverride st1;
                        bool sr1_vis = true;
                        if (sr1->mask_interaction == 1 || sr1->mask_interaction == 2) {
                            sr1_vis = mask_test(sr1, st1);
                        }
                        Material* mat1 = sr1_vis ? sr1->active_material_0() : nullptr;
                        if (sr1_vis && !mat1) mat1 = default_sprite_material();
                        uint8_t xform_order[3] = {1, 0, 2};
                        if (sr1_vis && mat1 == mat0 && stencil_state_equal(st0.stencil, st1.stencil) &&
                            sr0->sprite && sr1->sprite &&
                            (sr0->sprite->texture == sr1->sprite->texture || !sr0->sprite->texture ||
                             !sr1->sprite->texture) &&
                            material_allows_cpu_transform_batching(mat0, true, sprite_extended_batch_enabled(),
                                                                   xform_order)) {
                            const SpriteBatchKey k0 = sprite_batch_key_impl(sr0, tcache.world_at(d.world_idx),
                                                                            allow_static_batch, mat0, true);
                            if (k0.ok) {
                                const SpriteBatchKey k1 = sprite_batch_key_impl(
                                    sr1, tcache.world_at(list[i + 1].world_idx), allow_static_batch, mat1, true);
                                if (k1.ok && k1.mat == k0.mat && k1.main_tex == k0.main_tex &&
                                    k1.alpha_tex == k0.alpha_tex) {
                                    // Scan maximal consecutive compatible run (capping total simple vertices at 65535,
                                    // and chunking static-eligible runs below geometry_pool::kDedicated so promoted
                                    // high-vertex runs share pooled GPU pages instead of allocating dedicated buffers).
                                    const size_t sv0 = (sr0->draw_mode == 0) ? sr0->sprite->positions.size() : 0;
                                    const size_t sv1 = (sr1->draw_mode == 0) ? sr1->sprite->positions.size() : 0;
                                    const size_t si0 = (sr0->draw_mode == 0) ? sr0->sprite->indices.size() : 0;
                                    const size_t si1 = (sr1->draw_mode == 0) ? sr1->sprite->indices.size() : 0;
                                    size_t run_verts = sv0 + sv1;
                                    size_t run_indices = si0 + si1;
                                    const Color c0 = sr0->color;
                                    bool run_uniform_color = color_bits_equal(c0, sr1->color);
                                    bool run_non_simple = (sr0->draw_mode != 0 || sr1->draw_mode != 0);
                                    bool run_has_high_vert =
                                        (sv0 > kMaxSpriteBatchVertices) || (sv1 > kMaxSpriteBatchVertices);
                                    const size_t pair_stride =
                                        run_uniform_color ? sizeof(SpritePosUv) : sizeof(SpriteBatchVert);
                                    const bool pair_too_large =
                                        allow_static_batch && run_has_high_vert &&
                                        (run_verts * pair_stride > StaticSpriteBatchCache::kMaxChunkVbBytes ||
                                         run_indices * sizeof(uint16_t) > StaticSpriteBatchCache::kMaxChunkVbBytes);
                                    if (!pair_too_large && run_verts <= 65535u) {
                                        size_t end = i + 2;
                                        while (end < list.size() && list[end].kind == Drawable::SpriteR) {
                                            pf_upto(end);
                                            auto* sr = static_cast<SpriteRenderer*>(list[end].obj);
                                            StencilOverride stn;
                                            if (sr->mask_interaction == 1 || sr->mask_interaction == 2) {
                                                if (!mask_test(sr, stn)) break;
                                            }
                                            if (!stencil_state_equal(st0.stencil, stn.stencil)) break;
                                            Material* matn = sr->active_material_0();
                                            if (!matn) matn = default_sprite_material();
                                            if (matn != k0.mat) break;
                                            const SpriteBatchKey kn = sprite_batch_key_impl(
                                                sr, tcache.world_at(list[end].world_idx), allow_static_batch, matn,
                                                true);
                                            if (!kn.ok || kn.main_tex != k0.main_tex || kn.alpha_tex != k0.alpha_tex)
                                                break;
                                            const size_t sv = (sr->draw_mode == 0) ? sr->sprite->positions.size() : 0;
                                            const size_t si = (sr->draw_mode == 0) ? sr->sprite->indices.size() : 0;
                                            if (run_verts + sv > 65535u) break;
                                            const bool next_uniform =
                                                run_uniform_color && color_bits_equal(c0, sr->color);
                                            const size_t next_stride =
                                                next_uniform ? sizeof(SpritePosUv) : sizeof(SpriteBatchVert);
                                            if (allow_static_batch &&
                                                ((run_verts + sv) * next_stride >
                                                     StaticSpriteBatchCache::kMaxChunkVbBytes ||
                                                 (run_indices + si) * sizeof(uint16_t) >
                                                     StaticSpriteBatchCache::kMaxChunkVbBytes)) {
                                                break;
                                            }
                                            run_verts += sv;
                                            run_indices += si;
                                            run_uniform_color = next_uniform;
                                            if (sv > kMaxSpriteBatchVertices) run_has_high_vert = true;
                                            if (sr->draw_mode != 0) run_non_simple = true;
                                            ++end;
                                        }

                                        bool handled = false;
                                        if (allow_static_batch && run_verts <= 65535u) {
                                            uint64_t h = 14695981039346656037ull;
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
                                            for (size_t r = i; r < end; ++r) {
                                                auto* sr = static_cast<SpriteRenderer*>(list[r].obj);
                                                h = StaticSpriteBatchCache::hash_mix(
                                                    h, uint64_t(uint32_t(sr->instance_id)));
                                            }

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
                                                        entry->change_streak = 0;
                                                        entry->next_check_frame = -1;
                                                        if (entry->last_seen_frame != cur_frame) {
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
                                                                    if (!append_sprite_to_pos_uv_batch(
                                                                            sr, tcache.world_at(list[r].world_idx),
                                                                            xform_order, 65535u, batch_pos_uv,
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
                                                                    if (!append_sprite_to_interleaved_batch(
                                                                            sr, tcache.world_at(list[r].world_idx),
                                                                            xform_order, 65535u, batch_verts,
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
                                        }

                                        if (!handled) {
                                            draw_dynamic_sprite_run(k0, xform_order, i, end, stencil_ovr);
                                        }
                                        i = end - 1;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                    draw_sprite_renderer(sr0, tcache.world_at(d.world_idx), mat0, &st0);
                    break;
                }
                case Drawable::MeshR:
                    draw_mesh_renderer(static_cast<MeshRenderer*>(d.obj), tcache.world_at(d.world_idx));
                    break;
                case Drawable::ShapeR:
                    draw_sprite_shape_renderer(static_cast<SpriteShapeRenderer*>(d.obj), tcache.world_at(d.world_idx));
                    break;
                case Drawable::LineR: {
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
                            break;
                        }
                    }
                    draw_line_renderer(lr0, fwd);
                    break;
                }
                case Drawable::TrailR: {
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
                            break;
                        }
                    }
                    draw_trail_renderer(tr0, fwd);
                    break;
                }
                case Drawable::CanvasC: draw_canvas_tree(static_cast<Canvas*>(d.obj), false, mask); break;
                case Drawable::ParticleR: {
                    auto* pr0 = static_cast<particles::ParticleSystemRenderer*>(d.obj);
                    if (i + 1 < list.size() && list[i + 1].kind == Drawable::ParticleR) {
                        const particles::ParticleBatchKey k0 = particles::particle_batch_key(pr0);
                        if (k0.ok && material_allows_geometry_batching(k0.mat, nullptr, true)) {
                            const bool masked_run = (k0.mask_interaction == 1 || k0.mask_interaction == 2);
                            StencilOverride m0{};
                            const bool m0_shown = !masked_run || mask_test(pr0, m0);
                            if (m0_shown) {
                                auto face_same = [](const gfx::StencilFace& a, const gfx::StencilFace& b) {
                                    return a.comp == b.comp && a.pass == b.pass && a.fail == b.fail && a.zfail == b.zfail;
                                };
                                auto stencil_same = [&](const gfx::StencilState& a, const gfx::StencilState& b) {
                                    return a.enabled == b.enabled && a.ref == b.ref && a.read_mask == b.read_mask &&
                                           a.write_mask == b.write_mask && face_same(a.front, b.front) &&
                                           face_same(a.back, b.back);
                                };
                                auto mask_matches = [&](const particles::ParticleSystemRenderer* pr) {
                                    if (!masked_run) return true;
                                    StencilOverride mn{};
                                    return mask_test(pr, mn) && stencil_same(m0.stencil, mn.stencil);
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
                                    if (masked_run && m0.stencil.enabled) set_stencil_override(&m0);
                                    particles::draw_renderer_batch(run_particles.data(), run_particles.size(), &k0);
                                    if (masked_run && m0.stencil.enabled) set_stencil_override(nullptr);
                                    run_particles.clear();
                                    i = end - 1;
                                    break;
                                }
                            } else {
                                break;
                            }
                        }
                    }
                    with_mask_test(pr0, [&] { particles::draw_renderer(pr0); });
                    break;
                }
                case Drawable::TilemapR: {
                    auto* r = static_cast<TilemapRenderer*>(d.obj);
                    if (d.sub == Tilemap::kNone) {
                        with_mask_test(r, [&] { draw_tilemap(cam, r, nullptr, 0); });
                        break;
                    }
                    // Individual mode: the tiles of one renderer that sort next to each other draw together.
                    run_tiles.clear();
                    run_tiles.push_back(d.sub);
                    while (i + 1 < list.size() && list[i + 1].kind == Drawable::TilemapR && list[i + 1].obj == d.obj &&
                           list[i + 1].sub != Tilemap::kNone)
                        run_tiles.push_back(list[++i].sub);
                    with_mask_test(r, [&] { draw_tilemap(cam, r, run_tiles.data(), run_tiles.size()); });
                    break;
                }
            }
            i++;
        }
    }
    g_mask_ranges.clear();
    set_reserved_stencil_bits(0);
}

// --- SpriteMask rules -----------------------------------------------------------------------

uint8_t sprite_mask_range_bit(std::vector<SpriteMaskRange>& ranges, int64_t back, int64_t front, int32_t group,
                              int32_t owner) {
    SpriteMaskRange* r = nullptr;
    for (SpriteMaskRange& m : ranges)
        if (m.back == back && m.front == front && m.group == group) r = &m;
    if (!r) {
        static const uint8_t kBits[4] = {0x80, 0x40, 0x20, 0x10};
        if (ranges.size() >= 4) return 0;
        ranges.emplace_back();
        r = &ranges.back();
        r->back = back;
        r->front = front;
        r->group = group;
        r->bit = kBits[ranges.size() - 1];
    }
    if (owner && std::find(r->owners.begin(), r->owners.end(), owner) == r->owners.end()) r->owners.push_back(owner);
    return r->bit;
}

bool sprite_mask_stencil(int32_t interaction, int64_t key, int32_t group, const std::vector<SpriteMaskRange>& ranges,
                         gfx::StencilState* out, int32_t game_object) {
    *out = gfx::StencilState{};
    if (interaction != 1 && interaction != 2) return true;
    uint8_t bits = 0;
    for (const SpriteMaskRange& m : ranges) {
        if (m.group != group || key > m.front) continue;
        const bool at_own_back = key == m.back && game_object &&
                                 std::find(m.owners.begin(), m.owners.end(), game_object) != m.owners.end();
        if (m.back < key || at_own_back) bits |= m.bit;
    }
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

// --- reference cleanup ----------------------------------------------------------------------

void forget_texture_in_sprites(const Texture* t) {
    if (!t) return;
    g_static_sprite_batches.evict_matching_texture(t);
    for (Object* o : objects_of_class_raw(ClassID::Sprite)) {
        auto* sp = static_cast<Sprite*>(o);
        if (sp->texture == t) sp->texture = nullptr;
        if (sp->alpha_texture == t) sp->alpha_texture = nullptr;
        for (auto& st : sp->secondary_textures)
            if (st.texture == t) st.texture = nullptr;
    }
    for (ClassID cid : {ClassID::SpriteRenderer, ClassID::MeshRenderer, ClassID::SpriteMask,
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
    g_static_sprite_batches.evict_matching_material(m);
    if (m == g_default_sprite_material) g_default_sprite_material = nullptr;
    for (ClassID cid : {ClassID::SpriteRenderer, ClassID::MeshRenderer, ClassID::SpriteMask,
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
}

void forget_sprite_in_renderers(const Sprite* s) {
    if (!s) return;
    g_static_sprite_batches.evict_matching_sprite(s);
    for (Object* o : objects_of_class_raw(ClassID::SpriteRenderer)) {
        auto* sr = static_cast<SpriteRenderer*>(o);
        if (sr->sprite == s) sr->sprite = nullptr;
    }
    for (Object* o : objects_of_class_raw(ClassID::SpriteMask)) {
        auto* sm = static_cast<SpriteMask*>(o);
        if (sm->sprite == s) sm->sprite = nullptr;
    }
    for (Object* o : objects_of_class_raw(ClassID::SpriteShapeRenderer))
        for (Sprite*& slot : static_cast<SpriteShapeRenderer*>(o)->sprites)
            if (slot == s) slot = nullptr;
    forget_sprite_in_tilemaps(s);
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

struct SpriteRDData {
    u::PPtr texture;
    u::PPtr alpha_texture;
    std::vector<SecondaryTexData> secondary_textures;
    std::vector<SubMeshData> sub_meshes;
    std::vector<uint8_t> index_buffer;
    SpriteVertexData vertex_data;
    u::Rect texture_rect{0, 0, 0, 0};
    u::Vector2 texture_rect_offset{0, 0};
    uint32_t settings_raw = 0;
    Vec4Data uv_transform{0, 0, 0, 0};
    float downscale_multiplier = 1.0f;
};
const ser::Field kSpriteRDFields[] = {
    SER_STRUCT(SpriteRDData, "texture", texture, &u::PPtr::kFields),
    SER_STRUCT(SpriteRDData, "alphaTexture", alpha_texture, &u::PPtr::kFields),
    SER_ARRAY(SpriteRDData, "secondaryTextures", secondary_textures, &kSecondaryTexVecOps),
    SER_ARRAY(SpriteRDData, "m_SubMeshes", sub_meshes, &kSubMeshVecOps),
    SER_FLD(SpriteRDData, "m_IndexBuffer", Bytes, index_buffer),
    SER_STRUCT(SpriteRDData, "m_VertexData", vertex_data, &kSpriteVertexTable),
    SER_STRUCT(SpriteRDData, "textureRect", texture_rect, &u::Rect::kFields),
    SER_STRUCT(SpriteRDData, "textureRectOffset", texture_rect_offset, &u::Vector2::kFields),
    SER_FLD(SpriteRDData, "settingsRaw", U32, settings_raw),
    SER_STRUCT(SpriteRDData, "uvTransform", uv_transform, &kVec4Table),
    SER_FLD(SpriteRDData, "downscaleMultiplier", F32, downscale_multiplier),
};
SER_TABLE(kSpriteRDTable, "SpriteRenderData", kSpriteRDFields);

struct SpriteData {
    std::string name;
    u::Rect rect{0, 0, 0, 0};
    u::Vector2 offset{0, 0};
    Vec4Data border{0, 0, 0, 0};
    float pixels_per_unit = 100.0f;
    u::Vector2 pivot{0.5f, 0.5f};
    uint32_t extrude = 0;
    bool is_polygon = false;
    SpriteRDData rd;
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
    SER_STRUCT(SpriteData, "m_RD", rd, &kSpriteRDTable),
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
    for (const u::PPtr& mp : d.materials) {
        r->push_shared_material(dynamic_cast<Material*>(assets::load(h.file, mp)));
    }
    // Setting game_object here would make GameObject::add_component skip the renderer;
    // loading the GameObject lets it attach its components in m_Component order (assets/scene.cpp).
    if (!d.game_object.null()) assets::load(h.file, d.game_object);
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
};
const ser::Field kMeshRendererFields[] = {
    RENDERER_FIELD_ENTRIES(MeshRendererData),
};
SER_TABLE(kMeshRendererTable, "MeshRenderer", kMeshRendererFields);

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
    sp->texture = dynamic_cast<Texture2D*>(assets::load(h.file, rd.texture));
    sp->alpha_texture = dynamic_cast<Texture2D*>(assets::load(h.file, rd.alpha_texture));
    for (const SecondaryTexData& item : rd.secondary_textures) {
        Sprite::SecondaryTexture st;
        st.name = item.name;
        st.texture = dynamic_cast<Texture2D*>(assets::load(h.file, item.texture));
        if (!st.name.empty() && st.texture) sp->secondary_textures.push_back(std::move(st));
    }
    sp->texture_rect = {rd.texture_rect.x, rd.texture_rect.y, rd.texture_rect.width, rd.texture_rect.height};
    sp->texture_rect_offset = {rd.texture_rect_offset.x, rd.texture_rect_offset.y};
    sp->settings_raw = rd.settings_raw;
    sp->uv_transform = {rd.uv_transform.x, rd.uv_transform.y, rd.uv_transform.z, rd.uv_transform.w};
    sp->downscale_multiplier = rd.downscale_multiplier;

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
                const bool has_uv_transform = (sp->uv_transform.x != 0.0f || sp->uv_transform.z != 0.0f);
                const uint32_t pack_rot = (sp->settings_raw >> 2) & 0xFu;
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
                        float ux = px, uy = py;
                        if (pack_rot == 1) ux = -px;
                        else if (pack_rot == 2) uy = -py;
                        else if (pack_rot == 3) { ux = -px; uy = -py; }
                        else if (pack_rot == 4) { ux = py; uy = -px; }
                        sp->uvs[i] = {(ux * sp->uv_transform.x + sp->uv_transform.y) / tw,
                                      (uy * sp->uv_transform.z + sp->uv_transform.w) / th};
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

    if (sp->positions.empty() || sp->indices.empty()) sp->build_fallback_quad();
    else sp->recompute_bounds();
    return sp;
}

Object* load_sprite_renderer(ser::ObjectHandle h) {
    SpriteRendererData d;
    if (!assets::db().load_into(h, kSpriteRendererTable, &d)) return nullptr;

    auto* sr = new SpriteRenderer();
    sr->managed_class = render_classes().sprite_renderer;
    assets::adopt(h, sr);

    apply_renderer_data(sr, h, d);
    sr->sprite = dynamic_cast<Sprite*>(assets::load(h.file, d.sprite));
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

    mf->shared_mesh = dynamic_cast<Mesh*>(assets::load(h.file, d.mesh));
    // Attached by its GameObject (see apply_renderer_data).
    if (!d.game_object.null()) assets::load(h.file, d.game_object);
    return mf;
}

Object* load_mesh_renderer(ser::ObjectHandle h) {
    MeshRendererData d;
    if (!assets::db().load_into(h, kMeshRendererTable, &d)) return nullptr;

    auto* mr = new MeshRenderer();
    mr->managed_class = render_classes().mesh_renderer;
    assets::adopt(h, mr);

    apply_renderer_data(mr, h, d);
    return mr;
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
    sm->sprite = dynamic_cast<Sprite*>(assets::load(h.file, d.sprite));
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
    return mr;
}

Component* clone_mesh_renderer(const Component* src_c) {
    auto* src = static_cast<const MeshRenderer*>(src_c);
    auto* dst = new MeshRenderer();
    dst->managed_class = render_classes().mesh_renderer;
    copy_renderer_fields(src, dst);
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

const bool g_registered = []() {
    assets::register_factory(ClassID::Sprite, load_sprite);
    assets::register_factory(ClassID::SpriteRenderer, load_sprite_renderer);
    assets::register_factory(ClassID::MeshFilter, load_mesh_filter);
    assets::register_factory(ClassID::MeshRenderer, load_mesh_renderer);
    assets::register_factory(ClassID::SpriteMask, load_sprite_mask);
    assets::register_factory(ClassID::SpriteShapeRenderer, load_sprite_shape_renderer);
    player::register_component_maker("UnityEngine.SpriteRenderer", make_sprite_renderer, clone_sprite_renderer);
    player::register_component_maker("UnityEngine.MeshFilter", make_mesh_filter, clone_mesh_filter);
    player::register_component_maker("UnityEngine.MeshRenderer", make_mesh_renderer, clone_mesh_renderer);
    player::register_component_maker("UnityEngine.SpriteMask", make_sprite_mask, clone_sprite_mask);
    player::register_component_maker("UnityEngine.U2D.SpriteShapeRenderer", make_sprite_shape_renderer,
                                     clone_sprite_shape_renderer);
    return true;
}();

}  // namespace

}  // namespace radical::render
