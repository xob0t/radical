// ParticleSystemRenderer builds world-space vertices on the CPU for drawing and BakeMesh. Compatible billboard
// renderers can batch together. Mesh mode repeats the renderer's mesh in a separate indexed draw.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <type_traits>

// Rendering/culling-only ARM NEONv1 paths (renderer_world_bounds & ParticleFrustum::intersects_sphere).
// Kept strictly out of simulation to avoid ARMv7 NEON forced-FTZ simulation drift.
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#define RADICAL_PARTICLES_NEON 1
#else
#define RADICAL_PARTICLES_NEON 0
#endif

#include "core/env_switch.h"
#include "core/log.h"
#include "particles/internal.h"
#include "player/active.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/geometry_pool.h"
#include "render/instancing.h"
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

// Draw-time random salts live in particles/internal.h (DrawSalt) so render.cpp and GetCurrentSize*/Color agree.

// Interleaved particle vertices (single GPU stream; uploaded directly to transient vertex ring).
// Systems whose active color sources stay within LDR [0, 1] use 24-byte ParticleVert24 (UNorm8 RGBA);
// systems with HDR (> 1.0) or negative color stops and BakeMesh use 36-byte ParticleVert.
struct ParticleVert {
    Vector3 pos;
    Color col;
    Vector2 uv;
};
static_assert(sizeof(ParticleVert) == 36, "ParticleVert must be tightly packed");
static_assert(offsetof(ParticleVert, pos) == 0);
static_assert(offsetof(ParticleVert, col) == 12);
static_assert(offsetof(ParticleVert, uv) == 28);

// Legacy deferred passes consume world-space normals in both their base and final vertex programs.
struct LitParticleVert {
    Vector3 pos;
    Color col;
    Vector2 uv;
    Vector3 normal{};
};
static_assert(offsetof(LitParticleVert, normal) == sizeof(ParticleVert));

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

inline bool color_is_ldr(const Color& c) {
    return c.r >= 0.0f && c.r <= 1.0f && c.g >= 0.0f && c.g <= 1.0f && c.b >= 0.0f && c.b <= 1.0f &&
           c.a >= 0.0f && c.a <= 1.0f;
}

bool gradient_is_ldr(const Gradient& g) {
    const int nc = std::clamp<int>(g.color_count, 1, 8);
    for (int i = 0; i < nc; ++i) {
        const Color& c = g.colors[i];
        if (!(c.r >= 0.0f && c.r <= 1.0f && c.g >= 0.0f && c.g <= 1.0f && c.b >= 0.0f && c.b <= 1.0f))
            return false;
    }
    const int na = std::clamp<int>(g.alpha_count, 1, 8);
    for (int i = 0; i < na; ++i) {
        if (!(g.alphas[i] >= 0.0f && g.alphas[i] <= 1.0f)) return false;
    }
    return true;
}

bool min_max_gradient_is_ldr(const MinMaxGradient& mg) {
    switch (mg.mode) {
        case kColor: return color_is_ldr(mg.max_color);
        case kGradient: return gradient_is_ldr(mg.max_gradient());
        case kTwoColors: return color_is_ldr(mg.min_color) && color_is_ldr(mg.max_color);
        case kTwoGradients: return gradient_is_ldr(mg.min_gradient()) && gradient_is_ldr(mg.max_gradient());
        default: return gradient_is_ldr(mg.max_gradient());  // kRandomColor
    }
}

inline uint32_t pack_unorm8_color(const Color& c) {
    auto b = [](float v) -> uint32_t {
        return v > 0.0f ? (v < 1.0f ? uint32_t(v * 255.0f + 0.5f) : 255u) : 0u;
    };
    return b(c.r) | (b(c.g) << 8) | (b(c.b) << 16) | (b(c.a) << 24);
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
    uint32_t first;
    uint32_t second;
    bool operator<(const SortKey& o) const { return first != o.first ? first < o.first : second < o.second; }

    // Order IEEE floats as unsigned integers. Both signed zeros tie, invalid keys sort last.
    static uint32_t ordered(float key) {
        uint32_t bits;
        std::memcpy(&bits, &key, sizeof(bits));
        if ((bits << 1) == 0) bits = 0;
        if ((bits & 0x7fffffffu) > 0x7f800000u) return UINT32_MAX;
        return bits ^ ((bits >> 31) ? UINT32_MAX : 0x80000000u);
    }
};

// Input indices increase strictly, so a stable sort on the primary key preserves the tie break.
// Use byte passes for large disordered bursts and keep small draws off the extra scratch buffer.
void sort_particles(SortKey* keys, size_t count) {
    size_t i = 1;
    while (i < count && keys[i - 1].first <= keys[i].first) ++i;
    if (i >= count) return;
    if (count < 512) {
        std::sort(keys, keys + count);
        return;
    }
    static ScratchBuf<SortKey> scratch;
    scratch.ensure(count);
    SortKey* dst = scratch.data();
    for (unsigned shift = 0; shift < 32; shift += 8) {
        uint32_t offsets[256]{};
        for (size_t j = 0; j < count; ++j) ++offsets[(keys[j].first >> shift) & 255u];
        uint32_t sum = 0;
        for (auto& offset : offsets) {
            const uint32_t n = offset;
            offset = sum;
            sum += n;
        }
        for (size_t j = 0; j < count; ++j) dst[offsets[(keys[j].first >> shift) & 255u]++] = keys[j];
        std::swap(keys, dst);  // Four passes finish in the original buffer.
    }
}

struct SortedParticlePrep {
    uint32_t idx;
    float t;
    float sx;
    float sy;
    Vector3 wp;
    Vector3 wvel;
    float speed;
};

// Reused across draws: no allocation once warm.
std::vector<uint16_t> g_indices;
ScratchBuf<SortKey> g_keys;  // (sort key, particle or prep index)
ScratchBuf<SortedParticlePrep> g_sorted_prep;
ScratchBuf<ParticleVert> g_verts;
ScratchBuf<ParticleVert24> g_verts24;

// Cache the mesh by instance id and revision. Submesh 0 supplies triangles or quads, split into triangles.
// Each particle scales the vertices along its right, up and cross(right, up) axes and maps UV0 into its texture
// sheet frame. The particle supplies the colour. Mesh vertex colours are ignored.
struct MeshTemplate {
    int32_t mesh_id = 0;
    uint64_t revision = 0;
    bool ok = false;
    bool has_z = false;
    float max_abs_x = 0.0f;
    float max_abs_y = 0.0f;
    float max_abs_z = 0.0f;
    std::vector<Vector3> pos;
    std::vector<Vector3> normals;
    std::vector<Vector2> uv;
    std::vector<uint16_t> indices;
    gfx::Device* vb_dev = nullptr;
    std::unique_ptr<gfx::Buffer> vb;  // One local-space template, shared by every instance.
    // Cached static GPU index buffer holding repeated submesh-0 indices for `ib_cap_instances` particles.
    gfx::Device* ib_dev = nullptr;
    std::unique_ptr<gfx::Buffer> ib;
    size_t ib_cap_instances = 0;
    size_t nv() const { return pos.size(); }
};
// The last few meshes drawn (a scene rarely has more than a handful of particle meshes), least recently used out.
constexpr size_t kMeshTemplates = 8;
MeshTemplate g_mesh_templates[kMeshTemplates];
uint64_t g_mesh_template_use[kMeshTemplates] = {};
uint64_t g_mesh_template_clock = 0;
ScratchBuf<uint16_t> g_mesh_indices;

MeshTemplate* mesh_template(const ParticleSystemRenderer* r) {
    render::Mesh* m = r->mesh_id ? fast_object_cast<render::Mesh>(find_object(r->mesh_id)) : nullptr;
    if (!m || m->is_destroyed()) return nullptr;
    size_t slot = 0;
    size_t same_mesh_slot = kMeshTemplates;
    for (size_t i = 0; i < kMeshTemplates; i++) {
        MeshTemplate& c = g_mesh_templates[i];
        if (c.mesh_id == m->instance_id) {
            if (c.revision == m->revision()) {
                g_mesh_template_use[i] = ++g_mesh_template_clock;
                return c.ok ? &c : nullptr;
            }
            same_mesh_slot = i;
        }
        if (g_mesh_template_use[i] < g_mesh_template_use[slot]) slot = i;
    }
    if (same_mesh_slot < kMeshTemplates) slot = same_mesh_slot;
    g_mesh_template_use[slot] = ++g_mesh_template_clock;
    MeshTemplate& t = g_mesh_templates[slot];
    if (t.ib || t.vb) render::flush_legacy_prepass();
    t = MeshTemplate{};
    t.mesh_id = m->instance_id;
    t.revision = m->revision();
    std::vector<uint8_t> pos_bytes, uv_bytes;
    std::vector<uint32_t> idx;
    const int nv = m->vertex_count();
    const int topo = m->topology(0);
    if (nv <= 0 || nv > 65535 || (topo != 0 && topo != 2) || !m->ensure_cpu_data() ||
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
    for (const Vector3& p : t.pos) {
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) {
            t.has_z = true;
            t.max_abs_x = t.max_abs_y = t.max_abs_z = std::numeric_limits<float>::infinity();
            break;
        }
        if (p.z != 0.0f) t.has_z = true;
        t.max_abs_x = std::max(t.max_abs_x, std::fabs(p.x));
        t.max_abs_y = std::max(t.max_abs_y, std::fabs(p.y));
        t.max_abs_z = std::max(t.max_abs_z, std::fabs(p.z));
    }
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

// Populate only on the first deferred draw of a mesh revision. Procedural meshes may omit normals.
void ensure_mesh_normals(MeshTemplate& mt) {
    if (!mt.normals.empty()) return;
    mt.normals.resize(mt.nv());
    auto* mesh = fast_object_cast<render::Mesh>(find_object(mt.mesh_id));
    std::vector<uint8_t> bytes;
    if (mesh && mesh->has_channel(1) && mesh->ensure_cpu_data() &&
        mesh->read_channel(1, gfx::AttribFormat::Float32, 3, bytes) &&
        bytes.size() == mt.nv() * sizeof(Vector3)) {
        std::memcpy(mt.normals.data(), bytes.data(), bytes.size());
        return;
    }
    for (size_t i = 0; i < mt.indices.size(); i += 3) {
        const auto* ix = &mt.indices[i];
        const Vector3 a = mt.pos[ix[0]];
        const Vector3 n = cross(mt.pos[ix[1]] - a, mt.pos[ix[2]] - a);
        for (int k = 0; k < 3; ++k) mt.normals[ix[k]] = mt.normals[ix[k]] + n;
    }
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
        if (gfx::Buffer* b = render::geometry::buffer(gfx::BufferKind::Index, g_quad_ib.span)) {
            out_buf = b;
            out_first_index = g_quad_ib.span.offset / 2;
            return true;
        }
    }
    if (g_quad_ib.dev != dev ||
        (g_quad_ib.span.valid() && !render::geometry::buffer(gfx::BufferKind::Index, g_quad_ib.span))) {
        g_quad_ib = {};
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
            if (gfx::Buffer* b = render::geometry::buffer(gfx::BufferKind::Index, g_quad_ib.span)) {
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

bool get_mesh_index_buffer(MeshTemplate& mt, size_t instances, gfx::Buffer*& out_buf, uint32_t& out_first_index,
                           bool& out_transient) {
    out_buf = nullptr;
    out_first_index = 0;
    out_transient = false;
    gfx::Device* dev = render::device();
    const size_t nv = mt.nv();
    const size_t ni = mt.indices.size();
    if (!dev || instances == 0 || nv == 0 || ni == 0) return false;
    const size_t max_instances = 65535u / nv;
    if (instances > max_instances) return false;

    if (mt.ib && mt.ib_dev == dev && mt.ib_cap_instances >= instances) {
        out_buf = mt.ib.get();
        out_first_index = 0;
        return true;
    }

    if (mt.ib && mt.ib_dev != dev) {
        render::flush_legacy_prepass();
        mt.ib.reset();
        mt.ib_dev = nullptr;
        mt.ib_cap_instances = 0;
    }

    size_t want_instances = instances == 1 ? 1 : std::max<size_t>(16, mt.ib_cap_instances);
    while (want_instances < instances && want_instances < max_instances) want_instances *= 2;
    want_instances = std::min(want_instances, max_instances);

    g_mesh_indices.set_size_uninit(want_instances * ni);
    uint16_t* ix = g_mesh_indices.data();
    const uint16_t* src = mt.indices.data();
    for (size_t k = 0; k < want_instances; ++k) {
        const uint16_t base = uint16_t(k * nv);
        for (size_t i = 0; i < ni; ++i) *ix++ = uint16_t(base + src[i]);
    }

    if (auto buf = dev->create_buffer(gfx::BufferKind::Index, want_instances * ni * sizeof(uint16_t),
                                      g_mesh_indices.data(), gfx::BufferUsage::Static)) {
        if (mt.ib) render::flush_legacy_prepass();
        mt.ib = std::move(buf);
        mt.ib_dev = dev;
        mt.ib_cap_instances = want_instances;
        out_buf = mt.ib.get();
        out_first_index = 0;
        return true;
    }

    // Fallback to transient index ring if static GPU buffer allocation failed.
    uint32_t ib_off = 0;
    if (!render::upload_transient_bytes(gfx::BufferKind::Index, g_mesh_indices.data(),
                                        instances * ni * sizeof(uint16_t), out_buf, ib_off))
        return false;
    out_first_index = ib_off / 2;
    out_transient = true;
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

// Shared by bounds, the sorted cull pass and vertex expansion. Keep the two multiplies in
// module order: folding them into a single scale changes rounding at frustum edges.
struct PreparedSize {
    const MinMaxCurve& x;
    const MinMaxCurve& y;
    bool separate, varies, random_x, random_y, constant;

    template <typename Module>
    explicit PreparedSize(const Module& m)
        : x(m.x), y(m.y), separate(m.separate_axes),
          varies(m.enabled && (x.varies() || (separate && y.varies()))),
          random_x(x.needs_random()), random_y(separate && y.needs_random()),
          constant(x.mode == kConstant && (!separate || y.mode == kConstant)) {}

    template <DrawSalt X, DrawSalt Y>
    [[gnu::always_inline]] void apply(float t, uint32_t seed, float& sx, float& sy) const {
        if (constant) {
            sx *= x.scalar;
            sy *= separate ? y.scalar : x.scalar;
            return;
        }
        const float mx = x.eval(t, random_x ? rand01(seed, X) : 0.0f);
        sx *= mx;
        sy *= separate ? y.eval(t, random_y ? rand01(seed, Y) : 0.0f) : mx;
    }
};

struct ParticleSize {
    const SizeModule& life;
    const SizeBySpeedModule& speed;
    PreparedSize by_life, by_speed;

    ParticleSize(const SizeModule& l, const SizeBySpeedModule& s)
        : life(l), speed(s), by_life(l), by_speed(s) {}

    [[gnu::always_inline]] void apply(float t, float velocity, uint32_t seed, float& sx, float& sy) const {
        if (life.enabled) by_life.apply<kSaltSizeX, kSaltSizeY>(t, seed, sx, sy);
        if (speed.enabled) {
            const float fr = by_speed.varies ? speed_fraction(velocity, speed.range) : 0.0f;
            by_speed.apply<kSaltSizeSpeedX, kSaltSizeSpeedY>(fr, seed, sx, sy);
        }
    }
};

inline const render::Sprite* live_sprite(int32_t id) {
    if (!id) return nullptr;
    Object* o = find_object(id);
    return (o && !o->is_destroyed() && o->class_id == ClassID::Sprite) ? static_cast<const render::Sprite*>(o) : nullptr;
}

struct CameraBasis {
    Vector3 pos{0, 0, 0}, right{1, 0, 0}, up{0, 1, 0}, forward{0, 0, 1};
    bool ortho = true;
    float ortho_size = 5, tan_half_fov = 0.577f;
};

inline bool is_identity_rotation(const Quaternion& q) {
    return q.x == 0.0f && q.y == 0.0f && q.z == 0.0f && std::isfinite(q.w) && q.w != 0.0f;
}

CameraBasis camera_basis_from_pose(const Camera* cam, const Vector3& pos, const Quaternion& q) {
    CameraBasis b;
    if (!cam) return b;
    b.ortho = cam->orthographic;
    b.ortho_size = cam->orthographic_size;
    if (!b.ortho) b.tan_half_fov = std::tan(cam->field_of_view * 0.5f * 3.14159265f / 180.0f);
    b.pos = pos;
    if (!is_identity_rotation(q)) {
        b.right = rotate(q, Vector3{1, 0, 0});
        b.up = rotate(q, Vector3{0, 1, 0});
        b.forward = rotate(q, Vector3{0, 0, 1});
    }
    return b;
}

CameraBasis camera_basis(const Camera* cam) {
    if (!cam) return CameraBasis{};
    const Transform* t = cam->game_object ? cam->game_object->transform() : nullptr;
    const Vector3 pos = t ? t->position() : Vector3{0, 0, 0};
    const Quaternion q = t ? t->rotation() : Quaternion{0, 0, 0, 1};
    return camera_basis_from_pose(cam, pos, q);
}

int g_particle_frustum_cull_override = -1;
ParticleCullStats g_cull_stats;

bool particle_frustum_cull_enabled() {
    if (g_particle_frustum_cull_override >= 0) return g_particle_frustum_cull_override != 0;
    static int on = -1;
    if (on < 0) {
        const bool global_cull = env_switch("RADICAL_FRUSTUM_CULL", true);
        const bool particle_cull = env_switch("RADICAL_PARTICLE_FRUSTUM_CULL", true);
        on = (global_cull && particle_cull) ? 1 : 0;
        if (!particle_cull) RLOG("particles", "per-particle frustum culling off (RADICAL_PARTICLE_FRUSTUM_CULL=0)");
    }
    return on != 0;
}

// Camera clip frustum in world space for conservative per-particle bounding-sphere culling.
struct ParticleFrustum {
    struct Plane {
        float a = 0, b = 0, c = 0, d = 0;
        bool operator==(const Plane& o) const { return a == o.a && b == o.b && c == o.c && d == o.d; }
    };
    Plane planes[6];
#if RADICAL_PARTICLES_NEON
    // SoA layout of the 6 clip planes (planes 4..5 duplicated in 6..7) for 4-wide NEONv1 sphere testing.
    alignas(16) float pa[8]{};
    alignas(16) float pb[8]{};
    alignas(16) float pc[8]{};
    alignas(16) float pd[8]{};
#endif
    float min_x = 0, max_x = 0;
    float min_y = 0, max_y = 0;
    float min_z = 0, max_z = 0;
    bool valid = false;
    bool ortho_axis_aligned = false;

    static ParticleFrustum from_camera(const Camera* cam, const Vector3* known_pos = nullptr,
                                       const Quaternion* known_rot = nullptr) {
        ParticleFrustum f;
        if (!cam || !particle_frustum_cull_enabled()) return f;

        // Fast path for axis-aligned 2D orthographic cameras: compute world AABB directly without
        // Matrix4::inverse(), 4x4 projection*view multiply, or 6 plane normalizations (sqrt + div).
        if (cam->orthographic) {
            const Transform* t = cam->game_object ? cam->game_object->transform() : nullptr;
            const Quaternion q = known_rot ? *known_rot : (t ? t->rotation() : Quaternion{0, 0, 0, 1});
            if (is_identity_rotation(q)) {
                const Vector3 pos = known_pos ? *known_pos : (t ? t->position() : Vector3{0, 0, 0});
                const float s = cam->orthographic_size;
                const float aspect = render::camera_aspect(cam);
                const float n = cam->near_clip;
                const float fc = cam->far_clip;
                if (std::isfinite(s) && s != 0.0f && std::isfinite(aspect) && aspect != 0.0f &&
                    std::isfinite(n) && std::isfinite(fc) && n != fc && std::isfinite(fc - n) &&
                    std::isfinite(pos.x) && std::isfinite(pos.y) && std::isfinite(pos.z)) {
                    const float hw = std::fabs(s * aspect);
                    const float hh = std::fabs(s);
                    const float x0 = pos.x - hw, x1 = pos.x + hw;
                    const float y0 = pos.y - hh, y1 = pos.y + hh;
                    const float z0 = pos.z + n, z1 = pos.z + fc;
                    if (hw > 0.0f && hh > 0.0f && std::isfinite(x0) && std::isfinite(x1) && std::isfinite(y0) &&
                        std::isfinite(y1) && std::isfinite(z0) && std::isfinite(z1)) {
                        f.valid = true;
                        f.ortho_axis_aligned = true;
                        f.min_x = x0;
                        f.max_x = x1;
                        f.min_y = y0;
                        f.max_y = y1;
                        f.min_z = std::min(z0, z1);
                        f.max_z = std::max(z0, z1);
                        ++g_cull_stats.frustum_ortho_fast;
                        return f;
                    }
                }
            }
        }

        const render::Matrix4 vp = render::camera_projection(cam) * render::camera_world_to_camera(cam);
        const float r0[4] = {vp.at(0, 0), vp.at(0, 1), vp.at(0, 2), vp.at(0, 3)};
        const float r1[4] = {vp.at(1, 0), vp.at(1, 1), vp.at(1, 2), vp.at(1, 3)};
        const float r2[4] = {vp.at(2, 0), vp.at(2, 1), vp.at(2, 2), vp.at(2, 3)};
        const float r3[4] = {vp.at(3, 0), vp.at(3, 1), vp.at(3, 2), vp.at(3, 3)};

        // Check axis-aligned orthographic VP before normalizing 6 planes (planes[] are unread when ortho_axis_aligned).
        if (r3[0] == 0.0f && r3[1] == 0.0f && r3[2] == 0.0f && r3[3] == 1.0f && r0[1] == 0.0f && r0[2] == 0.0f &&
            r1[0] == 0.0f && r1[2] == 0.0f && r2[0] == 0.0f && r2[1] == 0.0f && std::isfinite(r0[0]) &&
            std::isfinite(r1[1]) && std::isfinite(r2[2]) && r0[0] != 0.0f && r1[1] != 0.0f && r2[2] != 0.0f) {
            const float x0 = (-1.0f - r0[3]) / r0[0], x1 = (1.0f - r0[3]) / r0[0];
            const float y0 = (-1.0f - r1[3]) / r1[1], y1 = (1.0f - r1[3]) / r1[1];
            const float z0 = (-1.0f - r2[3]) / r2[2], z1 = (1.0f - r2[3]) / r2[2];
            if (std::isfinite(x0) && std::isfinite(x1) && std::isfinite(y0) && std::isfinite(y1) &&
                std::isfinite(z0) && std::isfinite(z1)) {
                f.valid = true;
                f.ortho_axis_aligned = true;
                f.min_x = std::min(x0, x1);
                f.max_x = std::max(x0, x1);
                f.min_y = std::min(y0, y1);
                f.max_y = std::max(y0, y1);
                f.min_z = std::min(z0, z1);
                f.max_z = std::max(z0, z1);
                ++g_cull_stats.frustum_ortho_fast;
                return f;
            }
        }

        auto make_plane = [](float a, float b, float c, float d, bool& ok) -> Plane {
            const float len2 = a * a + b * b + c * c;
            if (!std::isfinite(a) || !std::isfinite(b) || !std::isfinite(c) || !std::isfinite(d) ||
                !std::isfinite(len2) || !(len2 > 0.0f)) {
                ok = false;
                return {};
            }
            const float inv = 1.0f / std::sqrt(len2);
            const float dn = d * inv;
            if (!std::isfinite(inv) || !std::isfinite(dn)) {
                ok = false;
                return {};
            }
            return {a * inv, b * inv, c * inv, dn};
        };
        bool ok = true;
        f.planes[0] = make_plane(r3[0] + r0[0], r3[1] + r0[1], r3[2] + r0[2], r3[3] + r0[3], ok);
        f.planes[1] = make_plane(r3[0] - r0[0], r3[1] - r0[1], r3[2] - r0[2], r3[3] - r0[3], ok);
        f.planes[2] = make_plane(r3[0] + r1[0], r3[1] + r1[1], r3[2] + r1[2], r3[3] + r1[3], ok);
        f.planes[3] = make_plane(r3[0] - r1[0], r3[1] - r1[1], r3[2] - r1[2], r3[3] - r1[3], ok);
        f.planes[4] = make_plane(r3[0] + r2[0], r3[1] + r2[1], r3[2] + r2[2], r3[3] + r2[3], ok);
        f.planes[5] = make_plane(r3[0] - r2[0], r3[1] - r2[1], r3[2] - r2[2], r3[3] - r2[3], ok);
        if (!ok) return ParticleFrustum{};
#if RADICAL_PARTICLES_NEON
        for (int i = 0; i < 6; ++i) {
            f.pa[i] = f.planes[i].a;
            f.pb[i] = f.planes[i].b;
            f.pc[i] = f.planes[i].c;
            f.pd[i] = f.planes[i].d;
        }
        for (int i = 6; i < 8; ++i) {
            f.pa[i] = f.planes[5].a;
            f.pb[i] = f.planes[5].b;
            f.pc[i] = f.planes[5].c;
            f.pd[i] = f.planes[5].d;
        }
#endif
        f.valid = true;
        return f;
    }

    bool intersects_sphere(const Vector3& wp, float rad) const {
        if (!valid) return true;
        if (!std::isfinite(wp.x) || !std::isfinite(wp.y) || !std::isfinite(wp.z) || !std::isfinite(rad)) return true;
        if (ortho_axis_aligned) {
            return (wp.x + rad >= min_x) && (wp.x - rad <= max_x) && (wp.y + rad >= min_y) &&
                   (wp.y - rad <= max_y) && (wp.z + rad >= min_z) && (wp.z - rad <= max_z);
        }
#if RADICAL_PARTICLES_NEON
        const float32x4_t vx = vdupq_n_f32(wp.x);
        const float32x4_t vy = vdupq_n_f32(wp.y);
        const float32x4_t vz = vdupq_n_f32(wp.z);
        const float32x4_t vrad = vdupq_n_f32(rad);
        const float32x4_t vzero = vdupq_n_f32(0.0f);
        // Exact left-to-right IEEE-754 float32 rounding (no FMA): (((a*x + b*y) + c*z) + d) + rad < 0.0f
        float32x4_t d0 = vaddq_f32(vmulq_f32(vld1q_f32(pa + 0), vx), vmulq_f32(vld1q_f32(pb + 0), vy));
        d0 = vaddq_f32(d0, vmulq_f32(vld1q_f32(pc + 0), vz));
        d0 = vaddq_f32(vaddq_f32(d0, vld1q_f32(pd + 0)), vrad);
        float32x4_t d1 = vaddq_f32(vmulq_f32(vld1q_f32(pa + 4), vx), vmulq_f32(vld1q_f32(pb + 4), vy));
        d1 = vaddq_f32(d1, vmulq_f32(vld1q_f32(pc + 4), vz));
        d1 = vaddq_f32(vaddq_f32(d1, vld1q_f32(pd + 4)), vrad);
        const uint32x4_t miss = vorrq_u32(vcltq_f32(d0, vzero), vcltq_f32(d1, vzero));
        const uint32x2_t m2 = vorr_u32(vget_low_u32(miss), vget_high_u32(miss));
        const uint32x2_t m1 = vpmax_u32(m2, m2);
        return vget_lane_u32(m1, 0) == 0u;
#else
        for (int i = 0; i < 6; ++i) {
            const Plane& p = planes[i];
            if (p.a * wp.x + p.b * wp.y + p.c * wp.z + p.d + rad < 0.0f) return false;
        }
        return true;
#endif
    }

    bool operator==(const ParticleFrustum& o) const {
        if (valid != o.valid || ortho_axis_aligned != o.ortho_axis_aligned) return false;
        if (!valid) return true;
        if (ortho_axis_aligned) {
            return min_x == o.min_x && max_x == o.max_x && min_y == o.min_y && max_y == o.max_y &&
                   min_z == o.min_z && max_z == o.max_z;
        }
        for (int i = 0; i < 6; ++i)
            if (!(planes[i] == o.planes[i])) return false;
        return true;
    }
};

// Per-camera cache for CameraBasis + ParticleFrustum across emitters in the same camera pass.
struct CachedCameraView {
    const Camera* cam = nullptr;
    int32_t cam_id = 0;
    const Transform* cam_t = nullptr;
    uint64_t tgen = 0;
    uint64_t cam_t_ver = 0;
    bool cull_on = false;
    bool ortho = false;
    float ortho_size = 0.0f;
    float fov = 0.0f;
    float near_clip = 0.0f;
    float far_clip = 0.0f;
    float raw_aspect = 0.0f;
    Rect rect{0, 0, 0, 0};
    bool to_texture = false;
    int target_w = 0;
    int target_h = 0;
    bool phys = false;
    Vector2 lens_shift{0, 0};
    Quaternion cam_rot{0, 0, 0, 1};
    CameraBasis basis;
    ParticleFrustum frustum;
    bool valid = false;
};
CachedCameraView g_cam_view_cache;

void resolve_camera_view(const Camera* cur_cam, CameraBasis& out_basis, ParticleFrustum& out_frustum) {
    if (!cur_cam) {
        out_basis = CameraBasis{};
        out_frustum = ParticleFrustum{};
        return;
    }
    const bool cull_on = particle_frustum_cull_enabled();
    const Transform* t = cur_cam->game_object ? cur_cam->game_object->transform() : nullptr;
    const uint64_t cur_tgen = transform_change_generation();
    int tw = player::state.screen_width, th = player::state.screen_height;
    const Object* ttex =
        (cur_cam->target_texture && !cur_cam->target_texture->is_destroyed()) ? cur_cam->target_texture : nullptr;
    const render::RenderTexture* rt =
        (ttex && ttex->class_id == ClassID::RenderTexture) ? static_cast<const render::RenderTexture*>(ttex) : nullptr;
    const bool to_texture = (rt != nullptr);
    if (rt) {
        tw = rt->width;
        th = rt->height;
    } else if (gfx::Device* dev = gfx::existing_device()) {
        dev->backbuffer_size(tw, th);
    }

    auto& c = g_cam_view_cache;
    const bool params_match =
        c.valid && c.cam == cur_cam && c.cam_id == cur_cam->instance_id && c.cam_t == t && c.cull_on == cull_on &&
        c.ortho == cur_cam->orthographic && c.ortho_size == cur_cam->orthographic_size &&
        c.fov == cur_cam->field_of_view && c.near_clip == cur_cam->near_clip && c.far_clip == cur_cam->far_clip &&
        c.raw_aspect == cur_cam->aspect && c.to_texture == to_texture && c.target_w == tw && c.target_h == th &&
        c.rect.x == cur_cam->rect.x && c.rect.y == cur_cam->rect.y && c.rect.width == cur_cam->rect.width &&
        c.rect.height == cur_cam->rect.height && c.phys == cur_cam->use_physical_properties &&
        c.lens_shift.x == cur_cam->lens_shift.x && c.lens_shift.y == cur_cam->lens_shift.y;

    Vector3 pos{0, 0, 0};
    Quaternion rot{0, 0, 0, 1};
    bool have_pose = false;
    if (params_match) {
        if (!t || c.tgen == cur_tgen || (!t->parent && t->transform_version == c.cam_t_ver)) {
            c.tgen = cur_tgen;
            if (cull_on) ++g_cull_stats.frustum_cache_hits;
            out_basis = c.basis;
            out_frustum = c.frustum;
            return;
        }
        pos = t->position();
        rot = t->rotation();
        have_pose = true;
        if (pos.x == c.basis.pos.x && pos.y == c.basis.pos.y && pos.z == c.basis.pos.z && rot.x == c.cam_rot.x &&
            rot.y == c.cam_rot.y && rot.z == c.cam_rot.z && rot.w == c.cam_rot.w) {
            c.tgen = cur_tgen;
            c.cam_t_ver = t->transform_version;
            if (cull_on) ++g_cull_stats.frustum_cache_hits;
            out_basis = c.basis;
            out_frustum = c.frustum;
            return;
        }
    }

    if (!have_pose && t) {
        pos = t->position();
        rot = t->rotation();
    }
    c.cam = cur_cam;
    c.cam_id = cur_cam->instance_id;
    c.cam_t = t;
    c.tgen = cur_tgen;
    c.cam_t_ver = t ? t->transform_version : 0;
    c.cull_on = cull_on;
    c.ortho = cur_cam->orthographic;
    c.ortho_size = cur_cam->orthographic_size;
    c.fov = cur_cam->field_of_view;
    c.near_clip = cur_cam->near_clip;
    c.far_clip = cur_cam->far_clip;
    c.raw_aspect = cur_cam->aspect;
    c.rect = cur_cam->rect;
    c.to_texture = to_texture;
    c.target_w = tw;
    c.target_h = th;
    c.phys = cur_cam->use_physical_properties;
    c.lens_shift = cur_cam->lens_shift;
    c.cam_rot = rot;
    c.basis = camera_basis_from_pose(cur_cam, pos, rot);
    c.frustum = ParticleFrustum::from_camera(cur_cam, &pos, &rot);
    if (cull_on) ++g_cull_stats.frustum_rebuilds;
    c.valid = true;
    out_basis = c.basis;
    out_frustum = c.frustum;
}

void detach_persistent_vb(const ParticleSystemRenderer* r, bool flush = true);

}  // namespace

void ensure_sprite_sheet_cache(const TextureSheetModule& ts) {
    const uint64_t rep = object_retire_epoch();
    const uint64_t tgen = render::texture_state_generation();
    if (ts.cache_retire_epoch == rep && ts.cache_tex_gen == tgen && ts.cache_ids == ts.sprite_ids) return;
    const bool had_prev = (ts.cache_retire_epoch != ~uint64_t(0));
    bool changed = !had_prev || ts.cache_frames.size() != ts.sprite_ids.size();
    ts.cache_retire_epoch = rep;
    ts.cache_tex_gen = tgen;
    ts.cache_ids = ts.sprite_ids;
    ts.cache_frames.resize(ts.sprite_ids.size());
    ts.cache_first_sprite = nullptr;
    render::Texture* new_first_tex = nullptr;
    int32_t new_first_tex_id = 0;
    float ax_hi = 0.0f, ay_hi = 0.0f;
    float min_px = 0.5f, max_px = 0.5f, min_py = 0.5f, max_py = 0.5f;
    float ref_w = 0.0f;
    bool any_missing = false;
    for (size_t i = 0; i < ts.sprite_ids.size(); i++) {
        ResolvedSpriteFrame rf;
        if (const render::Sprite* sp = live_sprite(ts.sprite_ids[i])) {
            if (i == 0) {
                ts.cache_first_sprite = sp;
                if (sp->texture && !sp->texture->is_destroyed()) {
                    new_first_tex = sp->texture;
                    new_first_tex_id = sp->texture->instance_id;
                }
            }
            const Vector4 uv = sp->outer_uvs();
            rf.u0 = uv.x; rf.v0 = uv.y; rf.u1 = uv.z; rf.v1 = uv.w;
            // Unity's Sprites-mode TextureSheetAnimation uses each sprite's tight textureRect (when valid, else rect),
            // scaled relative to the first live sprite's world width (width / ppu).
            const Rect& sr = (sp->texture_rect.width > 0.0f && sp->texture_rect.height > 0.0f) ? sp->texture_rect : sp->rect;
            if (sr.width > 0.0f && sr.height > 0.0f) {
                const float ppu = sp->pixels_per_unit > 0.0f ? sp->pixels_per_unit : 100.0f;
                const float sw = sr.width / ppu;
                const float sh = sr.height / ppu;
                if (ref_w <= 0.0f) ref_w = sw;
                rf.aspect_x = sw / ref_w;
                rf.aspect_y = sh / ref_w;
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
        if (!changed && !(ts.cache_frames[i] == rf)) changed = true;
        ts.cache_frames[i] = rf;
    }
    if (new_first_tex != ts.cache_first_tex || new_first_tex_id != ts.cache_first_tex_id) changed = true;
    ts.cache_first_tex = new_first_tex;
    ts.cache_first_tex_id = new_first_tex_id;
    if (changed) ++ts.cache_content_version;
    ts.cache_max_ax = any_missing ? std::max(1.0f, ax_hi) : (ax_hi > 0.0f ? ax_hi : 1.0f);
    ts.cache_max_ay = any_missing ? std::max(1.0f, ay_hi) : (ay_hi > 0.0f ? ay_hi : 1.0f);
    ts.cache_min_px = min_px;
    ts.cache_max_px = max_px;
    ts.cache_min_py = min_py;
    ts.cache_max_py = max_py;
}

bool renderer_mesh_max_abs(const ParticleSystemRenderer* r, Vector3& out_max_abs) {
    if (!r || r->render_mode != 4) return false;
    const MeshTemplate* mt = mesh_template(r);
    if (!mt) return false;
    if (!std::isfinite(mt->max_abs_x) || !std::isfinite(mt->max_abs_y) || !std::isfinite(mt->max_abs_z)) return false;
    out_max_abs = {mt->max_abs_x, mt->max_abs_y, mt->max_abs_z};
    return true;
}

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
            const float cycles = ts.cycles > 0.0f ? ts.cycles : 1.0f;
            float tt = t * cycles;
            tt -= std::floor(tt);
            if (t >= 1.0f) tt = 1.0f;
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
        detach_persistent_vb(r, true);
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
    detach_persistent_vb(this, true);
    unlink_cached_system();
}

void ParticleSystemRenderer::on_retire() {
    geom_cache_gen = 0;
    geom_cache_slot = 0xffffu;
    detach_persistent_vb(this, true);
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
    if (!r || r->render_mode == 5) return false;
    const bool is_mesh = (r->render_mode == 4);
    if (!is_mesh && r->min_particle_size > 0.0f) return false;
    if (is_mesh && r->mesh_id == 0) return false;
    const ParticleSystem* ps = system_of(r);
    if (!ps || ps->particles.empty()) return false;
    // If full bounds are already cached for this frame stamp, let renderer_world_bounds() hit O(1) directly.
    if (cache_stamp >= 0 && r->bounds_cache_stamp == cache_stamp && r->bounds_cache_count == ps->particles.size() &&
        r->bounds_cache_geom_ver == ps->geometry_version &&
        r->bounds_cache_tgen == transform_change_generation() &&
        r->bounds_cache_mesh_id == (is_mesh ? r->mesh_id : 0))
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
    if (!r || r->render_mode == 5) return false;
    const bool is_mesh = (r->render_mode == 4);
    if (!is_mesh && r->min_particle_size > 0.0f) return false;
    const ParticleSystem* ps = system_of(r);
    if (!ps || ps->particles.empty()) return false;
    const MeshTemplate* mt = is_mesh ? mesh_template(r) : nullptr;
    if (is_mesh && !mt) return false;
    const int32_t cur_mesh_id = is_mesh ? mt->mesh_id : 0;
    const uint64_t cur_mesh_rev = is_mesh ? mt->revision : 0;
    if (cache_stamp >= 0 && r->bounds_cache_stamp == cache_stamp && r->bounds_cache_count == ps->particles.size() &&
        r->bounds_cache_geom_ver == ps->geometry_version &&
        r->bounds_cache_tgen == transform_change_generation() && r->bounds_cache_mesh_id == cur_mesh_id &&
        (!is_mesh || r->bounds_cache_mesh_rev == cur_mesh_rev)) {
        if (!r->bounds_cache_valid) return false;
        center = r->bounds_cache_center;
        extents = r->bounds_cache_extents;
        return true;
    }
    auto store = [&](bool ok) {
        if (cache_stamp >= 0) {
            r->bounds_cache_stamp = cache_stamp;
            r->bounds_cache_count = ps->particles.size();
            r->bounds_cache_geom_ver = ps->geometry_version;
            r->bounds_cache_tgen = transform_change_generation();
            r->bounds_cache_mesh_id = cur_mesh_id;
            r->bounds_cache_mesh_rev = cur_mesh_rev;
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
    const float scx = std::fabs(f.scale.x), scy = std::fabs(f.scale.y), scz = std::fabs(f.scale.z);
    const bool stretched = r->render_mode == 1;

    // Worst-case quad or mesh reach per unit pre-aspect (sx, sy) across the renderer pivot and any Sprites-mode
    // texture sheet. Renderer pivot scales by pre-aspect particle size; sprite/mesh extents and sprite pivot scale
    // by post-aspect size.
    float max_ax = 1.0f, max_ay = 1.0f;
    float sprite_piv_x = 0.0f, sprite_piv_y = 0.0f;
    const TextureSheetModule& ts = c.texture_sheet.get();
    if (ts.enabled && ts.mode == 1 && !ts.sprite_ids.empty()) {
        ensure_sprite_sheet_cache(ts);
        max_ax = ts.cache_max_ax;
        max_ay = ts.cache_max_ay;
        sprite_piv_x = std::max(std::fabs(ts.cache_min_px - 0.5f), std::fabs(ts.cache_max_px - 0.5f));
        sprite_piv_y = std::max(std::fabs(ts.cache_min_py - 0.5f), std::fabs(ts.cache_max_py - 0.5f));
    }
    const float half_x = is_mesh ? mt->max_abs_x : 0.5f;
    const float half_y = is_mesh ? mt->max_abs_y : 0.5f;
    const float reach_x = std::fabs(r->pivot.x) + max_ax * (half_x + sprite_piv_x);
    const float reach_y = std::fabs(r->pivot.y) + max_ay * (half_y + sprite_piv_y);
    const float reach_z = (is_mesh && mt->has_z) ? (max_ax * mt->max_abs_z) : 0.0f;

    const bool uniform_size = !stretched && !c.main.size3d && (!size_mod.enabled || !size_mod.separate_axes) &&
                              (!size_speed.enabled || !size_speed.separate_axes);
    const float diag_factor =
        uniform_size ? std::sqrt((scx * reach_x) * (scx * reach_x) + (scy * reach_y) * (scy * reach_y) +
                                 (scx * reach_z) * (scx * reach_z)) *
                           1.001f
                     : 0.0f;
    const ParticleSize size(size_mod, size_speed);
    const bool need_t = size.by_life.varies;
    const bool need_speed = size.by_speed.varies || (stretched && r->velocity_scale != 0.0f);
    const float abs_len_scale = std::fabs(r->length_scale);
    const float abs_vel_scale = std::fabs(r->velocity_scale);

    Vector3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
    bool any = false;
    if (uniform_size && !size_mod.enabled && !size_speed.enabled) {
        if (f.space_is_identity) {
            const Particle* const data = ps->particles.data();
            const size_t n = ps->particles.size();
#if RADICAL_PARTICLES_NEON
            static_assert(sizeof(Vector3) == 12);
            static_assert(offsetof(Particle, velocity) == offsetof(Particle, position) + 12);
            {
                float32x4_t vlo0 = vdupq_n_f32(1e30f), vhi0 = vdupq_n_f32(-1e30f);
                float32x4_t vlo1 = vlo0, vhi1 = vhi0;
                size_t i = 0;
                for (; i + 1 < n; i += 2) {
                    if (i + 6 < n) __builtin_prefetch(&data[i + 6], 0, 0);
                    const Particle& p0 = data[i];
                    const Particle& p1 = data[i + 1];
                    const float32x4_t wp0 = vld1q_f32(&p0.position.x);
                    const float32x4_t wp1 = vld1q_f32(&p1.position.x);
                    const float32x4_t rad0 = vdupq_n_f32(std::fabs(p0.start_size.x) * diag_factor);
                    const float32x4_t rad1 = vdupq_n_f32(std::fabs(p1.start_size.x) * diag_factor);
                    vlo0 = vminq_f32(vlo0, vsubq_f32(wp0, rad0));
                    vhi0 = vmaxq_f32(vhi0, vaddq_f32(wp0, rad0));
                    vlo1 = vminq_f32(vlo1, vsubq_f32(wp1, rad1));
                    vhi1 = vmaxq_f32(vhi1, vaddq_f32(wp1, rad1));
                }
                float32x4_t vlo = vminq_f32(vlo0, vlo1);
                float32x4_t vhi = vmaxq_f32(vhi0, vhi1);
                if (i < n) {
                    const Particle& p = data[i];
                    const float32x4_t wp = vld1q_f32(&p.position.x);
                    const float32x4_t rad = vdupq_n_f32(std::fabs(p.start_size.x) * diag_factor);
                    vlo = vminq_f32(vlo, vsubq_f32(wp, rad));
                    vhi = vmaxq_f32(vhi, vaddq_f32(wp, rad));
                }
                alignas(16) float lo_arr[4], hi_arr[4];
                vst1q_f32(lo_arr, vlo);
                vst1q_f32(hi_arr, vhi);
                if (std::isfinite(lo_arr[0]) && std::isfinite(lo_arr[1]) && std::isfinite(lo_arr[2]) &&
                    std::isfinite(hi_arr[0]) && std::isfinite(hi_arr[1]) && std::isfinite(hi_arr[2])) {
                    lo = {lo_arr[0], lo_arr[1], lo_arr[2]};
                    hi = {hi_arr[0], hi_arr[1], hi_arr[2]};
                    center = (lo + hi) * 0.5f;
                    extents = (hi - lo) * 0.5f;
                    return store(true);
                }
            }
#endif
            for (size_t i = 0; i < n; ++i) {
                if (i + 4 < n) __builtin_prefetch(&data[i + 4], 0, 0);
                const Particle& p = data[i];
                const float rad = std::fabs(p.start_size.x) * diag_factor;
                const Vector3& wp = p.position;
                if (wp.x - rad < lo.x) lo.x = wp.x - rad;
                if (wp.y - rad < lo.y) lo.y = wp.y - rad;
                if (wp.z - rad < lo.z) lo.z = wp.z - rad;
                if (wp.x + rad > hi.x) hi.x = wp.x + rad;
                if (wp.y + rad > hi.y) hi.y = wp.y + rad;
                if (wp.z + rad > hi.z) hi.z = wp.z + rad;
            }
            center = (lo + hi) * 0.5f;
            extents = (hi - lo) * 0.5f;
            return store(true);
        }
        float max_sx = 0.0f;
        const Particle* const data = ps->particles.data();
        const size_t n = ps->particles.size();
        bool neon_ok = false;
#if RADICAL_PARTICLES_NEON
        {
            float32x4_t vlo0 = vdupq_n_f32(1e30f), vhi0 = vdupq_n_f32(-1e30f);
            float32x4_t vlo1 = vlo0, vhi1 = vhi0;
            float32x2_t vmax_sx = vdup_n_f32(0.0f);
            size_t i = 0;
            for (; i + 1 < n; i += 2) {
                if (i + 6 < n) __builtin_prefetch(&data[i + 6], 0, 0);
                const Particle& p0 = data[i];
                const Particle& p1 = data[i + 1];
                const float32x4_t pos0 = vld1q_f32(&p0.position.x);
                const float32x4_t pos1 = vld1q_f32(&p1.position.x);
                vlo0 = vminq_f32(vlo0, pos0);
                vhi0 = vmaxq_f32(vhi0, pos0);
                vlo1 = vminq_f32(vlo1, pos1);
                vhi1 = vmaxq_f32(vhi1, pos1);
                const float32x2_t sx01 = vset_lane_f32(p1.start_size.x, vdup_n_f32(p0.start_size.x), 1);
                vmax_sx = vmax_f32(vmax_sx, vabs_f32(sx01));
            }
            float32x4_t vlo = vminq_f32(vlo0, vlo1);
            float32x4_t vhi = vmaxq_f32(vhi0, vhi1);
            if (i < n) {
                const Particle& p = data[i];
                const float32x4_t pos = vld1q_f32(&p.position.x);
                vlo = vminq_f32(vlo, pos);
                vhi = vmaxq_f32(vhi, pos);
                vmax_sx = vmax_f32(vmax_sx, vabs_f32(vdup_n_f32(p.start_size.x)));
            }
            alignas(16) float lo_arr[4], hi_arr[4];
            alignas(8) float sx_arr[2];
            vst1q_f32(lo_arr, vlo);
            vst1q_f32(hi_arr, vhi);
            vst1_f32(sx_arr, vmax_sx);
            const float msx = std::max(sx_arr[0], sx_arr[1]);
            if (std::isfinite(lo_arr[0]) && std::isfinite(lo_arr[1]) && std::isfinite(lo_arr[2]) &&
                std::isfinite(hi_arr[0]) && std::isfinite(hi_arr[1]) && std::isfinite(hi_arr[2]) &&
                std::isfinite(msx)) {
                lo = {lo_arr[0], lo_arr[1], lo_arr[2]};
                hi = {hi_arr[0], hi_arr[1], hi_arr[2]};
                max_sx = msx;
                neon_ok = true;
            }
        }
#endif
        if (!neon_ok) {
            for (size_t i = 0; i < n; ++i) {
                if (i + 4 < n) __builtin_prefetch(&data[i + 4], 0, 0);
                const Particle& p = data[i];
                const Vector3& pos = p.position;
                if (pos.x < lo.x) lo.x = pos.x;
                if (pos.y < lo.y) lo.y = pos.y;
                if (pos.z < lo.z) lo.z = pos.z;
                if (pos.x > hi.x) hi.x = pos.x;
                if (pos.y > hi.y) hi.y = pos.y;
                if (pos.z > hi.z) hi.z = pos.z;
                const float ax = std::fabs(p.start_size.x);
                if (ax > max_sx) max_sx = ax;
            }
        }
        const Vector3 sc = (lo + hi) * 0.5f;
        const Vector3 se = (hi - lo) * 0.5f;
        const float rad = max_sx * diag_factor;
        center = f.to_world(sc);
        if (f.space_rot_is_identity) {
            const float sx_abs = f.space_scale_is_one ? 1.0f : std::fabs(f.space_scale.x);
            const float sy_abs = f.space_scale_is_one ? 1.0f : std::fabs(f.space_scale.y);
            const float sz_abs = f.space_scale_is_one ? 1.0f : std::fabs(f.space_scale.z);
            extents = {se.x * sx_abs + rad, se.y * sy_abs + rad, se.z * sz_abs + rad};
        } else {
            const Vector3 c0 = f.space_scale_is_one ? f.space_rot.c0 : (f.space_rot.c0 * f.space_scale.x);
            const Vector3 c1 = f.space_scale_is_one ? f.space_rot.c1 : (f.space_rot.c1 * f.space_scale.y);
            const Vector3 c2 = f.space_scale_is_one ? f.space_rot.c2 : (f.space_rot.c2 * f.space_scale.z);
            extents = {std::fabs(c0.x) * se.x + std::fabs(c1.x) * se.y + std::fabs(c2.x) * se.z + rad,
                       std::fabs(c0.y) * se.x + std::fabs(c1.y) * se.y + std::fabs(c2.y) * se.z + rad,
                       std::fabs(c0.z) * se.x + std::fabs(c1.z) * se.y + std::fabs(c2.z) * se.z + rad};
        }
        return store(true);
    }
    for (const Particle& p : ps->particles) {
        const float t = (need_t && p.start_lifetime > 0.0f)
                            ? std::clamp(1.0f - p.lifetime / p.start_lifetime, 0.0f, 1.0f)
                            : 0.0f;
        float sx = p.start_size.x;
        float speed = 0.0f;
        if (need_speed) speed = length(f.vector_to_world(p.velocity + p.animated_velocity));
        float sy = c.main.size3d ? p.start_size.y : sx;
        size.apply(t, speed, p.seed, sx, sy);
        float rad;
        if (uniform_size) {
            rad = std::fabs(sx) * diag_factor;
        } else {
            sx = std::fabs(sx) * scx;
            sy = std::fabs(sy) * scy;
            float hx, hy, hz = 0.0f;
            if (stretched) {
                // Stretched billboard is centred on wp with half-axes (len/2, sy/2).
                hx = 0.5f * (sx * max_ax * abs_len_scale + speed * abs_vel_scale);
                hy = 0.5f * sy * max_ay;
            } else {
                hx = sx * reach_x;
                hy = sy * reach_y;
                if (is_mesh && mt->has_z) {
                    hz = c.main.size3d ? (std::fabs(p.start_size.z) * scz * mt->max_abs_z) : (sx * reach_z);
                }
            }
            // Conservative Euclidean radius covering any rotation and camera orientation.
            rad = std::sqrt(hx * hx + hy * hy + hz * hz) * 1.001f;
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
    ParticleSystem* ps = system_of(this);
    if (ps && ps->culled_elapsed_time > 0.0f) flush_culled_catchup(ps);
    if (!ps || ps->particles.empty()) return;
    Frame f;
    if (!make_render_frame(ps, 0, f)) return;
    const Transform* t = game_object->transform();
    const render::Matrix4 w2l = render::transform_local_to_world(t).inverse();
    Vector3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
    for (const Particle& p : ps->particles) {
        const Vector3 lp = w2l.point(f.to_world(p.position));
        const float s = std::max(p.start_size.x, p.start_size.y) * 0.5f;
        if (lp.x - s < lo.x) lo.x = lp.x - s;
        if (lp.y - s < lo.y) lo.y = lp.y - s;
        if (lp.z - s < lo.z) lo.z = lp.z - s;
        if (lp.x + s > hi.x) hi.x = lp.x + s;
        if (lp.y + s > hi.y) hi.y = lp.y + s;
        if (lp.z + s > hi.z) hi.z = lp.z + s;
    }
    center = (lo + hi) * 0.5f;
    extents = (hi - lo) * 0.5f;
}

void ParticleSystemRenderer::compute_world_bounds(Vector3& center, Vector3& extents) const {
    center = {0, 0, 0};
    extents = {0, 0, 0};
    ParticleSystem* ps = system_of(this);
    if (ps && ps->culled_elapsed_time > 0.0f) flush_culled_catchup(ps);
    if (!ps || ps->particles.empty()) return;
    Frame f;
    if (!make_render_frame(ps, 0, f)) return;
    Vector3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
    if (f.space_is_identity) {
        for (const Particle& p : ps->particles) {
            const float s = std::max(p.start_size.x, p.start_size.y) * 0.5f;
            const Vector3& wp = p.position;
            if (wp.x - s < lo.x) lo.x = wp.x - s;
            if (wp.y - s < lo.y) lo.y = wp.y - s;
            if (wp.z - s < lo.z) lo.z = wp.z - s;
            if (wp.x + s > hi.x) hi.x = wp.x + s;
            if (wp.y + s > hi.y) hi.y = wp.y + s;
            if (wp.z + s > hi.z) hi.z = wp.z + s;
        }
        center = (lo + hi) * 0.5f;
        extents = (hi - lo) * 0.5f;
        return;
    }
    float max_s = 0.0f;
    for (const Particle& p : ps->particles) {
        const Vector3& pos = p.position;
        if (pos.x < lo.x) lo.x = pos.x;
        if (pos.y < lo.y) lo.y = pos.y;
        if (pos.z < lo.z) lo.z = pos.z;
        if (pos.x > hi.x) hi.x = pos.x;
        if (pos.y > hi.y) hi.y = pos.y;
        if (pos.z > hi.z) hi.z = pos.z;
        const float s = std::max(p.start_size.x, p.start_size.y) * 0.5f;
        if (s > max_s) max_s = s;
    }
    const Vector3 sc = (lo + hi) * 0.5f;
    const Vector3 se = (hi - lo) * 0.5f;
    center = f.to_world(sc);
    if (f.space_rot_is_identity) {
        const float sx_abs = f.space_scale_is_one ? 1.0f : std::fabs(f.space_scale.x);
        const float sy_abs = f.space_scale_is_one ? 1.0f : std::fabs(f.space_scale.y);
        const float sz_abs = f.space_scale_is_one ? 1.0f : std::fabs(f.space_scale.z);
        const float ws = max_s * std::max({sx_abs, sy_abs, sz_abs});
        extents = {se.x * sx_abs + ws, se.y * sy_abs + ws, se.z * sz_abs + ws};
    } else {
        const Vector3 c0 = f.space_scale_is_one ? f.space_rot.c0 : (f.space_rot.c0 * f.space_scale.x);
        const Vector3 c1 = f.space_scale_is_one ? f.space_rot.c1 : (f.space_rot.c1 * f.space_scale.y);
        const Vector3 c2 = f.space_scale_is_one ? f.space_rot.c2 : (f.space_rot.c2 * f.space_scale.z);
        const float ws =
            max_s * (f.space_scale_is_one
                         ? 1.0f
                         : std::max({std::fabs(f.space_scale.x), std::fabs(f.space_scale.y), std::fabs(f.space_scale.z)}));
        extents = {std::fabs(c0.x) * se.x + std::fabs(c1.x) * se.y + std::fabs(c2.x) * se.z + ws,
                   std::fabs(c0.y) * se.x + std::fabs(c1.y) * se.y + std::fabs(c2.y) * se.z + ws,
                   std::fabs(c0.z) * se.x + std::fabs(c1.z) * se.y + std::fabs(c2.z) * se.z + ws};
    }
}

namespace {

// Bounds on raw particle size seen during an orthographic `has_minmax` pass, allowing cache reuse across
// orthographic cameras with different `ortho_size` whenever neither camera clamps any particle.
struct OrthoSizeBounds {
    bool clamped_any = false;
    float min_raw_size = std::numeric_limits<float>::infinity();
    float max_raw_size = 0.0f;
};

// Orthonormal basis for ParticleSystemRenderSpace.Velocity (m_RenderAlignment = 4).
// Camera-independent: aligns +Z along world velocity using world +Z as reference up for billboards and world +Y
// for meshes, falling back to identity when velocity is zero (matches Unity 6000.3.23f1 BakeMesh).
inline void velocity_alignment_basis(const Vector3& wvel, bool is_mesh, Vector3& right, Vector3& up, Vector3& fwd) {
    const float vl = length(wvel);
    if (!(vl > 1e-6f)) {
        right = {1.0f, 0.0f, 0.0f};
        up = {0.0f, 1.0f, 0.0f};
        fwd = {0.0f, 0.0f, 1.0f};
        return;
    }
    fwd = wvel * (1.0f / vl);
    if (is_mesh) {
        const Vector3 rv{fwd.z, 0.0f, -fwd.x};  // cross((0, 1, 0), fwd)
        const float rl = length(rv);
        if (rl > 1e-6f) {
            right = rv * (1.0f / rl);
            up = cross(fwd, right);
        } else {
            right = {1.0f, 0.0f, 0.0f};
            up = {0.0f, 0.0f, fwd.y >= 0.0f ? -1.0f : 1.0f};
        }
    } else {
        const Vector3 rv{-fwd.y, fwd.x, 0.0f};  // cross((0, 0, 1), fwd)
        const float rl = length(rv);
        if (rl > 1e-6f) {
            right = rv * (1.0f / rl);
            up = cross(fwd, right);
        } else {
            right = {1.0f, 0.0f, 0.0f};
            up = {0.0f, fwd.z >= 0.0f ? 1.0f : -1.0f, 0.0f};
        }
    }
}

// Fast single-precision sin/cos for Vita billboard vertex rotation (< 2e-7 rad / < 0.0001 px error on |a| < 8192).
// Avoids two software libm calls per particle on ARMv7.
inline void fast_sincos_impl(float a, float& s, float& c) {
    if (!(std::fabs(a) < 8192.0f)) {
        s = std::sin(a);
        c = std::cos(a);
        return;
    }
    constexpr float kTwoOverPi = 0.63661977236758134308f;
    constexpr float kHalfPiHi = 1.5707962512969970703125f;
    constexpr float kHalfPiLo = 7.549789948768648e-8f;
    const float t = a * kTwoOverPi;
    const int k = int(t >= 0.0f ? (t + 0.5f) : (t - 0.5f));
    const float kf = float(k);
    const float x = (a - kf * kHalfPiHi) - kf * kHalfPiLo;
    const float x2 = x * x;
    const float sp =
        x + x * x2 * (-0.1666666716337204f + x2 * (0.00833333101850819f - 0.0001980741872793965f * x2));
    const float cp = 1.0f + x2 * (-0.5f + x2 * (0.04166664183139801f - 0.001388839743173248f * x2));
    switch (k & 3) {
        case 0: s = sp; c = cp; break;
        case 1: s = cp; c = -sp; break;
        case 2: s = -sp; c = -cp; break;
        default: s = -cp; c = sp; break;
    }
}

// Particle rotation sin/cos: uses inlined fast_sincos_impl on PS Vita ARMv7 for live drawing and exact
// std::sin/std::cos on PC or when baking script-readable meshes (BakeMesh).
inline void billboard_sincos(float a, float& s, float& c, bool exact = false) {
#ifdef __vita__
    if (!exact) {
        fast_sincos_impl(a, s, c);
        return;
    }
#else
    (void)exact;
#endif
    s = std::sin(a);
    c = std::cos(a);
}

// Particles in a burst often share their Z angle. Only nonzero Z-only rotations use this cache.
struct ZRotation {
    float angle = 0, sine = 0, cosine = 1;

    void eval(float a, float& s, float& c, bool exact) {
        if (a != angle) {
            billboard_sincos(a, sine, cosine, exact);
            angle = a;
        }
        s = sine;
        c = cosine;
    }
};

// Applies Unity's ZXY Euler particle rotation (Ry * Rx * Rz) inside the alignment basis [right, up, fwd].
// Billboards negate Euler angles (positive Z turns clockwise as seen by the camera); Mesh mode uses positive angles.
inline void apply_particle_rotation(const Vector3& right, const Vector3& up, const Vector3& fwd, const Vector3& rot,
                                    bool is_mesh, Vector3& rr, Vector3& uu, Vector3& ff, ZRotation& z_rotation,
                                    bool exact_trig) {
    if (rot.x == 0.0f && rot.y == 0.0f) {
        ff = fwd;
        if (rot.z == 0.0f) {
            rr = right;
            uu = up;
            return;
        }
        const float a = is_mesh ? rot.z : -rot.z;
        float sa, ca;
        z_rotation.eval(a, sa, ca, exact_trig);
        rr = right * ca + up * sa;
        uu = up * ca - right * sa;
        return;
    }
    const float ex = is_mesh ? rot.x : -rot.x;
    const float ey = is_mesh ? rot.y : -rot.y;
    const float ez = is_mesh ? rot.z : -rot.z;
    float sx, cx, sy, cy, sz, cz;
    billboard_sincos(ex, sx, cx, exact_trig);
    billboard_sincos(ey, sy, cy, exact_trig);
    billboard_sincos(ez, sz, cz, exact_trig);
    const Vector3 c0{cy * cz + sy * sx * sz, cx * sz, -sy * cz + cy * sx * sz};
    const Vector3 c1{-cy * sz + sy * sx * cz, cx * cz, sy * sz + cy * sx * cz};
    const Vector3 c2{sy * cx, -sx, cy * cx};
    rr = right * c0.x + up * c0.y + fwd * c0.z;
    uu = right * c1.x + up * c1.y + fwd * c1.z;
    ff = right * c2.x + up * c2.y + fwd * c2.z;
}

// Emits a 2D Z-rotated XY-plane billboard quad.
template <typename VertT, typename ColT>
inline void emit_xy_rotated_quad(VertT* dst, float cx, float cy, float z, float ca, float sa, float hx, float hy,
                                 ColT out_col, float u0, float v0, float u1, float v1) {
    const float ax_x = ca * hx, ax_y = sa * hx;
    const float ay_x = -sa * hy, ay_y = ca * hy;
    const float l_x = cx - ax_x, l_y = cy - ax_y;
    const float r_x = cx + ax_x, r_y = cy + ax_y;
    dst[0] = {{l_x - ay_x, l_y - ay_y, z}, out_col, {u0, v0}};
    dst[1] = {{l_x + ay_x, l_y + ay_y, z}, out_col, {u0, v1}};
    dst[2] = {{r_x + ay_x, r_y + ay_y, z}, out_col, {u1, v1}};
    dst[3] = {{r_x - ay_x, r_y - ay_y, z}, out_col, {u1, v0}};
}

// Appends world-space vertices for a quad or, with `mt`, a mesh per particle. Returns the first sprite of a
// Sprites-mode texture sheet (its texture draws), or null.
template <typename VertT>
const render::Sprite* append_quads_impl(const ParticleSystemRenderer* r, const ParticleSystem* ps, const Frame& f,
                                        const CameraBasis& cam, size_t max_count, ScratchBuf<VertT>& out_verts,
                                        const MeshTemplate* mt = nullptr, OrthoSizeBounds* out_ortho_bounds = nullptr,
                                        const ParticleFrustum* frustum = nullptr, bool* out_culled_any = nullptr,
                                        bool exact_trig = false,
                                        ScratchBuf<render::detail::ParticleInstance>* instances = nullptr) {
    constexpr bool kPackedColor = std::is_same_v<VertT, ParticleVert24>;
    constexpr bool kLit = std::is_same_v<VertT, LitParticleVert>;
    const SystemConfig& c = ps->cfg();
    const size_t n = std::min<size_t>(ps->particles.size(), max_count);
    const bool sorted = (r->sort_mode != 0 && n > 1);
    const bool cull = (frustum != nullptr && frustum->valid);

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
    const float ts_cycles = ts.cycles > 0.0f ? ts.cycles : 1.0f;
    const bool ts_frame_rand = sheet && frames > 1 && ts.frame_over_time.needs_random();
    const bool ts_start_zero = !sheet || (ts.start_frame.mode == kConstant && ts.start_frame.scalar == 0.0f);
    const bool ts_start_const = sheet && !ts_start_zero && ts.start_frame.mode == kConstant;
    const int32_t ts_start_const_off = ts_start_const ? int32_t(std::floor(ts.start_frame.scalar * f_frames)) : 0;
    const bool ts_start_rand = sheet && !ts_start_zero && ts.start_frame.needs_random();

    const ColorModule& col_mod = c.color.get();
    const ColorBySpeedModule& col_speed = c.color_by_speed.get();
    const SizeModule& size_mod = c.size.get();
    const SizeBySpeedModule& size_speed = c.size_by_speed.get();
    const float abs_scx = std::fabs(f.scale.x), abs_scy = std::fabs(f.scale.y), abs_scz = std::fabs(f.scale.z);

    const bool col_mod_const = col_mod.enabled && col_mod.gradient.mode == kColor;
    const bool col_mod_grad = col_mod.enabled && col_mod.gradient.mode == kGradient;
    const bool col_mod_rand = col_mod.enabled && col_mod.gradient.needs_random();
    const Color col_mod_const_val = col_mod_const ? col_mod.gradient.max_color : Color{1, 1, 1, 1};
    PreparedGradient col_mod_pg;
    if (col_mod_grad) col_mod_pg.init(col_mod.gradient.max_gradient());

    const bool col_speed_rand = col_speed.enabled && col_speed.gradient.needs_random();
    const ParticleSize size(size_mod, size_speed);
    const bool col_speed_varies = col_speed.enabled &&
        (col_speed.gradient.mode == kGradient || col_speed.gradient.mode == kTwoGradients);
    const bool col_speed_const = col_speed.gradient.mode == kColor;
    auto speed_color = [&](float speed, uint32_t seed) {
        if (col_speed_const) return col_speed.gradient.max_color;
        return col_speed.gradient.eval(col_speed_varies ? speed_fraction(speed, col_speed.range) : 0.0f,
                                       col_speed_rand ? rand01(seed, kSaltColorSpeed) : 0.0f);
    };

    const bool stretched = (r->render_mode == 1);
    const bool velocity_aligned = (!stretched && r->render_mode != 2 && r->render_mode != 3 && r->render_alignment == 4);
    const bool need_wvel = stretched || velocity_aligned;
    const bool need_speed = col_speed_varies || size.by_speed.varies ||
                            (cull && stretched && r->velocity_scale != 0.0f) ||
                            (sheet && frames > 1 && ts.time_mode == 1 && ts.frame_over_time.varies());
    const bool need_t =
        (col_mod.enabled && (col_mod.gradient.mode == kGradient || col_mod.gradient.mode == kTwoGradients)) ||
        size.by_life.varies ||
        (sheet && frames > 1 && ts.time_mode != 1 && ts.time_mode != 2 && ts.frame_over_time.varies());

    // Min and max particle size apply to billboards only (Unity: not in Mesh mode).
    const bool has_minmax = !mt && (r->max_particle_size > 0.0f || r->min_particle_size > 0.0f);
    const float ortho_vh = cam.ortho ? 2.0f * cam.ortho_size : 0.0f;
    const float ortho_hi = r->max_particle_size * ortho_vh;
    const float ortho_lo = r->min_particle_size * ortho_vh;
    const bool ortho_has_hi = cam.ortho && ortho_vh > 0.0f && r->max_particle_size > 0.0f;
    const bool ortho_has_lo = cam.ortho && ortho_vh > 0.0f && r->min_particle_size > 0.0f;

    // Conservative per-particle bounding radius factors covering renderer pivot, sprite-sheet aspect/pivots,
    // stretched velocity/length scale, rotation, and mesh vertex extents.
    float sheet_max_ax = 1.0f, sheet_max_ay = 1.0f;
    float sprite_piv_x = 0.0f, sprite_piv_y = 0.0f;
    if (ts.enabled && ts.mode == 1 && !ts.sprite_ids.empty()) {
        sheet_max_ax = ts.cache_max_ax;
        sheet_max_ay = ts.cache_max_ay;
        sprite_piv_x = std::max(std::fabs(ts.cache_min_px - 0.5f), std::fabs(ts.cache_max_px - 0.5f));
        sprite_piv_y = std::max(std::fabs(ts.cache_min_py - 0.5f), std::fabs(ts.cache_max_py - 0.5f));
    }
    const float cull_reach_x = std::fabs(r->pivot.x) + sheet_max_ax * ((mt ? mt->max_abs_x : 0.5f) + sprite_piv_x);
    const float cull_reach_y = std::fabs(r->pivot.y) + sheet_max_ay * ((mt ? mt->max_abs_y : 0.5f) + sprite_piv_y);
    const float abs_len_scale = std::fabs(r->length_scale);
    const float abs_vel_scale = std::fabs(r->velocity_scale);

    auto cull_radius = [&](const Particle& p, float sx, float sy, float speed) -> float {
        const float asx = std::fabs(sx);
        const float asy = std::fabs(sy);
        if (stretched) {
            const float hx = 0.5f * (asx * sheet_max_ax * abs_len_scale + speed * abs_vel_scale);
            const float hy = 0.5f * asy * sheet_max_ay;
            return (hx + hy) * 1.001f;
        }
        if (mt) {
            const float hx = asx * cull_reach_x;
            const float hy = asy * cull_reach_y;
            const float hz = mt->has_z ? (c.main.size3d ? std::fabs(p.start_size.z) * abs_scz : asx * sheet_max_ax) *
                                             mt->max_abs_z
                                       : 0.0f;
            return (hx + hy + hz) * 1.001f;
        }
        return (asx * cull_reach_x + asy * cull_reach_y) * 1.001f;
    };

    bool culled_any = false;
    uint64_t cull_tested = 0;
    uint64_t cull_culled = 0;
    float min_raw_size = std::numeric_limits<float>::infinity();
    float max_raw_size = 0.0f;
    bool clamped_any = false;
    size_t loop_count = n;
    const Particle* const particles = ps->particles.data();
    const bool sorted_prepped = sorted && cull;

    if (sorted) {
        g_keys.set_size_uninit(n);
        if (sorted_prepped) g_sorted_prep.set_size_uninit(n);
        size_t kept = 0;
        for (size_t i = 0; i < n; i++) {
            const Particle& p = particles[i];
            // Age sorting without culling needs no position until vertex expansion.
            const bool by_age = r->sort_mode == 2 || r->sort_mode == 3;
            const Vector3 wp = sorted_prepped || !by_age ? f.to_world(p.position) : Vector3{};
            if (sorted_prepped) {
                const float pt = (need_t && p.start_lifetime > 0.0f)
                                     ? std::clamp(1.0f - p.lifetime / p.start_lifetime, 0.0f, 1.0f)
                                     : 0.0f;
                const uint32_t ps_seed = p.seed;
                Vector3 wvel{0, 0, 0};
                float speed = 0.0f;
                if (need_wvel || need_speed) {
                    wvel = f.vector_to_world(p.velocity + p.animated_velocity);
                    if (need_speed) speed = length(wvel);
                }
                float sx = p.start_size.x, sy = c.main.size3d ? p.start_size.y : p.start_size.x;
                size.apply(pt, speed, ps_seed, sx, sy);
                sx *= abs_scx;
                sy *= abs_scy;
                if (!(sx > 0.0f) && !(sy > 0.0f)) continue;
                float raw_m = 0.0f;
                bool raw_m_valid = false;
                bool p_clamped = false;
                if (has_minmax) {
                    if (cam.ortho) {
                        const float m = std::max(sx, sy);
                        if (!(m > 0.0f)) {
                            p_clamped = true;
                        } else {
                            raw_m = m;
                            raw_m_valid = true;
                            if (ortho_has_hi && m > ortho_hi) {
                                p_clamped = true;
                                const float inv = ortho_hi / m;
                                sx *= inv;
                                sy *= inv;
                            } else if (ortho_has_lo && m < ortho_lo) {
                                p_clamped = true;
                                const float inv = ortho_lo / m;
                                sx *= inv;
                                sy *= inv;
                            }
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
                ++cull_tested;
                if (!frustum->intersects_sphere(wp, cull_radius(p, sx, sy, speed))) {
                    ++cull_culled;
                    culled_any = true;
                    continue;
                }
                if (p_clamped) clamped_any = true;
                if (raw_m_valid) {
                    if (raw_m < min_raw_size) min_raw_size = raw_m;
                    if (raw_m > max_raw_size) max_raw_size = raw_m;
                }
                g_sorted_prep[kept] = {uint32_t(i), pt, sx, sy, wp, wvel, speed};
            }
            float key = 0.0f;
            switch (r->sort_mode) {
                case 1: {  // Distance: far first (-dist^2 has exact same order as -length without sqrt)
                    const Vector3 d = wp - cam.pos;
                    key = -(d.x * d.x + d.y * d.y + d.z * d.z);
                    break;
                }
                case 2:  // OldestInFront: oldest last
                    key = p.start_lifetime - p.lifetime;
                    break;
                case 3:  // YoungestInFront: youngest last
                    key = p.lifetime - p.start_lifetime;
                    break;
                default:  // Depth: far first
                    key = -dot(wp - cam.pos, cam.forward);
                    break;
            }
            g_keys[kept] = {SortKey::ordered(key), uint32_t(sorted_prepped ? kept : i)};
            ++kept;
        }
        sort_particles(g_keys.data(), kept);
        loop_count = kept;
        if (loop_count == 0) {
            if (cull_tested) {
                g_cull_stats.tested += cull_tested;
                g_cull_stats.culled += cull_culled;
            }
            if (out_culled_any) *out_culled_any = culled_any;
            if (out_ortho_bounds) *out_ortho_bounds = OrthoSizeBounds{};
            return first_sprite;
        }
    }

    const bool flip_x_on = r->flip.x > 0.0f;
    const bool flip_y_on = r->flip.y > 0.0f;
    const bool sheet_flip_u = sheet && ts.flip_u > 0.0f;
    const bool sheet_flip_v = sheet && ts.flip_v > 0.0f;
    const bool any_flip = flip_x_on || flip_y_on || sheet_flip_u || sheet_flip_v;
    const bool per_particle_facing = (!stretched && r->render_mode == 0 && r->render_alignment == 3 && !cam.ortho);

    // Hoist alignment basis when invariant across particles in the system.
    Vector3 base_right = cam.right, base_up = cam.up;
    Vector3 base_fwd = mt ? cam.forward : Vector3{-cam.forward.x, -cam.forward.y, -cam.forward.z};
    if (!stretched && !per_particle_facing && !velocity_aligned) {
        switch (r->render_mode) {
            case 2:
                base_right = {1, 0, 0};
                base_up = {0, 0, 1};
                base_fwd = {0, -1, 0};
                break;
            case 3: {
                Vector3 fwd = cam.forward;
                fwd.y = 0;
                const float fl = length(fwd);
                fwd = fl > 1e-6f ? fwd * (1.0f / fl) : Vector3{0, 0, 1};
                base_up = {0, 1, 0};
                base_right = cross(base_up, fwd);
                base_fwd = {-fwd.x, -fwd.y, -fwd.z};
                break;
            }
            default:
                if (r->render_alignment == 1) {  // World
                    base_right = {1, 0, 0};
                    base_up = {0, 1, 0};
                    base_fwd = {0, 0, 1};
                } else if (r->render_alignment == 2) {  // Local
                    base_right = f.emitter_rot * Vector3{1, 0, 0};
                    base_up = f.emitter_rot * Vector3{0, 1, 0};
                    base_fwd = f.emitter_rot * Vector3{0, 0, 1};
                }
                break;
        }
    }
    const bool xy_billboard = !kLit && !mt && !stretched && !per_particle_facing && !velocity_aligned &&
                              base_right.x == 1.0f && base_right.y == 0.0f && base_right.z == 0.0f &&
                              base_up.x == 0.0f && base_up.y == 1.0f && base_up.z == 0.0f;

    const size_t base_verts = out_verts.size();
    const size_t verts_per = mt ? mt->nv() : 4;
    VertT* dst = nullptr;
    if (instances) {
        instances->ensure(loop_count);
    } else {
        out_verts.set_size_uninit(base_verts + loop_count * verts_per);
        dst = out_verts.data() + base_verts;
    }

    ZRotation z_rotation;
    const bool cull_in_loop = cull && !sorted;
    if constexpr (kPackedColor) {
        const bool fast_space = f.space_is_identity || (f.space_rot_is_identity && f.space_scale_is_one);
        if (cull_in_loop && !mt && xy_billboard && !c.main.size3d && !size_mod.enabled && !size_speed.enabled &&
            !col_mod.enabled && !col_speed.enabled && !sheet && !any_flip &&
            r->pivot.x == 0.0f && r->pivot.y == 0.0f &&
            frustum->ortho_axis_aligned && fast_space && cam.ortho) {
            const float spx = f.space_is_identity ? 0.0f : f.space_pos.x;
            const float spy = f.space_is_identity ? 0.0f : f.space_pos.y;
            const float spz = f.space_is_identity ? 0.0f : f.space_pos.z;
            const float f_min_x = frustum->min_x - spx, f_max_x = frustum->max_x - spx;
            const float f_min_y = frustum->min_y - spy, f_max_y = frustum->max_y - spy;
            const float f_min_z = frustum->min_z - spz, f_max_z = frustum->max_z - spz;
            const float rad_scale = (abs_scx + abs_scy) * 0.5005f;
            const float max_sc = std::max(abs_scx, abs_scy);
            const bool same_sc = (abs_scx == abs_scy);
            const bool early_cull = !ortho_has_lo;
            for (size_t k = 0; k < loop_count; ++k) {
                if (k + 4 < loop_count) __builtin_prefetch(&particles[k + 4], 0, 0);
                const Particle& p = particles[k];
                const float raw_s = p.start_size.x;
                if (!(raw_s > 0.0f)) continue;
                const Vector3& lp = p.position;
                if (early_cull) {
                    const float rad_hi = raw_s * rad_scale;
                    ++cull_tested;
                    if (lp.x + rad_hi < f_min_x || lp.x - rad_hi > f_max_x ||
                        lp.y + rad_hi < f_min_y || lp.y - rad_hi > f_max_y ||
                        lp.z + rad_hi < f_min_z || lp.z - rad_hi > f_max_z) {
                        ++cull_culled;
                        culled_any = true;
                        continue;
                    }
                }
                float sx = raw_s * abs_scx;
                float sy = same_sc ? sx : (raw_s * abs_scy);
                if (has_minmax) {
                    const float raw_m = same_sc ? sx : (raw_s * max_sc);
                    if (raw_m < min_raw_size) min_raw_size = raw_m;
                    if (raw_m > max_raw_size) max_raw_size = raw_m;
                    if (ortho_has_hi && raw_m > ortho_hi) {
                        clamped_any = true;
                        const float inv = ortho_hi / raw_m;
                        sx *= inv;
                        sy *= inv;
                    } else if (ortho_has_lo && raw_m < ortho_lo) {
                        clamped_any = true;
                        const float inv = ortho_lo / raw_m;
                        sx *= inv;
                        sy *= inv;
                    }
                }
                if (!early_cull) {
                    const float rad = (sx + sy) * 0.5005f;
                    ++cull_tested;
                    if (lp.x + rad < f_min_x || lp.x - rad > f_max_x ||
                        lp.y + rad < f_min_y || lp.y - rad > f_max_y ||
                        lp.z + rad < f_min_z || lp.z - rad > f_max_z) {
                        ++cull_culled;
                        culled_any = true;
                        continue;
                    }
                }
                const Vector3 wp = f.space_is_identity ? lp : Vector3{lp.x + spx, lp.y + spy, lp.z + spz};
                const uint32_t out_col = p.start_color;
                const float hx = sx * 0.5f, hy = sy * 0.5f;
                const float z = wp.z;
                if (p.rotation.x == 0.0f && p.rotation.y == 0.0f) {
                    if (p.rotation.z == 0.0f) {
                        const float x0 = wp.x - hx, x1 = wp.x + hx;
                        const float y0 = wp.y - hy, y1 = wp.y + hy;
                        dst[0] = {{x0, y0, z}, out_col, {0.0f, 0.0f}};
                        dst[1] = {{x0, y1, z}, out_col, {0.0f, 1.0f}};
                        dst[2] = {{x1, y1, z}, out_col, {1.0f, 1.0f}};
                        dst[3] = {{x1, y0, z}, out_col, {1.0f, 0.0f}};
                    } else {
                        float sa, ca;
                        z_rotation.eval(-p.rotation.z, sa, ca, exact_trig);
                        emit_xy_rotated_quad(dst, wp.x, wp.y, z, ca, sa, hx, hy, out_col, 0.0f, 0.0f, 1.0f, 1.0f);
                    }
                } else {
                    Vector3 rr, uu, ff_rot;
                    apply_particle_rotation(base_right, base_up, base_fwd, p.rotation, false, rr, uu, ff_rot,
                                            z_rotation, exact_trig);
                    const Vector3 ax = rr * hx, ay = uu * hy;
                    const Vector3 c_m_ax = wp - ax, c_p_ax = wp + ax;
                    dst[0] = {c_m_ax - ay, out_col, {0.0f, 0.0f}};
                    dst[1] = {c_m_ax + ay, out_col, {0.0f, 1.0f}};
                    dst[2] = {c_p_ax + ay, out_col, {1.0f, 1.0f}};
                    dst[3] = {c_p_ax - ay, out_col, {1.0f, 0.0f}};
                }
                dst += 4;
            }
            if (cull_tested) {
                g_cull_stats.tested += cull_tested;
                g_cull_stats.culled += cull_culled;
            }
            if (out_culled_any) *out_culled_any = culled_any;
            if (out_ortho_bounds) {
                out_ortho_bounds->clamped_any = clamped_any;
                out_ortho_bounds->min_raw_size = min_raw_size;
                out_ortho_bounds->max_raw_size = max_raw_size;
            }
            out_verts.set_size_uninit(size_t(dst - out_verts.data()));
            return first_sprite;
        }
    }
    for (size_t k = 0; k < loop_count; k++) {
        const Particle& p = sorted_prepped ? particles[g_sorted_prep[g_keys[k].second].idx]
                                           : particles[sorted ? g_keys[k].second : uint32_t(k)];
        const uint32_t s = p.seed;
        float t = 0.0f;
        Vector3 wvel{0, 0, 0};
        float speed = 0.0f;
        float sx = 0.0f, sy = 0.0f;
        Vector3 wp{0, 0, 0};
        if (sorted_prepped) {
            const SortedParticlePrep& sp = g_sorted_prep[g_keys[k].second];
            t = sp.t;
            wvel = sp.wvel;
            speed = sp.speed;
            sx = sp.sx;
            sy = sp.sy;
            wp = sp.wp;
        } else {
            t = (need_t && p.start_lifetime > 0.0f) ? std::clamp(1.0f - p.lifetime / p.start_lifetime, 0.0f, 1.0f) : 0.0f;
            if (need_wvel || need_speed) {
                wvel = f.vector_to_world(p.velocity + p.animated_velocity);
                if (need_speed) speed = length(wvel);
            }

            // Size first so degenerate zero-size particles skip color/UV work.
            sx = p.start_size.x;
            sy = c.main.size3d ? p.start_size.y : p.start_size.x;
            size.apply(t, speed, s, sx, sy);
            // The emitter's scale (Hierarchy or Local scaling) stretches the quad on each axis, 3D start size or not: a
            // system on a transform scaled (3.8, 1.7) draws its round sprite as a flat ellipse.
            sx *= abs_scx;
            sy *= abs_scy;
            if (!(sx > 0.0f) && !(sy > 0.0f)) continue;
            wp = f.to_world(p.position);
            if (has_minmax) {
                if (cam.ortho) {
                    const float m = std::max(sx, sy);
                    if (!(m > 0.0f)) {
                        clamped_any = true;
                    } else {
                        if (m < min_raw_size) min_raw_size = m;
                        if (m > max_raw_size) max_raw_size = m;
                        if (ortho_has_hi && m > ortho_hi) {
                            clamped_any = true;
                            const float inv = ortho_hi / m;
                            sx *= inv;
                            sy *= inv;
                        } else if (ortho_has_lo && m < ortho_lo) {
                            clamped_any = true;
                            const float inv = ortho_lo / m;
                            sx *= inv;
                            sy *= inv;
                        }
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
            if (cull_in_loop) {
                ++cull_tested;
                if (!frustum->intersects_sphere(wp, cull_radius(p, sx, sy, speed))) {
                    ++cull_culled;
                    culled_any = true;
                    continue;
                }
            }
        }

        // Colour.
        decltype(VertT::col) out_col;
        if constexpr (kPackedColor) {
            if (!col_mod.enabled && !col_speed.enabled) {
                out_col = p.start_color;
            } else if (col_mod.enabled && col_mod_grad && col_mod_pg.white_rgb && !col_speed.enabled) {
                const float a = float(p.start_color >> 24) * col_mod_pg.eval_alpha(t);
                const uint32_t a8 = a > 0.0f ? (a < 255.0f ? uint32_t(a + 0.5f) : 255u) : 0u;
                out_col = (p.start_color & 0x00ffffffu) | (a8 << 24);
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
                    const Color m = speed_color(speed, s);
                    color = {color.r * m.r, color.g * m.g, color.b * m.b, color.a * m.a};
                }
                out_col = pack_unorm8_color(color);
            }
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
                const Color m = speed_color(speed, s);
                color = {color.r * m.r, color.g * m.g, color.b * m.b, color.a * m.a};
            }
            out_col = color;
        }

        // UVs: the frame's rectangle. Keep pre-aspect size for renderer pivot (Unity scales renderer pivot by raw
        // particle size, while sprite pivot and quad extents use the post-aspect sprite size).
        const float sx_raw = sx, sy_raw = sy;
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
        if (xy_billboard && p.rotation.x == 0.0f && p.rotation.y == 0.0f) {
            const float off_x = sx_raw * r->pivot.x - sx * (px - 0.5f);
            const float off_y = sy_raw * r->pivot.y - sy * (py - 0.5f);
            const float hx = sx * 0.5f, hy = sy * 0.5f;
            const float z = wp.z;
            if (p.rotation.z == 0.0f) {
                const float cx = wp.x + off_x;
                const float cy = wp.y + off_y;
                const float x0 = cx - hx, x1 = cx + hx;
                const float y0 = cy - hy, y1 = cy + hy;
                dst[0] = {{x0, y0, z}, out_col, {u0, v0}};
                dst[1] = {{x0, y1, z}, out_col, {u0, v1}};
                dst[2] = {{x1, y1, z}, out_col, {u1, v1}};
                dst[3] = {{x1, y0, z}, out_col, {u1, v0}};
            } else {
                const float a = -p.rotation.z;
                float sa, ca;
                z_rotation.eval(a, sa, ca, exact_trig);
                float cx = wp.x, cy = wp.y;
                if (off_x != 0.0f) {
                    cx += ca * off_x;
                    cy += sa * off_x;
                }
                if (off_y != 0.0f) {
                    cx -= sa * off_y;
                    cy += ca * off_y;
                }
                emit_xy_rotated_quad(dst, cx, cy, z, ca, sa, hx, hy, out_col, u0, v0, u1, v1);
            }
            dst += 4;
            continue;
        }

        Vector3 ax, ay;
        Vector3 ff_rot = base_fwd;
        Vector3 center = wp;
        if (stretched) {  // Stretched billboard: along the velocity on screen
            // With unit stretch the cull pass already computed this exact length.
            const float stretch = abs_vel_scale == 0.0f ? 0.0f
                                  : need_speed && abs_vel_scale == 1.0f ? speed
                                                                       : length(wvel * r->velocity_scale);
            Vector3 dir = wvel - cam.forward * dot(wvel, cam.forward);
            float dl = length(dir);
            if (dl < 1e-6f) {
                dir = cam.up;
                dl = 1.0f;
            }
            dir = dir * (1.0f / dl);
            const float len = sx * r->length_scale + stretch;
            const Vector3 side = cross(cam.forward, dir);
            ax = dir * (len * 0.5f);  // u along the velocity, centred on the particle
            ay = side * (sy * 0.5f);
            ff_rot = cam.forward;
        } else {
            Vector3 right = base_right, up = base_up, fwd = base_fwd;
            if (per_particle_facing) {
                const Vector3 to = normalized(wp - cam.pos);
                right = normalized(cross(cam.up, to));
                up = cross(to, right);
                fwd = {-to.x, -to.y, -to.z};
            } else if (velocity_aligned) {
                velocity_alignment_basis(wvel, mt != nullptr, right, up, fwd);
            }
            Vector3 rr, uu;
            apply_particle_rotation(right, up, fwd, p.rotation, mt != nullptr, rr, uu, ff_rot, z_rotation, exact_trig);
            ax = rr * (sx * 0.5f);
            ay = uu * (sy * 0.5f);
            // Sprite pivot (post-aspect) and renderer pivot (pre-aspect).
            const float off_x = sx_raw * r->pivot.x - sx * (px - 0.5f);
            const float off_y = sy_raw * r->pivot.y - sy * (py - 0.5f);
            if (off_x != 0.0f) center = center + rr * off_x;
            if (off_y != 0.0f) center = center + uu * off_y;
        }
        if (mt) {
            // ax and ay are half the particle's size along the basis: a mesh vertex x of 0.5 lands where the
            // billboard's right edge would.
            const float du = u1 - u0, dv = v1 - v0;
            Vector3 az{0, 0, 0};
            if (mt->has_z || kLit || instances) {
                const float sz = c.main.size3d ? p.start_size.z * abs_scz : sx;
                az = ff_rot * sz;
            }
            if constexpr (kPackedColor) {
                if (instances) {
                    // Use exactly the CPU path's sorted, culled, pivoted basis and evaluated RGBA.
                    (*instances)[instances->count++] = {
                        render::detail::InstanceRows::from_columns(ax * 2.0f, ay * 2.0f, az, center), out_col};
                    continue;
                }
            }
            // Inverse transpose of the three orthogonal (scaled) particle basis columns.
            Vector3 nx{}, ny{}, nz{};
            if constexpr (kLit) {
                auto inverse_axis = [](Vector3 v) {
                    const float d = dot(v, v);
                    return d > 0.0f ? v * (1.0f / d) : Vector3{};
                };
                nx = inverse_axis(ax * 2.0f);
                ny = inverse_axis(ay * 2.0f);
                nz = inverse_axis(az);
            }
            const Vector3* mp = mt->pos.data();
            const Vector2* muv = mt->uv.data();
            for (size_t v = 0; v < verts_per; v++) {
                const Vector3 q = mp[v];
                Vector3 pos = center + ax * (2.0f * q.x) + ay * (2.0f * q.y);
                if (q.z != 0.0f) pos = pos + az * q.z;
                dst[v] = {pos, out_col, {u0 + muv[v].x * du, v0 + muv[v].y * dv}};
                if constexpr (kLit) {
                    const Vector3 n = mt->normals[v];
                    dst[v].normal = normalized(nx * n.x + ny * n.y + nz * n.z);
                }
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
        if constexpr (kLit) {
            // The front face follows the emitted winding. Normal Direction bends its corners outward.
            const Vector3 face = normalized(cross(ay, ax));
            const float bias = std::clamp(r->normal_direction, 0.0f, 1.0f);
            for (int k = 0; k < 4; ++k) {
                const Vector3 outward = normalized(dst[k].pos - center);
                dst[k].normal = normalized(face * bias + outward * (1.0f - bias));
            }
        }
        dst += 4;
    }
    if (cull_tested) {
        g_cull_stats.tested += cull_tested;
        g_cull_stats.culled += cull_culled;
    }
    if (out_culled_any) *out_culled_any = culled_any;
    if (out_ortho_bounds) {
        out_ortho_bounds->clamped_any = clamped_any;
        out_ortho_bounds->min_raw_size = min_raw_size;
        out_ortho_bounds->max_raw_size = max_raw_size;
    }
    if (!instances) out_verts.set_size_uninit(size_t(dst - out_verts.data()));
    return first_sprite;
}

// Submits pre-uploaded particle GPU buffers (one interleaved stream) with 16-bit
// indices. Used by both fresh uploads and same-frame multi-camera cache hits.
void submit_particle_gpu_draw(render::Material* mat, render::Texture* override_tex, const render::PropertySheet* pb,
                              gfx::Buffer* vb, uint32_t vb_off, size_t vert_stride, bool packed_color, gfx::Buffer* ib,
                              uint32_t first_index, uint32_t index_count,
                              const gfx::VertexStream* instance_stream = nullptr, uint32_t instance_count = 1) {
    if (!mat || !vb || !ib || index_count == 0) return;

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
    call.index_count = index_count;
    call.topology = gfx::Topology::Triangles;

    const bool normals = vert_stride == sizeof(LitParticleVert);
    const bool lit = normals && (!instance_stream || render::particle_uses_legacy_prepass(mat));
    if (normals) {
        static const gfx::VertexAttrib attribs[] = {
            kParticleAttribsF32[0], kParticleAttribsF32[1], kParticleAttribsF32[2],
            {gfx::Semantic::Normal, 0, gfx::AttribFormat::Float32, 3, 0, offsetof(LitParticleVert, normal)},
        };
        call.attribs = attribs;
        call.attrib_count = 4;
    }
    gfx::VertexAttrib attrs[16];
    if (instance_stream)
        render::detail::bind_instances(call, attrs, instance_stream->buffer, instance_stream->offset, instance_count, true);
    const bool has_pb = pb && !pb->all().empty();
    if (!lit && !has_pb) {
        render::submit_plain_particle_draw(mat, override_tex, call);
        return;
    }

    const bool need_rc = !mat->props.find(prop_renderer_color());
    const bool need_fl = !mat->props.find(prop_flip());
    static render::PropertySheet overrides;
    if (has_pb) overrides = *pb;
    else overrides.clear();
    if (!overrides.find(prop_main_tex()) && override_tex) overrides.set_texture(prop_main_tex(), override_tex);
    const float one[4] = {1, 1, 1, 1};
    if (!overrides.find(prop_renderer_color()) && need_rc) overrides.set_vector(prop_renderer_color(), one);
    if (!overrides.find(prop_flip()) && need_fl) overrides.set_vector(prop_flip(), one);
    if (lit && render::submit_legacy_particle_draw(mat, overrides, call)) return;
    render::submit_draw_call(mat, &overrides, nullptr, render::Matrix4::identity(), true, call);
}

// Uploads quad particle vertices into the transient vertex ring, binds the shared static quad index buffer,
// submits the draw call, and returns the uploaded GPU vertex span.
bool upload_and_submit_particle_quads(render::Material* mat, render::Texture* override_tex,
                                      const render::PropertySheet* pb, const void* verts_data, size_t vert_stride,
                                      bool packed_color, size_t quads, gfx::Buffer*& out_vb, uint32_t& out_vb_off) {
    out_vb = nullptr;
    out_vb_off = 0;
    if (!mat || quads == 0) return false;
    if (!render::upload_transient_bytes(gfx::BufferKind::Vertex, verts_data, quads * 4 * vert_stride, out_vb,
                                        out_vb_off))
        return false;
    gfx::Buffer* ib = nullptr;
    uint32_t first_index = 0;
    if (!get_quad_index_buffer(quads, ib, first_index)) return false;
    submit_particle_gpu_draw(mat, override_tex, pb, out_vb, out_vb_off, vert_stride, packed_color, ib, first_index,
                             uint32_t(quads * 6));
    return true;
}

// --- Same-frame multi-camera particle geometry cache ------------------------------------------------------------
//
// When multiple cameras draw the same ParticleSystemRenderer in one frame (e.g., Main Camera + LightMaskCamera),
// the generated transient vertex (and mesh index) spans remain immutable in the frame's open transient ring range
// until `rings_end_frame()` or a ring buffer reallocation (`transient_ring_epoch()`). Reusing those GPU spans
// avoids redundant CPU vertex generation and GPU uploads while keeping draw order and vertices bit-exact.

bool multicam_cache_enabled() {
    static int on = -1;
    if (on < 0) {
        on = env_switch("RADICAL_PARTICLE_MULTICAM_CACHE", true);
        if (!on) RLOG("particles", "multi-camera geometry cache off (RADICAL_PARTICLE_MULTICAM_CACHE=0)");
    }
    return on != 0;
}

MulticamCacheStats g_mc_stats;

inline bool same_v3(const Vector3& a, const Vector3& b) { return a.x == b.x && a.y == b.y && a.z == b.z; }
inline bool same_mat3(const Mat3& a, const Mat3& b) {
    return same_v3(a.c0, b.c0) && same_v3(a.c1, b.c1) && same_v3(a.c2, b.c2);
}

struct RenderFrameKey {
    Vector3 scale;
    Vector3 space_pos;
    Vector3 space_scale;
    Mat3 space_rot;
    Mat3 emitter_rot;
    bool space_is_identity = true;
    bool space_rot_is_identity = true;
    bool space_scale_is_one = true;
    bool has_emitter_rot = false;
};

inline void fill_frame_key(const ParticleSystemRenderer* r, const Frame& f, RenderFrameKey& k) {
    k.scale = f.scale;
    k.space_is_identity = f.space_is_identity;
    if (!f.space_is_identity) {
        k.space_pos = f.space_pos;
        k.space_rot_is_identity = f.space_rot_is_identity;
        k.space_scale_is_one = f.space_scale_is_one;
        if (!f.space_rot_is_identity) k.space_rot = f.space_rot;
        if (!f.space_scale_is_one) k.space_scale = f.space_scale;
    }
    k.has_emitter_rot = (r->render_alignment == 2 && r->render_mode != 1 && r->render_mode != 2 && r->render_mode != 3);
    if (k.has_emitter_rot) k.emitter_rot = f.emitter_rot;
}

inline bool frame_matches_key(const ParticleSystemRenderer* r, const Frame& f, const RenderFrameKey& b) {
    if (!same_v3(f.scale, b.scale) || f.space_is_identity != b.space_is_identity) return false;
    const bool has_erot = (r->render_alignment == 2 && r->render_mode != 1 && r->render_mode != 2 && r->render_mode != 3);
    if (has_erot != b.has_emitter_rot) return false;
    if (!f.space_is_identity) {
        if (!same_v3(f.space_pos, b.space_pos) || f.space_rot_is_identity != b.space_rot_is_identity ||
            f.space_scale_is_one != b.space_scale_is_one)
            return false;
        if (!f.space_rot_is_identity && !same_mat3(f.space_rot, b.space_rot)) return false;
        if (!f.space_scale_is_one && !same_v3(f.space_scale, b.space_scale)) return false;
    }
    if (has_erot && !same_mat3(f.emitter_rot, b.emitter_rot)) return false;
    return true;
}

struct RendererGeomProps {
    int32_t render_mode = 0;
    int32_t sort_mode = 0;
    int32_t render_alignment = 0;
    float min_particle_size = 0;
    float max_particle_size = 0;
    float velocity_scale = 0;
    float length_scale = 0;
    float pivot_x = 0, pivot_y = 0;
    float flip_x = 0, flip_y = 0;
    float normal_direction = 1;
    int32_t mesh_id = 0;
    uint64_t mesh_rev = 0;
};

inline void fill_renderer_props(const ParticleSystemRenderer* r, const MeshTemplate* mt, RendererGeomProps& p) {
    p.render_mode = r->render_mode;
    p.sort_mode = r->sort_mode;
    p.render_alignment = r->render_alignment;
    p.min_particle_size = r->min_particle_size;
    p.max_particle_size = r->max_particle_size;
    p.velocity_scale = r->velocity_scale;
    p.length_scale = r->length_scale;
    p.pivot_x = r->pivot.x;
    p.pivot_y = r->pivot.y;
    p.flip_x = r->flip.x;
    p.flip_y = r->flip.y;
    p.normal_direction = r->normal_direction;
    p.mesh_id = mt ? mt->mesh_id : 0;
    p.mesh_rev = mt ? mt->revision : 0;
}

inline bool renderer_matches_props(const ParticleSystemRenderer* r, const MeshTemplate* mt, const RendererGeomProps& b) {
    return r->render_mode == b.render_mode && r->sort_mode == b.sort_mode &&
           r->render_alignment == b.render_alignment && r->min_particle_size == b.min_particle_size &&
           r->max_particle_size == b.max_particle_size && r->velocity_scale == b.velocity_scale &&
           r->length_scale == b.length_scale && r->pivot.x == b.pivot_x && r->pivot.y == b.pivot_y &&
           r->flip.x == b.flip_x && r->flip.y == b.flip_y && r->normal_direction == b.normal_direction &&
           (mt ? mt->mesh_id : 0) == b.mesh_id && (mt ? mt->revision : 0) == b.mesh_rev;
}

enum VertLayout : uint8_t {
    kVertLayoutU8 = 0,
    kVertLayoutF32 = 1,
    kVertLayoutLit = 2,
};

template <typename VertT>
constexpr uint8_t vert_layout_of() {
    if constexpr (std::is_same_v<VertT, ParticleVert24>) return kVertLayoutU8;
    else if constexpr (std::is_same_v<VertT, LitParticleVert>) return kVertLayoutLit;
    else return kVertLayoutF32;
}

enum CamDepBits : uint8_t {
    kCamRight = 1u << 0,
    kCamUp = 1u << 1,
    kCamForward = 1u << 2,
    kCamPos = 1u << 3,
    kCamOrthoFlag = 1u << 4,
    kCamOrthoSize = 1u << 5,
    kCamPerspFov = 1u << 6,
};

uint8_t compute_cam_deps(const ParticleSystemRenderer* r, size_t particle_count, bool is_mesh, bool cam_ortho) {
    uint8_t deps = 0;
    const bool sorted = (r->sort_mode != 0 && particle_count > 1);
    if (sorted) {
        if (r->sort_mode == 1) deps |= kCamPos;
        else if (r->sort_mode != 2 && r->sort_mode != 3) deps |= (kCamPos | kCamForward);
    }
    const bool has_minmax = !is_mesh && (r->max_particle_size > 0.0f || r->min_particle_size > 0.0f);
    if (has_minmax) {
        deps |= kCamOrthoFlag;
        if (cam_ortho) deps |= kCamOrthoSize;
        else deps |= (kCamPos | kCamForward | kCamPerspFov);
    }
    if (r->render_mode == 1) {  // Stretched billboard
        deps |= (kCamForward | kCamUp);
    } else if (r->render_mode == 3) {  // VerticalBillboard
        deps |= kCamForward;
    } else if (r->render_mode != 2) {  // Billboard (0) or Mesh (4)
        if (r->render_alignment == 3) {  // Facing
            if (r->render_mode == 0) deps |= kCamOrthoFlag;
            if (r->render_mode == 0 && !cam_ortho) deps |= (kCamPos | kCamUp);
            else deps |= (kCamRight | kCamUp | kCamForward);
        } else if (r->render_alignment != 1 && r->render_alignment != 2 &&
                   r->render_alignment != 4) {  // View / default (World, Local, Velocity are camera-independent)
            deps |= (kCamRight | kCamUp | kCamForward);
        }
    }
    return deps;
}

struct CachedRendererGeom {
    const ParticleSystemRenderer* renderer = nullptr;
    int32_t renderer_id = 0;
    const ParticleSystem* ps = nullptr;
    int32_t ps_id = 0;
    const SystemConfig* config_ptr = nullptr;
    uint64_t ps_version = 0;
    size_t particle_count = 0;
    const Particle* particles_data = nullptr;
    uint64_t sprite_sheet_ver = 0;  // 0 when Sprites-mode TextureSheetModule is inactive
    RenderFrameKey frame;
    RendererGeomProps rprops;
    CameraBasis cam;
    uint8_t cam_deps = 0;
    OrthoSizeBounds ortho_bounds;
    bool culled_any = false;
    ParticleFrustum frustum;

    gfx::Buffer* vb = nullptr;
    uint32_t vb_off = 0;
    uint32_t draw_count = 0;   // quads (non-mesh) or index_count (mesh)
    uint32_t mesh_drawn = 0;   // particles drawn in mesh mode (for stats)
    gfx::Buffer* ib = nullptr; // mesh mode only (quad mode uses shared static quad IB)
    uint32_t ib_first_index = 0;
    uint64_t ib_epoch = 0;
    uint8_t vert_layout = 0;
    bool is_mesh = false;
    render::Texture* override_tex = nullptr;
};

template <typename EntryT>
bool same_camera_for_entry(const EntryT& e, const CameraBasis& cam, const ParticleFrustum& frustum) {
    // If the cached vertex span dropped off-screen particles for the producing camera, another camera can
    // reuse it only when its clip frustum is identical (otherwise particles visible in the second camera
    // would be missing). When no particle was culled, all particles are present and frustum differences
    // remain safely reusable across cameras.
    if (e.culled_any && !(e.frustum == frustum)) return false;
    const uint8_t d = e.cam_deps;
    if ((d & kCamOrthoFlag) && e.cam.ortho != cam.ortho) return false;
    if ((d & kCamRight) && !same_v3(e.cam.right, cam.right)) return false;
    if ((d & kCamUp) && !same_v3(e.cam.up, cam.up)) return false;
    if ((d & kCamForward) && !same_v3(e.cam.forward, cam.forward)) return false;
    if ((d & kCamPos) && !same_v3(e.cam.pos, cam.pos)) return false;
    if ((d & kCamPerspFov) && e.cam.tan_half_fov != cam.tan_half_fov) return false;
    if (d & kCamOrthoSize) {
        if (e.cam.ortho_size != cam.ortho_size) {
            if (e.ortho_bounds.clamped_any) return false;
            const float ortho_vh = 2.0f * cam.ortho_size;
            if (ortho_vh > 0.0f) {
                if (e.rprops.max_particle_size > 0.0f &&
                    e.ortho_bounds.max_raw_size > e.rprops.max_particle_size * ortho_vh)
                    return false;
                if (e.rprops.min_particle_size > 0.0f &&
                    e.ortho_bounds.min_raw_size < e.rprops.min_particle_size * ortho_vh)
                    return false;
            }
        }
    }
    return true;
}

constexpr size_t kMaxCachedRenderers = 256;
constexpr size_t kMinSplitCachedQuads = 32;

struct FrameGeomCache {
    gfx::Device* dev = nullptr;
    uint64_t vb_epoch = 0;
    uint32_t gen = 1;
    std::vector<CachedRendererGeom> entries;

    void sync(gfx::Device* cur_dev, uint64_t cur_vb_epoch) {
        if (dev == cur_dev && vb_epoch == cur_vb_epoch) return;
        dev = cur_dev;
        vb_epoch = cur_vb_epoch;
        entries.clear();
        if (++gen == 0) gen = 1;
    }

    const CachedRendererGeom* find(const ParticleSystemRenderer* r) const {
        if (r->geom_cache_gen != gen) return nullptr;
        const uint16_t slot = r->geom_cache_slot;
        if (slot >= entries.size()) return nullptr;
        const CachedRendererGeom& e = entries[slot];
        if (e.renderer != r || e.renderer_id != r->instance_id) return nullptr;
        return &e;
    }

    CachedRendererGeom* alloc_slot(const ParticleSystemRenderer* r) {
        if (r->geom_cache_gen == gen && r->geom_cache_slot < entries.size()) {
            CachedRendererGeom& e = entries[r->geom_cache_slot];
            if (e.renderer == r && e.renderer_id == r->instance_id) return &e;
        }
        if (entries.size() >= kMaxCachedRenderers) return nullptr;
        if (entries.capacity() < kMaxCachedRenderers) entries.reserve(kMaxCachedRenderers);
        const uint16_t slot = uint16_t(entries.size());
        entries.emplace_back();
        r->geom_cache_slot = slot;
        r->geom_cache_gen = gen;
        CachedRendererGeom& e = entries.back();
        e.renderer = r;
        e.renderer_id = r->instance_id;
        return &e;
    }
};

FrameGeomCache g_geom_cache;

// --- Cross-frame persistent particle VB cache -------------------------------------------------------------------
//
// Bounded per-renderer persistent GPU vertex buffer cache for ParticleSystemRenderers whose particles and
// render parameters stay unchanged across frames (slow-mo, paused, FixedUpdate-driven Simulate(), or idle).
// Mirrors SkinnedVBCache in runtime/render/sprite.cpp:
//   - Frame N (first frame or after change): builds into transient ring (zero create_buffer churn at 60Hz).
//   - Frame N+1 (unchanged key across frame_number() boundary): promotes once into a BufferUsage::Dynamic VB.
//   - Frames N+2..N+k: binds the persistent VB directly with 0 CPU transforms and 0 GPU uploads.
//   - Intermittent change (< kDemoteChanges): updates in-place via write_buffer(0) (GXM allocates fresh backing
//     memory & retires in-flight memory by fence; D3D11 maps WRITE_DISCARD), flushing legacy prepass first.
//   - Sustained per-frame motion (>= kDemoteChanges): demotes back to the transient ring.
//   - Camera-independent modes (e.g. Mesh with Local/World/Velocity alignment, cam_deps == 0) remain valid
//     across camera rotations; partially culled <= 64 KiB steady systems promote unculled on frustum rotation.

int g_particle_vb_cache_override = -1;
size_t g_particle_vb_budget_override = 0;
ParticleVBCacheStats g_pvb_stats;

bool particle_vb_cache_enabled() {
    if (g_particle_vb_cache_override >= 0) return g_particle_vb_cache_override != 0;
    static int on = -1;
    if (on < 0) {
        on = env_switch("RADICAL_PARTICLE_VB_CACHE", true);
        if (!on) RLOG("particles", "persistent particle VB cache off (RADICAL_PARTICLE_VB_CACHE=0)");
    }
    return on != 0;
}

inline uint64_t current_sprite_sheet_ver(const ParticleSystem* ps) {
    const TextureSheetModule& ts = ps->cfg().texture_sheet.get();
    if (!ts.enabled || ts.mode != 1 || ts.sprite_ids.empty()) return 0;
    ensure_sprite_sheet_cache(ts);
    return ts.cache_content_version;
}

template <typename EntryT>
bool sim_and_props_match(const EntryT& e, const ParticleSystemRenderer* r, const ParticleSystem* ps, const Frame& f,
                         const MeshTemplate* mt, uint64_t sprite_sheet_ver, uint8_t vert_layout, bool is_mesh) {
    if (e.ps != ps || e.ps_id != ps->instance_id || e.config_ptr != ps->config.get() ||
        e.ps_version != ps->geometry_version || e.particle_count != ps->particles.size() ||
        e.particles_data != ps->particles.data())
        return false;
    if (e.vert_layout != vert_layout || e.is_mesh != is_mesh) return false;
    if (e.sprite_sheet_ver != sprite_sheet_ver) return false;
    if (!renderer_matches_props(r, mt, e.rprops)) return false;
    if (!frame_matches_key(r, f, e.frame)) return false;
    return true;
}

struct PersistentVBEntry {
    const ParticleSystemRenderer* renderer = nullptr;
    int32_t renderer_id = 0;
    const ParticleSystem* ps = nullptr;
    int32_t ps_id = 0;
    const SystemConfig* config_ptr = nullptr;
    uint64_t ps_version = 0;
    size_t particle_count = 0;
    const Particle* particles_data = nullptr;
    uint64_t sprite_sheet_ver = 0;
    RenderFrameKey frame;
    RendererGeomProps rprops;
    CameraBasis cam;
    uint8_t cam_deps = 0;
    OrthoSizeBounds ortho_bounds;
    bool culled_any = false;
    ParticleFrustum frustum;
    uint8_t vert_layout = 0;
    bool is_mesh = false;

    std::unique_ptr<gfx::Buffer> vb;
    size_t vb_cap_bytes = 0;
    uint32_t vb_used_bytes = 0;
    uint32_t vert_count = 0;
    uint32_t draw_count = 0;   // quads (billboard) or index_count (mesh)
    uint32_t mesh_drawn = 0;   // drawn particle count (mesh mode)
    render::Texture* override_tex = nullptr;

    int last_seen_frame = -1;
    uint8_t consecutive_changes = 0;
    bool has_key = false;
};

struct ParticleVBCache {
#ifdef __vita__
    static constexpr size_t kDefaultMaxTotalBytes = 3 * 1024 * 1024;   // 3 MiB persistent budget on Vita
    static constexpr size_t kDefaultMaxSingleBytes = 512 * 1024;       // 512 KiB max per renderer on Vita
#else
    static constexpr size_t kDefaultMaxTotalBytes = 16 * 1024 * 1024;  // 16 MiB persistent budget on PC
    static constexpr size_t kDefaultMaxSingleBytes = 2 * 1024 * 1024;  // 2 MiB max per renderer on PC
#endif
    static constexpr size_t kMaxTrackedRenderers = 256;
    static constexpr size_t kMaxUnculledPromoteBytes = 64 * 1024;
    static constexpr int kIdleFrames = 48;
    static constexpr uint8_t kDemoteChanges = 4;

    std::vector<PersistentVBEntry> entries;
    size_t total_bytes = 0;
    size_t resident_buffers = 0;
    const gfx::Device* dev = nullptr;
    int last_prune_frame = -1;

    static size_t max_total_bytes() {
        return g_particle_vb_budget_override > 0 ? g_particle_vb_budget_override : kDefaultMaxTotalBytes;
    }
    static size_t max_single_bytes() { return std::min(kDefaultMaxSingleBytes, max_total_bytes()); }
    static size_t align_bytes(size_t bytes) { return (std::max<size_t>(bytes, 16) + 15) & ~size_t(15); }

    PersistentVBEntry* find(const ParticleSystemRenderer* r) {
        if (!r) return nullptr;
        const int32_t slot = r->persistent_vb_slot;
        if (slot < 0 || size_t(slot) >= entries.size()) return nullptr;
        PersistentVBEntry& e = entries[size_t(slot)];
        if (e.renderer != r || e.renderer_id != r->instance_id) return nullptr;
        return &e;
    }

    void release_buffer(PersistentVBEntry& e, bool flush, bool count_demotion) {
        if (!e.vb) return;
        if (flush) render::flush_legacy_prepass();
        total_bytes = (e.vb_cap_bytes <= total_bytes) ? (total_bytes - e.vb_cap_bytes) : 0;
        resident_buffers = (resident_buffers > 0) ? (resident_buffers - 1) : 0;
        e.vb.reset();
        e.vb_cap_bytes = 0;
        e.vb_used_bytes = 0;
        e.vert_count = 0;
        e.consecutive_changes = 0;
        if (count_demotion) ++g_pvb_stats.demotions;
    }

    void detach(const ParticleSystemRenderer* r, bool flush) {
        if (!r) return;
        const int32_t slot = r->persistent_vb_slot;
        r->persistent_vb_slot = -1;
        if (slot < 0 || size_t(slot) >= entries.size()) return;
        if (entries[size_t(slot)].renderer != r) return;
        if (entries[size_t(slot)].vb) {
            if (flush) render::flush_legacy_prepass();
            // Re-index after flush (defensive).
            PersistentVBEntry& e = entries[size_t(slot)];
            if (e.vb) {
                total_bytes = (e.vb_cap_bytes <= total_bytes) ? (total_bytes - e.vb_cap_bytes) : 0;
                resident_buffers = (resident_buffers > 0) ? (resident_buffers - 1) : 0;
                e.vb.reset();
                e.vb_cap_bytes = 0;
            }
        }
        const size_t last = entries.size() - 1;
        if (size_t(slot) != last) {
            entries[size_t(slot)] = std::move(entries[last]);
            if (entries[size_t(slot)].renderer) entries[size_t(slot)].renderer->persistent_vb_slot = slot;
        }
        entries.pop_back();
    }

    void detach_by_mesh(int32_t mesh_id) {
        if (!mesh_id) return;
        for (size_t i = entries.size(); i-- > 0;) {
            if (entries[i].is_mesh && entries[i].rprops.mesh_id == mesh_id) {
                detach(entries[i].renderer, true);
            }
        }
    }

    void clear(bool flush) {
        if (flush && resident_buffers > 0) render::flush_legacy_prepass();
        while (!entries.empty()) {
            if (entries.back().renderer) entries.back().renderer->persistent_vb_slot = -1;
            entries.pop_back();
        }
        total_bytes = 0;
        resident_buffers = 0;
        dev = nullptr;
        last_prune_frame = -1;
    }

    void sync_context(const gfx::Device* cur_dev, int cur_frame) {
        if (dev != cur_dev) {
            clear(false);
            dev = cur_dev;
        }
        if (cur_frame != last_prune_frame && (cur_frame < last_prune_frame || cur_frame - last_prune_frame >= 8)) {
            last_prune_frame = cur_frame;
            for (size_t i = entries.size(); i-- > 0;) {
                const int last = entries[i].last_seen_frame;
                if (cur_frame < last || cur_frame - last > kIdleFrames) {
                    const bool had_vb = (entries[i].vb != nullptr);
                    detach(entries[i].renderer, true);
                    if (had_vb) ++g_pvb_stats.evictions;
                }
            }
        }
    }

    bool make_room(size_t need_bytes, int cur_frame, const ParticleSystemRenderer* keep) {
        const size_t aligned = align_bytes(need_bytes);
        const size_t max_tot = max_total_bytes();
        const size_t max_one = max_single_bytes();
        if (need_bytes == 0 || aligned > max_one || aligned > max_tot) return false;
        while (total_bytes + aligned > max_tot) {
            size_t victim = SIZE_MAX;
            for (size_t i = 0; i < entries.size(); ++i) {
                const PersistentVBEntry& e = entries[i];
                if (!e.vb || e.renderer == keep || e.last_seen_frame == cur_frame) continue;
                if (victim == SIZE_MAX || e.last_seen_frame < entries[victim].last_seen_frame) victim = i;
            }
            if (victim == SIZE_MAX) return false;
            release_buffer(entries[victim], true, false);
            ++g_pvb_stats.evictions;
        }
        return true;
    }

    PersistentVBEntry* ensure_entry(const ParticleSystemRenderer* r, int cur_frame) {
        if (PersistentVBEntry* existing = find(r)) return existing;
        if (entries.size() >= kMaxTrackedRenderers) {
            // Prefer evicting an older metadata-only entry; otherwise an older non-current-frame resident entry.
            size_t victim = SIZE_MAX;
            for (size_t i = 0; i < entries.size(); ++i) {
                if (entries[i].vb || entries[i].last_seen_frame == cur_frame) continue;
                if (victim == SIZE_MAX || entries[i].last_seen_frame < entries[victim].last_seen_frame) victim = i;
            }
            if (victim == SIZE_MAX) {
                for (size_t i = 0; i < entries.size(); ++i) {
                    if (entries[i].last_seen_frame == cur_frame) continue;
                    if (victim == SIZE_MAX || entries[i].last_seen_frame < entries[victim].last_seen_frame) victim = i;
                }
            }
            if (victim == SIZE_MAX) return nullptr;
            const bool had_vb = (entries[victim].vb != nullptr);
            detach(entries[victim].renderer, true);
            if (had_vb) ++g_pvb_stats.evictions;
        }
        if (entries.capacity() < kMaxTrackedRenderers) entries.reserve(kMaxTrackedRenderers);
        const int32_t slot = int32_t(entries.size());
        entries.emplace_back();
        PersistentVBEntry& e = entries.back();
        e.renderer = r;
        e.renderer_id = r->instance_id;
        r->persistent_vb_slot = slot;
        return &e;
    }

    void attach_buffer(PersistentVBEntry& e, std::unique_ptr<gfx::Buffer> buf, uint32_t used_bytes,
                       uint32_t vert_count, int cur_frame) {
        if (e.vb) release_buffer(e, true, false);
        const size_t cap = buf->size > 0 ? buf->size : align_bytes(used_bytes);
        e.vb = std::move(buf);
        e.vb_cap_bytes = cap;
        e.vb_used_bytes = used_bytes;
        e.vert_count = vert_count;
        e.last_seen_frame = cur_frame;
        e.consecutive_changes = 0;
        total_bytes += cap;
        ++resident_buffers;
    }
};

ParticleVBCache g_pvb_cache;

void detach_persistent_vb(const ParticleSystemRenderer* r, bool flush) { g_pvb_cache.detach(r, flush); }

void fill_persistent_key(PersistentVBEntry& e, const ParticleSystemRenderer* r, const ParticleSystem* ps,
                         const Frame& f, const MeshTemplate* mt, const CameraBasis& cam, uint8_t cam_deps,
                         const OrthoSizeBounds& ortho_bounds, bool culled_any, const ParticleFrustum& frustum,
                         uint64_t sprite_sheet_ver, uint32_t draw_count, uint32_t mesh_drawn, uint8_t vert_layout,
                         bool is_mesh, render::Texture* override_tex, int cur_frame) {
    e.ps = ps;
    e.ps_id = ps->instance_id;
    e.config_ptr = ps->config.get();
    e.ps_version = ps->geometry_version;
    e.particle_count = ps->particles.size();
    e.particles_data = ps->particles.data();
    e.sprite_sheet_ver = sprite_sheet_ver;
    fill_frame_key(r, f, e.frame);
    fill_renderer_props(r, mt, e.rprops);
    e.cam = cam;
    e.cam_deps = cam_deps;
    e.ortho_bounds = ortho_bounds;
    e.culled_any = culled_any;
    e.frustum = frustum;
    e.draw_count = draw_count;
    e.mesh_drawn = mesh_drawn;
    e.vert_layout = vert_layout;
    e.is_mesh = is_mesh;
    e.override_tex = override_tex;
    e.last_seen_frame = cur_frame;
    e.has_key = true;
}

const CachedRendererGeom* lookup_valid_entry(const ParticleSystemRenderer* r, const ParticleSystem* ps,
                                             const Frame& f, const MeshTemplate* mt, const CameraBasis& cam,
                                             const ParticleFrustum& frustum, uint8_t vert_layout, bool is_mesh) {
    const CachedRendererGeom* e = g_geom_cache.find(r);
    if (!e) return nullptr;
    if (!sim_and_props_match(*e, r, ps, f, mt, current_sprite_sheet_ver(ps), vert_layout, is_mesh)) return nullptr;
    if (is_mesh && e->ib && e->ib_epoch != render::transient_ring_epoch(gfx::BufferKind::Index)) return nullptr;
    if (!same_camera_for_entry(*e, cam, frustum)) return nullptr;
    return e;
}

void fill_cache_entry(CachedRendererGeom& e, const ParticleSystemRenderer* r, const ParticleSystem* ps,
                      const Frame& f, const MeshTemplate* mt, const CameraBasis& cam, uint8_t cam_deps,
                      const OrthoSizeBounds& ortho_bounds, bool culled_any, const ParticleFrustum& frustum,
                      uint64_t sprite_sheet_ver, gfx::Buffer* vb, uint32_t vb_off, uint32_t draw_count,
                      uint32_t mesh_drawn, gfx::Buffer* ib, uint32_t ib_first_index, uint64_t ib_epoch,
                      uint8_t vert_layout, bool is_mesh, render::Texture* override_tex) {
    e.ps = ps;
    e.ps_id = ps->instance_id;
    e.config_ptr = ps->config.get();
    e.ps_version = ps->geometry_version;
    e.particle_count = ps->particles.size();
    e.particles_data = ps->particles.data();
    e.sprite_sheet_ver = sprite_sheet_ver;
    fill_frame_key(r, f, e.frame);
    fill_renderer_props(r, mt, e.rprops);
    e.cam = cam;
    e.cam_deps = cam_deps;
    e.ortho_bounds = ortho_bounds;
    e.culled_any = culled_any;
    e.frustum = frustum;
    e.vb = vb;
    e.vb_off = vb_off;
    e.draw_count = draw_count;
    e.mesh_drawn = mesh_drawn;
    e.ib = ib;
    e.ib_first_index = ib_first_index;
    e.ib_epoch = ib_epoch;
    e.vert_layout = vert_layout;
    e.is_mesh = is_mesh;
    e.override_tex = override_tex;
}

// The template has a white COLOR0 so the same shader can use COLOR0 on expanded fallback draws.
// Sheet animation/UV flips and HDR colors need data outside the 52-byte contract.
bool try_instanced_particles(const ParticleSystemRenderer* r, const ParticleSystem* ps, render::Material* mat,
                             const Frame& f, const CameraBasis& cam, const ParticleFrustum& frustum,
                             MeshTemplate& mt, gfx::Device* dev) {
    using namespace render::detail;
    const auto& cfg = ps->cfg();
    if (!r->enable_gpu_instancing || ps->particles.size() < 2 ||
        ps->particles.size() > gfx::max_instances(uint32_t(mt.indices.size())) ||
        cfg.texture_sheet.get().enabled || r->flip.x > 0 || r->flip.y > 0 || !system_uses_unorm8_color(cfg) ||
        !(material_dynamic_batch_3d_flags(mat) & kInstanceColor)) return false;

    static ScratchBuf<ParticleInstance> instances;
    instances.clear();
    ScratchBuf<ParticleVert24> unused;
    append_quads_impl(r, ps, f, cam, ps->particles.size(), unused, &mt, nullptr, &frustum, nullptr, false, &instances);
    if (instances.empty()) return true;
    if (instances.size() == 1) return false;
    if (!mt.vb || mt.vb_dev != dev) {
        if (mt.vb) render::flush_legacy_prepass();
        ensure_mesh_normals(mt);
        std::vector<LitParticleVert> data(mt.nv());
        for (size_t i = 0; i < mt.nv(); ++i)
            data[i] = {mt.pos[i], {1, 1, 1, 1}, mt.uv[i], mt.normals[i]};
        mt.vb = dev->create_buffer(gfx::BufferKind::Vertex, data.size() * sizeof(LitParticleVert), data.data(),
                                   gfx::BufferUsage::Static);
        if (!mt.vb) return false;
        mt.vb_dev = dev;
    }
    gfx::Buffer* ib;
    uint32_t first;
    bool transient;
    gfx::VertexStream stream;
    if (!get_mesh_index_buffer(mt, 1, ib, first, transient) ||
        !render::upload_transient_bytes(gfx::BufferKind::Vertex, instances.data(),
                                        instances.size() * sizeof(ParticleInstance), stream.buffer, stream.offset))
        return false;
    submit_particle_gpu_draw(mat, nullptr, r->property_block_if_any(), mt.vb.get(), 0, sizeof(LitParticleVert),
                             false, ib, first, uint32_t(mt.indices.size()), &stream, uint32_t(instances.size()));
    return true;
}

template <typename VertT>
void draw_mesh_particles_impl(const ParticleSystemRenderer* r, const ParticleSystem* ps, render::Material* mat,
                              const Frame& f, const CameraBasis& cam, const ParticleFrustum& frustum,
                              MeshTemplate& mt, ScratchBuf<VertT>& verts) {
    constexpr bool kPacked = std::is_same_v<VertT, ParticleVert24>;
    constexpr uint8_t kLayout = vert_layout_of<VertT>();
    const size_t nv = mt.nv();
    gfx::Device* dev = render::device();
    if (render::detail::gpu_instancing_enabled(dev) &&
        try_instanced_particles(r, ps, mat, f, cam, frustum, mt, dev)) return;
    // Expanded CPU geometry retains the BakeMesh limit.
    const size_t max_particles = std::min<size_t>(kMaxBatchQuads * 4 / nv, ps->particles.size());
    if (max_particles == 0) return;

    const bool use_pvb = particle_vb_cache_enabled() && dev != nullptr;
    const bool use_mc = multicam_cache_enabled() && dev != nullptr;
    const int cur_frame = render::frame_number();
    const uint64_t ss_ver = (use_pvb || use_mc) ? current_sprite_sheet_ver(ps) : 0;

    // 1. Cross-frame persistent VB fast path (0 CPU vertex transforms, 0 GPU uploads).
    PersistentVBEntry* pe = nullptr;
    if (use_pvb) {
        g_pvb_cache.sync_context(dev, cur_frame);
        pe = g_pvb_cache.find(r);
        if (pe && pe->vb && sim_and_props_match(*pe, r, ps, f, &mt, ss_ver, kLayout, true) &&
            same_camera_for_entry(*pe, cam, frustum)) {
            gfx::Buffer* ib = nullptr;
            uint32_t first_index = 0;
            bool transient_ib = false;
            if (pe->draw_count > 0 && get_mesh_index_buffer(mt, pe->mesh_drawn, ib, first_index, transient_ib)) {
                render::Texture* otex =
                    (pe->override_tex && !pe->override_tex->is_destroyed()) ? pe->override_tex : nullptr;
                submit_particle_gpu_draw(mat, otex, r->property_block_if_any(), pe->vb.get(), 0, sizeof(VertT),
                                         kPacked, ib, first_index, pe->draw_count);
                pe->last_seen_frame = cur_frame;
                pe->consecutive_changes = 0;
                ++g_pvb_stats.hits;
                g_pvb_stats.verts_saved += pe->vert_count;
                g_pvb_stats.bytes_saved += pe->vb_used_bytes;
                return;
            }
        }
    }

    // 2. Same-frame multi-camera transient ring cache (covers LitParticleVert, ParticleVert24, and ParticleVert).
    if (use_mc) {
        g_geom_cache.sync(dev, render::transient_ring_epoch(gfx::BufferKind::Vertex));
        if (const CachedRendererGeom* hit = lookup_valid_entry(r, ps, f, &mt, cam, frustum, kLayout, true)) {
            ++g_mc_stats.hits;
            if (hit->draw_count > 0) {
                gfx::Buffer* ib = hit->ib;
                uint32_t first_index = hit->ib_first_index;
                bool transient_ib = (ib != nullptr);
                if (ib || get_mesh_index_buffer(mt, hit->mesh_drawn, ib, first_index, transient_ib)) {
                    g_mc_stats.mesh_particles_saved += hit->mesh_drawn;
                    submit_particle_gpu_draw(mat, hit->override_tex, r->property_block_if_any(), hit->vb, hit->vb_off,
                                             sizeof(VertT), kPacked, ib, first_index, hit->draw_count);
                }
            }
            return;
        }
        ++g_mc_stats.misses;
    }

    // 3. Decide steady-state promotion (and optional unculled build for camera-independent steady meshes).
    const uint8_t cur_cam_deps = (use_pvb || use_mc) ? compute_cam_deps(r, max_particles, true, cam.ortho) : 0;
    const bool same_frame_active_pvb = (pe && pe->vb && pe->last_seen_frame == cur_frame);
    const bool sim_steady_cross_frame =
        use_pvb && pe && pe->has_key && !same_frame_active_pvb && pe->last_seen_frame != cur_frame &&
        sim_and_props_match(*pe, r, ps, f, &mt, ss_ver, kLayout, true);
    const bool exact_steady_repeat = sim_steady_cross_frame && same_camera_for_entry(*pe, cam, frustum);
    const size_t full_bytes = max_particles * nv * sizeof(VertT);
    const bool promote_unculled =
        sim_steady_cross_frame && !exact_steady_repeat && cur_cam_deps == 0 && pe->culled_any &&
        pe->mesh_drawn * 2u >= max_particles && full_bytes > 0 &&
        full_bytes <= ParticleVBCache::kMaxUnculledPromoteBytes;

    // 4. CPU vertex generation.
    verts.clear();
    bool culled_any = false;
    const ParticleFrustum* cull_frustum = (frustum.valid && !promote_unculled) ? &frustum : nullptr;
    const render::Sprite* first_sprite =
        append_quads_impl(r, ps, f, cam, max_particles, verts, &mt, nullptr, cull_frustum, &culled_any);
    const size_t drawn = verts.size() / nv;
    render::Texture* override_tex =
        (first_sprite && first_sprite->texture && !first_sprite->texture->is_destroyed()) ? first_sprite->texture
                                                                                         : nullptr;
    if (drawn == 0) {
        if (use_mc) {
            g_geom_cache.sync(dev, render::transient_ring_epoch(gfx::BufferKind::Vertex));
            if (CachedRendererGeom* slot = g_geom_cache.alloc_slot(r)) {
                fill_cache_entry(*slot, r, ps, f, &mt, cam, cur_cam_deps, OrthoSizeBounds{}, culled_any, frustum,
                                 ss_ver, nullptr, 0, 0, 0, nullptr, 0, 0, kLayout, true, override_tex);
            }
        }
        return;
    }

    const size_t verts_bytes = verts.size() * sizeof(VertT);
    const uint32_t index_count = uint32_t(drawn * mt.indices.size());
    gfx::Buffer* ib = nullptr;
    uint32_t first_index = 0;
    bool transient_ib = false;

    // 5. Upload: Case A (promote steady to persistent VB), Case B (intermittent update / demote), Case C (ring).
    if (use_pvb && !same_frame_active_pvb) {
        // Case A: steady across frames without a persistent VB -> promote to persistent Dynamic VB.
        if ((!pe || !pe->vb) && (exact_steady_repeat || promote_unculled) &&
            g_pvb_cache.make_room(verts_bytes, cur_frame, r)) {
            if (auto buf = dev->create_buffer(gfx::BufferKind::Vertex, verts_bytes, verts.data(),
                                              gfx::BufferUsage::Dynamic)) {
                if (PersistentVBEntry* slot = g_pvb_cache.ensure_entry(r, cur_frame)) {
                    g_pvb_cache.attach_buffer(*slot, std::move(buf), uint32_t(verts_bytes), uint32_t(verts.size()),
                                              cur_frame);
                    fill_persistent_key(*slot, r, ps, f, &mt, cam, cur_cam_deps, OrthoSizeBounds{}, culled_any,
                                        frustum, ss_ver, index_count, uint32_t(drawn), kLayout, true, override_tex,
                                        cur_frame);
                    ++g_pvb_stats.promotions;
                    ++g_pvb_stats.misses;
                    if (get_mesh_index_buffer(mt, drawn, ib, first_index, transient_ib)) {
                        submit_particle_gpu_draw(mat, override_tex, r->property_block_if_any(), slot->vb.get(), 0,
                                                 sizeof(VertT), kPacked, ib, first_index, index_count);
                    }
                    return;
                }
            }
        }

        // Case B: already owns a persistent VB and key changed on a new frame -> update in-place or demote.
        pe = g_pvb_cache.find(r);
        if (pe && pe->vb && pe->last_seen_frame != cur_frame) {
            if (pe->consecutive_changes < 255) ++pe->consecutive_changes;
            const bool fits_cap = (verts_bytes <= pe->vb_cap_bytes && verts_bytes * 2 >= pe->vb_cap_bytes);
            if (pe->consecutive_changes < ParticleVBCache::kDemoteChanges && fits_cap &&
                verts_bytes <= ParticleVBCache::max_single_bytes() &&
                g_pvb_cache.total_bytes <= ParticleVBCache::max_total_bytes()) {
                render::flush_legacy_prepass();
                if (dev->write_buffer(pe->vb.get(), 0, verts.data(), verts_bytes)) {
                    pe->vb_used_bytes = uint32_t(verts_bytes);
                    pe->vert_count = uint32_t(verts.size());
                    fill_persistent_key(*pe, r, ps, f, &mt, cam, cur_cam_deps, OrthoSizeBounds{}, culled_any, frustum,
                                        ss_ver, index_count, uint32_t(drawn), kLayout, true, override_tex, cur_frame);
                    ++g_pvb_stats.updates;
                    ++g_pvb_stats.misses;
                    if (get_mesh_index_buffer(mt, drawn, ib, first_index, transient_ib)) {
                        submit_particle_gpu_draw(mat, override_tex, r->property_block_if_any(), pe->vb.get(), 0,
                                                 sizeof(VertT), kPacked, ib, first_index, index_count);
                    }
                    return;
                }
            }
            g_pvb_cache.release_buffer(*pe, true, true);
        }
    }

    // Case C: upload to the transient vertex ring.
    gfx::Buffer* vb = nullptr;
    uint32_t vb_off = 0;
    const bool uploaded =
        render::upload_transient_bytes(gfx::BufferKind::Vertex, verts.data(), verts_bytes, vb, vb_off) &&
        get_mesh_index_buffer(mt, drawn, ib, first_index, transient_ib);
    if (uploaded) {
        submit_particle_gpu_draw(mat, override_tex, r->property_block_if_any(), vb, vb_off, sizeof(VertT), kPacked, ib,
                                 first_index, index_count);
    }
    if (use_pvb && uploaded) {
        ++g_pvb_stats.misses;
        if (!same_frame_active_pvb) {
            if (PersistentVBEntry* slot = g_pvb_cache.ensure_entry(r, cur_frame)) {
                if (!slot->vb) {
                    fill_persistent_key(*slot, r, ps, f, &mt, cam, cur_cam_deps, OrthoSizeBounds{}, culled_any,
                                        frustum, ss_ver, index_count, uint32_t(drawn), kLayout, true, override_tex,
                                        cur_frame);
                }
            }
        }
    }
    if (use_mc && uploaded) {
        const uint64_t post_vb_epoch = render::transient_ring_epoch(gfx::BufferKind::Vertex);
        const uint64_t post_ib_epoch = transient_ib ? render::transient_ring_epoch(gfx::BufferKind::Index) : 0;
        g_geom_cache.sync(dev, post_vb_epoch);
        if (CachedRendererGeom* slot = g_geom_cache.alloc_slot(r)) {
            fill_cache_entry(*slot, r, ps, f, &mt, cam, cur_cam_deps, OrthoSizeBounds{}, culled_any, frustum, ss_ver,
                             vb, vb_off, index_count, uint32_t(drawn), transient_ib ? ib : nullptr,
                             transient_ib ? first_index : 0, post_ib_epoch, kLayout, true, override_tex);
        }
    }
}

void draw_mesh_particles(const ParticleSystemRenderer* r, const ParticleSystem* ps, render::Material* mat,
                         const Frame& f, const CameraBasis& cam, const ParticleFrustum& frustum, bool use_u8) {
    MeshTemplate* mt = mesh_template(r);
    if (!mt) return;  // no mesh, or one that can't be drawn (logged once): Unity draws nothing without a mesh
    if (use_u8) draw_mesh_particles_impl(r, ps, mat, f, cam, frustum, *mt, g_verts24);
    else draw_mesh_particles_impl(r, ps, mat, f, cam, frustum, *mt, g_verts);
}

// Standalone billboard draw (all 3 vertex layouts: ParticleVert24, ParticleVert, LitParticleVert) with both
// cross-frame persistent VB caching and same-frame multi-camera transient caching.
template <typename VertT>
void draw_billboard_particles_impl(const ParticleSystemRenderer* r, const ParticleSystem* ps, render::Material* mat,
                                   const Frame& f, const CameraBasis& cam, const ParticleFrustum& frustum,
                                   ScratchBuf<VertT>& verts) {
    constexpr bool kPacked = std::is_same_v<VertT, ParticleVert24>;
    constexpr uint8_t kLayout = vert_layout_of<VertT>();
    const size_t n = std::min<size_t>(ps->particles.size(), kMaxBatchQuads);
    if (n == 0) return;

    gfx::Device* dev = render::device();
    const bool use_pvb = particle_vb_cache_enabled() && dev != nullptr;
    const bool use_mc = multicam_cache_enabled() && dev != nullptr;
    const int cur_frame = render::frame_number();
    const uint64_t ss_ver = (use_pvb || use_mc) ? current_sprite_sheet_ver(ps) : 0;

    // 1. Cross-frame persistent VB fast path.
    PersistentVBEntry* pe = nullptr;
    if (use_pvb) {
        g_pvb_cache.sync_context(dev, cur_frame);
        pe = g_pvb_cache.find(r);
        if (pe && pe->vb && sim_and_props_match(*pe, r, ps, f, nullptr, ss_ver, kLayout, false) &&
            same_camera_for_entry(*pe, cam, frustum)) {
            gfx::Buffer* ib = nullptr;
            uint32_t first_index = 0;
            if (pe->draw_count > 0 && get_quad_index_buffer(pe->draw_count, ib, first_index)) {
                render::Texture* otex =
                    (pe->override_tex && !pe->override_tex->is_destroyed()) ? pe->override_tex : nullptr;
                submit_particle_gpu_draw(mat, otex, r->property_block_if_any(), pe->vb.get(), 0, sizeof(VertT),
                                         kPacked, ib, first_index, pe->draw_count * 6u);
                pe->last_seen_frame = cur_frame;
                pe->consecutive_changes = 0;
                ++g_pvb_stats.hits;
                g_pvb_stats.verts_saved += pe->vert_count;
                g_pvb_stats.bytes_saved += pe->vb_used_bytes;
                return;
            }
        }
    }

    // 2. Same-frame multi-camera transient ring cache.
    if (use_mc) {
        g_geom_cache.sync(dev, render::transient_ring_epoch(gfx::BufferKind::Vertex));
        if (const CachedRendererGeom* hit = lookup_valid_entry(r, ps, f, nullptr, cam, frustum, kLayout, false)) {
            ++g_mc_stats.hits;
            if (hit->draw_count > 0) {
                gfx::Buffer* ib = nullptr;
                uint32_t first_index = 0;
                if (get_quad_index_buffer(hit->draw_count, ib, first_index)) {
                    g_mc_stats.quads_saved += hit->draw_count;
                    submit_particle_gpu_draw(mat, hit->override_tex, r->property_block_if_any(), hit->vb, hit->vb_off,
                                             sizeof(VertT), kPacked, ib, first_index, hit->draw_count * 6u);
                }
            }
            return;
        }
        ++g_mc_stats.misses;
    }

    // 3. Steady-state promotion decision.
    const uint8_t cur_cam_deps = (use_pvb || use_mc) ? compute_cam_deps(r, n, false, cam.ortho) : 0;
    const bool same_frame_active_pvb = (pe && pe->vb && pe->last_seen_frame == cur_frame);
    const bool sim_steady_cross_frame =
        use_pvb && pe && pe->has_key && !same_frame_active_pvb && pe->last_seen_frame != cur_frame &&
        sim_and_props_match(*pe, r, ps, f, nullptr, ss_ver, kLayout, false);
    const bool exact_steady_repeat = sim_steady_cross_frame && same_camera_for_entry(*pe, cam, frustum);
    const size_t full_bytes = n * 4 * sizeof(VertT);
    const bool promote_unculled =
        sim_steady_cross_frame && !exact_steady_repeat && cur_cam_deps == 0 && pe->culled_any &&
        pe->draw_count * 2u >= n && full_bytes > 0 && full_bytes <= ParticleVBCache::kMaxUnculledPromoteBytes;

    // 4. CPU vertex generation.
    OrthoSizeBounds ob;
    bool culled_any = false;
    verts.clear();
    const ParticleFrustum* cull_frustum = (frustum.valid && !promote_unculled) ? &frustum : nullptr;
    const render::Sprite* first_sprite =
        append_quads_impl(r, ps, f, cam, kMaxBatchQuads, verts, nullptr, (use_pvb || use_mc) ? &ob : nullptr,
                          cull_frustum, &culled_any);
    const size_t quads = verts.size() / 4;
    render::Texture* override_tex =
        (first_sprite && first_sprite->texture && !first_sprite->texture->is_destroyed()) ? first_sprite->texture
                                                                                         : nullptr;
    if (quads == 0) {
        if (use_mc) {
            g_geom_cache.sync(dev, render::transient_ring_epoch(gfx::BufferKind::Vertex));
            if (CachedRendererGeom* slot = g_geom_cache.alloc_slot(r)) {
                fill_cache_entry(*slot, r, ps, f, nullptr, cam, cur_cam_deps, ob, culled_any, frustum, ss_ver, nullptr,
                                 0, 0, 0, nullptr, 0, 0, kLayout, false, override_tex);
            }
        }
        return;
    }

    const size_t verts_bytes = quads * 4 * sizeof(VertT);

    // 5. Upload: Case A (promote), Case B (intermittent update / demote), Case C (transient ring).
    if (use_pvb && !same_frame_active_pvb) {
        if ((!pe || !pe->vb) && (exact_steady_repeat || promote_unculled) &&
            g_pvb_cache.make_room(verts_bytes, cur_frame, r)) {
            if (auto buf = dev->create_buffer(gfx::BufferKind::Vertex, verts_bytes, verts.data(),
                                              gfx::BufferUsage::Dynamic)) {
                if (PersistentVBEntry* slot = g_pvb_cache.ensure_entry(r, cur_frame)) {
                    g_pvb_cache.attach_buffer(*slot, std::move(buf), uint32_t(verts_bytes), uint32_t(quads * 4),
                                              cur_frame);
                    fill_persistent_key(*slot, r, ps, f, nullptr, cam, cur_cam_deps, ob, culled_any, frustum, ss_ver,
                                        uint32_t(quads), 0, kLayout, false, override_tex, cur_frame);
                    ++g_pvb_stats.promotions;
                    ++g_pvb_stats.misses;
                    gfx::Buffer* ib = nullptr;
                    uint32_t first_index = 0;
                    if (get_quad_index_buffer(quads, ib, first_index)) {
                        submit_particle_gpu_draw(mat, override_tex, r->property_block_if_any(), slot->vb.get(), 0,
                                                 sizeof(VertT), kPacked, ib, first_index, uint32_t(quads * 6));
                    }
                    return;
                }
            }
        }

        pe = g_pvb_cache.find(r);
        if (pe && pe->vb && pe->last_seen_frame != cur_frame) {
            if (pe->consecutive_changes < 255) ++pe->consecutive_changes;
            const bool fits_cap = (verts_bytes <= pe->vb_cap_bytes && verts_bytes * 2 >= pe->vb_cap_bytes);
            if (pe->consecutive_changes < ParticleVBCache::kDemoteChanges && fits_cap &&
                verts_bytes <= ParticleVBCache::max_single_bytes() &&
                g_pvb_cache.total_bytes <= ParticleVBCache::max_total_bytes()) {
                render::flush_legacy_prepass();
                if (dev->write_buffer(pe->vb.get(), 0, verts.data(), verts_bytes)) {
                    pe->vb_used_bytes = uint32_t(verts_bytes);
                    pe->vert_count = uint32_t(quads * 4);
                    fill_persistent_key(*pe, r, ps, f, nullptr, cam, cur_cam_deps, ob, culled_any, frustum, ss_ver,
                                        uint32_t(quads), 0, kLayout, false, override_tex, cur_frame);
                    ++g_pvb_stats.updates;
                    ++g_pvb_stats.misses;
                    gfx::Buffer* ib = nullptr;
                    uint32_t first_index = 0;
                    if (get_quad_index_buffer(quads, ib, first_index)) {
                        submit_particle_gpu_draw(mat, override_tex, r->property_block_if_any(), pe->vb.get(), 0,
                                                 sizeof(VertT), kPacked, ib, first_index, uint32_t(quads * 6));
                    }
                    return;
                }
            }
            g_pvb_cache.release_buffer(*pe, true, true);
        }
    }

    gfx::Buffer* vb = nullptr;
    uint32_t vb_off = 0;
    const bool uploaded = upload_and_submit_particle_quads(mat, override_tex, r->property_block_if_any(), verts.data(),
                                                           sizeof(VertT), kPacked, quads, vb, vb_off);
    if (use_pvb && uploaded) {
        ++g_pvb_stats.misses;
        if (!same_frame_active_pvb) {
            if (PersistentVBEntry* slot = g_pvb_cache.ensure_entry(r, cur_frame)) {
                if (!slot->vb) {
                    fill_persistent_key(*slot, r, ps, f, nullptr, cam, cur_cam_deps, ob, culled_any, frustum, ss_ver,
                                        uint32_t(quads), 0, kLayout, false, override_tex, cur_frame);
                }
            }
        }
    }
    if (use_mc && uploaded) {
        const uint64_t post_vb_epoch = render::transient_ring_epoch(gfx::BufferKind::Vertex);
        g_geom_cache.sync(dev, post_vb_epoch);
        if (CachedRendererGeom* slot = g_geom_cache.alloc_slot(r)) {
            fill_cache_entry(*slot, r, ps, f, nullptr, cam, cur_cam_deps, ob, culled_any, frustum, ss_ver, vb, vb_off,
                             uint32_t(quads), 0, nullptr, 0, 0, kLayout, false, override_tex);
        }
    }
}

template <typename VertT>
void draw_renderer_batch_impl(const ParticleSystemRenderer* const* list, size_t count, const ParticleBatchKey& k0,
                              const CameraBasis& cam, const ParticleFrustum& frustum, ScratchBuf<VertT>& verts) {
    constexpr bool kPacked = std::is_same_v<VertT, ParticleVert24>;
    constexpr uint8_t kLayout = vert_layout_of<VertT>();
    constexpr uint32_t kStride = uint32_t(sizeof(VertT));
    const bool use_cache = multicam_cache_enabled();
    const bool use_pvb = particle_vb_cache_enabled();
    const int cur_frame = render::frame_number();
    gfx::Device* dev = render::device();
    if (!dev) return;
    if (use_pvb) g_pvb_cache.sync_context(dev, cur_frame);

    struct PendingCacheEntry {
        const ParticleSystemRenderer* r;
        const ParticleSystem* ps;
        RenderFrameKey fkey;
        uint8_t cam_deps;
        OrthoSizeBounds ortho_bounds;
        bool culled_any;
        uint64_t sprite_sheet_ver;
        uint32_t rel_quad_off;
        uint32_t quads;
        render::Texture* override_tex;
    };
    static std::vector<PendingCacheEntry> pending;
    pending.clear();
    verts.clear();

    uint64_t cur_vb_epoch = use_cache ? render::transient_ring_epoch(gfx::BufferKind::Vertex) : 0;
    if (use_cache) g_geom_cache.sync(dev, cur_vb_epoch);

    auto flush_pending = [&]() {
        const size_t quads = verts.size() / 4;
        if (quads > 0) {
            gfx::Buffer* vb = nullptr;
            uint32_t vb_off = 0;
            const bool uploaded = upload_and_submit_particle_quads(
                k0.mat, k0.override_tex, nullptr, verts.data(), sizeof(VertT), kPacked, quads, vb, vb_off);
            if (use_cache) {
                cur_vb_epoch = render::transient_ring_epoch(gfx::BufferKind::Vertex);
                g_geom_cache.sync(dev, cur_vb_epoch);
                if (uploaded && !pending.empty()) {
                    for (const PendingCacheEntry& pe : pending) {
                        if (CachedRendererGeom* slot = g_geom_cache.alloc_slot(pe.r)) {
                            slot->ps = pe.ps;
                            slot->ps_id = pe.ps->instance_id;
                            slot->config_ptr = pe.ps->config.get();
                            slot->ps_version = pe.ps->geometry_version;
                            slot->particle_count = pe.ps->particles.size();
                            slot->particles_data = pe.ps->particles.data();
                            slot->sprite_sheet_ver = pe.sprite_sheet_ver;
                            slot->frame = pe.fkey;
                            fill_renderer_props(pe.r, nullptr, slot->rprops);
                            slot->cam = cam;
                            slot->cam_deps = pe.cam_deps;
                            slot->ortho_bounds = pe.ortho_bounds;
                            slot->culled_any = pe.culled_any;
                            slot->frustum = frustum;
                            slot->vb = vb;
                            slot->vb_off = vb_off + pe.rel_quad_off * 4u * kStride;
                            slot->draw_count = pe.quads;
                            slot->mesh_drawn = 0;
                            slot->ib = nullptr;
                            slot->ib_first_index = 0;
                            slot->ib_epoch = 0;
                            slot->vert_layout = kLayout;
                            slot->is_mesh = false;
                            slot->override_tex = pe.override_tex;
                        }
                    }
                }
            }
        } else if (use_cache && !pending.empty()) {
            cur_vb_epoch = render::transient_ring_epoch(gfx::BufferKind::Vertex);
            g_geom_cache.sync(dev, cur_vb_epoch);
            for (const PendingCacheEntry& pe : pending) {
                if (CachedRendererGeom* slot = g_geom_cache.alloc_slot(pe.r)) {
                    slot->ps = pe.ps;
                    slot->ps_id = pe.ps->instance_id;
                    slot->config_ptr = pe.ps->config.get();
                    slot->ps_version = pe.ps->geometry_version;
                    slot->particle_count = pe.ps->particles.size();
                    slot->particles_data = pe.ps->particles.data();
                    slot->sprite_sheet_ver = pe.sprite_sheet_ver;
                    slot->frame = pe.fkey;
                    fill_renderer_props(pe.r, nullptr, slot->rprops);
                    slot->cam = cam;
                    slot->cam_deps = pe.cam_deps;
                    slot->ortho_bounds = pe.ortho_bounds;
                    slot->culled_any = pe.culled_any;
                    slot->frustum = frustum;
                    slot->vb = nullptr;
                    slot->vb_off = 0;
                    slot->draw_count = 0;
                    slot->mesh_drawn = 0;
                    slot->ib = nullptr;
                    slot->ib_first_index = 0;
                    slot->ib_epoch = 0;
                    slot->vert_layout = kLayout;
                    slot->is_mesh = false;
                    slot->override_tex = pe.override_tex;
                }
            }
        }
        verts.clear();
        pending.clear();
    };

    for (size_t i = 0; i < count;) {
        const ParticleSystemRenderer* r = list[i];
        ParticleSystem* ps = system_of(r);
        if (!ps || ps->particles.empty()) {
            ++i;
            continue;
        }
        Frame f;
        if (!make_render_frame(ps, r->render_alignment, f)) {
            ++i;
            continue;
        }
        // Large (>= kMinSplitCachedQuads) steady batched renderers participate in the cross-frame persistent
        // VB cache; small emitters stay merged in one transient batch draw call.
        if (use_pvb) {
            if (PersistentVBEntry* pe = g_pvb_cache.find(r)) {
                const uint64_t ss_ver = current_sprite_sheet_ver(ps);
                const bool key_ok = sim_and_props_match(*pe, r, ps, f, nullptr, ss_ver, kLayout, false) &&
                                    same_camera_for_entry(*pe, cam, frustum);
                if (pe->vb && key_ok && (pe->draw_count >= kMinSplitCachedQuads || (verts.empty() && i + 1 == count))) {
                    if (!verts.empty()) flush_pending();
                    gfx::Buffer* ib = nullptr;
                    uint32_t first_index = 0;
                    if (pe->draw_count > 0 && get_quad_index_buffer(pe->draw_count, ib, first_index)) {
                        render::Texture* otex =
                            (pe->override_tex && !pe->override_tex->is_destroyed()) ? pe->override_tex : nullptr;
                        submit_particle_gpu_draw(k0.mat, otex ? otex : k0.override_tex, nullptr, pe->vb.get(), 0,
                                                 sizeof(VertT), kPacked, ib, first_index, pe->draw_count * 6u);
                        pe->last_seen_frame = cur_frame;
                        pe->consecutive_changes = 0;
                        ++g_pvb_stats.hits;
                        g_pvb_stats.verts_saved += pe->vert_count;
                        g_pvb_stats.bytes_saved += pe->vb_used_bytes;
                        ++i;
                        continue;
                    }
                } else if (pe->has_key && pe->last_seen_frame != cur_frame &&
                           ((!pe->vb && key_ok && pe->draw_count >= kMinSplitCachedQuads) ||
                            (pe->vb && pe->draw_count >= kMinSplitCachedQuads))) {
                    if (!verts.empty()) flush_pending();
                    draw_billboard_particles_impl(r, ps, k0.mat, f, cam, frustum, verts);
                    verts.clear();
                    if (use_cache) {
                        cur_vb_epoch = render::transient_ring_epoch(gfx::BufferKind::Vertex);
                        g_geom_cache.sync(dev, cur_vb_epoch);
                    }
                    ++i;
                    continue;
                }
            }
        }
        if (use_cache) {
            if (const CachedRendererGeom* first_hit = lookup_valid_entry(r, ps, f, nullptr, cam, frustum, kLayout, false)) {
                gfx::Buffer* run_vb = first_hit->draw_count > 0 ? first_hit->vb : nullptr;
                uint32_t run_vb_off = first_hit->draw_count > 0 ? first_hit->vb_off : 0u;
                uint32_t run_quads = first_hit->draw_count;
                size_t run_hits = 1;
                size_t j = i + 1;
                while (j < count) {
                    const ParticleSystemRenderer* rj = list[j];
                    ParticleSystem* psj = system_of(rj);
                    if (!psj || psj->particles.empty()) {
                        ++j;
                        continue;
                    }
                    Frame fj;
                    if (!make_render_frame(psj, rj->render_alignment, fj)) {
                        ++j;
                        continue;
                    }
                    const CachedRendererGeom* hj = lookup_valid_entry(rj, psj, fj, nullptr, cam, frustum, kLayout, false);
                    if (!hj) break;
                    if (hj->draw_count > 0) {
                        if (!run_vb) {
                            run_vb = hj->vb;
                            run_vb_off = hj->vb_off;
                            run_quads = hj->draw_count;
                        } else {
                            if (hj->vb != run_vb || hj->vb_off != run_vb_off + run_quads * 4u * kStride ||
                                size_t(run_quads) + hj->draw_count > kMaxBatchQuads)
                                break;
                            run_quads += hj->draw_count;
                        }
                    }
                    ++run_hits;
                    ++j;
                }
                const bool use_run = (run_quads == 0) || (run_quads >= kMinSplitCachedQuads) ||
                                     (verts.empty() && j == count);
                if (use_run) {
                    bool still_valid = true;
                    if (run_quads > 0 && !verts.empty()) {
                        const uint64_t pre_flush_epoch = cur_vb_epoch;
                        flush_pending();
                        // If flushing uncached vertices reallocated the transient vertex ring, `run_vb` is stale.
                        if (cur_vb_epoch != pre_flush_epoch) still_valid = false;
                    }
                    if (still_valid) {
                        bool drew = (run_quads == 0);
                        if (run_quads > 0) {
                            gfx::Buffer* ib = nullptr;
                            uint32_t first_index = 0;
                            if (get_quad_index_buffer(run_quads, ib, first_index)) {
                                submit_particle_gpu_draw(k0.mat, k0.override_tex, nullptr, run_vb, run_vb_off,
                                                         sizeof(VertT), kPacked, ib, first_index, run_quads * 6u);
                                drew = true;
                            }
                        }
                        if (drew) {
                            g_mc_stats.hits += run_hits;
                            g_mc_stats.quads_saved += run_quads;
                            if (run_hits > 1) ++g_mc_stats.batch_hits;
                        }
                        i = j;
                        continue;
                    }
                }
            }
        }

        const size_t n = std::min<size_t>(ps->particles.size(), kMaxBatchQuads);
        if (verts.size() / 4 + n > kMaxBatchQuads && !verts.empty()) flush_pending();
        const uint32_t rel_quad_off = uint32_t(verts.size() / 4);
        OrthoSizeBounds ob;
        bool culled_any = false;
        const render::Sprite* first_sprite = append_quads_impl(
            r, ps, f, cam, n, verts, nullptr, (use_cache || use_pvb) ? &ob : nullptr, frustum.valid ? &frustum : nullptr,
            &culled_any);
        const uint32_t added_quads = uint32_t(verts.size() / 4) - rel_quad_off;
        render::Texture* override_tex =
            (first_sprite && first_sprite->texture && !first_sprite->texture->is_destroyed()) ? first_sprite->texture
                                                                                             : nullptr;
        const uint8_t cur_cam_deps = (use_cache || use_pvb) ? compute_cam_deps(r, n, false, cam.ortho) : 0;
        const uint64_t ss_ver = (use_cache || use_pvb) ? current_sprite_sheet_ver(ps) : 0;
        if (use_pvb && added_quads >= kMinSplitCachedQuads) {
            ++g_pvb_stats.misses;
            if (PersistentVBEntry* slot = g_pvb_cache.ensure_entry(r, cur_frame)) {
                if (!slot->vb) {
                    fill_persistent_key(*slot, r, ps, f, nullptr, cam, cur_cam_deps, ob, culled_any, frustum, ss_ver,
                                        added_quads, 0, kLayout, false, override_tex, cur_frame);
                }
            }
        }
        if (use_cache) {
            ++g_mc_stats.misses;
            PendingCacheEntry& pe = pending.emplace_back();
            pe.r = r;
            pe.ps = ps;
            fill_frame_key(r, f, pe.fkey);
            pe.cam_deps = cur_cam_deps;
            pe.ortho_bounds = ob;
            pe.culled_any = culled_any;
            pe.sprite_sheet_ver = ss_ver;
            pe.rel_quad_off = rel_quad_off;
            pe.quads = added_quads;
            pe.override_tex = override_tex;
        }
        ++i;
    }
    flush_pending();
}

}  // namespace

void fast_sincos(float a, float& s, float& c) { fast_sincos_impl(a, s, c); }

bool system_uses_unorm8_color(const SystemConfig& c) {
    // Compact 24-byte ParticleVert24 (UNorm8 RGBA) is lossless-range whenever every active color source
    // stays within [0, 1]. Any HDR (> 1.0), negative (< 0.0), or non-finite stop keeps 36-byte Float32
    // ParticleVert so Bloom/HDR particles stay exact.
    if (!min_max_gradient_is_ldr(c.main.start_color)) return false;
    if (c.color && c.color.raw()->enabled && !min_max_gradient_is_ldr(c.color.raw()->gradient)) return false;
    if (c.color_by_speed && c.color_by_speed.raw()->enabled &&
        !min_max_gradient_is_ldr(c.color_by_speed.raw()->gradient))
        return false;
    return true;
}

void forget_mesh(const render::Mesh* m) {
    if (!m) return;
    const int32_t id = m->instance_id;
    forget_mesh_shape_cache(id);
    g_pvb_cache.detach_by_mesh(id);
    for (size_t i = 0; i < kMeshTemplates; ++i) {
        if (g_mesh_templates[i].mesh_id == id) {
            if (g_mesh_templates[i].ib || g_mesh_templates[i].vb) render::flush_legacy_prepass();
            g_mesh_templates[i] = MeshTemplate{};
            g_mesh_template_use[i] = 0;
        }
    }
}

void release_gpu_resources() {
    g_pvb_cache.clear(false);
    g_quad_ib = {};
    for (size_t i = 0; i < kMeshTemplates; ++i) {
        g_mesh_templates[i].vb.reset();
        g_mesh_templates[i].vb_dev = nullptr;
        g_mesh_templates[i].ib.reset();
        g_mesh_templates[i].ib_dev = nullptr;
        g_mesh_templates[i].ib_cap_instances = 0;
    }
    g_geom_cache.entries.clear();
    g_geom_cache.dev = nullptr;
    g_geom_cache.vb_epoch = 0;
    if (++g_geom_cache.gen == 0) g_geom_cache.gen = 1;
}

MulticamCacheStats multicam_cache_stats() { return g_mc_stats; }
void reset_multicam_cache_stats() { g_mc_stats = MulticamCacheStats{}; }

ParticleVBCacheStats particle_vb_cache_stats() {
    ParticleVBCacheStats st = g_pvb_stats;
    st.resident_buffers = g_pvb_cache.resident_buffers;
    st.resident_bytes = g_pvb_cache.total_bytes;
    return st;
}
void reset_particle_vb_cache_stats() { g_pvb_stats = ParticleVBCacheStats{}; }
void set_particle_vb_cache_for_test(int mode) {
    g_particle_vb_cache_override = mode;
    if (mode == 0) g_pvb_cache.clear(render::device() != nullptr);
}
void set_particle_vb_cache_budget_for_test(size_t max_total_bytes) { g_particle_vb_budget_override = max_total_bytes; }

ParticleCullStats particle_cull_stats() { return g_cull_stats; }
void reset_particle_cull_stats() {
    g_cull_stats = ParticleCullStats{};
    g_cam_view_cache.valid = false;
}
void set_particle_frustum_cull_for_test(int mode) { g_particle_frustum_cull_override = mode; }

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
    if (render::particle_uses_legacy_prepass(mat) || !render::material_has_drawable_pass(mat, true)) return k;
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
    const bool lit = render::particle_uses_legacy_prepass(mat);
    if (!lit && !render::material_has_drawable_pass(mat, true)) return;
    Frame f;
    if (!make_render_frame(ps, r->render_alignment, f)) return;
    const Camera* cur_cam = render::current_camera();
    CameraBasis cam;
    ParticleFrustum frustum;
    resolve_camera_view(cur_cam, cam, frustum);
    if (lit) {
        static ScratchBuf<LitParticleVert> verts;
        if (r->render_mode == 4) {
            MeshTemplate* mt = mesh_template(r);
            if (!mt) return;
            ensure_mesh_normals(*mt);
            draw_mesh_particles_impl(r, ps, mat, f, cam, frustum, *mt, verts);
        } else {
            draw_billboard_particles_impl(r, ps, mat, f, cam, frustum, verts);
        }
        return;
    }
    const bool use_u8 = system_uses_unorm8_color(ps->cfg());
    if (r->render_mode == 4) {
        draw_mesh_particles(r, ps, mat, f, cam, frustum, use_u8);
        return;
    }
    if (use_u8) draw_billboard_particles_impl(r, ps, mat, f, cam, frustum, g_verts24);
    else draw_billboard_particles_impl(r, ps, mat, f, cam, frustum, g_verts);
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
    if (!render::material_has_drawable_pass(k0.mat, true)) return;
    const Camera* cur_cam = render::current_camera();
    CameraBasis cam;
    ParticleFrustum frustum;
    resolve_camera_view(cur_cam, cam, frustum);
    bool all_u8 = true;
    for (size_t i = 0; i < count; i++) {
        const ParticleSystem* ps = system_of(list[i]);
        if (ps && !ps->particles.empty() && !system_uses_unorm8_color(ps->cfg())) {
            all_u8 = false;
            break;
        }
    }
    if (all_u8) draw_renderer_batch_impl(list, count, k0, cam, frustum, g_verts24);
    else draw_renderer_batch_impl(list, count, k0, cam, frustum, g_verts);
}

bool bake_mesh(const ParticleSystemRenderer* r, const Camera* camera, int32_t options, render::Mesh* out) {
    if (!out) return false;
    out->clear(false);
    // Unlike drawing, baking ignores whether the renderer is enabled (UI particle components turn the renderers off
    // and bake them themselves).
    if (!r || r->is_destroyed() || r->render_mode == 5) return true;
    ParticleSystem* ps = system_of(r);
    if (ps && ps->culled_elapsed_time > 0.0f) flush_culled_catchup(ps);
    if (!ps || ps->particles.empty()) return true;
    const Transform* t = r->game_object ? r->game_object->transform() : nullptr;
    if (!t) return true;
    const MeshTemplate* mt = r->render_mode == 4 ? mesh_template(r) : nullptr;
    if (r->render_mode == 4 && !mt) return true;
    Frame f;
    if (!make_render_frame(ps, r->render_alignment, f)) return true;
    g_verts.clear();
    append_quads_impl(r, ps, f, camera_basis(camera), mt ? kMaxBatchQuads * 4 / mt->nv() : kMaxBatchQuads, g_verts,
                      mt, nullptr, nullptr, nullptr, /*exact_trig=*/true);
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
