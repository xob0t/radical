// Drawing a ParticleSystemRenderer: one quad per particle, built on the CPU in world space and sent as one transient
// draw (render/renderer.h), the path SpriteRenderer uses. Billboard (view, world, local and facing alignment),
// stretched, horizontal and vertical billboards, and meshes (the renderer's mesh per particle); sort modes; texture
// sheet animation (grid and sprites); size, colour and rotation over lifetime and by speed; renderer flip, pivot and
// min/max particle size.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <type_traits>

#include "core/log.h"
#include "particles/internal.h"
#include "player/active.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/geometry_pool.h"
#include "render/material.h"
#include "render/objects.h"
#include "render/renderer.h"

namespace radical::particles {

namespace {

int32_t prop_main_tex() {
    static int32_t id = render::property_id("_MainTex");
    return id;
}
int32_t prop_renderer_color() {
    static int32_t id = render::property_id("_RendererColor");
    return id;
}
int32_t prop_flip() {
    static int32_t id = render::property_id("_Flip");
    return id;
}

// Salts of the draw-time randoms (particles/math.h rand01): fixed per particle.
enum : uint32_t { kSaltRow = 101, kSaltStartFrame, kSaltFrameCurve, kSaltFlipX, kSaltFlipY, kSaltColorLife,
                  kSaltColorSpeed, kSaltSizeX, kSaltSizeY, kSaltSizeSpeedX, kSaltSizeSpeedY };

// Interleaved particle vertices (single GPU stream; uploaded directly to transient vertex ring).
// Systems without per-particle color modules use 24-byte ParticleVert24 (exact UNorm8 RGBA start_color);
// systems with Color/ColorBySpeed modules and BakeMesh use 36-byte ParticleVert.
struct ParticleVert {
    Vector3 pos;
    Color col;
    Vector2 uv;
};
static_assert(sizeof(ParticleVert) == 36, "ParticleVert must be tightly packed");
static_assert(offsetof(ParticleVert, pos) == 0);
static_assert(offsetof(ParticleVert, col) == 12);
static_assert(offsetof(ParticleVert, uv) == 28);

struct ParticleVert24 {
    Vector3 pos;
    uint32_t col;
    Vector2 uv;
};
static_assert(sizeof(ParticleVert24) == 24, "ParticleVert24 must be tightly packed");
static_assert(offsetof(ParticleVert24, pos) == 0);
static_assert(offsetof(ParticleVert24, col) == 12);
static_assert(offsetof(ParticleVert24, uv) == 16);

// Uninitialized-storage scratch buffer for trivially copyable vertex/sort arrays: avoids std::vector::resize()'s
// per-draw zero-fill right before every element is overwritten.
template <class T>
struct ScratchBuf {
    static_assert(std::is_trivially_copyable_v<T>);
    std::unique_ptr<T[]> ptr;
    size_t count = 0;
    size_t cap = 0;

    T* data() { return ptr.get(); }
    const T* data() const { return ptr.get(); }
    size_t size() const { return count; }
    bool empty() const { return count == 0; }
    void clear() { count = 0; }
    void ensure(size_t n) {
        if (n <= cap) return;
        size_t next = std::max<size_t>(64, cap * 2);
        while (next < n) next *= 2;
        auto fresh = std::make_unique<T[]>(next);
        if (count > 0) std::memcpy(fresh.get(), ptr.get(), count * sizeof(T));
        ptr = std::move(fresh);
        cap = next;
    }
    void set_size_uninit(size_t n) {
        ensure(n);
        count = n;
    }
    T& operator[](size_t i) { return ptr[i]; }
    const T& operator[](size_t i) const { return ptr[i]; }
};

bool system_uses_unorm8_color(const SystemConfig& c) {
    // Only exact (zero quantization) when no per-particle color multiplier modifies uint32_t start_color:
    // otherwise HDR material tints / additive stacks can amplify 1-LSB UNorm8 rounding.
    if (c.color && c.color.raw()->enabled) return false;
    if (c.color_by_speed && c.color_by_speed.raw()->enabled) return false;
    return true;
}

struct PreparedGradient {
    Color colors[8];
    float color_times[8];
    float inv_cspan[7];
    float alphas[8];
    float alpha_times[8];
    float inv_aspan[7];
    int nc = 1, na = 1;
    bool fixed = false;
    bool const_rgb = true;
    bool white_rgb = true;
    bool const_a = true;

    void init(const Gradient& g) {
        fixed = (g.mode == 1);
        nc = std::clamp<int>(g.color_count, 1, 8);
        na = std::clamp<int>(g.alpha_count, 1, 8);
        const_rgb = true;
        for (int i = 0; i < nc; i++) {
            colors[i] = g.colors[i];
            color_times[i] = g.color_times[i];
            if (i > 0 && (colors[i].r != colors[0].r || colors[i].g != colors[0].g || colors[i].b != colors[0].b))
                const_rgb = false;
        }
        white_rgb = const_rgb && colors[0].r == 1.0f && colors[0].g == 1.0f && colors[0].b == 1.0f;
        for (int i = 0; i + 1 < nc; i++) {
            const float span = color_times[i + 1] - color_times[i];
            inv_cspan[i] = span > 0.0f ? (1.0f / span) : 0.0f;
        }
        const_a = true;
        for (int i = 0; i < na; i++) {
            alphas[i] = g.alphas[i];
            alpha_times[i] = g.alpha_times[i];
            if (i > 0 && alphas[i] != alphas[0]) const_a = false;
        }
        for (int i = 0; i + 1 < na; i++) {
            const float span = alpha_times[i + 1] - alpha_times[i];
            inv_aspan[i] = span > 0.0f ? (1.0f / span) : 0.0f;
        }
    }

    Color eval(float t) const {
        Color c;
        if (const_rgb || t <= color_times[0]) {
            c.r = colors[0].r;
            c.g = colors[0].g;
            c.b = colors[0].b;
        } else if (t >= color_times[nc - 1]) {
            c.r = colors[nc - 1].r;
            c.g = colors[nc - 1].g;
            c.b = colors[nc - 1].b;
        } else {
            int i = 0;
            while (i + 2 < nc && color_times[i + 1] < t) i++;
            if (fixed) {
                const Color& k = colors[i + 1];
                c.r = k.r;
                c.g = k.g;
                c.b = k.b;
            } else {
                const float f = (t - color_times[i]) * inv_cspan[i];
                c.r = colors[i].r + (colors[i + 1].r - colors[i].r) * f;
                c.g = colors[i].g + (colors[i + 1].g - colors[i].g) * f;
                c.b = colors[i].b + (colors[i + 1].b - colors[i].b) * f;
            }
        }
        if (const_a || t <= alpha_times[0]) {
            c.a = alphas[0];
        } else if (t >= alpha_times[na - 1]) {
            c.a = alphas[na - 1];
        } else {
            int i = 0;
            while (i + 2 < na && alpha_times[i + 1] < t) i++;
            if (fixed) {
                c.a = alphas[i + 1];
            } else {
                const float f = (t - alpha_times[i]) * inv_aspan[i];
                c.a = alphas[i] + (alphas[i + 1] - alphas[i]) * f;
            }
        }
        return c;
    }

    float eval_alpha(float t) const {
        if (const_a || t <= alpha_times[0]) return alphas[0];
        if (t >= alpha_times[na - 1]) return alphas[na - 1];
        int i = 0;
        while (i + 2 < na && alpha_times[i + 1] < t) i++;
        if (fixed) return alphas[i + 1];
        const float f = (t - alpha_times[i]) * inv_aspan[i];
        return alphas[i] + (alphas[i + 1] - alphas[i]) * f;
    }
};

constexpr size_t kMaxBatchQuads = 16383;  // 16-bit indices: 4 vertices per quad (65,532 <= 65,535)

struct SortKey {
    float first;
    uint32_t second;
    bool operator<(const SortKey& o) const { return first != o.first ? first < o.first : second < o.second; }
};

// Reused across draws: no allocation once warm.
std::vector<uint16_t> g_indices;
ScratchBuf<SortKey> g_keys;  // (sort key, particle index): sorted in place, no zero-init
ScratchBuf<ParticleVert> g_verts;
ScratchBuf<ParticleVert24> g_verts24;

// Mesh render mode: the renderer's mesh, read once per mesh state (instance id and revision). Each particle draws
// its triangles (submesh 0) in the particle's billboard basis, as Unity does: a vertex at (x, y, z) sits at the
// particle centre + x * size.x along the basis' right, y * size.y along its up and z * size.z towards the camera, so
// a mesh whose vertices span -0.5..0.5 covers what a billboard of that size covers. Its UV0 is mapped into the
// particle's texture sheet frame. Mesh vertex colours are not applied (the particle's colour is).
struct MeshTemplate {
    int32_t mesh_id = 0;
    uint64_t revision = 0;
    bool ok = false;
    bool has_z = false;
    std::vector<Vector3> pos;
    std::vector<Vector2> uv;
    std::vector<uint16_t> indices;
    size_t nv() const { return pos.size(); }
};
// The last few meshes drawn (a scene rarely has more than a handful of particle meshes), least recently used out.
constexpr size_t kMeshTemplates = 8;
MeshTemplate g_mesh_templates[kMeshTemplates];
uint64_t g_mesh_template_use[kMeshTemplates] = {};
uint64_t g_mesh_template_clock = 0;
ScratchBuf<uint16_t> g_mesh_indices;

const MeshTemplate* mesh_template(const ParticleSystemRenderer* r) {
    render::Mesh* m = r->mesh_id ? fast_object_cast<render::Mesh>(find_object(r->mesh_id)) : nullptr;
    if (!m || m->is_destroyed()) return nullptr;
    size_t slot = 0;
    for (size_t i = 0; i < kMeshTemplates; i++) {
        const MeshTemplate& c = g_mesh_templates[i];
        if (c.mesh_id == m->instance_id && c.revision == m->revision()) {
            g_mesh_template_use[i] = ++g_mesh_template_clock;
            return c.ok ? &c : nullptr;
        }
        if (g_mesh_template_use[i] < g_mesh_template_use[slot]) slot = i;
    }
    g_mesh_template_use[slot] = ++g_mesh_template_clock;
    MeshTemplate& t = g_mesh_templates[slot];
    t = MeshTemplate{};
    t.mesh_id = m->instance_id;
    t.revision = m->revision();
    std::vector<uint8_t> pos_bytes, uv_bytes;
    std::vector<uint32_t> idx;
    const int nv = m->vertex_count();
    const int topo = m->topology(0);
    if (nv <= 0 || nv > 65535 || !m->has_cpu_data() || (topo != 0 && topo != 2) ||
        !m->read_channel(0, gfx::AttribFormat::Float32, 3, pos_bytes) ||
        !m->read_indices(0, true, idx) || pos_bytes.size() != size_t(nv) * sizeof(Vector3)) {
        RWARN_ONCE("particles", "ParticleSystemRenderer mesh '%s' can't be drawn as particles (%d vertices, topology %d, "
                   "CPU data %d); the particles draw nothing",
                   m->name.c_str(), nv, topo, int(m->has_cpu_data()));
        return nullptr;
    }
    t.pos.resize(size_t(nv));
    std::memcpy(t.pos.data(), pos_bytes.data(), pos_bytes.size());
    t.uv.assign(size_t(nv), Vector2{0, 0});
    if (m->has_channel(4) && m->read_channel(4, gfx::AttribFormat::Float32, 2, uv_bytes) &&
        uv_bytes.size() == size_t(nv) * sizeof(Vector2))
        std::memcpy(t.uv.data(), uv_bytes.data(), uv_bytes.size());
    for (const Vector3& p : t.pos)
        if (p.z != 0.0f) t.has_z = true;
    if (topo == 2) {  // quads: two triangles each
        for (size_t q = 0; q + 3 < idx.size(); q += 4) {
            const uint32_t a = idx[q], b = idx[q + 1], c2 = idx[q + 2], d = idx[q + 3];
            for (uint32_t v : {a, b, c2, a, c2, d}) t.indices.push_back(uint16_t(v));
        }
    } else {
        t.indices.reserve(idx.size() - idx.size() % 3);
        for (size_t i = 0; i + 2 < idx.size(); i += 3)
            for (int k = 0; k < 3; k++) t.indices.push_back(uint16_t(idx[i + size_t(k)]));
    }
    for (uint16_t v : t.indices)
        if (v >= nv) return nullptr;
    t.ok = !t.indices.empty();
    return t.ok ? &t : nullptr;
}

// Shared static quad index buffer (0,1,2, 0,2,3, ...), allocated once in render::geometry pool.
struct QuadIndexCache {
    gfx::Device* dev = nullptr;
    render::geometry::Span span;
    size_t cap_quads = 0;
};
QuadIndexCache g_quad_ib;

void ensure_cpu_quad_indices(size_t quads) {
    if (g_indices.size() >= quads * 6) return;
    const size_t have = g_indices.size() / 6;
    g_indices.resize(quads * 6);
    for (size_t q = have; q < quads; q++) {
        const uint16_t b = uint16_t(q * 4);
        uint16_t* ix = &g_indices[q * 6];
        ix[0] = b; ix[1] = uint16_t(b + 1); ix[2] = uint16_t(b + 2);
        ix[3] = b; ix[4] = uint16_t(b + 2); ix[5] = uint16_t(b + 3);
    }
}

bool get_quad_index_buffer(size_t quads, gfx::Buffer*& out_buf, uint32_t& out_first_index) {
    gfx::Device* dev = render::device();
    if (!dev || quads == 0 || quads > kMaxBatchQuads) return false;
    if (g_quad_ib.dev == dev && g_quad_ib.span.valid() && g_quad_ib.cap_quads >= quads) {
        if (gfx::Buffer* b = render::geometry::buffer(gfx::BufferKind::Index, g_quad_ib.span.page)) {
            out_buf = b;
            out_first_index = g_quad_ib.span.offset / 2;
            return true;
        }
    }
    const size_t want_quads =
        std::min<size_t>(kMaxBatchQuads, std::max<size_t>(1024, std::max(quads, g_quad_ib.cap_quads * 2)));
    ensure_cpu_quad_indices(want_quads);
    if (g_quad_ib.dev == nullptr || g_quad_ib.dev == dev) {
        render::geometry::Span next_span;
        if (render::geometry::alloc(gfx::BufferKind::Index, g_indices.data(), want_quads * 6 * sizeof(uint16_t),
                                    next_span)) {
            if (g_quad_ib.dev == dev && g_quad_ib.span.valid()) {
                render::geometry::release(gfx::BufferKind::Index, g_quad_ib.span,
                                          g_quad_ib.cap_quads * 6 * sizeof(uint16_t));
            }
            g_quad_ib.dev = dev;
            g_quad_ib.span = next_span;
            g_quad_ib.cap_quads = want_quads;
            if (gfx::Buffer* b = render::geometry::buffer(gfx::BufferKind::Index, g_quad_ib.span.page)) {
                out_buf = b;
                out_first_index = g_quad_ib.span.offset / 2;
                return true;
            }
        }
    }
    // Fallback to transient index ring if geometry pool cannot allocate or a test switched devices.
    uint32_t ib_off = 0;
    if (!render::upload_transient_bytes(gfx::BufferKind::Index, g_indices.data(), quads * 6 * sizeof(uint16_t), out_buf,
                                        ib_off))
        return false;
    out_first_index = ib_off / 2;
    return true;
}

Color unpack(uint32_t c) {
    constexpr float kInv255 = 1.0f / 255.0f;
    return {float(c & 255) * kInv255, float((c >> 8) & 255) * kInv255, float((c >> 16) & 255) * kInv255,
            float(c >> 24) * kInv255};
}

float speed_fraction(float speed, Vector2 range) {
    const float span = range.y - range.x;
    return span > 0 ? std::clamp((speed - range.x) / span, 0.0f, 1.0f) : 0.0f;
}

inline const render::Sprite* live_sprite(int32_t id) {
    if (!id) return nullptr;
    Object* o = find_object(id);
    return (o && !o->is_destroyed() && o->class_id == ClassID::Sprite) ? static_cast<const render::Sprite*>(o) : nullptr;
}

void ensure_sprite_sheet_cache(const TextureSheetModule& ts) {
    const uint64_t rep = object_retire_epoch();
    const uint64_t tgen = render::texture_state_generation();
    if (ts.cache_retire_epoch == rep && ts.cache_tex_gen == tgen && ts.cache_ids == ts.sprite_ids) return;
    ts.cache_retire_epoch = rep;
    ts.cache_tex_gen = tgen;
    ts.cache_ids = ts.sprite_ids;
    ts.cache_frames.resize(ts.sprite_ids.size());
    ts.cache_first_sprite = nullptr;
    float ax_hi = 0.0f, ay_hi = 0.0f;
    float min_px = 0.5f, max_px = 0.5f, min_py = 0.5f, max_py = 0.5f;
    bool any_missing = false;
    for (size_t i = 0; i < ts.sprite_ids.size(); i++) {
        ResolvedSpriteFrame rf;
        if (const render::Sprite* sp = live_sprite(ts.sprite_ids[i])) {
            if (i == 0) ts.cache_first_sprite = sp;
            const Vector4 uv = sp->outer_uvs();
            rf.u0 = uv.x; rf.v0 = uv.y; rf.u1 = uv.z; rf.v1 = uv.w;
            const float w = sp->rect.width, h = sp->rect.height;
            if (w > 0.0f && h > 0.0f) {
                if (w >= h) rf.aspect_y = h / w;
                else rf.aspect_x = w / h;
            }
            rf.px = sp->pivot_norm.x;
            rf.py = sp->pivot_norm.y;
            ax_hi = std::max(ax_hi, rf.aspect_x);
            ay_hi = std::max(ay_hi, rf.aspect_y);
            min_px = std::min(min_px, rf.px);
            max_px = std::max(max_px, rf.px);
            min_py = std::min(min_py, rf.py);
            max_py = std::max(max_py, rf.py);
        } else {
            any_missing = true;
        }
        ts.cache_frames[i] = rf;
    }
    ts.cache_max_ax = any_missing ? 1.0f : (ax_hi > 0.0f ? ax_hi : 1.0f);
    ts.cache_max_ay = any_missing ? 1.0f : (ay_hi > 0.0f ? ay_hi : 1.0f);
    ts.cache_min_px = min_px;
    ts.cache_max_px = max_px;
    ts.cache_min_py = min_py;
    ts.cache_max_py = max_py;
}

struct CameraBasis {
    Vector3 pos{0, 0, 0}, right{1, 0, 0}, up{0, 1, 0}, forward{0, 0, 1};
    bool ortho = true;
    float ortho_size = 5, tan_half_fov = 0.577f;
};

CameraBasis camera_basis(const Camera* cam) {
    CameraBasis b;
    if (!cam) return b;
    b.ortho = cam->orthographic;
    b.ortho_size = cam->orthographic_size;
    b.tan_half_fov = std::tan(cam->field_of_view * 0.5f * 3.14159265f / 180.0f);
    if (const Transform* t = cam->game_object ? cam->game_object->transform() : nullptr) {
        const Quaternion q = t->rotation();
        b.pos = t->position();
        b.right = rotate(q, Vector3{1, 0, 0});
        b.up = rotate(q, Vector3{0, 1, 0});
        b.forward = rotate(q, Vector3{0, 0, 1});
    }
    return b;
}

}  // namespace

int32_t sheet_frame(const TextureSheetModule& ts, const Particle& p, float t, float speed, int32_t frames) {
    if (frames <= 1) return 0;
    const uint32_t s = p.seed;
    float fr = 0;
    switch (ts.time_mode) {
        case 1:
            fr = ts.frame_over_time.eval(speed_fraction(speed, ts.speed_range),
                                         ts.frame_over_time.needs_random() ? rand01(s, kSaltFrameCurve) : 0.0f);
            break;
        case 2: fr = std::fmod((p.start_lifetime - p.lifetime) * ts.fps / float(frames), 1.0f); break;
        default: {
            float tt = t * std::max(ts.cycles, 0.0f);
            tt -= std::floor(tt);
            if (t >= 1 && ts.cycles > 0) tt = 1;
            fr = ts.frame_over_time.eval(tt, ts.frame_over_time.needs_random() ? rand01(s, kSaltFrameCurve) : 0.0f);
            break;
        }
    }
    int32_t frame = int32_t(std::floor(fr * float(frames)));
    // Start frame is serialized as a fraction of the sheet, as frame over time is.
    if (!(ts.start_frame.mode == kConstant && ts.start_frame.scalar == 0.0f)) {
        frame += int32_t(
            std::floor(ts.start_frame.eval(0, ts.start_frame.needs_random() ? rand01(s, kSaltStartFrame) : 0.0f) *
                       float(frames)));
    }
    if (uint32_t(frame) < uint32_t(frames)) return frame;
    frame %= frames;
    return frame < 0 ? frame + frames : frame;
}

void ParticleSystem::unlink_cached_renderer() {
    if (ParticleSystemRenderer* r = cached_renderer) {
        cached_renderer = nullptr;
        if (r->cached_system == this) r->cached_system = nullptr;
    }
}

void ParticleSystemRenderer::unlink_cached_system() {
    if (ParticleSystem* ps = cached_system) {
        cached_system = nullptr;
        if (ps->cached_renderer == this) ps->cached_renderer = nullptr;
    }
}

ParticleSystemRenderer::~ParticleSystemRenderer() {
    begin_destroy();
    unlink_cached_system();
}

void ParticleSystemRenderer::on_retire() {
    unlink_cached_system();
    render::Renderer::on_retire();
}

ParticleSystem* system_of(const ParticleSystemRenderer* r) {
    if (!r || r->is_destroyed() || !r->game_object) return nullptr;
    if (ParticleSystem* cached = r->cached_system) {
        if (!cached->is_destroyed() && cached->game_object == r->game_object) return cached;
        const_cast<ParticleSystemRenderer*>(r)->unlink_cached_system();
    }
    for (Component* c : r->game_object->components) {
        if (c && !c->is_destroyed() && c->class_id == ClassID::ParticleSystem) {
            auto* ps = static_cast<ParticleSystem*>(c);
            ps->unlink_cached_renderer();
            r->cached_system = ps;
            ps->cached_renderer = const_cast<ParticleSystemRenderer*>(r);
            return ps;
        }
    }
    return nullptr;
}

ParticleSystemRenderer* renderer_of(const ParticleSystem* ps) {
    if (!ps || ps->is_destroyed() || !ps->game_object) return nullptr;
    if (ParticleSystemRenderer* cached = ps->cached_renderer) {
        if (!cached->is_destroyed() && cached->game_object == ps->game_object) return cached;
        const_cast<ParticleSystem*>(ps)->unlink_cached_renderer();
    }
    for (Component* c : ps->game_object->components) {
        if (c && !c->is_destroyed() && c->class_id == ClassID::ParticleSystemRenderer) {
            auto* r = static_cast<ParticleSystemRenderer*>(c);
            r->unlink_cached_system();
            ps->cached_renderer = r;
            r->cached_system = const_cast<ParticleSystem*>(ps);
            return r;
        }
    }
    return nullptr;
}

bool renderer_visible(const ParticleSystemRenderer* r) {
    if (!r || r->is_destroyed() || !r->enabled || r->force_rendering_off || r->render_mode == 5) return false;
    if (!r->game_object || r->game_object->is_destroyed() || r->persistent_asset) return false;
    if (!player::active_in_hierarchy(r->game_object)) return false;
    const ParticleSystem* ps = system_of(r);
    if (!ps || ps->particles.empty()) return false;
    return r->active_material(0) != nullptr;
}

Vector3 renderer_sort_position(const ParticleSystemRenderer* r) {
    const Transform* t = r && r->game_object ? r->game_object->transform() : nullptr;
    return t ? t->position() : Vector3{0, 0, 0};
}

bool renderer_sample_world_points(const ParticleSystemRenderer* r, Vector3 out[3], int& count, int64_t cache_stamp) {
    count = 0;
    if (!r || r->render_mode == 4 || r->render_mode == 5 || r->min_particle_size > 0.0f) return false;
    const ParticleSystem* ps = system_of(r);
    if (!ps || ps->particles.empty()) return false;
    // If full bounds are already cached for this frame stamp, let renderer_world_bounds() hit O(1) directly.
    if (cache_stamp >= 0 && r->bounds_cache_stamp == cache_stamp && r->bounds_cache_count == ps->particles.size() &&
        r->bounds_cache_tgen == transform_change_generation())
        return false;
    const size_t n = ps->particles.size();
    const size_t idxs[3] = {0, n >> 1, n - 1};
    const int n_idx = (n == 1) ? 1 : (n == 2 ? 2 : 3);
    const SystemConfig& c = ps->cfg();
    if (c.main.simulation_space == 1) {  // World space: particle positions are already world-space.
        for (int i = 0; i < n_idx; ++i) {
            const Vector3& wp = ps->particles[idxs[i]].position;
            if (std::isfinite(wp.x) && std::isfinite(wp.y) && std::isfinite(wp.z)) out[count++] = wp;
        }
        return count > 0;
    }
    Frame f;
    if (!make_render_frame(ps, 0, f)) return false;
    for (int i = 0; i < n_idx; ++i) {
        const Vector3 wp = f.to_world(ps->particles[idxs[i]].position);
        if (std::isfinite(wp.x) && std::isfinite(wp.y) && std::isfinite(wp.z)) out[count++] = wp;
    }
    return count > 0;
}

bool renderer_world_bounds(const ParticleSystemRenderer* r, Vector3& center, Vector3& extents, int64_t cache_stamp) {
    if (!r || r->render_mode == 4 || r->render_mode == 5 || r->min_particle_size > 0.0f) return false;
    const ParticleSystem* ps = system_of(r);
    if (!ps || ps->particles.empty()) return false;
    if (cache_stamp >= 0 && r->bounds_cache_stamp == cache_stamp && r->bounds_cache_count == ps->particles.size() &&
        r->bounds_cache_tgen == transform_change_generation()) {
        if (!r->bounds_cache_valid) return false;
        center = r->bounds_cache_center;
        extents = r->bounds_cache_extents;
        return true;
    }
    auto store = [&](bool ok) {
        if (cache_stamp >= 0) {
            r->bounds_cache_stamp = cache_stamp;
            r->bounds_cache_count = ps->particles.size();
            r->bounds_cache_tgen = transform_change_generation();
            r->bounds_cache_valid = ok;
            if (ok) {
                r->bounds_cache_center = center;
                r->bounds_cache_extents = extents;
            }
        }
        return ok;
    };
    const SystemConfig& c = ps->cfg();
    Frame f;
    if (!make_render_frame(ps, 0, f)) return store(false);
    const SizeModule& size_mod = c.size.get();
    const SizeBySpeedModule& size_speed = c.size_by_speed.get();
    const float scx = std::fabs(f.scale.x), scy = std::fabs(f.scale.y);
    const bool stretched = r->render_mode == 1;

    // Worst-case quad reach per unit (sx, sy) across the renderer pivot and any Sprites-mode texture sheet.
    // build_quads() places corners at wp + rr * sx * (r->pivot.x - (px - 0.5) +- 0.5) + uu * sy * (...).
    float reach_x = 0.5f + std::fabs(r->pivot.x);
    float reach_y = 0.5f + std::fabs(r->pivot.y);
    float max_ax = 1.0f, max_ay = 1.0f;
    const TextureSheetModule& ts = c.texture_sheet.get();
    if (ts.enabled && ts.mode == 1 && !ts.sprite_ids.empty()) {
        ensure_sprite_sheet_cache(ts);
        max_ax = ts.cache_max_ax;
        max_ay = ts.cache_max_ay;
        reach_x = std::max(reach_x, 0.5f + std::max(std::fabs(r->pivot.x - (ts.cache_min_px - 0.5f)),
                                                    std::fabs(r->pivot.x - (ts.cache_max_px - 0.5f))));
        reach_y = std::max(reach_y, 0.5f + std::max(std::fabs(r->pivot.y - (ts.cache_min_py - 0.5f)),
                                                    std::fabs(r->pivot.y - (ts.cache_max_py - 0.5f))));
    }

    const float sx_scale = scx * max_ax;
    const float sy_scale = scy * max_ay;
    const bool uniform_size = !stretched && !c.main.size3d && (!size_mod.enabled || !size_mod.separate_axes) &&
                              (!size_speed.enabled || !size_speed.separate_axes);
    const float diag_factor =
        uniform_size ? std::sqrt((sx_scale * reach_x) * (sx_scale * reach_x) +
                                 (sy_scale * reach_y) * (sy_scale * reach_y)) *
                           1.001f
                     : 0.0f;
    const bool need_t = size_mod.enabled && (size_mod.x.varies() || (size_mod.separate_axes && size_mod.y.varies()));
    const bool need_speed = size_speed.enabled || stretched;
    const bool smx_rand = size_mod.enabled && size_mod.x.needs_random();
    const bool smy_rand = size_mod.enabled && size_mod.separate_axes && size_mod.y.needs_random();
    const bool ssx_rand = size_speed.enabled && size_speed.x.needs_random();
    const bool ssy_rand = size_speed.enabled && size_speed.separate_axes && size_speed.y.needs_random();
    const float abs_len_scale = std::fabs(r->length_scale);
    const float abs_vel_scale = std::fabs(r->velocity_scale);

    Vector3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
    bool any = false;
    for (const Particle& p : ps->particles) {
        const float t = (need_t && p.start_lifetime > 0.0f)
                            ? std::clamp(1.0f - p.lifetime / p.start_lifetime, 0.0f, 1.0f)
                            : 0.0f;
        float sx = p.start_size.x;
        float speed = 0.0f;
        if (need_speed) speed = length(f.vector_to_world(p.velocity + p.animated_velocity));
        float rad;
        if (uniform_size) {
            if (size_mod.enabled) sx *= size_mod.x.eval(t, smx_rand ? rand01(p.seed, kSaltSizeX) : 0.0f);
            if (size_speed.enabled) {
                const float fr = speed_fraction(speed, size_speed.range);
                sx *= size_speed.x.eval(fr, ssx_rand ? rand01(p.seed, kSaltSizeSpeedX) : 0.0f);
            }
            rad = std::fabs(sx) * diag_factor;
        } else {
            float sy = c.main.size3d ? p.start_size.y : p.start_size.x;
            if (size_mod.enabled) {
                const float mx = size_mod.x.eval(t, smx_rand ? rand01(p.seed, kSaltSizeX) : 0.0f);
                sx *= mx;
                sy *= size_mod.separate_axes ? size_mod.y.eval(t, smy_rand ? rand01(p.seed, kSaltSizeY) : 0.0f) : mx;
            }
            if (size_speed.enabled) {
                const float fr = speed_fraction(speed, size_speed.range);
                const float mx = size_speed.x.eval(fr, ssx_rand ? rand01(p.seed, kSaltSizeSpeedX) : 0.0f);
                sx *= mx;
                sy *= size_speed.separate_axes ? size_speed.y.eval(fr, ssy_rand ? rand01(p.seed, kSaltSizeSpeedY) : 0.0f)
                                               : mx;
            }
            sx = std::fabs(sx) * sx_scale;
            sy = std::fabs(sy) * sy_scale;
            float hx, hy;
            if (stretched) {
                // Stretched billboard is centred on wp with half-axes (len/2, sy/2).
                hx = 0.5f * (sx * abs_len_scale + speed * abs_vel_scale);
                hy = 0.5f * sy;
            } else {
                hx = sx * reach_x;
                hy = sy * reach_y;
            }
            // Conservative Euclidean radius covering any rotation and camera orientation.
            rad = std::sqrt(hx * hx + hy * hy) * 1.001f;
        }
        const Vector3 wp = f.to_world(p.position);
        lo = {std::min(lo.x, wp.x - rad), std::min(lo.y, wp.y - rad), std::min(lo.z, wp.z - rad)};
        hi = {std::max(hi.x, wp.x + rad), std::max(hi.y, wp.y + rad), std::max(hi.z, wp.z + rad)};
        any = true;
    }
    if (!any) return store(false);
    center = (lo + hi) * 0.5f;
    extents = (hi - lo) * 0.5f;
    return store(true);
}

void ParticleSystemRenderer::compute_local_bounds(Vector3& center, Vector3& extents) const {
    center = {0, 0, 0};
    extents = {0, 0, 0};
    const ParticleSystem* ps = system_of(this);
    if (!ps || ps->particles.empty()) return;
    Frame f;
    if (!make_frame(ps, f)) return;
    const Transform* t = game_object->transform();
    Vector3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
    for (const Particle& p : ps->particles) {
        const Vector3 lp = t->inverse_transform_point(f.to_world(p.position));
        const float s = std::max(p.start_size.x, p.start_size.y) * 0.5f;
        lo = {std::min(lo.x, lp.x - s), std::min(lo.y, lp.y - s), std::min(lo.z, lp.z - s)};
        hi = {std::max(hi.x, lp.x + s), std::max(hi.y, lp.y + s), std::max(hi.z, lp.z + s)};
    }
    center = (lo + hi) * 0.5f;
    extents = (hi - lo) * 0.5f;
}

namespace {

// Appends one quad per particle (4 interleaved vertices) in world space to `out_verts`, facing `cam`; with `mt`
// (Mesh render mode), the mesh's vertices per particle instead (MeshTemplate). Returns the first sprite of a
// Sprites-mode texture sheet (its texture draws), or null.
template <typename VertT>
const render::Sprite* append_quads_impl(const ParticleSystemRenderer* r, const ParticleSystem* ps, const Frame& f,
                                        const CameraBasis& cam, size_t max_count, ScratchBuf<VertT>& out_verts,
                                        const MeshTemplate* mt = nullptr) {
    constexpr bool kPackedColor = std::is_same_v<VertT, ParticleVert24>;
    const SystemConfig& c = ps->cfg();
    const size_t n = std::min<size_t>(ps->particles.size(), max_count);
    const bool sorted = (r->sort_mode != 0 && n > 1);
    if (sorted) {
        g_keys.set_size_uninit(n);
        const Particle* const parts = ps->particles.data();
        switch (r->sort_mode) {
            case 1:  // Distance: far first (-dist^2 has exact same order as -length without sqrt)
                for (size_t i = 0; i < n; i++) {
                    const Vector3 d = f.to_world(parts[i].position) - cam.pos;
                    g_keys[i] = {-(d.x * d.x + d.y * d.y + d.z * d.z), uint32_t(i)};
                }
                break;
            case 2:  // OldestInFront: oldest last
                for (size_t i = 0; i < n; i++) g_keys[i] = {parts[i].start_lifetime - parts[i].lifetime, uint32_t(i)};
                break;
            case 3:  // YoungestInFront: youngest last
                for (size_t i = 0; i < n; i++) g_keys[i] = {parts[i].lifetime - parts[i].start_lifetime, uint32_t(i)};
                break;
            default:  // Depth: far first
                for (size_t i = 0; i < n; i++)
                    g_keys[i] = {-dot(f.to_world(parts[i].position) - cam.pos, cam.forward), uint32_t(i)};
                break;
        }
        // The index breaks ties, so std::sort is stable here without std::stable_sort's buffer.
        std::sort(g_keys.data(), g_keys.data() + n);
    }

    // Texture sheet.
    const TextureSheetModule& ts = c.texture_sheet.get();
    const bool sheet = ts.enabled && (ts.mode == 1 ? !ts.sprite_ids.empty() : (ts.tiles_x > 1 || ts.tiles_y > 1));
    const int32_t tiles_x = std::max(1, ts.tiles_x), tiles_y = std::max(1, ts.tiles_y);
    const float inv_tiles_x = 1.0f / float(tiles_x), inv_tiles_y = 1.0f / float(tiles_y);
    const int32_t frames = !sheet ? 1
                           : ts.mode == 1 ? int32_t(ts.sprite_ids.size())
                           : ts.animation_type == 1 ? tiles_x
                                                    : tiles_x * tiles_y;
    const render::Sprite* first_sprite = nullptr;
    const ResolvedSpriteFrame* sheet_frames = nullptr;
    if (ts.enabled && ts.mode == 1 && !ts.sprite_ids.empty()) {
        ensure_sprite_sheet_cache(ts);
        first_sprite = ts.cache_first_sprite;
        sheet_frames = ts.cache_frames.data();
    }
    const bool single_sprite_sheet = sheet && ts.mode == 1 && frames == 1 && sheet_frames != nullptr;
    const float single_u0 = single_sprite_sheet ? sheet_frames[0].u0 : 0.0f;
    const float single_v0 = single_sprite_sheet ? sheet_frames[0].v0 : 0.0f;
    const float single_u1 = single_sprite_sheet ? sheet_frames[0].u1 : 1.0f;
    const float single_v1 = single_sprite_sheet ? sheet_frames[0].v1 : 1.0f;
    const float single_px = single_sprite_sheet ? sheet_frames[0].px : 0.5f;
    const float single_py = single_sprite_sheet ? sheet_frames[0].py : 0.5f;
    const float single_ax = single_sprite_sheet ? sheet_frames[0].aspect_x : 1.0f;
    const float single_ay = single_sprite_sheet ? sheet_frames[0].aspect_y : 1.0f;
    const float f_frames = float(frames);
    const float ts_cycles = std::max(ts.cycles, 0.0f);
    const bool ts_frame_rand = sheet && frames > 1 && ts.frame_over_time.needs_random();
    const bool ts_start_zero = !sheet || (ts.start_frame.mode == kConstant && ts.start_frame.scalar == 0.0f);
    const bool ts_start_const = sheet && !ts_start_zero && ts.start_frame.mode == kConstant;
    const int32_t ts_start_const_off = ts_start_const ? int32_t(std::floor(ts.start_frame.scalar * f_frames)) : 0;
    const bool ts_start_rand = sheet && !ts_start_zero && ts.start_frame.needs_random();

    const ColorModule& col_mod = c.color.get();
    const ColorBySpeedModule& col_speed = c.color_by_speed.get();
    const SizeModule& size_mod = c.size.get();
    const SizeBySpeedModule& size_speed = c.size_by_speed.get();
    const float abs_scx = std::fabs(f.scale.x), abs_scy = std::fabs(f.scale.y);

    const bool col_mod_const = col_mod.enabled && col_mod.gradient.mode == kColor;
    const bool col_mod_grad = col_mod.enabled && col_mod.gradient.mode == kGradient;
    const bool col_mod_rand = col_mod.enabled && col_mod.gradient.needs_random();
    const Color col_mod_const_val = col_mod_const ? col_mod.gradient.max_color : Color{1, 1, 1, 1};
    PreparedGradient col_mod_pg;
    if (col_mod_grad) col_mod_pg.init(col_mod.gradient.max_gradient());

    const bool col_speed_rand = col_speed.enabled && col_speed.gradient.needs_random();
    const bool size_mod_x_rand = size_mod.enabled && size_mod.x.needs_random();
    const bool size_mod_y_rand = size_mod.enabled && size_mod.separate_axes && size_mod.y.needs_random();
    const bool size_speed_x_rand = size_speed.enabled && size_speed.x.needs_random();
    const bool size_speed_y_rand = size_speed.enabled && size_speed.separate_axes && size_speed.y.needs_random();

    const bool need_wvel = (r->render_mode == 1);
    const bool need_speed = col_speed.enabled || size_speed.enabled || (sheet && frames > 1 && ts.time_mode == 1);
    const bool need_t =
        (col_mod.enabled && (col_mod.gradient.mode == kGradient || col_mod.gradient.mode == kTwoGradients)) ||
        (size_mod.enabled && (size_mod.x.varies() || (size_mod.separate_axes && size_mod.y.varies()))) ||
        (sheet && frames > 1 && ts.time_mode != 1 && ts.time_mode != 2);

    // Min and max particle size apply to billboards only (Unity: not in Mesh mode).
    const bool has_minmax = !mt && (r->max_particle_size > 0.0f || r->min_particle_size > 0.0f);
    const float ortho_vh = cam.ortho ? 2.0f * cam.ortho_size : 0.0f;
    const float ortho_hi = r->max_particle_size * ortho_vh;
    const float ortho_lo = r->min_particle_size * ortho_vh;
    const bool ortho_has_hi = cam.ortho && ortho_vh > 0.0f && r->max_particle_size > 0.0f;
    const bool ortho_has_lo = cam.ortho && ortho_vh > 0.0f && r->min_particle_size > 0.0f;

    const bool flip_x_on = r->flip.x > 0.0f;
    const bool flip_y_on = r->flip.y > 0.0f;
    const bool sheet_flip_u = sheet && ts.flip_u > 0.0f;
    const bool sheet_flip_v = sheet && ts.flip_v > 0.0f;
    const bool any_flip = flip_x_on || flip_y_on || sheet_flip_u || sheet_flip_v;
    const bool stretched = (r->render_mode == 1);
    const bool per_particle_facing = (!stretched && r->render_mode == 0 && r->render_alignment == 3 && !cam.ortho);

    // Hoist billboard basis when invariant across particles in the system.
    Vector3 base_right = cam.right, base_up = cam.up;
    if (!stretched && !per_particle_facing) {
        switch (r->render_mode) {
            case 2:
                base_right = {1, 0, 0};
                base_up = {0, 0, 1};
                break;
            case 3: {
                Vector3 fwd = cam.forward;
                fwd.y = 0;
                const float fl = length(fwd);
                fwd = fl > 1e-6f ? fwd * (1.0f / fl) : Vector3{0, 0, 1};
                base_up = {0, 1, 0};
                base_right = cross(base_up, fwd);
                break;
            }
            default:
                if (r->render_alignment == 1) {  // World
                    base_right = {1, 0, 0};
                    base_up = {0, 1, 0};
                } else if (r->render_alignment == 2) {  // Local
                    base_right = f.emitter_rot * Vector3{1, 0, 0};
                    base_up = f.emitter_rot * Vector3{0, 1, 0};
                }
                break;
        }
    }
    const bool xy_billboard = !mt && !stretched && !per_particle_facing &&
                              base_right.x == 1.0f && base_right.y == 0.0f && base_right.z == 0.0f &&
                              base_up.x == 0.0f && base_up.y == 1.0f && base_up.z == 0.0f;

    const size_t base_verts = out_verts.size();
    const size_t verts_per = mt ? mt->nv() : 4;
    out_verts.set_size_uninit(base_verts + n * verts_per);
    VertT* dst = out_verts.data() + base_verts;

    const Particle* const particles = ps->particles.data();
    for (size_t k = 0; k < n; k++) {
        const Particle& p = particles[sorted ? g_keys[k].second : uint32_t(k)];
        const float t = need_t ? std::clamp(1.0f - p.lifetime / p.start_lifetime, 0.0f, 1.0f) : 0.0f;
        const uint32_t s = p.seed;
        Vector3 wvel{0, 0, 0};
        float speed = 0.0f;
        if (need_wvel || need_speed) {
            wvel = f.vector_to_world(p.velocity + p.animated_velocity);
            if (need_speed) speed = length(wvel);
        }

        // Size first so degenerate zero-size particles skip color/UV work.
        float sx = p.start_size.x, sy = c.main.size3d ? p.start_size.y : p.start_size.x;
        if (size_mod.enabled) {
            const float mx = size_mod.x.eval(t, size_mod_x_rand ? rand01(s, kSaltSizeX) : 0.0f);
            sx *= mx;
            sy *= size_mod.separate_axes ? size_mod.y.eval(t, size_mod_y_rand ? rand01(s, kSaltSizeY) : 0.0f) : mx;
        }
        if (size_speed.enabled) {
            const float fr = speed_fraction(speed, size_speed.range);
            const float mx = size_speed.x.eval(fr, size_speed_x_rand ? rand01(s, kSaltSizeSpeedX) : 0.0f);
            sx *= mx;
            sy *= size_speed.separate_axes ? size_speed.y.eval(fr, size_speed_y_rand ? rand01(s, kSaltSizeSpeedY) : 0.0f)
                                           : mx;
        }
        // The emitter's scale (Hierarchy or Local scaling) stretches the quad on each axis, 3D start size or not: a
        // system on a transform scaled (3.8, 1.7) draws its round sprite as a flat ellipse.
        sx *= abs_scx;
        sy *= abs_scy;
        if (!(sx > 0.0f) && !(sy > 0.0f)) continue;
        const Vector3 wp = f.to_world(p.position);
        if (has_minmax) {
            if (cam.ortho) {
                const float m = std::max(sx, sy);
                if (ortho_has_hi && m > ortho_hi && m > 0.0f) {
                    const float inv = ortho_hi / m;
                    sx *= inv;
                    sy *= inv;
                } else if (ortho_has_lo && m < ortho_lo && m > 0.0f) {
                    const float inv = ortho_lo / m;
                    sx *= inv;
                    sy *= inv;
                }
            } else {
                const float vh = 2.0f * std::max(0.0f, dot(wp - cam.pos, cam.forward)) * cam.tan_half_fov;
                if (vh > 0.0f) {
                    const float hi = r->max_particle_size * vh;
                    const float lo = r->min_particle_size * vh;
                    const float m = std::max(sx, sy);
                    if (r->max_particle_size > 0.0f && m > hi && m > 0.0f) {
                        const float inv = hi / m;
                        sx *= inv;
                        sy *= inv;
                    } else if (m < lo && m > 0.0f) {
                        const float inv = lo / m;
                        sx *= inv;
                        sy *= inv;
                    }
                }
            }
        }

        // Colour.
        decltype(VertT::col) out_col;
        if constexpr (kPackedColor) {
            out_col = p.start_color;
        } else {
            Color color = unpack(p.start_color);
            if (col_mod.enabled) {
                if (col_mod_grad && col_mod_pg.white_rgb) {
                    color.a *= col_mod_pg.eval_alpha(t);
                } else {
                    Color m;
                    if (col_mod_const) m = col_mod_const_val;
                    else if (col_mod_grad) m = col_mod_pg.eval(t);
                    else m = col_mod.gradient.eval(t, col_mod_rand ? rand01(s, kSaltColorLife) : 0.0f);
                    color = {color.r * m.r, color.g * m.g, color.b * m.b, color.a * m.a};
                }
            }
            if (col_speed.enabled) {
                const Color m = col_speed.gradient.eval(speed_fraction(speed, col_speed.range),
                                                        col_speed_rand ? rand01(s, kSaltColorSpeed) : 0.0f);
                color = {color.r * m.r, color.g * m.g, color.b * m.b, color.a * m.a};
            }
            out_col = color;
        }

        // UVs: the frame's rectangle.
        float u0, v0, u1, v1;
        float px, py;  // the quad's pivot (sprites)
        if (!sheet) {
            u0 = 0.0f; v0 = 0.0f; u1 = 1.0f; v1 = 1.0f;
            px = 0.5f; py = 0.5f;
        } else if (single_sprite_sheet) {
            u0 = single_u0; v0 = single_v0; u1 = single_u1; v1 = single_v1;
            px = single_px; py = single_py;
            sx *= single_ax;
            sy *= single_ay;
        } else {
            int32_t frame = 0;
            if (frames > 1) {
                float fr = 0.0f;
                switch (ts.time_mode) {
                    case 1:
                        fr = ts.frame_over_time.eval(speed_fraction(speed, ts.speed_range),
                                                     ts_frame_rand ? rand01(s, kSaltFrameCurve) : 0.0f);
                        break;
                    case 2:
                        fr = std::fmod((p.start_lifetime - p.lifetime) * ts.fps / f_frames, 1.0f);
                        break;
                    default: {
                        float tt = t * ts_cycles;
                        tt -= std::floor(tt);
                        if (t >= 1.0f && ts_cycles > 0.0f) tt = 1.0f;
                        fr = ts.frame_over_time.eval(tt, ts_frame_rand ? rand01(s, kSaltFrameCurve) : 0.0f);
                        break;
                    }
                }
                frame = int32_t(std::floor(fr * f_frames));
                if (!ts_start_zero) {
                    frame += ts_start_const
                                 ? ts_start_const_off
                                 : int32_t(std::floor(
                                       ts.start_frame.eval(0.0f, ts_start_rand ? rand01(s, kSaltStartFrame) : 0.0f) *
                                       f_frames));
                }
                if (uint32_t(frame) >= uint32_t(frames)) {
                    frame %= frames;
                    if (frame < 0) frame += frames;
                }
            }
            if (ts.mode == 1) {
                const ResolvedSpriteFrame& rf = sheet_frames[size_t(frame)];
                u0 = rf.u0; v0 = rf.v0; u1 = rf.u1; v1 = rf.v1;
                px = rf.px; py = rf.py;
                sx *= rf.aspect_x;
                sy *= rf.aspect_y;
            } else {
                px = 0.5f; py = 0.5f;
                int32_t col, row;
                if (ts.animation_type == 1) {
                    col = frame;
                    row = ts.row_mode == 0 ? ts.row_index : int32_t(rand01(s, kSaltRow) * float(tiles_y));
                    row = std::clamp(row, 0, tiles_y - 1);
                } else {
                    col = frame % tiles_x;
                    row = frame / tiles_x;
                }
                u0 = float(col) * inv_tiles_x;
                u1 = float(col + 1) * inv_tiles_x;
                v1 = 1.0f - float(row) * inv_tiles_y;
                v0 = 1.0f - float(row + 1) * inv_tiles_y;
            }
        }
        if (any_flip) {
            if (sheet_flip_u && rand01(s, kSaltFlipX) < ts.flip_u) std::swap(u0, u1);
            if (sheet_flip_v && rand01(s, kSaltFlipY) < ts.flip_v) std::swap(v0, v1);
            if (flip_x_on && rand01(s, kSaltFlipX + 50) < r->flip.x) std::swap(u0, u1);
            if (flip_y_on && rand01(s, kSaltFlipY + 50) < r->flip.y) std::swap(v0, v1);
        }

        // The quad's corners.
        if (xy_billboard) {
            const float ox = r->pivot.x - (px - 0.5f);
            const float oy = r->pivot.y - (py - 0.5f);
            const float hx = sx * 0.5f, hy = sy * 0.5f;
            const float z = wp.z;
            if (p.rotation == 0.0f) {
                const float cx = (ox != 0.0f) ? (wp.x + sx * ox) : wp.x;
                const float cy = (oy != 0.0f) ? (wp.y + sy * oy) : wp.y;
                const float x0 = cx - hx, x1 = cx + hx;
                const float y0 = cy - hy, y1 = cy + hy;
                dst[0] = {{x0, y0, z}, out_col, {u0, v0}};
                dst[1] = {{x0, y1, z}, out_col, {u0, v1}};
                dst[2] = {{x1, y1, z}, out_col, {u1, v1}};
                dst[3] = {{x1, y0, z}, out_col, {u1, v0}};
            } else {
                const float a = -p.rotation;
                const float ca = std::cos(a), sa = std::sin(a);
                float cx = wp.x, cy = wp.y;
                if (ox != 0.0f) {
                    const float d = sx * ox;
                    cx += ca * d;
                    cy += sa * d;
                }
                if (oy != 0.0f) {
                    const float d = sy * oy;
                    cx -= sa * d;
                    cy += ca * d;
                }
                const float ax_x = ca * hx, ax_y = sa * hx;
                const float ay_x = -sa * hy, ay_y = ca * hy;
                const float l_x = cx - ax_x, l_y = cy - ax_y;
                const float r_x = cx + ax_x, r_y = cy + ax_y;
                dst[0] = {{l_x - ay_x, l_y - ay_y, z}, out_col, {u0, v0}};
                dst[1] = {{l_x + ay_x, l_y + ay_y, z}, out_col, {u0, v1}};
                dst[2] = {{r_x + ay_x, r_y + ay_y, z}, out_col, {u1, v1}};
                dst[3] = {{r_x - ay_x, r_y - ay_y, z}, out_col, {u1, v0}};
            }
            dst += 4;
            continue;
        }

        Vector3 ax, ay;
        Vector3 center = wp;
        if (stretched) {  // Stretched billboard: along the velocity on screen
            const Vector3 v = wvel * r->velocity_scale;
            Vector3 dir = wvel - cam.forward * dot(wvel, cam.forward);
            float dl = length(dir);
            if (dl < 1e-6f) {
                dir = cam.up;
                dl = 1.0f;
            }
            dir = dir * (1.0f / dl);
            const float len = sx * r->length_scale + length(v);
            const Vector3 side = cross(cam.forward, dir);
            ax = dir * (len * 0.5f);  // u along the velocity, centred on the particle
            ay = side * (sy * 0.5f);
        } else {
            Vector3 right = base_right, up = base_up;
            if (per_particle_facing) {
                const Vector3 to = normalized(wp - cam.pos);
                right = normalized(cross(cam.up, to));
                up = cross(to, right);
            }
            // Rotation: positive turns clockwise as seen by the camera.
            Vector3 rr, uu;
            if (p.rotation == 0.0f) {
                rr = right;
                uu = up;
            } else {
                const float a = -p.rotation;
                const float ca = std::cos(a), sa = std::sin(a);
                rr = right * ca + up * sa;
                uu = up * ca - right * sa;
            }
            ax = rr * (sx * 0.5f);
            ay = uu * (sy * 0.5f);
            // Sprite pivot, then the renderer's pivot (in particle sizes).
            const float ox = r->pivot.x - (px - 0.5f);
            const float oy = r->pivot.y - (py - 0.5f);
            if (ox != 0.0f) center = center + rr * (sx * ox);
            if (oy != 0.0f) center = center + uu * (sy * oy);
        }
        if (mt) {
            // ax and ay are half the particle's size along the basis: a mesh vertex x of 0.5 lands where the
            // billboard's right edge would.
            const float du = u1 - u0, dv = v1 - v0;
            Vector3 az{0, 0, 0};
            if (mt->has_z) {
                const float sz = c.main.size3d ? p.start_size.z * std::fabs(f.scale.z) : sx;
                const Vector3 n3 = cross(ax, ay);
                const float nl = length(n3);
                if (nl > 0.0f) az = n3 * (sz / nl);
            }
            const Vector3* mp = mt->pos.data();
            const Vector2* muv = mt->uv.data();
            for (size_t v = 0; v < verts_per; v++) {
                const Vector3 q = mp[v];
                Vector3 pos = center + ax * (2.0f * q.x) + ay * (2.0f * q.y);
                if (q.z != 0.0f) pos = pos + az * q.z;
                dst[v] = {pos, out_col, {u0 + muv[v].x * du, v0 + muv[v].y * dv}};
            }
            dst += verts_per;
            continue;
        }
        const Vector3 c_m_ax = center - ax;
        const Vector3 c_p_ax = center + ax;
        dst[0] = {c_m_ax - ay, out_col, {u0, v0}};
        dst[1] = {c_m_ax + ay, out_col, {u0, v1}};
        dst[2] = {c_p_ax + ay, out_col, {u1, v1}};
        dst[3] = {c_p_ax - ay, out_col, {u1, v0}};
        dst += 4;
    }
    out_verts.set_size_uninit(size_t(dst - out_verts.data()));
    return first_sprite;
}

// Submits particle vertices (one stream, ParticleVert or ParticleVert24) with 16-bit indices: the shared quad index
// buffer for `quads` quads, or `mesh_indices` (Mesh render mode) when given.
void submit_particle_verts(render::Material* mat, render::Texture* override_tex, const render::PropertySheet* pb,
                           const void* verts_data, size_t vert_stride, bool packed_color, size_t quads,
                           size_t mesh_verts = 0, const uint16_t* mesh_indices = nullptr, size_t mesh_index_count = 0) {
    if (!mat) return;
    if (mesh_indices ? (mesh_verts == 0 || mesh_index_count == 0) : quads == 0) return;
    gfx::Buffer* vb = nullptr;
    uint32_t vb_off = 0;
    gfx::Buffer* ib = nullptr;
    uint32_t first_index = 0;
    const size_t verts = mesh_indices ? mesh_verts : quads * 4;
    if (!render::upload_transient_bytes(gfx::BufferKind::Vertex, verts_data, verts * vert_stride, vb, vb_off))
        return;
    if (mesh_indices) {
        uint32_t ib_off = 0;
        if (!render::upload_transient_bytes(gfx::BufferKind::Index, mesh_indices, mesh_index_count * sizeof(uint16_t),
                                            ib, ib_off))
            return;
        first_index = ib_off / 2;
    } else if (!get_quad_index_buffer(quads, ib, first_index)) {
        return;
    }

    static const gfx::VertexAttrib kParticleAttribsF32[3] = {
        {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0},
        {gfx::Semantic::Color, 0, gfx::AttribFormat::Float32, 4, 0, 12},
        {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 2, 0, 28},
    };
    static const gfx::VertexAttrib kParticleAttribsU8[3] = {
        {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0},
        {gfx::Semantic::Color, 0, gfx::AttribFormat::UNorm8, 4, 0, 12},
        {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 2, 0, 16},
    };
    gfx::DrawCall call;
    call.streams[0] = {vb, uint32_t(vert_stride), vb_off};
    call.stream_count = 1;
    call.attribs = packed_color ? kParticleAttribsU8 : kParticleAttribsF32;
    call.attrib_count = 3;
    call.index_buffer = ib;
    call.index32 = false;
    call.first_index = first_index;
    call.index_count = uint32_t(mesh_indices ? mesh_index_count : quads * 6);
    call.topology = gfx::Topology::Triangles;

    const bool has_pb = pb && !pb->all().empty();
    if (!has_pb) {
        render::submit_plain_particle_draw(mat, override_tex, call);
        return;
    }

    const bool need_rc = !mat->props.find(prop_renderer_color());
    const bool need_fl = !mat->props.find(prop_flip());
    static render::PropertySheet overrides;
    overrides = *pb;
    if (!overrides.find(prop_main_tex()) && override_tex) overrides.set_texture(prop_main_tex(), override_tex);
    const float one[4] = {1, 1, 1, 1};
    if (!overrides.find(prop_renderer_color()) && need_rc) overrides.set_vector(prop_renderer_color(), one);
    if (!overrides.find(prop_flip()) && need_fl) overrides.set_vector(prop_flip(), one);
    render::submit_draw_call(mat, &overrides, nullptr, render::Matrix4::identity(), true, call);
}

// Mesh render mode: the renderer's mesh per particle, as many particles as 16-bit indices reach in one draw (the
// first ones in draw order; a mesh of 4 vertices reaches 16,383, as quads do).
template <typename VertT>
void draw_mesh_particles_impl(const ParticleSystemRenderer* r, const ParticleSystem* ps, render::Material* mat,
                              const Frame& f, const CameraBasis& cam, const MeshTemplate& mt, ScratchBuf<VertT>& verts) {
    const size_t nv = mt.nv();
    const size_t max_particles = std::min<size_t>(kMaxBatchQuads * 4 / nv, ps->particles.size());
    if (max_particles == 0) return;
    verts.clear();
    const render::Sprite* first_sprite = append_quads_impl(r, ps, f, cam, max_particles, verts, &mt);
    const size_t drawn = verts.size() / nv;
    if (drawn == 0) return;
    const size_t ni = mt.indices.size();
    g_mesh_indices.set_size_uninit(drawn * ni);
    uint16_t* ix = g_mesh_indices.data();
    for (size_t k = 0; k < drawn; k++) {
        const uint16_t base = uint16_t(k * nv);
        for (size_t i = 0; i < ni; i++) *ix++ = uint16_t(base + mt.indices[i]);
    }
    render::Texture* override_tex =
        (first_sprite && first_sprite->texture && !first_sprite->texture->is_destroyed()) ? first_sprite->texture
                                                                                         : nullptr;
    submit_particle_verts(mat, override_tex, r->property_block_if_any(), verts.data(), sizeof(VertT),
                          std::is_same_v<VertT, ParticleVert24>, 0, verts.size(), g_mesh_indices.data(),
                          g_mesh_indices.size());
}

void draw_mesh_particles(const ParticleSystemRenderer* r, const ParticleSystem* ps, render::Material* mat,
                         const Frame& f, const CameraBasis& cam, bool use_u8) {
    const MeshTemplate* mt = mesh_template(r);
    if (!mt) return;  // no mesh, or one that can't be drawn (logged once): Unity draws nothing without a mesh
    if (use_u8) draw_mesh_particles_impl(r, ps, mat, f, cam, *mt, g_verts24);
    else draw_mesh_particles_impl(r, ps, mat, f, cam, *mt, g_verts);
}

}  // namespace

ParticleBatchKey particle_batch_key(const ParticleSystemRenderer* r) {
    ParticleBatchKey k;
    if (!r || r->is_destroyed() || !r->enabled || r->force_rendering_off || r->render_mode == 4 || r->render_mode == 5)
        return k;
    if (!r->game_object || r->game_object->is_destroyed() || r->persistent_asset) return k;
    if (!player::active_in_hierarchy(r->game_object)) return k;
    if (const render::PropertySheet* pb = r->property_block_if_any(); pb && !pb->all().empty()) return k;
    const ParticleSystem* ps = system_of(r);
    if (!ps || ps->particles.empty()) return k;
    render::Material* mat = r->active_material(0);
    if (!mat || mat->is_destroyed() || !mat->shader || mat->shader->is_destroyed() || !mat->shader->data) return k;
    if (!render::material_has_drawable_pass(mat, true)) return k;
    const TextureSheetModule& ts = ps->cfg().texture_sheet.get();
    render::Texture* override_tex = nullptr;
    if (ts.enabled && ts.mode == 1 && !ts.sprite_ids.empty()) {
        ensure_sprite_sheet_cache(ts);
        if (const render::Sprite* sp = ts.cache_first_sprite; sp && sp->texture && !sp->texture->is_destroyed())
            override_tex = sp->texture;
    }
    k.mat = mat;
    k.override_tex = override_tex;
    k.mask_interaction = r->mask_interaction;
    k.ok = true;
    return k;
}

void draw_renderer(const ParticleSystemRenderer* r) {
    if (!renderer_visible(r)) return;
    ParticleSystem* ps = system_of(r);
    render::Material* mat = r->active_material(0);
    if (!mat || !mat->shader || mat->shader->is_destroyed() || !mat->shader->data) return;
    if (!render::material_has_drawable_pass(mat, true)) return;
    Frame f;
    if (!make_render_frame(ps, r->render_alignment, f)) return;
    const CameraBasis cam = camera_basis(render::current_camera());
    const bool use_u8 = system_uses_unorm8_color(ps->cfg());
    if (r->render_mode == 4) {
        draw_mesh_particles(r, ps, mat, f, cam, use_u8);
        return;
    }
    const render::Sprite* first_sprite = nullptr;
    size_t quads = 0;
    if (use_u8) {
        g_verts24.clear();
        first_sprite = append_quads_impl(r, ps, f, cam, kMaxBatchQuads, g_verts24);
        quads = g_verts24.size() / 4;
    } else {
        g_verts.clear();
        first_sprite = append_quads_impl(r, ps, f, cam, kMaxBatchQuads, g_verts);
        quads = g_verts.size() / 4;
    }
    if (quads == 0) return;
    render::Texture* override_tex =
        (first_sprite && first_sprite->texture && !first_sprite->texture->is_destroyed()) ? first_sprite->texture
                                                                                         : nullptr;
    if (use_u8) {
        submit_particle_verts(mat, override_tex, r->property_block_if_any(), g_verts24.data(), sizeof(ParticleVert24),
                              true, quads);
    } else {
        submit_particle_verts(mat, override_tex, r->property_block_if_any(), g_verts.data(), sizeof(ParticleVert), false,
                              quads);
    }
}

void draw_renderer_batch(const ParticleSystemRenderer* const* list, size_t count,
                         const ParticleBatchKey* precomputed_key) {
    if (!list || count == 0) return;
    if (count == 1) {
        draw_renderer(list[0]);
        return;
    }
    const ParticleBatchKey k0 = precomputed_key ? *precomputed_key : particle_batch_key(list[0]);
    if (!k0.ok) {
        for (size_t i = 0; i < count; i++) draw_renderer(list[i]);
        return;
    }
    const CameraBasis cam = camera_basis(render::current_camera());
    bool all_u8 = true;
    for (size_t i = 0; i < count; i++) {
        const ParticleSystem* ps = system_of(list[i]);
        if (ps && !ps->particles.empty() && !system_uses_unorm8_color(ps->cfg())) {
            all_u8 = false;
            break;
        }
    }
    if (all_u8) {
        g_verts24.clear();
        for (size_t i = 0; i < count; i++) {
            const ParticleSystemRenderer* r = list[i];
            ParticleSystem* ps = system_of(r);
            if (!ps || ps->particles.empty()) continue;
            Frame f;
            if (!make_render_frame(ps, r->render_alignment, f)) continue;
            const size_t n = std::min<size_t>(ps->particles.size(), kMaxBatchQuads);
            if (g_verts24.size() / 4 + n > kMaxBatchQuads && !g_verts24.empty()) {
                submit_particle_verts(k0.mat, k0.override_tex, nullptr, g_verts24.data(), sizeof(ParticleVert24), true,
                                      g_verts24.size() / 4);
                g_verts24.clear();
            }
            append_quads_impl(r, ps, f, cam, n, g_verts24);
        }
        const size_t quads = g_verts24.size() / 4;
        if (quads > 0) {
            submit_particle_verts(k0.mat, k0.override_tex, nullptr, g_verts24.data(), sizeof(ParticleVert24), true,
                                  quads);
        }
        return;
    }
    g_verts.clear();
    for (size_t i = 0; i < count; i++) {
        const ParticleSystemRenderer* r = list[i];
        ParticleSystem* ps = system_of(r);
        if (!ps || ps->particles.empty()) continue;
        Frame f;
        if (!make_render_frame(ps, r->render_alignment, f)) continue;
        const size_t n = std::min<size_t>(ps->particles.size(), kMaxBatchQuads);
        if (g_verts.size() / 4 + n > kMaxBatchQuads && !g_verts.empty()) {
            submit_particle_verts(k0.mat, k0.override_tex, nullptr, g_verts.data(), sizeof(ParticleVert), false,
                                  g_verts.size() / 4);
            g_verts.clear();
        }
        append_quads_impl(r, ps, f, cam, n, g_verts);
    }
    const size_t quads = g_verts.size() / 4;
    if (quads > 0) submit_particle_verts(k0.mat, k0.override_tex, nullptr, g_verts.data(), sizeof(ParticleVert), false, quads);
}

bool bake_mesh(const ParticleSystemRenderer* r, const Camera* camera, int32_t options, render::Mesh* out) {
    if (!out) return false;
    out->clear(false);
    // Unlike drawing, baking ignores whether the renderer is enabled (UI particle components turn the renderers off
    // and bake them themselves).
    if (!r || r->is_destroyed() || r->render_mode == 5) return true;
    ParticleSystem* ps = system_of(r);
    if (!ps || ps->particles.empty()) return true;
    const Transform* t = r->game_object ? r->game_object->transform() : nullptr;
    if (!t) return true;
    const MeshTemplate* mt = r->render_mode == 4 ? mesh_template(r) : nullptr;
    if (r->render_mode == 4 && !mt) return true;
    Frame f;
    if (!make_render_frame(ps, r->render_alignment, f)) return true;
    g_verts.clear();
    append_quads_impl(r, ps, f, camera_basis(camera), mt ? kMaxBatchQuads * 4 / mt->nv() : kMaxBatchQuads, g_verts,
                      mt);
    const size_t nv = g_verts.size();
    if (nv == 0) return true;
    static std::vector<Vector3> pos;
    static std::vector<Vector2> uv;
    static std::vector<uint8_t> colors;
    pos.resize(nv);
    uv.resize(nv);
    colors.resize(nv * 4);
    // The vertices are built in world space; take out what the options leave out of the transform.
    const bool with_position = (options & 2) != 0, with_rotation_scale = (options & 1) != 0;
    const Vector3 origin = (!with_position || !with_rotation_scale) ? t->position() : Vector3{0, 0, 0};
    const render::Matrix4 to_local =
        (!with_position || !with_rotation_scale) ? render::transform_local_to_world(t).inverse()
                                                 : render::Matrix4::identity();
    for (size_t i = 0; i < nv; i++) {
        Vector3 v = g_verts[i].pos;
        if (!with_position || !with_rotation_scale) {
            if (with_rotation_scale) v = v - origin;        // rotated and scaled, about the origin
            else if (with_position) v = to_local.vector(v);  // world position without rotation/scale
            else v = to_local.point(v);                      // local space
        }
        pos[i] = v;
        uv[i] = g_verts[i].uv;
        const Color& c = g_verts[i].col;
        const float ch[4] = {c.r, c.g, c.b, c.a};
        for (int k = 0; k < 4; k++) colors[i * 4 + k] = uint8_t(std::lround(std::clamp(ch[k], 0.0f, 1.0f) * 255.0f));
    }
    static std::vector<uint32_t> indices;
    if (mt) {
        const size_t per = mt->nv(), ni = mt->indices.size();
        indices.resize(nv / per * ni);
        for (size_t k = 0; k < nv / per; k++)
            for (size_t i = 0; i < ni; i++) indices[k * ni + i] = uint32_t(k * per + mt->indices[i]);
    } else {
        indices.resize(nv / 4 * 6);
    }
    for (size_t q = 0; !mt && q < nv / 4; q++) {
        const uint32_t b = uint32_t(q * 4);
        uint32_t* ix = &indices[q * 6];
        ix[0] = b; ix[1] = b + 1; ix[2] = b + 2;
        ix[3] = b; ix[4] = b + 2; ix[5] = b + 3;
    }
    out->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos.data()), int(nv), true);
    out->set_channel(3, gfx::AttribFormat::UNorm8, 4, colors.data(), int(nv));
    out->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(uv.data()), int(nv));
    out->set_indices(-1, 0, indices.data(), int(indices.size()), true, 0);
    return true;
}

}  // namespace radical::particles
