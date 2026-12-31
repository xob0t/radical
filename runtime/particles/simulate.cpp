// ParticleSystem playback and simulation (particles/particles.h).
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <string_view>
#include <type_traits>
#include <unordered_map>

#include "assets/settings.h"
#include "core/det_math.h"
#include "core/env_switch.h"
#include "core/frame_workers.h"
#include "core/gradient.h"
#include "core/log.h"
#include "particles/math.h"
#include "particles/internal.h"
#include "physics2d/physics2d.h"
#include "player/active.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/matrix.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "scripting/managed.h"
#include "core/mutex.h"

namespace radical::particles {

namespace {
void set_listed_nonempty(ParticleSystem* ps, bool on);
}  // namespace

// --- The emitter's frame (internal.h) ----------------------------------------------------------------------------

Vector3 safe_inv(Vector3 s) {
    auto inv = [](float v) {
        if (std::fabs(v) < 1e-6f) v = v < 0 ? -1e-6f : 1e-6f;
        return 1.0f / v;
    };
    return {inv(s.x), inv(s.y), inv(s.z)};
}

namespace {

bool is_identity_quat(const Quaternion& q) {
    return q.x == 0.0f && q.y == 0.0f && q.z == 0.0f;
}

bool is_one_vec3(const Vector3& v) { return v.x == 1.0f && v.y == 1.0f && v.z == 1.0f; }

inline Vector3 fast_transform_pos(const Transform* t) {
    return (!t->parent && t->class_id != ClassID::RectTransform) ? t->local_position : t->position();
}
inline Quaternion fast_transform_rot(const Transform* t) {
    return (!t->parent && t->class_id != ClassID::RectTransform) ? t->local_rotation : t->rotation();
}
inline Vector3 fast_transform_lossy_scale(const Transform* t) {
    return (!t->parent && t->class_id != ClassID::RectTransform) ? t->local_scale : t->lossy_scale();
}

bool is_identity_mat3(const Mat3& m) {
    return m.c0.x == 1.0f && m.c0.y == 0.0f && m.c0.z == 0.0f &&
           m.c1.x == 0.0f && m.c1.y == 1.0f && m.c1.z == 0.0f &&
           m.c2.x == 0.0f && m.c2.y == 0.0f && m.c2.z == 1.0f;
}

bool make_frame_at(const ParticleSystem* ps, Frame& f, const Vector3* emitter_pos_override,
                   bool* out_space_follows_emitter = nullptr) {
    const GameObject* go = ps->game_object;
    const Transform* t = go ? go->transform() : nullptr;
    if (!t) return false;
    const MainModule& m = ps->cfg().main;
    f.emitter_pos = emitter_pos_override ? *emitter_pos_override : fast_transform_pos(t);
    const Quaternion erot_q = fast_transform_rot(t);
    if (is_identity_quat(erot_q)) {
        f.emitter_rot = Mat3();
        f.emitter_rot_is_identity = true;
    } else {
        f.emitter_rot = Mat3::rotation(erot_q);
        f.emitter_rot_is_identity = is_identity_mat3(f.emitter_rot);
    }
    switch (m.scaling_mode) {
        case 0: {
            const Vector3 lossy = fast_transform_lossy_scale(t);
            f.scale = lossy;
            f.shape_scale = lossy;
            break;  // Hierarchy
        }
        case 2:
            f.scale = {1, 1, 1};
            f.shape_scale = fast_transform_lossy_scale(t);
            break;  // Shape
        default:
            f.scale = t->local_scale;
            f.shape_scale = t->local_scale;
            break;  // Local
    }
    const Transform* custom = nullptr;
    if (m.simulation_space == 2 && m.custom_space_id) {
        Object* o = find_object(m.custom_space_id);
        custom = (o && !o->is_destroyed() && (o->class_id == ClassID::Transform || o->class_id == ClassID::RectTransform))
                     ? static_cast<const Transform*>(o)
                     : nullptr;
    }
    if (m.simulation_space == 1) {  // World
        const bool scale_one = is_one_vec3(f.scale);
        const Mat3 emitter_linear =
            f.emitter_rot_is_identity ? Mat3::diagonal(f.scale) : (f.emitter_rot * Mat3::diagonal(f.scale));
        f.space_pos = {0, 0, 0};
        f.space_rot = Mat3();
        f.space_rot_inv = Mat3();
        f.space_scale = {1, 1, 1};
        f.inv_space_scale = {1, 1, 1};
        f.local_to_sim = emitter_linear;
        f.world_to_sim = Mat3();
        f.space_is_identity = true;
        f.space_rot_is_identity = true;
        f.space_scale_is_one = true;
        f.local_to_sim_is_identity = (f.emitter_rot_is_identity && scale_one) || is_identity_mat3(emitter_linear);
        f.is_local_space = false;
        if (out_space_follows_emitter) *out_space_follows_emitter = false;
    } else if (custom) {  // Custom: the custom Transform's position, rotation, and scale
        const Mat3 emitter_linear =
            f.emitter_rot_is_identity ? Mat3::diagonal(f.scale) : (f.emitter_rot * Mat3::diagonal(f.scale));
        f.space_pos = fast_transform_pos(custom);
        const Quaternion cq = fast_transform_rot(custom);
        if (is_identity_quat(cq)) {
            f.space_rot = Mat3();
            f.space_rot_inv = Mat3();
            f.space_rot_is_identity = true;
        } else {
            f.space_rot = Mat3::rotation(cq);
            f.space_rot_inv = f.space_rot.transposed();
            f.space_rot_is_identity = is_identity_mat3(f.space_rot);
        }
        const Vector3 cscale = fast_transform_lossy_scale(custom);
        f.space_scale = cscale;
        f.space_scale_is_one = is_one_vec3(cscale);
        f.inv_space_scale = f.space_scale_is_one ? Vector3{1, 1, 1} : safe_inv(cscale);
        const Mat3 custom_inv =
            (f.space_rot_is_identity && f.space_scale_is_one)
                ? Mat3()
                : (f.space_rot_is_identity ? Mat3::diagonal(f.inv_space_scale)
                                           : Mat3::diagonal(f.inv_space_scale) * f.space_rot_inv);
        f.local_to_sim = (f.space_rot_is_identity && f.space_scale_is_one) ? emitter_linear : (custom_inv * emitter_linear);
        f.world_to_sim = custom_inv;
        f.space_is_identity = false;
        f.local_to_sim_is_identity = is_identity_mat3(f.local_to_sim);
        f.is_local_space = false;
        if (out_space_follows_emitter) *out_space_follows_emitter = false;
    } else {  // Local (and Custom without its Transform)
        f.space_pos = f.emitter_pos;
        f.space_rot = f.emitter_rot;
        f.space_rot_inv = f.emitter_rot_is_identity ? Mat3() : f.emitter_rot.transposed();
        f.space_scale = f.scale;
        f.space_rot_is_identity = f.emitter_rot_is_identity;
        f.space_scale_is_one = is_one_vec3(f.scale);
        f.inv_space_scale = f.space_scale_is_one ? Vector3{1, 1, 1} : safe_inv(f.scale);
        f.local_to_sim = Mat3();
        f.world_to_sim = (f.space_rot_is_identity && f.space_scale_is_one)
                             ? Mat3()
                             : (f.space_rot_is_identity ? Mat3::diagonal(f.inv_space_scale)
                                                        : Mat3::diagonal(f.inv_space_scale) * f.space_rot_inv);
        f.space_is_identity = false;
        f.local_to_sim_is_identity = true;
        f.is_local_space = true;
        if (out_space_follows_emitter) *out_space_follows_emitter = true;
    }
    f.emitter_moved = false;
    return true;
}

}  // namespace

bool make_frame(const ParticleSystem* ps, Frame& f) { return make_frame_at(ps, f, nullptr); }

bool make_render_frame(const ParticleSystem* ps, int32_t render_alignment, Frame& f) {
    const GameObject* go = ps->game_object;
    const Transform* t = go ? go->transform() : nullptr;
    if (!t) return false;
    const MainModule& m = ps->cfg().main;
    switch (m.scaling_mode) {
        case 0: f.scale = fast_transform_lossy_scale(t); break;  // Hierarchy
        case 2: f.scale = {1, 1, 1}; break;                      // Shape
        default: f.scale = t->local_scale; break;                // Local
    }
    if (m.simulation_space == 1) {  // World: skip position/space transforms; only compute emitter_rot if Local align
        f.space_is_identity = true;
        f.space_rot_is_identity = true;
        f.space_scale_is_one = true;
        if (render_alignment == 2) {
            const Quaternion q = fast_transform_rot(t);
            if (is_identity_quat(q)) {
                f.emitter_rot = Mat3();
                f.emitter_rot_is_identity = true;
            } else {
                f.emitter_rot = Mat3::rotation(q);
                f.emitter_rot_is_identity = false;
            }
        }
        return true;
    }
    const Transform* custom = nullptr;
    if (m.simulation_space == 2 && m.custom_space_id) {
        Object* o = find_object(m.custom_space_id);
        custom = (o && !o->is_destroyed() && (o->class_id == ClassID::Transform || o->class_id == ClassID::RectTransform))
                     ? static_cast<const Transform*>(o)
                     : nullptr;
    }
    if (custom) {
        f.space_is_identity = false;
        f.space_pos = fast_transform_pos(custom);
        const Quaternion cq = fast_transform_rot(custom);
        if (is_identity_quat(cq)) {
            f.space_rot_is_identity = true;
            f.space_rot = Mat3();
        } else {
            f.space_rot = Mat3::rotation(cq);
            f.space_rot_is_identity = is_identity_mat3(f.space_rot);
        }
        f.space_scale = fast_transform_lossy_scale(custom);
        f.space_scale_is_one = is_one_vec3(f.space_scale);
        if (render_alignment == 2) {
            const Quaternion q = fast_transform_rot(t);
            f.emitter_rot = is_identity_quat(q) ? Mat3() : Mat3::rotation(q);
        }
        return true;
    }
    // Local space.
    f.space_is_identity = false;
    f.space_pos = fast_transform_pos(t);
    f.space_scale = f.scale;
    f.space_scale_is_one = is_one_vec3(f.scale);
    const Quaternion q = fast_transform_rot(t);
    if (is_identity_quat(q)) {
        f.emitter_rot = Mat3();
        f.emitter_rot_is_identity = true;
        f.space_rot_is_identity = true;
    } else {
        f.emitter_rot = Mat3::rotation(q);
        f.emitter_rot_is_identity = is_identity_mat3(f.emitter_rot);
        f.space_rot = f.emitter_rot;
        f.space_rot_is_identity = f.emitter_rot_is_identity;
    }
    return true;
}

Vector3 world_to_sim_point(const Frame& f, Vector3 wp) {
    if (f.space_is_identity) return wp;
    Vector3 d = f.space_rot_inv * (wp - f.space_pos);
    return mul(d, f.inv_space_scale);
}

namespace {

using unity_math::kDeg2Rad;
using unity_math::kPi;
// Emission accumulators round up across float steps (50 steps of 0.02 s at 10/s make 10, not 9.99...).
constexpr double kAccumSlack = 1e-4;

// Salts for a particle's own randoms (rand01(seed, salt)): fixed for its life.
enum Salt : uint32_t {
    kSaltVelX = 1, kSaltVelY, kSaltVelZ, kSaltOrbX, kSaltOrbY, kSaltOrbZ, kSaltRadial, kSaltSpeedMod, kSaltLimit,
    kSaltDrag, kSaltForceX, kSaltForceY, kSaltForceZ, kSaltRotX, kSaltRotY, kSaltRot, kSaltRotSpeed, kSaltNoise,
    kSaltNoiseStrength, kSaltGravity, kSaltRotSpeedX, kSaltRotSpeedY, kSaltLimitX, kSaltLimitY, kSaltLimitZ,
    kSaltColBounce, kSaltColDampen, kSaltColLifeLoss,
};

// --- Auto random seeds ----------------------------------------------------------------------------------------------
//
// Each hierarchy hash has its own sequence of automatic seeds. Starting a system with another hash leaves this
// sequence unchanged. Systems sharing a hash take seeds in playback order.

uint32_t g_auto_base = 0x5eed1234u;
std::unordered_map<uint32_t, uint32_t> g_identity_plays;  // plays so far per seed_identity

uint32_t hash_bytes(uint32_t h, std::string_view s) {
    for (unsigned char ch : s) h = (h ^ ch) * 16777619u;  // FNV-1a
    return h;
}

// The system's place in the hierarchy: its GameObject's name and each ancestor's, and, below a parent, how many
// earlier siblings have the same name (Transform children keep their serialized order; roots have none Radical
// keeps, and same-named roots or clones are told apart by their play count instead). Cached at first auto-seeding.
uint32_t seed_identity(ParticleSystem* ps) {
    if (ps->seed_identity) return ps->seed_identity;
    uint32_t h = 2166136261u;
    const Transform* t = ps->game_object ? ps->game_object->transform() : nullptr;
    for (int depth = 0; t && depth < 256; t = t->parent, depth++) {
        const std::string_view name = t->game_object ? t->game_object->name.view() : std::string_view{};
        h = hash_bytes(h, name);
        uint32_t rank = 0;
        if (t->parent) {
            for (const Transform* sib : t->parent->children) {
                if (sib == t) break;
                if (sib && sib->game_object && sib->game_object->name.view() == name) rank++;
            }
        }
        h = mix32(h ^ (rank * 0x9e3779b9u + 0x2f)) * 16777619u;  // a level's end: "a/b" never hashes as "ab"
    }
    ps->seed_identity = h ? h : 1;
    return ps->seed_identity;
}

uint32_t next_auto_seed(ParticleSystem* ps) {
    const uint32_t id = seed_identity(ps);
    const uint32_t n = g_identity_plays[id]++;
    return mix32(g_auto_base ^ mix32(id ^ mix32(n + 0x51a7u)));
}

// --- Sub-emitter order -----------------------------------------------------------------------------------------------
//
// A sub-system steps after the systems that emit into it (as Unity updates sub-emitters after their parents), so
// what a parent starts in a frame runs in the same frame whatever order the systems were made in.
uint8_t g_max_sub_depth = 0;
constexpr uint8_t kMaxSubDepth = 7;

void note_sub_depth(ParticleSystem* sub, const ParticleSystem* parent) {
    const uint8_t d = uint8_t(std::min<int>(parent->sub_depth + 1, kMaxSubDepth));
    if (sub->sub_depth >= d) return;
    sub->sub_depth = d;
    g_max_sub_depth = std::max(g_max_sub_depth, d);
}

// --- Noise --------------------------------------------------------------------------------------------------------

inline float hash_lattice(uint32_t h) {
    h ^= h >> 13;
    h *= 0x85ebca6bu;
    h ^= h >> 16;
    return float(h & 0xffffu) * (2.0f / 65535.0f) - 1.0f;
}

inline int32_t fast_floor_i32(float x) {
    if (std::fabs(x) < 2147483520.0f) {
        const int32_t i = int32_t(x);
        return (float(i) > x) ? (i - 1) : i;
    }
    return int32_t(std::floor(x));
}

inline float value_noise(float x, float y, uint32_t salt) {
    const int32_t ix = fast_floor_i32(x), iy = fast_floor_i32(y);
    float u = x - float(ix), v = y - float(iy);
    u = u * u * (3.0f - 2.0f * u);
    v = v * v * (3.0f - 2.0f * v);
    const uint32_t hx0 = uint32_t(ix) * 0x8da6b343u;
    const uint32_t hx1 = uint32_t(ix + 1) * 0x8da6b343u;
    const uint32_t s = salt * 0xcb1ab31fu;
    const uint32_t hy0 = (uint32_t(iy) * 0xd8163841u) ^ s;
    const uint32_t hy1 = (uint32_t(iy + 1) * 0xd8163841u) ^ s;
    const float a = hash_lattice(hx0 ^ hy0), b = hash_lattice(hx1 ^ hy0);
    const float c = hash_lattice(hx0 ^ hy1), d = hash_lattice(hx1 ^ hy1);
    const float ab = a + (b - a) * u;
    const float cd = c + (d - c) * u;
    return ab + (cd - ab) * v;
}

float fbm_norm(const NoiseModule& n, int oct) {
    float amp = 1.0f, norm = 0.0f;
    for (int i = 0; i < oct; i++) {
        norm += amp;
        amp *= n.octave_multiplier;
    }
    return norm;
}

inline float fbm_precomputed(const NoiseModule& n, int oct, float norm, float x, float y, uint32_t salt) {
    if (oct == 1) return value_noise(x, y, salt);
    if (!(norm > 0.0f)) return 0.0f;
    float sum = 0.0f, amp = 1.0f, freq = 1.0f;
    for (int i = 0; i < oct; i++) {
        sum += value_noise(x * freq, y * freq, salt + uint32_t(i) * 7919u) * amp;
        amp *= n.octave_multiplier;
        freq *= n.octave_scale;
    }
    return sum / norm;
}

bool is_const_zero(const MinMaxCurve& c) { return c.mode == kConstant && c.scalar == 0.0f; }
bool is_const_one(const MinMaxCurve& c) { return c.mode == kConstant && c.scalar == 1.0f; }

// Evaluates a MinMaxCurve while always consuming exactly one draw from `r` (matching r.value() RNG progression).
inline float eval_with_rng(const MinMaxCurve& c, float tn, Rand& r) {
    if (c.mode == kConstant) {
        r.next();
        return c.scalar;
    }
    return c.eval(tn, r.value());
}

// --- Shapes -------------------------------------------------------------------------------------------------------

Vector3 random_unit(Rand& r) {
    const float z = r.value() * 2 - 1;
    const float a = r.value() * 2 * kPi;
    const float s = std::sqrt(std::max(0.0f, 1 - z * z));
    const detmath::SinCos sc = detmath::sincos(a);
    return {s * sc.c, s * sc.s, z};
}

// A [0, 1) fraction for an arc or radius in its mode: Random, Loop, PingPong, BurstSpread; snapped to `spread`.
float multi_mode(const MultiModeValue& v, Rand& r, const ParticleSystem* ps, int32_t index, int32_t count) {
    float f;
    switch (v.mode) {
        case 1:  // Loop
        case 2: {  // PingPong
            float speed = v.speed.eval(ps->time / std::max(ps->cfg().main.duration, 1e-4f), r.value());
            float p = ps->total_time * speed;
            p -= std::floor(p);
            if (v.mode == 2) {
                float q = ps->total_time * speed;
                if (int64_t(std::floor(q)) & 1) p = 1 - p;
            }
            f = p;
            break;
        }
        case 3: f = count > 0 ? float(index) / float(count) : 0; break;  // BurstSpread
        default: f = r.value(); break;
    }
    if (v.spread > 0) f = std::floor(f / v.spread) * v.spread;
    return f;
}

Quaternion euler_deg(Vector3 e) {
    // Quaternion.Euler: z, then x, then y.
    auto axis = [](float deg, int a) {
        const float h = deg * kDeg2Rad * 0.5f;
        const detmath::SinCos sc = detmath::sincos(h);
        Quaternion q{0, 0, 0, sc.c};
        (&q.x)[a] = sc.s;
        return q;
    };
    return axis(e.y, 1) * axis(e.x, 0) * axis(e.z, 2);
}

// --- Mesh emission shape sampling cache ---------------------------------------------------------------------------
//
// Caches CPU vertex positions, unit normals, vertex colors, triangle indices, and lazy area/edge-length CDFs for
// meshes sampled by ShapeModule (Mesh / MeshRenderer / SkinnedMeshRenderer). Keyed by (mesh_id, revision, submesh
// range) so shared meshes hit one entry with zero per-particle heap allocations. Cleared via forget_mesh_shape_cache
// when a Mesh retires or is destroyed.

struct MeshShapeCache {
    int32_t mesh_id = 0;
    uint64_t revision = 0;
    int32_t submesh_start = 0;
    int32_t submesh_count = 0;
    bool submesh_filtered = false;
    bool ok = false;
    bool has_normals = false;
    bool has_colors = false;
    bool tri_indices_built = false;
    bool tri_cdf_built = false;
    bool edge_cdf_built = false;
    std::vector<Vector3> positions;
    std::vector<Vector3> normals;
    std::vector<Color> colors;
    std::vector<uint32_t> submesh_verts;  // sorted unique vertex indices when submesh_filtered
    std::vector<uint32_t> tri_indices;    // 3 * num_tris (Triangles + Quads expanded, built lazily on Edge/Triangle)
    std::vector<float> tri_area_cdf;      // num_tris, normalized [0, 1] (empty if total area == 0)
    std::vector<float> edge_len_cdf;      // 3 * num_tris, normalized [0, 1] (empty if total length == 0)
};

constexpr size_t kMeshShapeCacheSlots = 16;
#ifdef __vita__
constexpr size_t kDefaultMeshShapeCacheMaxBytes = 3 * 1024 * 1024;
#else
constexpr size_t kDefaultMeshShapeCacheMaxBytes = 16 * 1024 * 1024;
#endif
MeshShapeCache g_mesh_shape_cache[kMeshShapeCacheSlots];
uint64_t g_mesh_shape_use[kMeshShapeCacheSlots] = {};
uint64_t g_mesh_shape_clock = 0;
size_t g_mesh_shape_cache_budget_override = 0;

size_t mesh_shape_cache_max_bytes() {
    return g_mesh_shape_cache_budget_override > 0 ? g_mesh_shape_cache_budget_override
                                                  : kDefaultMeshShapeCacheMaxBytes;
}

size_t mesh_shape_cache_slot_bytes(const MeshShapeCache& c) {
    return c.positions.capacity() * sizeof(Vector3) + c.normals.capacity() * sizeof(Vector3) +
           c.colors.capacity() * sizeof(Color) + c.submesh_verts.capacity() * sizeof(uint32_t) +
           c.tri_indices.capacity() * sizeof(uint32_t) + c.tri_area_cdf.capacity() * sizeof(float) +
           c.edge_len_cdf.capacity() * sizeof(float);
}

void enforce_mesh_shape_cache_budget(size_t keep_slot) {
    const size_t cap = mesh_shape_cache_max_bytes();
    size_t total = 0;
    for (size_t i = 0; i < kMeshShapeCacheSlots; ++i) {
        total += mesh_shape_cache_slot_bytes(g_mesh_shape_cache[i]);
    }
    while (total > cap) {
        size_t victim = kMeshShapeCacheSlots;
        for (size_t i = 0; i < kMeshShapeCacheSlots; ++i) {
            if (i == keep_slot) continue;
            if (g_mesh_shape_cache[i].mesh_id == 0 && mesh_shape_cache_slot_bytes(g_mesh_shape_cache[i]) == 0) continue;
            if (victim == kMeshShapeCacheSlots || g_mesh_shape_use[i] < g_mesh_shape_use[victim]) victim = i;
        }
        if (victim == kMeshShapeCacheSlots) break;  // Always retain keep_slot so a single large mesh still works.
        total -= mesh_shape_cache_slot_bytes(g_mesh_shape_cache[victim]);
        g_mesh_shape_cache[victim] = MeshShapeCache{};
        g_mesh_shape_use[victim] = 0;
    }
}

void ensure_tri_indices(MeshShapeCache& c, const render::Mesh* m) {
    if (c.tri_indices_built) return;
    c.tri_indices_built = true;
    if (!m || !m->ensure_cpu_data()) return;
    const int32_t total_sub = m->submesh_count();
    const uint32_t unv = uint32_t(c.positions.size());
    std::vector<uint32_t> idx;
    for (int32_t si = c.submesh_start; si < c.submesh_start + c.submesh_count; ++si) {
        if (si < 0 || si >= total_sub) continue;
        if (!m->read_indices(si, /*apply_base_vertex=*/true, idx) || idx.empty()) continue;
        const int topo = m->topology(si);
        if (topo == 0) {  // Triangles
            c.tri_indices.reserve(c.tri_indices.size() + idx.size() - idx.size() % 3);
            for (size_t i = 0; i + 2 < idx.size(); i += 3) {
                const uint32_t a = idx[i], b = idx[i + 1], d = idx[i + 2];
                if (a < unv && b < unv && d < unv) {
                    c.tri_indices.push_back(a);
                    c.tri_indices.push_back(b);
                    c.tri_indices.push_back(d);
                }
            }
        } else if (topo == 2) {  // Quads -> two triangles
            c.tri_indices.reserve(c.tri_indices.size() + (idx.size() / 4) * 6);
            for (size_t q = 0; q + 3 < idx.size(); q += 4) {
                const uint32_t a = idx[q], b = idx[q + 1], d = idx[q + 2], e = idx[q + 3];
                if (a < unv && b < unv && d < unv && e < unv) {
                    c.tri_indices.push_back(a);
                    c.tri_indices.push_back(b);
                    c.tri_indices.push_back(d);
                    c.tri_indices.push_back(a);
                    c.tri_indices.push_back(d);
                    c.tri_indices.push_back(e);
                }
            }
        }
    }
}

void ensure_tri_area_cdf(MeshShapeCache& c) {
    if (c.tri_cdf_built) return;
    c.tri_cdf_built = true;
    const size_t ntris = c.tri_indices.size() / 3;
    if (ntris == 0) return;
    c.tri_area_cdf.resize(ntris);
    double total = 0.0;
    for (size_t t = 0; t < ntris; ++t) {
        const Vector3& a = c.positions[c.tri_indices[t * 3 + 0]];
        const Vector3& b = c.positions[c.tri_indices[t * 3 + 1]];
        const Vector3& d = c.positions[c.tri_indices[t * 3 + 2]];
        const float area2 = length(cross(b - a, d - a));
        if (std::isfinite(area2) && area2 > 0.0f) total += double(area2);
        c.tri_area_cdf[t] = float(total);
    }
    if (total > 0.0) {
        const double inv = 1.0 / total;
        for (size_t t = 0; t < ntris; ++t) c.tri_area_cdf[t] = float(double(c.tri_area_cdf[t]) * inv);
        c.tri_area_cdf.back() = 1.0f;
    } else {
        c.tri_area_cdf.clear();
    }
}

void ensure_edge_len_cdf(MeshShapeCache& c) {
    if (c.edge_cdf_built) return;
    c.edge_cdf_built = true;
    const size_t ntris = c.tri_indices.size() / 3;
    if (ntris == 0) return;
    const size_t nedges = ntris * 3;
    c.edge_len_cdf.resize(nedges);
    double total = 0.0;
    for (size_t t = 0; t < ntris; ++t) {
        const uint32_t i0 = c.tri_indices[t * 3 + 0];
        const uint32_t i1 = c.tri_indices[t * 3 + 1];
        const uint32_t i2 = c.tri_indices[t * 3 + 2];
        const float l0 = length(c.positions[i1] - c.positions[i0]);
        const float l1 = length(c.positions[i2] - c.positions[i1]);
        const float l2 = length(c.positions[i0] - c.positions[i2]);
        if (std::isfinite(l0) && l0 > 0.0f) total += double(l0);
        c.edge_len_cdf[t * 3 + 0] = float(total);
        if (std::isfinite(l1) && l1 > 0.0f) total += double(l1);
        c.edge_len_cdf[t * 3 + 1] = float(total);
        if (std::isfinite(l2) && l2 > 0.0f) total += double(l2);
        c.edge_len_cdf[t * 3 + 2] = float(total);
    }
    if (total > 0.0) {
        const double inv = 1.0 / total;
        for (size_t e = 0; e < nedges; ++e) c.edge_len_cdf[e] = float(double(c.edge_len_cdf[e]) * inv);
        c.edge_len_cdf.back() = 1.0f;
    } else {
        c.edge_len_cdf.clear();
    }
}

const MeshShapeCache* acquire_mesh_shape_cache(const render::Mesh* m, int32_t sub_start, int32_t sub_count,
                                               int32_t placement_mode, int8_t& out_slot) {
    out_slot = -1;
    if (!m || m->is_destroyed()) return nullptr;
    const int32_t mid = m->instance_id;
    const uint64_t rev = m->revision();
    size_t lru_slot = 0;
    size_t same_key_slot = kMeshShapeCacheSlots;
    for (size_t i = 0; i < kMeshShapeCacheSlots; ++i) {
        MeshShapeCache& c = g_mesh_shape_cache[i];
        if (c.mesh_id == mid && c.submesh_start == sub_start && c.submesh_count == sub_count) {
            if (c.revision == rev) {
                g_mesh_shape_use[i] = ++g_mesh_shape_clock;
                if (!c.ok) return nullptr;
                bool grew = false;
                if (placement_mode == 1) {
                    if (!c.tri_indices_built) {
                        ensure_tri_indices(c, m);
                        grew = true;
                    }
                    if (!c.edge_cdf_built) {
                        ensure_edge_len_cdf(c);
                        grew = true;
                    }
                } else if (placement_mode == 2) {
                    if (!c.tri_indices_built) {
                        ensure_tri_indices(c, m);
                        grew = true;
                    }
                    if (!c.tri_cdf_built) {
                        ensure_tri_area_cdf(c);
                        grew = true;
                    }
                }
                if (grew) enforce_mesh_shape_cache_budget(i);
                out_slot = int8_t(i);
                return &c;
            }
            same_key_slot = i;
        }
        if (g_mesh_shape_use[i] < g_mesh_shape_use[lru_slot]) lru_slot = i;
    }
    const size_t slot = same_key_slot < kMeshShapeCacheSlots ? same_key_slot : lru_slot;
    g_mesh_shape_use[slot] = ++g_mesh_shape_clock;
    MeshShapeCache& c = g_mesh_shape_cache[slot];
    c = MeshShapeCache{};
    c.mesh_id = mid;
    c.revision = rev;
    c.submesh_start = sub_start;
    c.submesh_count = sub_count;
    const int32_t total_sub = m->submesh_count();
    c.submesh_filtered = (sub_start != 0 || sub_count != total_sub);

    const int nv = m->vertex_count();
    if (nv <= 0 || !m->has_channel(0) || !m->ensure_cpu_data()) return nullptr;
    std::vector<uint8_t> bytes;
    if (!m->read_channel(0, gfx::AttribFormat::Float32, 3, bytes) || bytes.size() != size_t(nv) * sizeof(Vector3))
        return nullptr;
    c.positions.resize(size_t(nv));
    std::memcpy(c.positions.data(), bytes.data(), bytes.size());

    if (m->has_channel(1) && m->read_channel(1, gfx::AttribFormat::Float32, 3, bytes) &&
        bytes.size() == size_t(nv) * sizeof(Vector3)) {
        c.normals.resize(size_t(nv));
        std::memcpy(c.normals.data(), bytes.data(), bytes.size());
        for (Vector3& n : c.normals) {
            const float len = length(n);
            n = (std::isfinite(len) && len > 1e-6f) ? (n * (1.0f / len)) : Vector3{0, 1, 0};
        }
        c.has_normals = true;
    }

    if (m->has_channel(3) && m->read_channel(3, gfx::AttribFormat::Float32, 4, bytes) &&
        bytes.size() == size_t(nv) * sizeof(Color)) {
        c.colors.resize(size_t(nv));
        std::memcpy(c.colors.data(), bytes.data(), bytes.size());
        if (const render::MeshBlob* cb = m->channel(3); cb && cb->dim < 4) {
            for (Color& col : c.colors) col.a = 1.0f;
        }
        c.has_colors = true;
    }

    if (c.submesh_filtered) {
        std::vector<uint32_t> idx;
        const uint32_t unv = uint32_t(nv);
        for (int32_t si = sub_start; si < sub_start + sub_count; ++si) {
            if (si < 0 || si >= total_sub) continue;
            if (!m->read_indices(si, /*apply_base_vertex=*/true, idx) || idx.empty()) continue;
            c.submesh_verts.reserve(c.submesh_verts.size() + idx.size());
            for (uint32_t v : idx) {
                if (v < unv) c.submesh_verts.push_back(v);
            }
        }
        if (!c.submesh_verts.empty()) {
            std::sort(c.submesh_verts.begin(), c.submesh_verts.end());
            c.submesh_verts.erase(std::unique(c.submesh_verts.begin(), c.submesh_verts.end()), c.submesh_verts.end());
        }
    }

    c.ok = !c.positions.empty();
    if (!c.ok) return nullptr;
    if (placement_mode == 1) {
        ensure_tri_indices(c, m);
        ensure_edge_len_cdf(c);
    } else if (placement_mode == 2) {
        ensure_tri_indices(c, m);
        ensure_tri_area_cdf(c);
    }
    enforce_mesh_shape_cache_budget(slot);
    out_slot = int8_t(slot);
    return &c;
}

// Per-system emitter shape invariants, prepared once per step (or once for an entire prewarm).
struct PreparedShape {
    bool enabled = false;
    bool has_rot = false;
    bool has_scale = false;
    bool has_sprite = false;
    bool use_renderer_xform = false;
    int8_t mesh_cache_slot = -1;
    int32_t mesh_id = 0;
    uint64_t mesh_rev = 0;
    int32_t mesh_sub_start = 0;
    int32_t mesh_sub_count = 0;
    float radius = 0.0f;
    float thick = 1.0f;
    float inner_dim2 = 0.0f;
    float inner_dim3 = 0.0f;
    float cone_angle_rad = 0.0f;
    float sprite_w = 0.0f, sprite_h = 0.0f;
    Vector2 sprite_pivot{0, 0};
    Mat3 rot;
    render::Matrix4 renderer_l2w = render::Matrix4::identity();
    Mat3 renderer_normal_to_world;
};

void prepare_shape(const ParticleSystem* ps, const ShapeModule& s, PreparedShape& out) {
    out.enabled = s.enabled;
    out.use_renderer_xform = false;
    out.mesh_cache_slot = -1;
    out.mesh_id = 0;
    out.mesh_rev = 0;
    out.mesh_sub_start = 0;
    out.mesh_sub_count = 0;
    if (!s.enabled) return;
    out.radius = s.radius.value;
    out.thick = std::clamp(s.radius_thickness, 0.0f, 1.0f);
    out.has_rot = !(s.rotation.x == 0 && s.rotation.y == 0 && s.rotation.z == 0);
    if (out.has_rot) out.rot = Mat3::rotation(euler_deg(s.rotation));
    out.has_scale = !(s.scale.x == 1.0f && s.scale.y == 1.0f && s.scale.z == 1.0f);
    out.inner_dim2 = 0.0f;
    out.inner_dim3 = 0.0f;
    out.cone_angle_rad = 0.0f;
    out.has_sprite = false;
    switch (s.type) {
        case kSphere:
        case kHemisphere:
            if (out.thick > 0.0f && out.thick < 1.0f) out.inner_dim3 = detmath::pow(1.0f - out.thick, 3.0f);
            break;
        case kCone:
        case kConeShell:
        case kConeVolume:
        case kConeVolumeShell:
            out.cone_angle_rad = std::clamp(s.angle, 0.0f, 90.0f) * kDeg2Rad;
            if ((s.type == kCone || s.type == kConeVolume) && out.thick > 0.0f && out.thick < 1.0f)
                out.inner_dim2 = detmath::pow(1.0f - out.thick, 2.0f);
            break;
        case kCircle:
        case kDonut:
            if (out.thick > 0.0f && out.thick < 1.0f) out.inner_dim2 = detmath::pow(1.0f - out.thick, 2.0f);
            break;
        case kSprite:
        case kSpriteRenderer: {
            const render::Sprite* sp = nullptr;
            if (s.type == kSprite && s.sprite_id) {
                sp = fast_object_cast<render::Sprite>(find_object(s.sprite_id));
            } else if (s.sprite_renderer_id) {
                if (auto* sr = fast_object_cast<render::SpriteRenderer>(find_object(s.sprite_renderer_id)))
                    sp = sr->sprite;
            }
            if (sp && !sp->is_destroyed()) {
                const float ppu = sp->pixels_per_unit > 0 ? sp->pixels_per_unit : 100.0f;
                out.has_sprite = true;
                out.sprite_w = sp->rect.width / ppu;
                out.sprite_h = sp->rect.height / ppu;
                out.sprite_pivot = sp->pivot_norm;
            }
            break;
        }
        case kMesh:
        case kMeshRenderer:
        case kSkinnedMeshRenderer: {
            const render::Mesh* m = nullptr;
            const Transform* renderer_tf = nullptr;
            int32_t base_start = 0;
            int32_t base_count = 0;
            if (s.type == kMesh) {
                if (s.mesh_id) m = fast_object_cast<render::Mesh>(find_object(s.mesh_id));
            } else if (s.type == kMeshRenderer) {
                if (s.mesh_renderer_id) {
                    if (auto* mr = fast_object_cast<render::MeshRenderer>(find_object(s.mesh_renderer_id));
                        mr && !mr->is_destroyed()) {
                        m = mr->active_mesh();
                        renderer_tf = mr->render_transform();
                        if (mr->batch_count > 0) {
                            base_start = mr->first_submesh;
                            base_count = mr->batch_count;
                        }
                    }
                }
            } else if (s.skinned_mesh_renderer_id) {
                if (auto* smr = fast_object_cast<render::SkinnedMeshRenderer>(find_object(s.skinned_mesh_renderer_id));
                    smr && !smr->is_destroyed()) {
                    m = smr->active_mesh();
                    renderer_tf = smr->render_transform();
                }
            }
            if (m && !m->is_destroyed()) {
                const int32_t total_sub = m->submesh_count();
                if (base_count <= 0) {
                    base_start = 0;
                    base_count = total_sub;
                } else if (base_start < 0 || base_start + base_count > total_sub) {
                    break;
                }
                int32_t sub_start = base_start;
                int32_t sub_count = base_count;
                if (s.use_mesh_material_index) {
                    if (s.mesh_material_index < 0 || s.mesh_material_index >= base_count) break;
                    sub_start = base_start + s.mesh_material_index;
                    sub_count = 1;
                }
                int8_t slot = -1;
                if (acquire_mesh_shape_cache(m, sub_start, sub_count, s.mesh_shape_type, slot)) {
                    out.mesh_cache_slot = slot;
                    out.mesh_id = m->instance_id;
                    out.mesh_rev = m->revision();
                    out.mesh_sub_start = sub_start;
                    out.mesh_sub_count = sub_count;
                    const Transform* ps_tf = (ps && ps->game_object) ? ps->game_object->transform() : nullptr;
                    if (renderer_tf && !renderer_tf->is_destroyed() && renderer_tf != ps_tf) {
                        out.use_renderer_xform = true;
                        out.renderer_l2w = render::transform_local_to_world(renderer_tf);
                        const Vector3 c0{out.renderer_l2w.m[0], out.renderer_l2w.m[1], out.renderer_l2w.m[2]};
                        const Vector3 c1{out.renderer_l2w.m[4], out.renderer_l2w.m[5], out.renderer_l2w.m[6]};
                        const Vector3 c2{out.renderer_l2w.m[8], out.renderer_l2w.m[9], out.renderer_l2w.m[10]};
                        const float max_col = std::max({length(c0), length(c1), length(c2)});
                        bool normal_xform_ok = false;
                        if (std::isfinite(max_col) && max_col > 0.0f) {
                            const float inv_col = 1.0f / max_col;
                            const Vector3 s0 = c0 * inv_col;
                            const Vector3 s1 = c1 * inv_col;
                            const Vector3 s2 = c2 * inv_col;
                            const Vector3 cof0 = cross(s1, s2);
                            const Vector3 cof1 = cross(s2, s0);
                            const Vector3 cof2 = cross(s0, s1);
                            const float det = dot(s0, cof0);
                            const float max_cof = std::max({length(cof0), length(cof1), length(cof2)});
                            if (std::isfinite(det) && std::fabs(det) > 1e-12f && std::isfinite(max_cof) &&
                                max_cof > 0.0f) {
                                const float scale = (det < 0.0f ? -1.0f : 1.0f) / max_cof;
                                out.renderer_normal_to_world =
                                    Mat3::from_columns(cof0 * scale, cof1 * scale, cof2 * scale);
                                normal_xform_ok = true;
                            }
                        }
                        if (!normal_xform_ok) {
                            out.renderer_normal_to_world = Mat3::rotation(fast_transform_rot(renderer_tf));
                        }
                    }
                }
            }
            break;
        }
        default: break;
    }
}

// A point and direction of the shape in emitter space (before the emitter's scale), plus optional mesh vertex color.
void sample_shape(ParticleSystem* ps, const PreparedShape& ps_shape, Rand& r, int32_t index, int32_t count,
                  Vector3& pos, Vector3& dir, Color& mesh_color, bool& has_mesh_color) {
    pos = {0, 0, 0};
    dir = {0, 0, 1};
    has_mesh_color = false;
    if (!ps_shape.enabled) return;
    const ShapeModule& s = ps->cfg().shape;
    const float radius = ps_shape.radius;
    // A radius fraction, uniform over the shell's area (dim 2) or volume (dim 3) between 1 - thickness and 1.
    auto radial_fraction = [&](int dim, bool shell) {
        if (shell) return 1.0f;
        const float u = s.radius.mode == 0 ? r.value() : multi_mode(s.radius, r, ps, index, count);
        if (ps_shape.thick == 0.0f) return 1.0f;
        const float inner = (dim == 2) ? ps_shape.inner_dim2 : ps_shape.inner_dim3;
        return detmath::pow(inner + (1.0f - inner) * u, 1.0f / float(dim));
    };
    auto arc_angle = [&]() {
        const float f = multi_mode(s.arc, r, ps, index, count);
        return f * s.arc.value * kDeg2Rad;
    };
    switch (s.type) {
        case kSphere:
        case kSphereShell:
        case kHemisphere:
        case kHemisphereShell: {
            Vector3 d = random_unit(r);
            if (s.type == kHemisphere || s.type == kHemisphereShell) d.z = std::fabs(d.z);
            const float f = radial_fraction(3, s.type == kSphereShell || s.type == kHemisphereShell);
            pos = d * (radius * f);
            dir = d;
            break;
        }
        case kCone:
        case kConeShell:
        case kConeVolume:
        case kConeVolumeShell: {
            const float a = arc_angle();
            const bool shell = s.type == kConeShell || s.type == kConeVolumeShell;
            const float f = radial_fraction(2, shell);
            const detmath::SinCos sc = detmath::sincos(a);
            const float ca = sc.c, sa = sc.s;
            const float tilt = ps_shape.cone_angle_rad * f;
            const float st = (tilt == 0.0f) ? 0.0f : detmath::sin(tilt);
            const float ct = (tilt == 0.0f) ? 1.0f : detmath::cos(tilt);
            dir = {ca * st, sa * st, ct};
            pos = {ca * radius * f, sa * radius * f, 0};
            if (s.type == kConeVolume || s.type == kConeVolumeShell) pos = pos + dir * (s.length * r.value());
            break;
        }
        case kCircle:
        case kCircleEdge: {
            const float a = arc_angle();
            const float f = radial_fraction(2, s.type == kCircleEdge);
            const detmath::SinCos sc = detmath::sincos(a);
            const Vector3 d{sc.c, sc.s, 0};
            pos = d * (radius * f);
            dir = d;
            break;
        }
        case kSingleSidedEdge: {
            const float f = s.radius.mode == 0 ? r.value() : multi_mode(s.radius, r, ps, index, count);
            pos = {(f * 2 - 1) * radius, 0, 0};
            dir = {0, 1, 0};
            break;
        }
        case kDonut: {
            const float a = arc_angle();
            const detmath::SinCos sc = detmath::sincos(a);
            const Vector3 ring{sc.c, sc.s, 0};
            const float b = r.value() * 2 * kPi;
            const float tube = s.donut_radius * radial_fraction(2, false);
            const detmath::SinCos sb = detmath::sincos(b);
            const Vector3 off = ring * (sb.c * tube) + Vector3{0, 0, sb.s * tube};
            pos = ring * radius + off;
            const float len = length(off);
            dir = len > 1e-6f ? off * (1.0f / len) : ring;
            break;
        }
        case kBox:
        case kBoxShell:
        case kBoxEdge: {
            Vector3 p{r.value() - 0.5f, r.value() - 0.5f, r.value() - 0.5f};
            if (s.type != kBox) {
                // Shell: one coordinate on a face; edge: two.
                const int a = int(r.next() % 3u);
                (&p.x)[a] = (r.next() & 1u) ? 0.5f : -0.5f;
                if (s.type == kBoxEdge) {
                    const int b = (a + 1 + int(r.next() & 1u)) % 3;
                    (&p.x)[b] = (r.next() & 1u) ? 0.5f : -0.5f;
                }
            }
            pos = p;
            dir = {0, 0, 1};
            break;
        }
        case kRectangle: {
            pos = {r.value() - 0.5f, r.value() - 0.5f, 0};
            dir = {0, 0, 1};
            break;
        }
        case kSprite:
        case kSpriteRenderer: {
            if (ps_shape.has_sprite) {
                pos = {(r.value() - ps_shape.sprite_pivot.x) * ps_shape.sprite_w,
                       (r.value() - ps_shape.sprite_pivot.y) * ps_shape.sprite_h, 0};
            }
            dir = {0, 0, 1};
            break;
        }
        case kMesh:
        case kMeshRenderer:
        case kSkinnedMeshRenderer: {
            const MeshShapeCache* mc = nullptr;
            if (ps_shape.mesh_cache_slot >= 0 && ps_shape.mesh_cache_slot < int8_t(kMeshShapeCacheSlots)) {
                const MeshShapeCache& cand = g_mesh_shape_cache[size_t(ps_shape.mesh_cache_slot)];
                if (cand.ok && cand.mesh_id == ps_shape.mesh_id && cand.revision == ps_shape.mesh_rev &&
                    cand.submesh_start == ps_shape.mesh_sub_start && cand.submesh_count == ps_shape.mesh_sub_count) {
                    mc = &cand;
                }
            }
            if (!mc) break;
            auto face_normal_or_up = [](const Vector3& a, const Vector3& b, const Vector3& d) -> Vector3 {
                const Vector3 fn = cross(b - a, d - a);
                const float len = length(fn);
                return (std::isfinite(len) && len > 1e-6f) ? (fn * (1.0f / len)) : Vector3{0, 1, 0};
            };
            Vector3 normal{0, 1, 0};
            bool sampled = false;
            if (s.mesh_shape_type == 1) {  // Edge
                const size_t ntris = mc->tri_indices.size() / 3;
                if (ntris > 0) {
                    const size_t nedges = ntris * 3;
                    size_t ei = 0;
                    if (mc->edge_len_cdf.size() == nedges) {
                        const float u = r.value();
                        const auto it = std::upper_bound(mc->edge_len_cdf.begin(), mc->edge_len_cdf.end(), u);
                        ei = std::min<size_t>(size_t(it - mc->edge_len_cdf.begin()), nedges - 1);
                    } else {
                        ei = size_t(r.next() % uint32_t(nedges));
                    }
                    const size_t ti = ei / 3;
                    const size_t side = ei % 3;
                    const uint32_t i0 = mc->tri_indices[ti * 3 + side];
                    const uint32_t i1 = mc->tri_indices[ti * 3 + ((side + 1) % 3)];
                    const float t = r.value();
                    pos = mc->positions[i0] + (mc->positions[i1] - mc->positions[i0]) * t;
                    if (mc->has_normals) {
                        const Vector3 n = mc->normals[i0] + (mc->normals[i1] - mc->normals[i0]) * t;
                        const float len = length(n);
                        normal = (std::isfinite(len) && len > 1e-6f)
                                     ? (n * (1.0f / len))
                                     : face_normal_or_up(mc->positions[mc->tri_indices[ti * 3 + 0]],
                                                         mc->positions[mc->tri_indices[ti * 3 + 1]],
                                                         mc->positions[mc->tri_indices[ti * 3 + 2]]);
                    } else {
                        normal = face_normal_or_up(mc->positions[mc->tri_indices[ti * 3 + 0]],
                                                   mc->positions[mc->tri_indices[ti * 3 + 1]],
                                                   mc->positions[mc->tri_indices[ti * 3 + 2]]);
                    }
                    if (s.use_mesh_colors && mc->has_colors) {
                        const Color& c0 = mc->colors[i0];
                        const Color& c1 = mc->colors[i1];
                        mesh_color = {c0.r + (c1.r - c0.r) * t, c0.g + (c1.g - c0.g) * t,
                                      c0.b + (c1.b - c0.b) * t, c0.a + (c1.a - c0.a) * t};
                        has_mesh_color = true;
                    }
                    sampled = true;
                }
            } else if (s.mesh_shape_type == 2) {  // Triangle
                const size_t ntris = mc->tri_indices.size() / 3;
                if (ntris > 0) {
                    size_t ti = 0;
                    if (mc->tri_area_cdf.size() == ntris) {
                        const float u = r.value();
                        const auto it = std::upper_bound(mc->tri_area_cdf.begin(), mc->tri_area_cdf.end(), u);
                        ti = std::min<size_t>(size_t(it - mc->tri_area_cdf.begin()), ntris - 1);
                    } else {
                        ti = size_t(r.next() % uint32_t(ntris));
                    }
                    const uint32_t i0 = mc->tri_indices[ti * 3 + 0];
                    const uint32_t i1 = mc->tri_indices[ti * 3 + 1];
                    const uint32_t i2 = mc->tri_indices[ti * 3 + 2];
                    const float su = std::sqrt(r.value());
                    const float v = r.value();
                    const float b0 = 1.0f - su;
                    const float b1 = su * (1.0f - v);
                    const float b2 = su * v;
                    const Vector3& p0 = mc->positions[i0];
                    const Vector3& p1 = mc->positions[i1];
                    const Vector3& p2 = mc->positions[i2];
                    pos = p0 * b0 + p1 * b1 + p2 * b2;
                    if (mc->has_normals) {
                        const Vector3 n = mc->normals[i0] * b0 + mc->normals[i1] * b1 + mc->normals[i2] * b2;
                        const float len = length(n);
                        normal = (std::isfinite(len) && len > 1e-6f) ? (n * (1.0f / len))
                                                                     : face_normal_or_up(p0, p1, p2);
                    } else {
                        normal = face_normal_or_up(p0, p1, p2);
                    }
                    if (s.use_mesh_colors && mc->has_colors) {
                        const Color& c0 = mc->colors[i0];
                        const Color& c1 = mc->colors[i1];
                        const Color& c2 = mc->colors[i2];
                        mesh_color = {c0.r * b0 + c1.r * b1 + c2.r * b2, c0.g * b0 + c1.g * b1 + c2.g * b2,
                                      c0.b * b0 + c1.b * b1 + c2.b * b2, c0.a * b0 + c1.a * b1 + c2.a * b2};
                        has_mesh_color = true;
                    }
                    sampled = true;
                }
            } else {  // Vertex (0, default)
                uint32_t vi = 0;
                if (mc->submesh_filtered) {
                    if (!mc->submesh_verts.empty()) {
                        vi = mc->submesh_verts[size_t(r.next() % uint32_t(mc->submesh_verts.size()))];
                        sampled = true;
                    }
                } else if (!mc->positions.empty()) {
                    vi = r.next() % uint32_t(mc->positions.size());
                    sampled = true;
                }
                if (sampled) {
                    pos = mc->positions[vi];
                    normal = mc->has_normals ? mc->normals[vi] : Vector3{0, 1, 0};
                    if (s.use_mesh_colors && mc->has_colors) {
                        mesh_color = mc->colors[vi];
                        has_mesh_color = true;
                    }
                }
            }
            if (sampled) {
                if (s.mesh_normal_offset != 0.0f) pos = pos + normal * s.mesh_normal_offset;
                dir = normal;
            }
            break;
        }
        default: break;
    }
    // The shape's own transform.
    if (ps_shape.has_scale) pos = mul(pos, s.scale);
    if (ps_shape.has_rot) {
        pos = ps_shape.rot * pos;
        dir = ps_shape.rot * dir;
    }
    pos = pos + s.position;
    if (s.random_position > 0) pos = pos + random_unit(r) * (s.random_position * r.value());
    if (s.spherical_direction > 0) {
        Vector3 out = pos - s.position;
        const float len = length(out);
        if (len > 1e-6f) dir = normalized(dir + (out * (1.0f / len) - dir) * s.spherical_direction);
    }
    if (s.random_direction > 0) dir = normalized(dir + (random_unit(r) - dir) * s.random_direction);
}

uint32_t pack_color(Color c) {
    auto b = [](float v) { return uint32_t(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
    return b(c.r) | (b(c.g) << 8) | (b(c.b) << 16) | (b(c.a) << 24);
}

// Flip Rotation: a fixed share of particles turn the other way (chosen by the particle's seed).
bool flipped(const Particle& p, float flip_rotation) {
    return flip_rotation > 0 && rand01(p.seed, 0xf11bu) < flip_rotation;
}

// --- Sub-emitters -------------------------------------------------------------------------------------------------
//
// A sub-emitter plays the sub-system's emission schedule (rate over time and bursts over its duration, looping or
// not) for each parent particle: a birth sub-emitter follows its particle while it lives (the schedule's time is the
// particle's age), a death one runs from where the particle died (a SubInstance on the sub-system, stepped with it,
// for one duration). The schedule keeps no state between steps: what falls in [prev, now) of its time is emitted,
// the rate's rounding phase coming from the parent particle's seed. One call emits at most kMaxSubBatch particles,
// and the sub-system's max particles bounds the rest.

constexpr int32_t kMaxSubBatch = 256;
constexpr size_t kMaxSubInstances = 64;

// Per-system spawn invariants, lazily prepared on the first particle spawned in a step or prewarm.
struct PreparedSpawn {
    bool ready = false;
    bool defer_globals = false;  // true on FrameWorkers: main thread syncs nonempty_systems() after dispatch
    PreparedShape shape;
    bool start_color_const = false;
    uint32_t start_color_packed = 0;
    bool inherit_vel_on = false;
    bool emitter_vel_zero = false;
    bool align_to_dir = false;
    bool has_shape_scale = false;
};

void prepare_spawn(const ParticleSystem* ps, const Frame& f, PreparedSpawn& out) {
    const SystemConfig& c = ps->cfg();
    const MainModule& m = c.main;
    prepare_shape(ps, c.shape, out.shape);
    out.start_color_const = (m.start_color.mode == kColor);
    out.start_color_packed = out.start_color_const ? pack_color(m.start_color.max_color) : 0u;
    out.inherit_vel_on = c.inherit_velocity && c.inherit_velocity.raw()->enabled;
    out.emitter_vel_zero =
        ps->emitter_velocity.x == 0.0f && ps->emitter_velocity.y == 0.0f && ps->emitter_velocity.z == 0.0f;
    out.align_to_dir = c.shape.enabled && c.shape.align_to_direction;
    out.has_shape_scale = !(f.shape_scale.x == 1.0f && f.shape_scale.y == 1.0f && f.shape_scale.z == 1.0f);
    out.ready = true;
}

void spawn(ParticleSystem* ps, const Frame& f, PreparedSpawn& sp, float tn, float age, int32_t index, int32_t count,
           const Vector3* world_origin, uint32_t inherit_color, const Vector3* inherit_size,
           const EmitParams* overrides = nullptr);

// What a sub-emitter passes on from its parent particle.
struct SubSource {
    Vector3 from, to;  // world positions at the start and end of the step
    float step_dt;     // the step's length (ages of what is emitted)
    uint32_t seed;
    uint32_t color;    // 0xffffffff: none
    Vector3 size;      // x < 0: none
};

// Emits what the sub-system's schedule has in [prev, now) of its time, placed along the source's path.
void run_schedule(ParticleSystem* sub, const Frame& sf, PreparedSpawn& sp, float prev, float now,
                  const SubSource& src) {
    const SystemConfig& sc = sub->cfg();
    if (!sc.emission.enabled) return;
    const float dur = std::max(sc.main.duration, 1e-4f);
    if (!sc.main.looping) {
        if (prev >= dur) return;
        now = std::min(now, dur);
    }
    if (!(now > prev)) return;
    const float span = now - prev;
    const Vector3* size = src.size.x >= 0 ? &src.size : nullptr;
    int32_t budget = std::min(kMaxSubBatch, std::max(0, sc.main.max_particles - sub->particle_count()));
    auto place = [&](float at, int32_t k, int32_t n) {
        if (budget <= 0) return;
        budget--;
        const float frac = std::clamp((at - prev) / span, 0.0f, 1.0f);
        const Vector3 origin = src.from + (src.to - src.from) * frac;
        const float tn = std::fmod(at, dur) / dur;
        spawn(sub, sf, sp, tn, src.step_dt * (1 - frac), k, n, &origin, src.color, size);
    };
    const float tn = std::fmod(prev, dur) / dur;
    const float rate = std::max(0.0f, sc.emission.rate_over_time.eval(tn, rand01(src.seed, 0x5b1u)));
    const double phase = rand01(src.seed, 0x5b2u);
    const int32_t n = int32_t(std::floor(double(rate) * now + phase) - std::floor(double(rate) * prev + phase));
    for (int32_t k = 0; k < n && budget > 0; k++) place(prev + span * (float(k) + 0.5f) / float(n), k, n);
    // Bursts, in each cycle the step touches (a few at most).
    const int64_t c0 = int64_t(std::floor(prev / dur)), c1 = int64_t(std::floor(now / dur));
    for (int64_t cyc = c0; cyc <= c1 && cyc - c0 < 4; cyc++) {
        for (size_t b = 0; b < sc.emission.bursts.size(); b++) {
            const Burst& bu = sc.emission.bursts[b];
            const int32_t reps = bu.cycles > 0 ? std::min(bu.cycles, 64) : 64;
            for (int32_t r = 0; r < reps; r++) {
                const float local = bu.time + float(r) * std::max(bu.interval, 1e-4f);
                if (local >= dur) break;
                const float at = float(cyc) * dur + local;
                if (at >= now) break;
                if (at < prev) continue;
                const uint32_t salt = 0x5b3u + uint32_t(b) * 977u + uint32_t(r) * 31u + uint32_t(cyc) * 7919u;
                if (bu.probability < 1 && rand01(src.seed, salt) >= bu.probability) continue;
                const int32_t cnt = int32_t(std::max(0.0f, bu.count.eval(local / dur, rand01(src.seed, salt + 1))));
                for (int32_t k = 0; k < cnt && budget > 0; k++) place(at, k, cnt);
            }
        }
    }
}

// The sub-systems of a parent's sub-emitters of one type, resolved once per step (or once per prewarm).
struct SubTarget {
    ParticleSystem* sys;
    const SubEmitter* entry;
    uint32_t slot;  // the entry's place in the parent's list: what tells its randoms apart from its siblings'
    Frame frame;
    PreparedSpawn spawn;
};

int resolve_subs(ParticleSystem* parent, int32_t type, SubTarget* out, int max) {
    const SystemConfig& c = parent->cfg();
    if (!c.sub_emitters || !c.sub_emitters.raw()->enabled) return 0;
    int n = 0;
    const std::vector<SubEmitter>& list = c.sub_emitters.raw()->emitters;
    for (size_t slot = 0; slot < list.size(); slot++) {
        const SubEmitter& e = list[slot];
        if (n >= max) break;
        if (e.type != type || !e.system_id) continue;
        auto* sub = fast_object_cast<ParticleSystem>(find_object(e.system_id));
        if (!sub || sub->is_destroyed() || sub == parent || !sub->game_object || sub->persistent_asset) continue;
        sub->sub_emitter = true;
        note_sub_depth(sub, parent);
        out[n].sys = sub;
        out[n].entry = &e;
        out[n].slot = uint32_t(slot);
        out[n].spawn.ready = false;
        if (!make_frame(sub, out[n].frame)) continue;
        n++;
    }
    return n;
}

bool chosen(const SubEmitter& e, uint32_t seed, int index) {
    return e.probability >= 1 || rand01(seed, 0x50bu + uint32_t(index)) < e.probability;
}

// The sub-emission's seed: the parent particle's, told apart per entry by the entry's place in the list. Never the
// sub-system's instance id: that follows load order, so the same data would replay differently.
SubSource source_of(const Particle& p, Vector3 from, Vector3 to, float dt, const SubEmitter& e, uint32_t slot) {
    return {from, to, dt, mix32(p.seed ^ mix32(0x50b5e000u + slot)),
            (e.properties & 1) ? p.start_color : 0xffffffffu,
            (e.properties & 2) ? p.start_size : Vector3{-1, -1, -1}};
}

// A particle died: its death sub-emitters start at its position (their time-0 bursts at once).
void start_death_subs(SubTarget* subs, int n, const Particle& p, Vector3 wp) {
    constexpr float kStart = 1e-6f;
    for (int i = 0; i < n; i++) {
        if (!chosen(*subs[i].entry, p.seed, 100 + int(subs[i].slot))) continue;
        ParticleSystem* sub = subs[i].sys;
        const SubSource src = source_of(p, wp, wp, 0, *subs[i].entry, subs[i].slot);
        run_schedule(sub, subs[i].frame, subs[i].spawn, 0, kStart, src);
        if (sub->sub_instances.size() < kMaxSubInstances)
            sub->sub_instances.push_back({wp, kStart, src.seed, src.color, src.size});
    }
}

// A sub-system's running death sub-emitters advance by dt; finished ones (past one duration) are dropped.
void step_sub_instances(ParticleSystem* ps, const Frame& f, PreparedSpawn& sp, float dt) {
    std::vector<SubInstance>& v = ps->sub_instances;
    if (v.empty()) return;
    const float dur = std::max(ps->cfg().main.duration, 1e-4f);
    for (size_t i = 0; i < v.size();) {
        SubInstance& in = v[i];
        const SubSource src{in.world_pos, in.world_pos, dt, in.seed, in.color, in.size};
        const float prev = in.time;
        in.time += dt;
        run_schedule(ps, f, sp, prev, std::min(in.time, dur), src);
        if (in.time >= dur) {
            in = v.back();
            v.pop_back();
            continue;
        }
        i++;
    }
    if (v.empty() && ps->particles.empty()) set_listed_nonempty(ps, false);
}

// --- Emission -----------------------------------------------------------------------------------------------------

void grow_pool(ParticleSystem* ps, int32_t max_particles) {
    std::vector<Particle>& v = ps->particles;
    if (v.size() < v.capacity()) return;
    size_t want = std::max<size_t>(16, v.capacity() * 2);
    want = std::min<size_t>(want, size_t(std::max(1, max_particles)));
    if (want > v.capacity()) v.reserve(want);
}

Color mul_color(Color a, uint32_t rgba8) {
    return {a.r * float(rgba8 & 255) / 255.0f, a.g * float((rgba8 >> 8) & 255) / 255.0f,
            a.b * float((rgba8 >> 16) & 255) / 255.0f, a.a * float(rgba8 >> 24) / 255.0f};
}

// One new particle at normalized system time tn, aged `age` seconds. world_origin: a sub-emitter's spawn point (the
// shape is placed there instead of at the emitter).
void spawn(ParticleSystem* ps, const Frame& f, PreparedSpawn& sp, float tn, float age, int32_t index, int32_t count,
           const Vector3* world_origin, uint32_t inherit_color, const Vector3* inherit_size,
           const EmitParams* overrides) {
    const SystemConfig& c = ps->cfg();
    const MainModule& m = c.main;
    if (ps->particle_count() >= m.max_particles) return;
    if (!sp.ready) prepare_spawn(ps, f, sp);
    Rand& r = ps->rng;
    Particle p{};
    p.seed = (overrides && overrides->random_seed_set) ? overrides->particle.seed : r.next();
    const float life =
        (overrides && overrides->start_lifetime_set) ? overrides->particle.start_lifetime : eval_with_rng(m.start_lifetime, tn, r);
    if (!(life > 0) && !(life == 0.0f && age == 0.0f)) return;
    Vector3 spos, sdir;
    Color mesh_color{1, 1, 1, 1};
    bool has_mesh_color = false;
    sample_shape(ps, sp.shape, r, index, count, spos, sdir, mesh_color, has_mesh_color);
    const bool use_renderer_xform = sp.shape.use_renderer_xform && !world_origin;
    Vector3 wdir{0, 1, 0};
    if (use_renderer_xform) {
        const Vector3 wn = sp.shape.renderer_normal_to_world * sdir;
        const float wlen = length(wn);
        wdir = (std::isfinite(wlen) && wlen > 1e-6f) ? (wn * (1.0f / wlen)) : Vector3{0, 1, 0};
    }
    const float speed = eval_with_rng(m.start_speed, tn, r);
    if (overrides && overrides->start_size_set) {
        p.start_size = overrides->particle.start_size;
    } else if (m.size3d) {
        p.start_size = {eval_with_rng(m.start_size, tn, r), eval_with_rng(m.start_size_y, tn, r),
                        eval_with_rng(m.start_size_z, tn, r)};
    } else {
        const float s = eval_with_rng(m.start_size, tn, r);
        p.start_size = {s, s, s};
    }
    if (inherit_size) p.start_size = mul(p.start_size, *inherit_size);
    if (overrides && overrides->rotation_set) {
        p.rotation = overrides->particle.rotation;
    } else {
        if (m.rotation3d) {
            p.rotation = {eval_with_rng(m.start_rotation_x, tn, r),
                          eval_with_rng(m.start_rotation_y, tn, r),
                          eval_with_rng(m.start_rotation, tn, r)};
        } else {
            p.rotation = {0.0f, 0.0f, eval_with_rng(m.start_rotation, tn, r)};
        }
        if (sp.align_to_dir) {
            const Vector3 adir =
                use_renderer_xform ? (f.emitter_rot_is_identity ? wdir : f.emitter_rot.transposed() * wdir) : sdir;
            p.rotation.z += detmath::atan2(adir.x, adir.y);
        }
    }
    if (overrides && overrides->start_color_set) {
        p.start_color = overrides->particle.start_color;
    } else if (sp.start_color_const && inherit_color == 0xffffffffu && !has_mesh_color) {
        r.next();
        p.start_color = sp.start_color_packed;
    } else {
        Color col = m.start_color.eval(tn, r.value());
        if (inherit_color != 0xffffffffu) col = mul_color(col, inherit_color);
        if (has_mesh_color) {
            col.r *= mesh_color.r;
            col.g *= mesh_color.g;
            col.b *= mesh_color.b;
            col.a *= mesh_color.a;
        }
        p.start_color = pack_color(col);
    }
    p.angular_velocity =
        (overrides && overrides->angular_velocity_set) ? overrides->particle.angular_velocity : Vector3{0.0f, 0.0f, 0.0f};
    p.start_lifetime = life;
    p.lifetime = life;
    p.fresh = true;

    // Position: the shape point (scaled per scaling mode) at the emitter, in world, then into sim space. Outside local
    // space the emitter is where it was at the particle's birth within the step (a moving emitter leaves a trail).
    const bool in_local_space = f.is_local_space;
    const Vector3 local = sp.has_shape_scale ? mul(spos, f.shape_scale) : spos;
    Vector3 shape_sim_pos;
    if (use_renderer_xform) {
        shape_sim_pos = world_to_sim_point(f, sp.shape.renderer_l2w.point(spos));
    } else if (in_local_space && !world_origin) {
        // Avoid round-tripping through world space in Local simulation space.
        shape_sim_pos = (m.scaling_mode == 2) ? local : spos;
    } else {
        Vector3 origin = f.emitter_pos;
        if (world_origin) {
            origin = *world_origin;
        } else if (m.simulation_space != 0 && f.step_dt > 0 && f.emitter_moved) {
            const float frac = std::clamp(1 - age / f.step_dt, 0.0f, 1.0f);
            origin = f.prev_emitter_pos + (f.emitter_pos - f.prev_emitter_pos) * frac;
        }
        Vector3 wp = f.emitter_rot_is_identity ? (local + origin) : (f.emitter_rot * local + origin);
        shape_sim_pos = world_to_sim_point(f, wp);
    }
    if (overrides && overrides->position_set) {
        if (overrides->apply_shape_to_position) {
            if (use_renderer_xform) {
                p.position = overrides->particle.position + f.world_to_sim * sp.shape.renderer_l2w.vector(spos);
            } else if (in_local_space) {
                p.position = overrides->particle.position + shape_sim_pos;
            } else {
                const Vector3 shape_off = f.emitter_rot_is_identity ? local : (f.emitter_rot * local);
                p.position = overrides->particle.position + f.world_to_sim * shape_off;
            }
        } else {
            p.position = overrides->particle.position;
        }
    } else {
        p.position = shape_sim_pos;
    }
    if (overrides && overrides->velocity_set) {
        p.velocity = overrides->particle.velocity;
    } else {
        if (use_renderer_xform) {
            p.velocity = f.world_to_sim * (wdir * speed);
        } else {
            const Vector3 sv = sdir * speed;
            p.velocity = f.local_to_sim_is_identity ? sv : (f.local_to_sim * sv);
        }
        if (sp.inherit_vel_on && !world_origin) {
            const float k = eval_with_rng(c.inherit_velocity.raw()->curve, tn, r);
            if (!sp.emitter_vel_zero) p.velocity = p.velocity + f.world_to_sim * (ps->emitter_velocity * k);
        }
    }
    p.animated_velocity = {0, 0, 0};
    if (!(overrides && overrides->rotation_set) && flipped(p, m.flip_rotation)) {
        p.rotation.x = -p.rotation.x;
        p.rotation.y = -p.rotation.y;
        p.rotation.z = -p.rotation.z;
    }
    // Spread across the step: move it on by its age, as if born earlier.
    if (age > 0) {
        p.position = p.position + p.velocity * age;
        p.lifetime -= age;
        if (!(p.lifetime > 0)) return;
    }
    grow_pool(ps, m.max_particles);
    ps->particles.push_back(p);
    ++ps->geometry_version;
    if (!sp.defer_globals && ps->nonempty_slot < 0) set_listed_nonempty(ps, true);
    ps->emitted_total++;
}

// Emission over [t0, t1] of the cycle: rate over time and distance, and bursts.
// `tail`: the step's time after t1 (a looping system's later cycle), added to every age.
void emit_range(ParticleSystem* ps, const Frame& f, PreparedSpawn& sp, float t0, float t1, float distance, float tail) {
    const SystemConfig& c = ps->cfg();
    const EmissionModule& e = c.emission;
    if (!e.enabled || ps->sub_emitter) return;
    const float dur = std::max(c.main.duration, 1e-4f);
    const float span = t1 - t0;
    const float tn = std::clamp(t0 / dur, 0.0f, 1.0f);
    const int32_t max_p = c.main.max_particles;
    if (span > 0) {
        const float rate = eval_with_rng(e.rate_over_time, tn, ps->rng);
        ps->rate_accum += double(std::max(0.0f, rate)) * span;
        const int32_t n = int32_t(ps->rate_accum + kAccumSlack);
        ps->rate_accum -= n;
        for (int32_t k = 0; k < n; k++) {
            if (ps->particle_count() >= max_p) break;
            spawn(ps, f, sp, tn, tail + span * (float(k) + 0.5f) / float(n), k, n, nullptr, 0xffffffffu, nullptr);
        }
    }
    if (distance > 0) {
        const float rate = eval_with_rng(e.rate_over_distance, tn, ps->rng);
        ps->distance_accum += double(std::max(0.0f, rate)) * distance;
        const int32_t n = int32_t(ps->distance_accum + kAccumSlack);
        ps->distance_accum -= n;
        for (int32_t k = 0; k < n; k++) {
            if (ps->particle_count() >= max_p) break;
            spawn(ps, f, sp, tn, tail + span * (float(k) + 0.5f) / float(n), k, n, nullptr, 0xffffffffu, nullptr);
        }
    }
    if (ps->burst_cycles_done.size() != e.bursts.size()) ps->burst_cycles_done.assign(e.bursts.size(), 0);
    for (size_t b = 0; b < e.bursts.size(); b++) {
        const Burst& bu = e.bursts[b];
        int32_t& done = ps->burst_cycles_done[b];
        for (int guard = 0; guard < 256; guard++) {
            if (bu.cycles > 0 && done >= bu.cycles) break;
            const float at = bu.time + float(done) * std::max(bu.interval, 1e-4f);
            if (at > t1 || at >= dur + 1e-6f) break;
            done++;
            if (at < t0 - 1e-6f && !(t0 == 0 && at <= 0)) continue;  // passed before this range (time was set)
            if (bu.probability < 1 && ps->rng.value() >= bu.probability) continue;
            const int32_t n = int32_t(std::max(0.0f, eval_with_rng(bu.count, at / dur, ps->rng)));
            for (int32_t k = 0; k < n; k++) {
                if (ps->particle_count() >= max_p) break;
                spawn(ps, f, sp, at / dur, tail + std::max(0.0f, t1 - at), k, n, nullptr, 0xffffffffu, nullptr);
            }
        }
    }
}

// --- Particle update ----------------------------------------------------------------------------------------------

// Per-system, per-step (or per-prewarm) invariants hoisted out of the particle loop and across stationary prewarm steps.
struct PreparedUpdate {
    const SystemConfig* cfg = nullptr;
    float dur = 1e-4f;
    float dt = 0.0f;

    bool gravity_random = false;
    bool gravity_varies = false;
    bool gravity_on_const = false;
    Vector3 gravity_unit{0, 0, 0};
    Vector3 gravity_fixed_step_const{0, 0, 0};

    const VelocityModule* vel = nullptr;
    const LimitVelocityModule* lim = nullptr;
    const ForceModule* force = nullptr;
    const NoiseModule* noise = nullptr;
    const RotationModule* rot = nullptr;
    const RotationBySpeedModule* rbs = nullptr;
    const CollisionModule* col2d = nullptr;
    const TriggerModule* trig = nullptr;
    bool record_callbacks = true;
    bool defer_globals = false;  // true on FrameWorkers: main thread syncs nonempty_systems() after dispatch
    int substep_index = 0;

    SubTarget* birth = nullptr;
    SubTarget* death = nullptr;
    int n_birth = 0;
    int n_death = 0;

    Mat3 vel_to_sim;
    bool vel_to_sim_id = false;
    bool vel_has_lin = false;
    bool vel_lin_const = false;
    Vector3 vel_const_av{0, 0, 0};
    bool vel_has_orb = false;
    bool vel_orb_const = false;
    float vel_orb_x = 0.0f, vel_orb_y = 0.0f, vel_orb_z = 0.0f;
    float vel_orb_cm1_x = 0.0f, vel_orb_sx = 0.0f;
    float vel_orb_cm1_y = 0.0f, vel_orb_sy = 0.0f;
    float vel_orb_cm1_z = 0.0f, vel_orb_sz = 0.0f;
    bool vel_has_rad = false;
    bool vel_rad_const = false;
    float vel_rad_val = 0.0f;
    bool vel_has_off = false;
    bool vel_off_const = false;
    Vector3 center{0, 0, 0};
    bool vel_has_spd = false;
    bool vel_spd_const = false;
    float vel_const_spd = 1.0f;
    float const_step_scale = 0.0f;

    bool force_const = false;
    bool force_two_const = false;
    bool force_to_sim_id = false;
    Mat3 force_to_sim;
    Vector3 force_const_step{0, 0, 0};
    Vector3 force_lo{0, 0, 0};
    Vector3 force_span{0, 0, 0};
    bool force_rx = false, force_ry = false, force_rz = false;
    bool force_has_x = false, force_has_y = false, force_has_z = false;

    float limit_dampen = 0.0f;
    bool lim_mag_const = false;
    float lim_mag_val = 0.0f;
    bool lim_drag_const = false;
    float lim_drag_val = 0.0f;
    bool lim_sep_id = true;
    Mat3 lim_sim_to_mod;
    Mat3 lim_mod_to_sim;

    bool noise_active = false;
    bool noise_scroll_zero = true;
    int noise_oct = 1;
    float noise_norm = 1.0f;
    bool noise_str_const = false;
    bool noise_stry_const = false;
    bool noise_amt_const = false;
    bool noise_scale_const = false;
    float noise_str_val = 0.0f;
    float noise_stry_val = 0.0f;
    float noise_amt_val = 0.0f;

    bool rot_sep = false;
    bool rot_const = false;
    bool rot_two_const = false;
    Vector3 rot_const_vec{0.0f, 0.0f, 0.0f};
    Vector3 rot_lo{0.0f, 0.0f, 0.0f};
    Vector3 rot_span{0.0f, 0.0f, 0.0f};
    bool rot_rx = false, rot_ry = false, rot_rz = false;
    float rbs_span = 0.0f;
    bool rbs_const = false;
    Vector3 rbs_value{};

    float flip_rotation = 0.0f;
    bool has_av = false;
    bool need_t = false;
    bool fast_ballistic = false;

    // Both update loops have already written the current animated velocity. Speed rotation
    // replaces the stored spin only when there is no rotation-over-lifetime module.
    Vector3 with_speed_rotation(Particle& p) const {
        Vector3 spin = rbs_value;
        if (!rbs_const) {
            float fr = 0;
            if (rbs_span > 0) {
                const float speed = has_av ? length(p.velocity + p.animated_velocity) : length(p.velocity);
                fr = std::clamp((speed - rbs->range.x) / rbs_span, 0.0f, 1.0f);
            }
            const uint32_t s = p.seed;
            spin.z = rbs->z.eval(fr, rbs->z.needs_random() ? rand01(s, kSaltRotSpeed) : 0.0f);
            if (rbs->separate_axes) {
                spin.x = rbs->x.eval(fr, rbs->x.needs_random() ? rand01(s, kSaltRotSpeedX) : 0.0f);
                spin.y = rbs->y.eval(fr, rbs->y.needs_random() ? rand01(s, kSaltRotSpeedY) : 0.0f);
            }
        }
        if (rot) return p.angular_velocity + spin;
        p.angular_velocity = spin;
        return spin;
    }
};

void prepare_update(ParticleSystem* ps, const Frame& f, float dt, PreparedUpdate& pu,
                    SubTarget* birth_buf, SubTarget* death_buf) {
    const SystemConfig& c = ps->cfg();
    pu.cfg = &c;
    pu.dur = std::max(c.main.duration, 1e-4f);
    pu.dt = dt;

    // Gravity: per particle when random between two values (fixed by its seed), else one value for the step.
    const MinMaxCurve& gm = c.main.gravity_modifier;
    pu.gravity_random = gm.mode == kTwoConstants || gm.mode == kTwoCurves;
    pu.gravity_varies = gm.mode == kCurve || gm.mode == kTwoCurves;
    if (!pu.gravity_varies) {
        const float gravity_fixed = pu.gravity_random ? 0.0f : gm.scalar;
        pu.gravity_on_const = pu.gravity_random || gravity_fixed != 0.0f;
        pu.gravity_unit = pu.gravity_on_const ? (f.world_to_sim * Vector3{0, -9.81f, 0}) : Vector3{0, 0, 0};
        pu.gravity_fixed_step_const = (!pu.gravity_random && pu.gravity_on_const)
                                          ? (pu.gravity_unit * (gravity_fixed * dt))
                                          : Vector3{0, 0, 0};
    } else {
        pu.gravity_on_const = false;
        pu.gravity_unit = f.world_to_sim * Vector3{0, -9.81f, 0};
        pu.gravity_fixed_step_const = {0, 0, 0};
    }

    pu.vel = (c.velocity && c.velocity.raw()->enabled) ? c.velocity.raw() : nullptr;
    pu.lim = (c.limit_velocity && c.limit_velocity.raw()->enabled) ? c.limit_velocity.raw() : nullptr;
    pu.force = (c.force && c.force.raw()->enabled) ? c.force.raw() : nullptr;
    pu.noise = (c.noise && c.noise.raw()->enabled) ? c.noise.raw() : nullptr;
    pu.rot = (c.rotation && c.rotation.raw()->enabled) ? c.rotation.raw() : nullptr;
    pu.rbs = (c.rotation_by_speed && c.rotation_by_speed.raw()->enabled) ? c.rotation_by_speed.raw() : nullptr;
    pu.col2d = (c.collision && c.collision.raw()->enabled && c.collision.raw()->type == 1 &&
                c.collision.raw()->mode == 1)
                   ? c.collision.raw()
                   : nullptr;
    pu.trig = (c.trigger && c.trigger.raw()->enabled &&
               (c.trigger.raw()->inside != 0 || c.trigger.raw()->outside != 0 ||
                c.trigger.raw()->enter != 0 || c.trigger.raw()->exit != 0))
                  ? c.trigger.raw()
                  : nullptr;

    pu.birth = birth_buf;
    pu.death = death_buf;
    if (birth_buf && death_buf && c.sub_emitters && c.sub_emitters.raw()->enabled) {
        pu.n_birth = resolve_subs(ps, 0, pu.birth, 4);
        pu.n_death = resolve_subs(ps, 2, pu.death, 4);
    } else {
        pu.n_birth = 0;
        pu.n_death = 0;
    }

    if (pu.vel) {
        const VelocityModule& vel = *pu.vel;
        if (vel.world_space) {
            if (c.main.simulation_space == 1) {
                pu.vel_to_sim = Mat3::diagonal(f.scale);
            } else if (c.main.simulation_space == 2 && c.main.custom_space_id != 0) {
                pu.vel_to_sim = f.world_to_sim * Mat3::diagonal(f.scale);
            } else {
                // Local sim space: emitter's scalingMode scale cancels inv_space_scale, leaving pure rotation.
                pu.vel_to_sim = f.space_rot_inv;
            }
        } else {
            pu.vel_to_sim = f.local_to_sim;
        }
        pu.vel_to_sim_id = is_identity_mat3(pu.vel_to_sim);
        pu.vel_has_lin = !is_const_zero(vel.x) || !is_const_zero(vel.y) || !is_const_zero(vel.z);
        pu.vel_lin_const =
            pu.vel_has_lin && vel.x.mode == kConstant && vel.y.mode == kConstant && vel.z.mode == kConstant;
        pu.vel_const_av =
            pu.vel_lin_const ? (pu.vel_to_sim_id ? Vector3{vel.x.scalar, vel.y.scalar, vel.z.scalar}
                                                 : pu.vel_to_sim * Vector3{vel.x.scalar, vel.y.scalar, vel.z.scalar})
                             : Vector3{0, 0, 0};
        pu.vel_has_orb =
            !is_const_zero(vel.orbital_x) || !is_const_zero(vel.orbital_y) || !is_const_zero(vel.orbital_z);
        pu.vel_orb_const = pu.vel_has_orb && vel.orbital_x.mode == kConstant && vel.orbital_y.mode == kConstant &&
                           vel.orbital_z.mode == kConstant;
        if (pu.vel_orb_const) {
            pu.vel_orb_x = vel.orbital_x.scalar;
            pu.vel_orb_y = vel.orbital_y.scalar;
            pu.vel_orb_z = vel.orbital_z.scalar;
            auto prep_orb = [&](float omega, float& cm1, float& s_out) {
                const float th = omega * dt;
                const float sh = detmath::sin(0.5f * th);
                cm1 = -2.0f * sh * sh;  // cos(th) - 1 without catastrophic cancellation
                s_out = detmath::sin(th);
            };
            if (pu.vel_orb_x != 0) prep_orb(pu.vel_orb_x, pu.vel_orb_cm1_x, pu.vel_orb_sx);
            if (pu.vel_orb_y != 0) prep_orb(pu.vel_orb_y, pu.vel_orb_cm1_y, pu.vel_orb_sy);
            if (pu.vel_orb_z != 0) prep_orb(pu.vel_orb_z, pu.vel_orb_cm1_z, pu.vel_orb_sz);
        }
        pu.vel_has_rad = !is_const_zero(vel.radial);
        pu.vel_rad_const = pu.vel_has_rad && vel.radial.mode == kConstant;
        pu.vel_rad_val = pu.vel_rad_const ? vel.radial.scalar : 0.0f;
        pu.vel_has_off =
            (pu.vel_has_orb || pu.vel_has_rad) &&
            (!is_const_zero(vel.offset_x) || !is_const_zero(vel.offset_y) || !is_const_zero(vel.offset_z));
        pu.vel_off_const = pu.vel_has_off && vel.offset_x.mode == kConstant && vel.offset_y.mode == kConstant &&
                           vel.offset_z.mode == kConstant;
        // Orbits and radial speed turn about the emitter (plus the module's offset), in sim space.
        pu.center = (pu.vel_has_orb || pu.vel_has_rad) ? world_to_sim_point(f, f.emitter_pos) : Vector3{0, 0, 0};
        if (pu.vel_off_const) {
            pu.center = pu.center + Vector3{vel.offset_x.scalar, vel.offset_y.scalar, vel.offset_z.scalar};
        }
        pu.vel_has_spd = !is_const_one(vel.speed_modifier);
        pu.vel_spd_const = pu.vel_has_spd && vel.speed_modifier.mode == kConstant;
        pu.vel_const_spd = pu.vel_spd_const ? vel.speed_modifier.scalar : 1.0f;
    }
    pu.const_step_scale = pu.vel_const_spd * dt;

    auto is_effectively_const = [](const MinMaxCurve& cv) {
        return cv.mode == kConstant || (cv.mode == kTwoConstants && cv.min_scalar == cv.scalar);
    };
    auto const_value_of = [](const MinMaxCurve& cv) {
        return cv.mode == kConstant ? cv.scalar : cv.min_scalar;
    };

    if (pu.force) {
        const ForceModule& force = *pu.force;
        pu.force_to_sim = force.world_space ? f.world_to_sim : f.local_to_sim;
        pu.force_to_sim_id = is_identity_mat3(pu.force_to_sim);
        pu.force_const = is_effectively_const(force.x) && is_effectively_const(force.y) && is_effectively_const(force.z);
        pu.force_two_const = !force.x.varies() && !force.y.varies() && !force.z.varies();
        if (pu.force_const) {
            const Vector3 fv{const_value_of(force.x), const_value_of(force.y), const_value_of(force.z)};
            pu.force_const_step = (pu.force_to_sim_id ? fv : pu.force_to_sim * fv) * dt;
        } else if (pu.force_two_const) {
            pu.force_lo = {const_value_of(force.x), const_value_of(force.y), const_value_of(force.z)};
            pu.force_span = {force.x.mode == kTwoConstants ? (force.x.scalar - force.x.min_scalar) : 0.0f,
                             force.y.mode == kTwoConstants ? (force.y.scalar - force.y.min_scalar) : 0.0f,
                             force.z.mode == kTwoConstants ? (force.z.scalar - force.z.min_scalar) : 0.0f};
            pu.force_rx = force.x.mode == kTwoConstants && force.x.scalar != force.x.min_scalar;
            pu.force_ry = force.y.mode == kTwoConstants && force.y.scalar != force.y.min_scalar;
            pu.force_rz = force.z.mode == kTwoConstants && force.z.scalar != force.z.min_scalar;
            pu.force_has_x = pu.force_rx || pu.force_lo.x != 0.0f;
            pu.force_has_y = pu.force_ry || pu.force_lo.y != 0.0f;
            pu.force_has_z = pu.force_rz || pu.force_lo.z != 0.0f;
        }
    }

    if (pu.lim) {
        const LimitVelocityModule& lim = *pu.lim;
        pu.limit_dampen = 1 - detmath::pow(1 - std::clamp(lim.dampen, 0.0f, 1.0f), dt * 30.0f);
        pu.lim_mag_const = lim.magnitude.mode == kConstant;
        pu.lim_mag_val = pu.lim_mag_const ? lim.magnitude.scalar : 0.0f;
        pu.lim_drag_const = lim.drag.mode == kConstant;
        pu.lim_drag_val = pu.lim_drag_const ? lim.drag.scalar : 0.0f;
        if (lim.separate_axes) {
            if (lim.world_space) {
                pu.lim_sim_to_mod = f.space_rot;
                pu.lim_mod_to_sim = f.space_rot_inv;
            } else {
                const Mat3 erot_inv = f.emitter_rot_is_identity ? Mat3() : f.emitter_rot.transposed();
                pu.lim_sim_to_mod = f.space_rot_is_identity ? erot_inv : (erot_inv * f.space_rot);
                pu.lim_mod_to_sim = f.space_rot_is_identity ? f.emitter_rot : (f.space_rot_inv * f.emitter_rot);
            }
            pu.lim_sep_id = is_identity_mat3(pu.lim_sim_to_mod);
        }
    }

    if (pu.noise) {
        const NoiseModule& noise = *pu.noise;
        pu.noise_scroll_zero = is_const_zero(noise.scroll_speed);
        pu.noise_oct = std::clamp(noise.octaves, 1, 4);
        pu.noise_norm = fbm_norm(noise, pu.noise_oct);
        pu.noise_str_const = noise.strength.mode == kConstant;
        pu.noise_stry_const = !noise.separate_axes ? pu.noise_str_const : noise.strength_y.mode == kConstant;
        pu.noise_amt_const = noise.position_amount.mode == kConstant;
        pu.noise_str_val = pu.noise_str_const ? noise.strength.scalar : 0.0f;
        pu.noise_stry_val =
            pu.noise_stry_const ? (noise.separate_axes ? noise.strength_y.scalar : pu.noise_str_val) : 0.0f;
        pu.noise_amt_val = pu.noise_amt_const ? noise.position_amount.scalar : 0.0f;
        pu.noise_scale_const = pu.noise_str_const && pu.noise_stry_const && pu.noise_amt_const;
        pu.noise_active = !(pu.noise_amt_const && pu.noise_amt_val == 0.0f) &&
                          !(pu.noise_str_const && pu.noise_str_val == 0.0f &&
                            pu.noise_stry_const && pu.noise_stry_val == 0.0f);
    }

    if (pu.rot) {
        pu.rot_sep = pu.rot->separate_axes;
        pu.rot_const = pu.rot_sep
                           ? (is_effectively_const(pu.rot->x) && is_effectively_const(pu.rot->y) &&
                              is_effectively_const(pu.rot->z))
                           : is_effectively_const(pu.rot->z);
        pu.rot_two_const = pu.rot_sep
                               ? (!pu.rot->x.varies() && !pu.rot->y.varies() && !pu.rot->z.varies())
                               : !pu.rot->z.varies();
        if (pu.rot_const) {
            pu.rot_const_vec = pu.rot_sep ? Vector3{const_value_of(pu.rot->x), const_value_of(pu.rot->y),
                                                    const_value_of(pu.rot->z)}
                                          : Vector3{0.0f, 0.0f, const_value_of(pu.rot->z)};
        } else if (pu.rot_two_const) {
            pu.rot_lo = pu.rot_sep ? Vector3{const_value_of(pu.rot->x), const_value_of(pu.rot->y),
                                             const_value_of(pu.rot->z)}
                                   : Vector3{0.0f, 0.0f, const_value_of(pu.rot->z)};
            pu.rot_span = {pu.rot_sep && pu.rot->x.mode == kTwoConstants ? (pu.rot->x.scalar - pu.rot->x.min_scalar) : 0.0f,
                           pu.rot_sep && pu.rot->y.mode == kTwoConstants ? (pu.rot->y.scalar - pu.rot->y.min_scalar) : 0.0f,
                           pu.rot->z.mode == kTwoConstants ? (pu.rot->z.scalar - pu.rot->z.min_scalar) : 0.0f};
            pu.rot_rx = pu.rot_sep && pu.rot->x.mode == kTwoConstants && pu.rot->x.scalar != pu.rot->x.min_scalar;
            pu.rot_ry = pu.rot_sep && pu.rot->y.mode == kTwoConstants && pu.rot->y.scalar != pu.rot->y.min_scalar;
            pu.rot_rz = pu.rot->z.mode == kTwoConstants && pu.rot->z.scalar != pu.rot->z.min_scalar;
        }
    }
    if (pu.rbs) {
        const RotationBySpeedModule& rbs = *pu.rbs;
        const bool varies = rbs.z.varies() || (rbs.separate_axes && (rbs.x.varies() || rbs.y.varies()));
        pu.rbs_span = varies ? rbs.range.y - rbs.range.x : 0.0f;
        pu.rbs_const = rbs.z.mode == kConstant &&
                       (!rbs.separate_axes || (rbs.x.mode == kConstant && rbs.y.mode == kConstant));
        if (pu.rbs_const) {
            pu.rbs_value = {rbs.separate_axes ? rbs.x.scalar : 0.0f,
                            rbs.separate_axes ? rbs.y.scalar : 0.0f, rbs.z.scalar};
        }
    }

    pu.flip_rotation = c.main.flip_rotation;
    pu.has_av = pu.vel_has_lin || pu.vel_has_orb || pu.vel_has_rad || (pu.noise != nullptr);
    pu.need_t = (pu.force && !pu.force_two_const) ||
                (pu.lim && (pu.lim->magnitude.varies() || pu.lim->drag.varies() ||
                            (pu.lim->separate_axes &&
                             (pu.lim->x.varies() || pu.lim->y.varies() || pu.lim->z.varies())))) ||
                (pu.rot && !pu.rot_two_const) ||
                (pu.vel_has_lin && (pu.vel->x.varies() || pu.vel->y.varies() || pu.vel->z.varies())) ||
                (pu.vel_has_off &&
                 (pu.vel->offset_x.varies() || pu.vel->offset_y.varies() || pu.vel->offset_z.varies())) ||
                (pu.vel_has_orb &&
                 (pu.vel->orbital_x.varies() || pu.vel->orbital_y.varies() || pu.vel->orbital_z.varies())) ||
                (pu.vel_has_rad && pu.vel->radial.varies()) ||
                (pu.vel_has_spd && pu.vel->speed_modifier.varies()) ||
                (pu.noise_active && (pu.noise->strength.varies() ||
                                     (pu.noise->separate_axes && pu.noise->strength_y.varies()) ||
                                     pu.noise->position_amount.varies())) ||
                (pu.col2d && (pu.col2d->bounce.varies() || pu.col2d->dampen.varies() ||
                              pu.col2d->lifetime_loss.varies()));
    pu.fast_ballistic = !pu.gravity_random && !pu.gravity_varies &&
                        (!pu.force || (!pu.force->randomize_per_frame && (pu.force_const || pu.force_two_const))) &&
                        (!pu.vel || (!pu.vel_has_orb && !pu.vel_has_rad &&
                                     (!pu.vel_has_lin || pu.vel_lin_const) &&
                                     (!pu.vel_has_spd || pu.vel_spd_const))) &&
                        !pu.lim && !pu.noise_active &&
                        (!pu.rot || pu.rot_const || pu.rot_two_const) &&
                        // Keep randomized force on its general path (different rounding in the X-only shortcut).
                        (!pu.rbs || !pu.force || pu.force_const) &&
                        pu.n_birth == 0 && pu.n_death == 0 &&
                        !pu.col2d && !pu.trig;
}

void update_particles_prepared(ParticleSystem* ps, const Frame& f, PreparedUpdate& pu) {
    std::vector<Particle>& v = ps->particles;
    if (v.empty()) return;
    ++ps->geometry_version;
    const uint32_t step_mix = mix32(++ps->step_counter + 0x9e3779b9u);
    const float dt = pu.dt;

    if (pu.fast_ballistic) {
        const bool grav_on = pu.gravity_on_const;
        const Vector3 grav_step = pu.gravity_fixed_step_const;
        const bool force_const_on = pu.force != nullptr && pu.force_const;
        const bool force_rand_on = pu.force != nullptr && !pu.force_const && pu.force_two_const;
        const Vector3 force_step = pu.force_const_step;
        const bool force_id = pu.force_to_sim_id;
        const Mat3 force_m = pu.force_to_sim;
        const Vector3 f_lo = pu.force_lo, f_span = pu.force_span;
        const bool f_rx = pu.force_rx, f_ry = pu.force_ry, f_rz = pu.force_rz;
        const bool f_hx = pu.force_has_x, f_hy = pu.force_has_y, f_hz = pu.force_has_z;
        const bool f_only_x = force_rand_on && f_hx && !f_hy && !f_hz;
        const bool has_av = pu.has_av;
        const Vector3 const_av = pu.vel_const_av;
        const float step_scale = pu.const_step_scale;
        const bool rot_const_on = pu.rot != nullptr && pu.rot_const;
        const bool rot_rand_on = pu.rot != nullptr && !pu.rot_const && pu.rot_two_const;
        const bool rot_sep = pu.rot_sep;
        const Vector3 rot_val = pu.rot_const_vec;
        const Vector3 r_lo = pu.rot_lo, r_span = pu.rot_span;
        const bool r_rx = pu.rot_rx, r_ry = pu.rot_ry, r_rz = pu.rot_rz;
        const float flip_rot = pu.flip_rotation;
        const bool flip_on = flip_rot > 0.0f;
        const Vector3 f_lo_dt = f_lo * dt;
        const Vector3 f_span_dt = f_span * dt;
        const Vector3 force_m_c0_dt = force_m.c0 * dt;
        const bool clear_av = !has_av && ps->has_nonzero_av;
        // Common 2D ballistic snow/weather/sparks path: single-axis kTwoConstants force (X only),
        // optional 2D Z rotation over lifetime, no animated velocity, no flip_rotation.
        if (f_only_x && !has_av && !flip_on && !rot_sep && !rot_const_on) {
            const float r_lo_z = r_lo.z;
            const float r_span_z = r_span.z;
            const bool r_z_on = rot_rand_on;
            const bool r_z_rand = r_rz;
            for (size_t i = 0; i < v.size();) {
                if (i + 4 < v.size()) __builtin_prefetch(&v[i + 4], 1, 0);
                Particle& p = v[i];
                p.fresh = false;
                p.lifetime -= dt;
                if (!(p.lifetime > 0)) {
                    p = v.back();
                    v.pop_back();
                    continue;
                }
                if (grav_on) p.velocity = p.velocity + grav_step;
                const uint32_t s = p.seed;
                if (force_id) {
                    p.velocity.x += f_rx ? (f_lo_dt.x + f_span_dt.x * rand01(s, kSaltForceX)) : f_lo_dt.x;
                } else {
                    const float fx = f_rx ? (f_lo.x + f_span.x * rand01(s, kSaltForceX)) : f_lo.x;
                    p.velocity = p.velocity + force_m_c0_dt * fx;
                }
                if (clear_av) p.animated_velocity = {0, 0, 0};
                p.position = p.position + p.velocity * step_scale;
                if (r_z_on) {
                    p.angular_velocity = {0.0f, 0.0f, r_z_rand ? (r_lo_z + r_span_z * rand01(s, kSaltRot)) : r_lo_z};
                }
                if (p.angular_velocity.x != 0.0f || p.angular_velocity.y != 0.0f || p.angular_velocity.z != 0.0f) {
                    p.rotation.x += p.angular_velocity.x * dt;
                    p.rotation.y += p.angular_velocity.y * dt;
                    p.rotation.z += p.angular_velocity.z * dt;
                }
                i++;
            }
            if (clear_av) ps->has_nonzero_av = false;
            if (!pu.defer_globals && v.empty()) set_listed_nonempty(ps, false);
            return;
        }
        for (size_t i = 0; i < v.size();) {
            if (i + 4 < v.size()) __builtin_prefetch(&v[i + 4], 1, 0);
            Particle& p = v[i];
            p.fresh = false;
            p.lifetime -= dt;
            if (!(p.lifetime > 0)) {
                p = v.back();
                v.pop_back();
                continue;
            }
            if (grav_on) p.velocity = p.velocity + grav_step;
            if (force_const_on) {
                p.velocity = p.velocity + force_step;
            } else if (force_rand_on) {
                const uint32_t s = p.seed;
                if (f_only_x) {
                    if (force_id) {
                        p.velocity.x += f_rx ? (f_lo_dt.x + f_span_dt.x * rand01(s, kSaltForceX)) : f_lo_dt.x;
                    } else {
                        const float fx = f_rx ? (f_lo.x + f_span.x * rand01(s, kSaltForceX)) : f_lo.x;
                        p.velocity = p.velocity + force_m_c0_dt * fx;
                    }
                } else {
                    const float fx = f_rx ? (f_lo.x + f_span.x * rand01(s, kSaltForceX)) : f_lo.x;
                    const float fy = f_ry ? (f_lo.y + f_span.y * rand01(s, kSaltForceY)) : f_lo.y;
                    const float fz = f_rz ? (f_lo.z + f_span.z * rand01(s, kSaltForceZ)) : f_lo.z;
                    const Vector3 fv{fx, fy, fz};
                    p.velocity = p.velocity + (force_id ? fv : force_m * fv) * dt;
                }
            }
            if (has_av) {
                p.animated_velocity = const_av;
                p.position = p.position + (p.velocity + const_av) * step_scale;
            } else {
                if (clear_av) p.animated_velocity = {0, 0, 0};
                p.position = p.position + p.velocity * step_scale;
            }
            if (rot_const_on) {
                p.angular_velocity = rot_val;
            } else if (rot_rand_on) {
                const uint32_t s = p.seed;
                if (rot_sep) {
                    p.angular_velocity.x = r_rx ? (r_lo.x + r_span.x * rand01(s, kSaltRotX)) : r_lo.x;
                    p.angular_velocity.y = r_ry ? (r_lo.y + r_span.y * rand01(s, kSaltRotY)) : r_lo.y;
                } else {
                    p.angular_velocity.x = 0.0f;
                    p.angular_velocity.y = 0.0f;
                }
                p.angular_velocity.z = r_rz ? (r_lo.z + r_span.z * rand01(s, kSaltRot)) : r_lo.z;
            }
            const Vector3 angular = pu.rbs ? pu.with_speed_rotation(p) : p.angular_velocity;
            if (angular.x != 0.0f || angular.y != 0.0f || angular.z != 0.0f) {
                const float dir = (flip_on && flipped(p, flip_rot)) ? -dt : dt;
                p.rotation = p.rotation + angular * dir;
            }
            i++;
        }
        if (has_av) ps->has_nonzero_av = !v.empty();
        else if (clear_av) ps->has_nonzero_av = false;
        if (!pu.defer_globals && v.empty()) set_listed_nonempty(ps, false);
        return;
    }

    const SystemConfig& c = *pu.cfg;
    const float tsys = (pu.gravity_varies || (pu.noise_active && !pu.noise_scroll_zero))
                           ? std::clamp(ps->time / pu.dur, 0.0f, 1.0f)
                           : 0.0f;
    const MinMaxCurve& gm = c.main.gravity_modifier;
    bool gravity_on = pu.gravity_on_const;
    Vector3 gravity_fixed_step = pu.gravity_fixed_step_const;
    if (pu.gravity_varies) {
        const float gravity_fixed = pu.gravity_random ? 0.0f : gm.eval(tsys, 0);
        gravity_on = pu.gravity_random || gravity_fixed != 0.0f;
        gravity_fixed_step = (!pu.gravity_random && gravity_on) ? (pu.gravity_unit * (gravity_fixed * dt))
                                                                : Vector3{0, 0, 0};
    }
    const float noise_scroll =
        (pu.noise_active && !pu.noise_scroll_zero) ? pu.noise->scroll_speed.eval(tsys, 0.5f) * ps->total_time : 0.0f;

    const bool has_av = pu.has_av;
    const bool clear_av = !has_av && ps->has_nonzero_av;
    const bool need_t = pu.need_t;
    const float flip_rotation = pu.flip_rotation;
    const int n_birth = pu.n_birth;
    const int n_death = pu.n_death;

    // 2D World Collision and 2D Trigger per-step setup (zero cost when both are disabled).
    if (pu.col2d || (pu.trig && !pu.trig->collider_ids.empty())) physics2d::prepare_query();
    const CollisionModule* col2d = (pu.col2d && physics2d::has_world()) ? pu.col2d : nullptr;
    physics2d::ContactFilter col_filter;
    bool col_allow_dyn = true;
    bool col_interior = false;
    float col_rad_scale = 1.0f;
    if (col2d) {
        col_filter.use_triggers = false;
        col_filter.use_layer_mask = true;
        col_filter.layer_mask = int32_t(col2d->collides_with);
        col_allow_dyn = col2d->enable_dynamic_colliders;
        col_interior = col2d->interior_collisions;
        col_rad_scale = std::max(0.0f, col2d->radius_scale);
    }

    struct ResolvedTriggerCol {
        physics2d::Collider2D* col = nullptr;
        int32_t id = 0;
        Vector2 lo{0, 0}, hi{0, 0};
    };
    const TriggerModule* trig = pu.trig;
    std::vector<ResolvedTriggerCol> trig_cols;
    float trig_rad_scale = 1.0f;
    if (trig) {
        trig_rad_scale = std::max(0.0f, trig->radius_scale);
        if (!trig->collider_ids.empty() && physics2d::has_world()) {
            trig_cols.reserve(trig->collider_ids.size());
            for (int32_t cid : trig->collider_ids) {
                if (!cid) continue;
                auto* col = fast_object_cast<physics2d::Collider2D>(find_object(cid));
                if (!col || col->is_destroyed() || col->doomed || !col->enabled || !col->game_object ||
                    !player::active_in_hierarchy(col->game_object))
                    continue;
                Vector2 lo, hi;
                if (physics2d::collider_bounds(col, lo, hi)) trig_cols.push_back({col, col->instance_id, lo, hi});
            }
        }
        if (trig_cols.empty() && trig->outside == 0 && trig->exit == 0) {
            for (Particle& p : v) p.trigger_inside = false;
            trig = nullptr;
        }
    }

    const bool has_size_mod =
        (col2d || trig) && ((c.size && c.size.raw()->enabled) || (c.size_by_speed && c.size_by_speed.raw()->enabled));
    const float max_scale_xy = (col2d || trig) ? std::max(std::fabs(f.scale.x), std::fabs(f.scale.y)) : 1.0f;

    auto swap_remove_at = [&](size_t idx) {
        if (ps->physics_state && ps->physics_state->trigger_callback_pending) {
            ps->physics_state->on_particle_swap_remove(uint32_t(idx), uint32_t(v.size() - 1));
        }
        v[idx] = v.back();
        v.pop_back();
    };

    for (size_t i = 0; i < v.size();) {
        Particle& p = v[i];
        const float life_before = p.lifetime;
        const float age_before = (n_birth && !p.fresh) ? (p.start_lifetime - life_before) : 0.0f;
        p.fresh = false;
        p.lifetime -= dt;
        if (!(p.lifetime > 0)) {
            if (n_death) start_death_subs(pu.death, n_death, p, f.to_world(p.position));
            swap_remove_at(i);
            continue;
        }
        const Vector3 pos_before = p.position;
        const float t = need_t ? std::clamp(1.0f - life_before / p.start_lifetime, 0.0f, 1.0f) : 0.0f;
        const uint32_t s = p.seed;
        if (gravity_on) {
            if (pu.gravity_random) {
                const float g = gm.eval(tsys, rand01(s, kSaltGravity));
                p.velocity = p.velocity + pu.gravity_unit * (g * dt);
            } else {
                p.velocity = p.velocity + gravity_fixed_step;
            }
        }
        if (pu.force) {
            if (pu.force_const) {
                p.velocity = p.velocity + pu.force_const_step;
            } else {
                const ForceModule& force = *pu.force;
                const uint32_t fseed = force.randomize_per_frame ? (s ^ step_mix) : s;
                auto rforce = [&](const MinMaxCurve& cv, uint32_t salt) {
                    return cv.needs_random() ? rand01(fseed, salt) : 0.0f;
                };
                const Vector3 fv{force.x.eval(t, rforce(force.x, kSaltForceX)),
                                 force.y.eval(t, rforce(force.y, kSaltForceY)),
                                 force.z.eval(t, rforce(force.z, kSaltForceZ))};
                p.velocity = p.velocity + (pu.force_to_sim_id ? fv : pu.force_to_sim * fv) * dt;
            }
        }
        Vector3 av{0, 0, 0};
        float speed_mod = pu.vel_const_spd;
        if (pu.vel) {
            const VelocityModule& vel = *pu.vel;
            if (pu.vel_has_lin) {
                if (pu.vel_lin_const) {
                    av = pu.vel_const_av;
                } else {
                    const Vector3 lin{vel.x.eval(t, vel.x.needs_random() ? rand01(s, kSaltVelX) : 0.0f),
                                      vel.y.eval(t, vel.y.needs_random() ? rand01(s, kSaltVelY) : 0.0f),
                                      vel.z.eval(t, vel.z.needs_random() ? rand01(s, kSaltVelZ) : 0.0f)};
                    av = pu.vel_to_sim_id ? lin : pu.vel_to_sim * lin;
                }
            }
            if (pu.vel_has_orb || pu.vel_has_rad) {
                Vector3 ctr = pu.center;
                if (pu.vel_has_off && !pu.vel_off_const) {
                    ctr = ctr + Vector3{vel.offset_x.eval(t, 0.5f), vel.offset_y.eval(t, 0.5f),
                                        vel.offset_z.eval(t, 0.5f)};
                }
                Vector3 rel_cur = p.position - ctr;
                if (pu.vel_has_orb) {
                    Vector3 rel = rel_cur;
                    Vector3 orb_delta{0, 0, 0};
                    auto apply_orb_axis = [](float& a0, float& a1, float& d0, float& d1, float cm1, float sa) {
                        const float dx0 = a0 * cm1 - a1 * sa;
                        const float dx1 = a0 * sa + a1 * cm1;
                        a0 += dx0;
                        a1 += dx1;
                        d0 += dx0;
                        d1 += dx1;
                    };
                    if (pu.vel_orb_const) {
                        if (pu.vel_orb_x != 0)
                            apply_orb_axis(rel.y, rel.z, orb_delta.y, orb_delta.z, pu.vel_orb_cm1_x, pu.vel_orb_sx);
                        if (pu.vel_orb_y != 0)
                            apply_orb_axis(rel.z, rel.x, orb_delta.z, orb_delta.x, pu.vel_orb_cm1_y, pu.vel_orb_sy);
                        if (pu.vel_orb_z != 0)
                            apply_orb_axis(rel.x, rel.y, orb_delta.x, orb_delta.y, pu.vel_orb_cm1_z, pu.vel_orb_sz);
                    } else {
                        const float ox =
                            vel.orbital_x.eval(t, vel.orbital_x.needs_random() ? rand01(s, kSaltOrbX) : 0.0f);
                        const float oy =
                            vel.orbital_y.eval(t, vel.orbital_y.needs_random() ? rand01(s, kSaltOrbY) : 0.0f);
                        const float oz =
                            vel.orbital_z.eval(t, vel.orbital_z.needs_random() ? rand01(s, kSaltOrbZ) : 0.0f);
                        auto turn = [&](float omega, float& a0, float& a1, float& d0, float& d1) {
                            if (omega == 0.0f) return;
                            const float th = omega * dt;
                            const float sh = detmath::sin(0.5f * th);
                            apply_orb_axis(a0, a1, d0, d1, -2.0f * sh * sh, detmath::sin(th));
                        };
                        turn(ox, rel.y, rel.z, orb_delta.y, orb_delta.z);
                        turn(oy, rel.z, rel.x, orb_delta.z, orb_delta.x);
                        turn(oz, rel.x, rel.y, orb_delta.x, orb_delta.y);
                    }
                    // Express orbital displacement as animatedVelocity without cos(th) - 1 cancellation.
                    av = av + orb_delta * (1.0f / dt);
                    rel_cur = rel;
                }
                if (pu.vel_has_rad) {
                    const float radial =
                        pu.vel_rad_const ? pu.vel_rad_val
                                         : vel.radial.eval(t, vel.radial.needs_random() ? rand01(s, kSaltRadial) : 0.0f);
                    if (radial != 0) {
                        const float len = length(rel_cur);
                        if (len > 1e-6f) av = av + rel_cur * (radial / len);
                    }
                }
            }
            if (pu.vel_has_spd && !pu.vel_spd_const) {
                speed_mod = vel.speed_modifier.eval(
                    t, vel.speed_modifier.needs_random() ? rand01(s, kSaltSpeedMod) : 0.0f);
            }
        }
        if (pu.lim) {
            const LimitVelocityModule& lim = *pu.lim;
            bool clamped = false;
            float speed = 0.0f;
            if (lim.separate_axes) {
                Vector3 vm = pu.lim_sep_id ? p.velocity : (pu.lim_sim_to_mod * p.velocity);
                const float lx = lim.x.eval(t, lim.x.needs_random() ? rand01(s, kSaltLimitX) : 0.0f);
                const float ly = lim.y.eval(t, lim.y.needs_random() ? rand01(s, kSaltLimitY) : 0.0f);
                const float lz = lim.z.eval(t, lim.z.needs_random() ? rand01(s, kSaltLimitZ) : 0.0f);
                float axes[3] = {vm.x, vm.y, vm.z};
                const float lims[3] = {lx, ly, lz};
                for (int axis = 0; axis < 3; ++axis) {
                    const float ac = std::fabs(axes[axis]);
                    const float lim_v = std::max(0.0f, lims[axis]);
                    if (ac > lim_v && ac > 0.0f) {
                        const float target = ac - (ac - lim_v) * pu.limit_dampen;
                        axes[axis] = axes[axis] < 0.0f ? -target : target;
                        clamped = true;
                    }
                }
                if (clamped) {
                    vm = {axes[0], axes[1], axes[2]};
                    p.velocity = pu.lim_sep_id ? vm : (pu.lim_mod_to_sim * vm);
                }
            } else {
                speed = length(p.velocity);
                const float limit =
                    pu.lim_mag_const ? pu.lim_mag_val
                                     : lim.magnitude.eval(t, lim.magnitude.needs_random() ? rand01(s, kSaltLimit) : 0.0f);
                if (speed > limit && speed > 0) {
                    const float target = speed - (speed - limit) * pu.limit_dampen;
                    p.velocity = p.velocity * (target / speed);
                    clamped = true;
                }
            }
            const float drag =
                pu.lim_drag_const ? pu.lim_drag_val
                                  : lim.drag.eval(t, lim.drag.needs_random() ? rand01(s, kSaltDrag) : 0.0f);
            if (drag > 0.0f) {
                const float sp = (clamped || lim.separate_axes) ? length(p.velocity) : speed;
                if (sp > 0.0f) {
                    float drag_accel = drag;
                    if (lim.multiply_drag_by_size) {
                        const float r = 0.5f * std::max(p.start_size.x, p.start_size.y);
                        drag_accel *= kPi * r * r;
                    }
                    if (lim.multiply_drag_by_velocity) drag_accel *= sp * sp;
                    const float new_sp = std::max(0.0f, sp - drag_accel * dt);
                    p.velocity = p.velocity * (new_sp / sp);
                }
            }
        }
        if (pu.noise_active) {
            const NoiseModule& noise = *pu.noise;
            if (pu.noise_scale_const) {
                const float fq = noise.frequency;
                const float nx = p.position.x * fq + noise_scroll, ny = p.position.y * fq;
                if (pu.noise_oct == 1) {
                    if (pu.noise_str_val != 0.0f)
                        av.x += value_noise(nx, ny, 17u) * pu.noise_str_val * pu.noise_amt_val;
                    if (pu.noise_stry_val != 0.0f)
                        av.y += value_noise(nx + 31.4f, ny + 47.2f, 29u) * pu.noise_stry_val * pu.noise_amt_val;
                } else {
                    if (pu.noise_str_val != 0.0f)
                        av.x += fbm_precomputed(noise, pu.noise_oct, pu.noise_norm, nx, ny, 17u) * pu.noise_str_val *
                                pu.noise_amt_val;
                    if (pu.noise_stry_val != 0.0f)
                        av.y += fbm_precomputed(noise, pu.noise_oct, pu.noise_norm, nx + 31.4f, ny + 47.2f, 29u) *
                                pu.noise_stry_val * pu.noise_amt_val;
                }
            } else {
                const float strength =
                    pu.noise_str_const
                        ? pu.noise_str_val
                        : noise.strength.eval(t, noise.strength.needs_random() ? rand01(s, kSaltNoiseStrength) : 0.0f);
                const float sy =
                    pu.noise_stry_const
                        ? pu.noise_stry_val
                        : (noise.separate_axes
                               ? noise.strength_y.eval(
                                     t, noise.strength_y.needs_random() ? rand01(s, kSaltNoiseStrength) : 0.0f)
                               : strength);
                const float amount = pu.noise_amt_const ? pu.noise_amt_val : noise.position_amount.eval(t, 0.5f);
                if (amount != 0.0f && (strength != 0.0f || sy != 0.0f)) {
                    const float fq = noise.frequency;
                    const float nx = p.position.x * fq + noise_scroll, ny = p.position.y * fq;
                    if (strength != 0.0f)
                        av.x += fbm_precomputed(noise, pu.noise_oct, pu.noise_norm, nx, ny, 17u) * strength * amount;
                    if (sy != 0.0f)
                        av.y += fbm_precomputed(noise, pu.noise_oct, pu.noise_norm, nx + 31.4f, ny + 47.2f, 29u) * sy *
                                amount;
                }
            }
        }
        const float step_scale = (pu.vel_has_spd && !pu.vel_spd_const) ? (speed_mod * dt) : pu.const_step_scale;
        if (has_av) {
            p.animated_velocity = av;
            p.position = p.position + (p.velocity + av) * step_scale;
        } else {
            if (clear_av) p.animated_velocity = {0, 0, 0};
            p.position = p.position + p.velocity * step_scale;
        }
        if (pu.rot) {
            if (pu.rot_const) {
                p.angular_velocity = pu.rot_const_vec;
            } else {
                if (pu.rot_sep) {
                    p.angular_velocity.x = pu.rot->x.eval(t, pu.rot->x.needs_random() ? rand01(s, kSaltRotX) : 0.0f);
                    p.angular_velocity.y = pu.rot->y.eval(t, pu.rot->y.needs_random() ? rand01(s, kSaltRotY) : 0.0f);
                } else {
                    p.angular_velocity.x = 0.0f;
                    p.angular_velocity.y = 0.0f;
                }
                p.angular_velocity.z = pu.rot->z.eval(t, pu.rot->z.needs_random() ? rand01(s, kSaltRot) : 0.0f);
            }
        }
        const Vector3 angular = pu.rbs ? pu.with_speed_rotation(p) : p.angular_velocity;
        if (angular.x != 0.0f || angular.y != 0.0f || angular.z != 0.0f) {
            const float dir = flipped(p, flip_rotation) ? -dt : dt;
            p.rotation = p.rotation + angular * dir;
        }
        float world_size = 0.0f;
        if (col2d || trig) {
            const float base_size = has_size_mod ? current_size(ps, p) : p.start_size.x;
            world_size = std::max(0.0f, base_size * max_scale_xy);
        }
        if (col2d) {
            Vector3 w_from;
            if (f.is_local_space && f.emitter_moved) {
                if (f.space_rot_is_identity) {
                    w_from = f.space_scale_is_one ? (f.prev_emitter_pos + pos_before)
                                                  : (f.prev_emitter_pos + mul(f.space_scale, pos_before));
                } else {
                    w_from = f.prev_emitter_pos +
                             f.space_rot * (f.space_scale_is_one ? pos_before : mul(f.space_scale, pos_before));
                }
            } else {
                w_from = f.to_world(pos_before);
            }
            const Vector3 w_to = f.to_world(p.position);
            const Vector2 p0{w_from.x, w_from.y};
            const Vector2 p1{w_to.x, w_to.y};
            const Vector2 disp{p1.x - p0.x, p1.y - p0.y};
            const float move_dist = detmath::hypot(disp.x, disp.y);
            const float radius = 0.5f * world_size * col_rad_scale;

            const Vector3 w_bv = f.vector_to_world(p.velocity);
            const Vector3 w_vel = has_av ? f.vector_to_world(p.velocity + p.animated_velocity) : w_bv;
            const Vector3 w_vel_sweep =
                (f.is_local_space && f.emitter_moved && dt > 1e-6f)
                    ? (w_vel + (f.emitter_pos - f.prev_emitter_pos) * (1.0f / dt))
                    : w_vel;

            physics2d::Hit hit{};
            Vector2 hit_normal{0.0f, 1.0f};
            bool has_hit = false;
            auto accept_hit = [&](const physics2d::Hit& h) -> bool {
                if (!h.collider) return false;
                if (!col_allow_dyn) {
                    if (const physics2d::Rigidbody2D* rb = physics2d::rigidbody_of(h.collider);
                        rb && rb->body_type != 2)
                        return false;
                }
                Vector2 n2 = h.normal;
                const float nlen = detmath::hypot(n2.x, n2.y);
                if (nlen > 1e-5f) {
                    n2 = {n2.x / nlen, n2.y / nlen};
                } else if (move_dist > 1e-6f) {
                    n2 = {-disp.x / move_dist, -disp.y / move_dist};
                } else {
                    n2 = {0.0f, 1.0f};
                }
                if (h.fraction == 0.0f && !col_interior) {
                    if (physics2d::collider_overlap_point(h.collider, p0)) return false;
                    const float vn_total = w_vel_sweep.x * n2.x + w_vel_sweep.y * n2.y;
                    if (vn_total >= 0.0f) return false;
                }
                hit_normal = n2;
                return true;
            };
            if (radius > 1e-4f) {
                const Vector2 dir = move_dist > 1e-6f ? Vector2{disp.x / move_dist, disp.y / move_dist}
                                                      : Vector2{0.0f, 0.0f};
                physics2d::SmallBuf<physics2d::Hit, 32> hits;
                physics2d::shape_cast(0, p0, {radius, radius}, 0.0f, 0, dir, move_dist, col_filter, hits, 1);
                for (const physics2d::Hit& h : hits) {
                    if (accept_hit(h)) {
                        hit = h;
                        has_hit = true;
                        break;
                    }
                }
            } else if (move_dist > 1e-6f) {
                const Vector2 dir{disp.x / move_dist, disp.y / move_dist};
                if (col_allow_dyn && col_interior) {
                    if (physics2d::raycast_first(p0, dir, move_dist, col_filter, hit, 1) && accept_hit(hit))
                        has_hit = true;
                } else {
                    physics2d::SmallBuf<physics2d::Hit, 32> hits;
                    physics2d::raycast(p0, dir, move_dist, col_filter, hits, 1);
                    for (const physics2d::Hit& h : hits) {
                        if (accept_hit(h)) {
                            hit = h;
                            has_hit = true;
                            break;
                        }
                    }
                }
            }
            if (has_hit) {
                const Vector2 n2 = hit_normal;
                const Vector3 wn{n2.x, n2.y, 0.0f};
                const float bounce = std::clamp(
                    col2d->bounce.eval(t, col2d->bounce.needs_random() ? rand01(s, kSaltColBounce) : 0.0f),
                    0.0f, 2.0f);
                const float dampen = std::clamp(
                    col2d->dampen.eval(t, col2d->dampen.needs_random() ? rand01(s, kSaltColDampen) : 0.0f),
                    0.0f, 1.0f);
                const float life_loss = std::clamp(
                    col2d->lifetime_loss.eval(
                        t, col2d->lifetime_loss.needs_random() ? rand01(s, kSaltColLifeLoss) : 0.0f),
                    0.0f, 1.0f);

                const float vn = w_bv.x * wn.x + w_bv.y * wn.y;
                Vector3 w_bv_after;
                if (vn < 0.0f) {
                    const Vector3 v_norm = wn * vn;
                    const Vector3 v_tan = w_bv - v_norm;
                    w_bv_after = (v_tan - v_norm * bounce) * (1.0f - dampen);
                } else {
                    w_bv_after = w_bv * (1.0f - dampen);
                }
                p.velocity = f.space_is_identity ? w_bv_after : (f.world_to_sim * w_bv_after);

                const Vector3 w_pos_after{hit.centroid.x + n2.x * 1e-3f, hit.centroid.y + n2.y * 1e-3f, w_to.z};
                p.position = world_to_sim_point(f, w_pos_after);

                if (life_loss > 0.0f) p.lifetime -= p.start_lifetime * life_loss;
                const float post_speed = length(w_bv_after);
                if (post_speed < col2d->min_kill_speed || post_speed > col2d->max_kill_speed) p.lifetime = 0.0f;

                if (pu.record_callbacks) {
                    ParticlePhysicsState& st = ps->ensure_physics_state();
                    constexpr size_t kMaxCollisionEventsPerFrame = 4096;
                    const int32_t col_go_id =
                        hit.collider->game_object ? hit.collider->game_object->instance_id : 0;
                    const physics2d::Rigidbody2D* hit_rb = physics2d::rigidbody_of(hit.collider);
                    const int32_t target_go_id =
                        (hit_rb && hit_rb->game_object) ? hit_rb->game_object->instance_id : col_go_id;
                    if (st.collision_events.size() < kMaxCollisionEventsPerFrame) {
                        ParticleCollisionEvent ev;
                        ev.intersection = {hit.point.x, hit.point.y, w_to.z};
                        ev.normal = wn;
                        ev.velocity = w_vel;
                        ev.collider_instance_id = hit.collider->instance_id;
                        ev.collider_go_id = col_go_id;
                        ev.target_go_id = target_go_id;
                        st.collision_events.push_back(ev);
                    }
                    if (col2d->send_collision_messages && target_go_id) {
                        auto& ng = st.collision_notify_gos;
                        if (std::find(ng.begin(), ng.end(), target_go_id) == ng.end()) ng.push_back(target_go_id);
                    }
                }

                if (!(p.lifetime > 0.0f)) {
                    if (n_death) start_death_subs(pu.death, n_death, p, w_pos_after);
                    swap_remove_at(i);
                    continue;
                }
            }
        }
        if (trig) {
            const Vector3 w_now = f.to_world(p.position);
            const Vector2 p2{w_now.x, w_now.y};
            const float tr = 0.5f * world_size * trig_rad_scale;
            const float tr_sq = tr * tr;
            const float pad = tr + 0.02f;
            bool now_inside = false;
            int32_t hit_col_id = 0;
            for (const ResolvedTriggerCol& tc : trig_cols) {
                if (p2.x + pad < tc.lo.x || p2.x - pad > tc.hi.x ||
                    p2.y + pad < tc.lo.y || p2.y - pad > tc.hi.y)
                    continue;
                if (tr <= 1e-4f) {
                    if (physics2d::collider_overlap_point(tc.col, p2)) {
                        now_inside = true;
                        hit_col_id = tc.id;
                        break;
                    }
                } else {
                    const Vector2 cp = physics2d::closest_point(tc.col, p2);
                    const float dx = p2.x - cp.x, dy = p2.y - cp.y;
                    if (dx * dx + dy * dy <= tr_sq) {
                        now_inside = true;
                        hit_col_id = tc.id;
                        break;
                    }
                }
            }
            const bool was_inside = p.trigger_inside;
            p.trigger_inside = now_inside;
            bool killed = false;
            auto apply_trigger_action = [&](int32_t event_type, int32_t action) {
                if (action == 1) {  // Kill
                    killed = true;
                } else if (action == 2 && pu.record_callbacks) {  // Callback
                    ParticlePhysicsState& st = ps->ensure_physics_state();
                    auto& list = st.trigger_events[event_type];
                    bool dup = false;
                    if (pu.substep_index > 0) {
                        for (TriggerParticleEntry& existing : list) {
                            if (existing.live_index == uint32_t(i)) {
                                existing.particle = p;
                                existing.collider_id = hit_col_id;
                                dup = true;
                                break;
                            }
                        }
                    }
                    if (!dup) list.push_back({p, uint32_t(i), hit_col_id});
                    st.trigger_callback_pending = true;
                }
            };
            if (now_inside) {
                if (!was_inside) apply_trigger_action(2, trig->enter);
                if (!killed) apply_trigger_action(0, trig->inside);
            } else {
                if (was_inside) apply_trigger_action(3, trig->exit);
                if (!killed) apply_trigger_action(1, trig->outside);
            }
            if (killed) {
                if (n_death) start_death_subs(pu.death, n_death, p, w_now);
                swap_remove_at(i);
                continue;
            }
        }
        if (n_birth) {
            // Birth sub-emitters follow the particle: their schedule over its age, along its path this step.
            const Vector3 from = f.to_world(pos_before), to = f.to_world(p.position);
            const float age_now = p.start_lifetime - p.lifetime;
            for (int k = 0; k < n_birth; k++) {
                if (!chosen(*pu.birth[k].entry, s, int(pu.birth[k].slot))) continue;
                run_schedule(pu.birth[k].sys, pu.birth[k].frame, pu.birth[k].spawn, age_before, age_now,
                             source_of(p, from, to, dt, *pu.birth[k].entry, pu.birth[k].slot));
            }
        }
        i++;
    }
    if (has_av) ps->has_nonzero_av = !v.empty();
    else if (clear_av) ps->has_nonzero_av = false;
    if (!pu.defer_globals && v.empty() && ps->particles.empty()) set_listed_nonempty(ps, false);
}

struct StopAction {
    int32_t ps_id;
    int32_t action;
    uint32_t generation;  // the system's Play generation when it stopped
};
std::vector<StopAction> g_stop_actions, g_stop_scratch;
std::vector<int32_t> g_physics_notify_systems;

void dispatch_particle_physics_callbacks(int32_t ps_id) {
    auto* ps = fast_object_cast<ParticleSystem>(find_object(ps_id));
    if (!ps || ps->is_destroyed() || !ps->physics_state) return;
    GameObject* ps_go = ps->game_object;
    if (!ps_go || ps_go->is_destroyed()) return;
    const int32_t ps_go_id = ps_go->instance_id;

    std::vector<int32_t> notify_gos = std::move(ps->physics_state->collision_notify_gos);
    ps->physics_state->collision_notify_gos.clear();
    const bool do_trigger = ps->physics_state->trigger_callback_pending;
    ps->physics_state->trigger_callback_pending = false;

    for (int32_t hit_go_id : notify_gos) {
        ps = fast_object_cast<ParticleSystem>(find_object(ps_id));
        if (!ps || ps->is_destroyed()) return;
        auto* cur_ps_go = fast_object_cast<GameObject>(find_object(ps_go_id));
        auto* hit_go = fast_object_cast<GameObject>(find_object(hit_go_id));
        if (cur_ps_go && !cur_ps_go->is_destroyed() && player::active_in_hierarchy(cur_ps_go) &&
            hit_go && !hit_go->is_destroyed() && player::has_physics_message(cur_ps_go, "OnParticleCollision")) {
            player::send_physics_message(cur_ps_go, "OnParticleCollision", managed::wrapper_of(hit_go));
        }
        if (hit_go_id != ps_go_id) {
            ps = fast_object_cast<ParticleSystem>(find_object(ps_id));
            if (!ps || ps->is_destroyed()) return;
            cur_ps_go = fast_object_cast<GameObject>(find_object(ps_go_id));
            hit_go = fast_object_cast<GameObject>(find_object(hit_go_id));
            if (cur_ps_go && !cur_ps_go->is_destroyed() &&
                hit_go && !hit_go->is_destroyed() && player::active_in_hierarchy(hit_go) &&
                player::has_physics_message(hit_go, "OnParticleCollision")) {
                player::send_physics_message(hit_go, "OnParticleCollision", managed::wrapper_of(cur_ps_go));
            }
        }
    }

    if (do_trigger) {
        ps = fast_object_cast<ParticleSystem>(find_object(ps_id));
        if (!ps || ps->is_destroyed()) return;
        auto* cur_ps_go = fast_object_cast<GameObject>(find_object(ps_go_id));
        if (cur_ps_go && !cur_ps_go->is_destroyed() && player::active_in_hierarchy(cur_ps_go) &&
            player::has_physics_message(cur_ps_go, "OnParticleTrigger")) {
            player::send_physics_message(cur_ps_go, "OnParticleTrigger", nullptr);
        }
    }
}

void run_particle_physics_callbacks() {
    if (g_physics_notify_systems.empty()) return;
    std::vector<int32_t> batch;
    batch.swap(g_physics_notify_systems);
    for (int32_t ps_id : batch) dispatch_particle_physics_callbacks(ps_id);
}

void queue_stop_action(ParticleSystem* ps) {
    if (ps->sub_emitter) return;
    const int32_t action = ps->cfg().main.stop_action;
    if (action != 0) g_stop_actions.push_back({ps->instance_id, action, ps->generation});
}

// The system finished: no particles and nothing more to emit.
void check_finished(ParticleSystem* ps, bool* out_queue_stop_action = nullptr) {
    if (!ps->playing || ps->emitting || ps->paused || !ps->particles.empty()) return;
    ps->playing = false;
    ps->cycle_started = false;
    if (out_queue_stop_action) {
        if (!ps->sub_emitter && ps->cfg().main.stop_action != 0) *out_queue_stop_action = true;
    } else {
        queue_stop_action(ps);
    }
}

void run_stop_actions() {
    if (g_stop_actions.empty()) return;
    g_stop_scratch.swap(g_stop_actions);  // actions may stop other systems: they queue for the next frame
    for (const StopAction& a : g_stop_scratch) {
        auto* ps = fast_object_cast<ParticleSystem>(find_object(a.ps_id));
        if (!ps || ps->is_destroyed() || !ps->game_object || ps->game_object->is_destroyed()) continue;
        // Played again (Stop then Play in one frame, a pooled effect reactivated) or alive again: not stopped.
        if (ps->generation != a.generation || ps->playing || !ps->particles.empty()) continue;
        GameObject* go = ps->game_object;
        switch (a.action) {
            case 1: player::set_active(go, false); break;
            case 2: player::destroy(go); break;
            case 3:
                if (player::active_in_hierarchy(go)) player::send_physics_message(go, "OnParticleSystemStopped", nullptr);
                break;
            default: break;
        }
    }
    g_stop_scratch.clear();
}

void restart_cycle(ParticleSystem* ps) {
    const SystemConfig& c = ps->cfg();
    ps->time = 0;
    ps->total_time = 0;
    ps->rate_accum = 0;
    ps->distance_accum = 0;
    ps->burst_cycles_done.assign(c.emission.bursts.size(), 0);
    ps->rng.seed(c.main.auto_random_seed ? next_auto_seed(ps) : c.main.random_seed);
    ps->rng_seeded = true;
    ps->cycle_started = true;
    ps->delay_left = std::max(0.0f, c.main.start_delay.eval(0, ps->rng.value()));
    ps->emitted_total = 0;
    ps->step_counter = 0;
    ps->generation++;
    // Do not snapshot the Transform here: pooled and instantiated objects are routinely activated
    // (Play On Awake) or Play()'d before the caller sets transform.position. The first simulation
    // step establishes the emitter's baseline position so initial placement is not treated as motion.
    ps->has_last_pos = false;
    ps->has_frame_last_pos = false;
}

void advance_clock_only(ParticleSystem* ps, float dt) {
    const MainModule& m = ps->cfg().main;
    float t = dt;
    if (ps->delay_left > 0) {
        const float use = std::min(ps->delay_left, t);
        ps->delay_left -= use;
        ps->total_time += use;
        t -= use;
        if (t <= 0) return;
    }
    const float dur = std::max(m.duration, 1e-4f);
    if (!m.looping) {
        const float rem = std::max(0.0f, dur - ps->time);
        const float add = std::min(t, rem);
        ps->total_time += add;
        ps->time = std::min(ps->time + t, dur);
    } else {
        ps->total_time += t;
        ps->time = std::fmod(ps->time + t, dur);
    }
}

// Advance the emitter's clock by dt and emit; wraps or ends the cycle.
void emit_step(ParticleSystem* ps, const Frame& f, PreparedSpawn& sp, float dt, float distance) {
    const SystemConfig& c = ps->cfg();
    float t = dt;
    if (ps->delay_left > 0) {
        const float use = std::min(ps->delay_left, t);
        ps->delay_left -= use;
        ps->total_time += use;
        t -= use;
        if (t <= 0) return;
    }
    const float dur = std::max(c.main.duration, 1e-4f);
    if (!c.main.looping && ps->time + t >= dur) {
        ps->total_time += std::max(0.0f, dur - ps->time);
    } else {
        ps->total_time += t;
    }
    float t0 = ps->time, t1 = ps->time + t;
    const float dist_per_sec = (distance > 0 && t > 0) ? distance / t : 0.0f;
    for (int guard = 0; guard < 64; guard++) {
        const float end = std::min(t1, dur);
        emit_range(ps, f, sp, t0, end, dist_per_sec * (end - t0), std::max(0.0f, t1 - end));
        if (t1 < dur) {
            ps->time = t1;
            return;
        }
        if (!c.main.looping) {
            ps->time = dur;
            ps->emitting = false;
            return;
        }
        t1 -= dur;
        t0 = 0;
        ps->time = t1;
        std::fill(ps->burst_cycles_done.begin(), ps->burst_cycles_done.end(), 0);
        if (t1 <= 0) return;
    }
}

// Systems on active GameObjects (the only ones update() looks at), and systems made since the last update that
// haven't been reconciled yet. Kept on activity changes; reused buffers, so update() doesn't allocate.
std::vector<ParticleSystem*> g_active, g_active_scratch;
std::vector<ParticleSystem*> g_nonempty;
std::vector<ParticleSystem*> g_pending, g_pending_scratch;
platform::Mutex g_pending_mutex;  // systems may be made by a loading thread
std::atomic<size_t> g_pending_unreconciled{0};
std::atomic<bool> g_pending_nonempty{false};

void set_listed_nonempty(ParticleSystem* ps, bool on) {
    if (!ps || on == (ps->nonempty_slot >= 0)) return;
    if (on) {
        ps->nonempty_slot = int32_t(g_nonempty.size());
        g_nonempty.push_back(ps);
        return;
    }
    const size_t i = size_t(ps->nonempty_slot);
    ParticleSystem* last = g_nonempty.back();
    g_nonempty[i] = last;
    last->nonempty_slot = int32_t(i);
    g_nonempty.pop_back();
    ps->nonempty_slot = -1;
}

void set_listed_active(ParticleSystem* ps, bool on) {
    if (on == (ps->active_slot >= 0)) return;
    if (on) {
        ps->active_slot = int32_t(g_active.size());
        g_active.push_back(ps);
        return;
    }
    const size_t i = size_t(ps->active_slot);
    ParticleSystem* last = g_active.back();
    g_active[i] = last;
    last->active_slot = int32_t(i);
    g_active.pop_back();
    ps->active_slot = -1;
}

void forget(ParticleSystem* ps) {
    set_listed_active(ps, false);
    set_listed_nonempty(ps, false);
    if (ps->pending) {
        std::lock_guard<platform::Mutex> lock(g_pending_mutex);
        g_pending.erase(std::remove(g_pending.begin(), g_pending.end(), ps), g_pending.end());
        ps->pending = false;
        if (ps->pending_unreconciled) {
            ps->pending_unreconciled = false;
            g_pending_unreconciled.fetch_sub(1, std::memory_order_release);
        }
        if (g_pending.empty()) g_pending_nonempty.store(false, std::memory_order_release);
    }
}

bool simulated(const ParticleSystem* ps) {
    return ps && !ps->is_destroyed() && !ps->persistent_asset && ps->game_object &&
           !ps->game_object->persistent_asset && !ps->game_object->is_destroyed();
}

void step_impl(ParticleSystem* ps, float dt, const Vector3* frame_velocity, const Vector3* step_pos,
               bool record_callbacks = true);

void prewarm(ParticleSystem* ps) {
    if (!simulated(ps)) return;
    const SystemConfig& c = ps->cfg();
    const MainModule& m = c.main;
    const float dur = std::max(m.duration, 1e-4f);
    const int steps = std::clamp(int(std::ceil(dur * 20)), 1, 200);
    const float d = dur / float(steps);
    ps->delay_left = 0;  // a prewarmed system ignores its start delay

    Frame f;
    if (!make_frame_at(ps, f, nullptr)) {
        ps->has_last_pos = false;
        ps->has_frame_last_pos = false;
        return;
    }
    f.step_dt = d;

    int start_step = 0;
    if (ps->has_last_pos) {
        step_impl(ps, d, nullptr, nullptr, false);
        start_step = 1;
    }

    if (start_step < steps) {
        // Stationary emitter across all remaining prewarm steps: frame, velocity, shape, and module invariants
        // are computed once outside the step loop instead of up to 200 times.
        f.prev_emitter_pos = f.emitter_pos;
        f.emitter_moved = false;
        ps->emitter_velocity = (m.emitter_velocity_mode == 2) ? m.custom_emitter_velocity : Vector3{0, 0, 0};
        ps->last_world_pos = f.emitter_pos;
        ps->has_last_pos = true;

        PreparedUpdate pu;
        bool update_prepared = false;
        PreparedSpawn sp;
        std::unique_ptr<SubTarget[]> birth_buf, death_buf;
        const bool has_subs = c.sub_emitters && c.sub_emitters.raw()->enabled;
        if (has_subs) {
            birth_buf = std::make_unique<SubTarget[]>(4);
            death_buf = std::make_unique<SubTarget[]>(4);
        }
        if (c.emission.enabled && !ps->sub_emitter && ps->burst_cycles_done.size() != c.emission.bursts.size())
            ps->burst_cycles_done.assign(c.emission.bursts.size(), 0);

        for (int i = start_step; i < steps; i++) {
            if (!ps->particles.empty()) {
                if (!update_prepared) {
                    prepare_update(ps, f, d, pu, birth_buf.get(), death_buf.get());
                    pu.record_callbacks = false;
                    update_prepared = true;
                }
                update_particles_prepared(ps, f, pu);
            }
            if (!ps->sub_instances.empty()) step_sub_instances(ps, f, sp, d);
            if (ps->playing && ps->emitting) emit_step(ps, f, sp, d, 0.0f);
            check_finished(ps);
        }
    }

    if (ps->physics_state) ps->physics_state->clear_frame();
    ps->has_last_pos = false;
    ps->has_frame_last_pos = false;
}

}  // namespace

// --- ParticleSystem -----------------------------------------------------------------------------------------------

ParticleSystem::ParticleSystem() : Component(ClassID::ParticleSystem, DeferRegister{}) {
    config = default_system_config();
    {
        std::lock_guard<platform::Mutex> lock(g_pending_mutex);
        g_pending.push_back(this);
        pending = true;
        pending_unreconciled = true;
        g_pending_unreconciled.fetch_add(1, std::memory_order_release);
        g_pending_nonempty.store(true, std::memory_order_release);
    }
    register_object();
}

ParticleSystem::~ParticleSystem() {
    begin_destroy();
    release_all_cached_curve_handles();
    release_all_cached_gradient_handles();
    unlink_cached_renderer();
    forget(this);
}

void ParticleSystem::on_retire() {
    release_all_cached_curve_handles();
    release_all_cached_gradient_handles();
    unlink_cached_renderer();
    forget(this);
    particles.clear();
    particles.shrink_to_fit();
    physics_state.reset();
    has_nonzero_av = false;
    culled_elapsed_time = 0.0f;
    cached_cull_bounds = {};
    sub_instances.clear();
    ++geometry_version;
    Component::on_retire();
}

intptr_t ParticleSystem::cached_curve_handle(uint32_t slot, const Curve& curve) const {
    if (curve.keys.empty()) {
        release_cached_curve_handle(slot);
        return 0;
    }
    if (curve_handles) {
        for (CurveHandleEntry& e : *curve_handles) {
            if (e.slot != slot) continue;
            if (std::shared_ptr<NativeAnimationCurve> nc = acquire_animation_curve(e.handle)) {
                std::lock_guard<NativeAnimationCurve::Mutex> lock(nc->mutex);
                nc->keys = curve.keys;
                nc->pre_wrap_mode = 8;
                nc->post_wrap_mode = 8;
                nc->rotation_order = 4;
                return e.handle;
            }
            e.handle = create_animation_curve(curve.keys.data(), curve.keys.size());
            return e.handle;
        }
    } else {
        curve_handles = std::make_unique<std::vector<CurveHandleEntry>>();
    }
    const intptr_t h = create_animation_curve(curve.keys.data(), curve.keys.size());
    if (h) curve_handles->push_back(CurveHandleEntry{slot, h});
    return h;
}

void ParticleSystem::sync_cached_curve_handle(uint32_t slot, const Curve& curve) const {
    if (!curve_handles) return;
    if (curve.keys.empty()) {
        release_cached_curve_handle(slot);
        return;
    }
    for (auto it = curve_handles->begin(); it != curve_handles->end(); ++it) {
        if (it->slot != slot) continue;
        if (std::shared_ptr<NativeAnimationCurve> nc = acquire_animation_curve(it->handle)) {
            std::lock_guard<NativeAnimationCurve::Mutex> lock(nc->mutex);
            nc->keys = curve.keys;
            nc->pre_wrap_mode = 8;
            nc->post_wrap_mode = 8;
            nc->rotation_order = 4;
        } else {
            curve_handles->erase(it);
        }
        return;
    }
}

void ParticleSystem::release_cached_curve_handle(uint32_t slot) const {
    if (!curve_handles) return;
    for (auto it = curve_handles->begin(); it != curve_handles->end(); ++it) {
        if (it->slot == slot) {
            destroy_animation_curve(it->handle);
            curve_handles->erase(it);
            return;
        }
    }
}

void ParticleSystem::release_cached_curve_handles_from(uint32_t min_slot) const {
    if (!curve_handles) return;
    auto& v = *curve_handles;
    size_t keep = 0;
    for (size_t i = 0; i < v.size(); ++i) {
        if (v[i].slot >= min_slot) {
            destroy_animation_curve(v[i].handle);
        } else {
            v[keep++] = v[i];
        }
    }
    v.resize(keep);
}

void ParticleSystem::release_all_cached_curve_handles() const {
    if (!curve_handles) return;
    for (const CurveHandleEntry& e : *curve_handles) destroy_animation_curve(e.handle);
    curve_handles.reset();
}

namespace {

NativeGradient to_native_gradient(const Gradient& g) {
    NativeGradient ng;
    ng.mode = int32_t(g.mode);
    ng.color_count = std::clamp<uint8_t>(g.color_count, 1, 8);
    ng.alpha_count = std::clamp<uint8_t>(g.alpha_count, 1, 8);
    for (int i = 0; i < ng.color_count; ++i) {
        ng.colors[i] = g.colors[i];
        ng.color_times[i] = g.color_times[i];
    }
    for (int i = 0; i < ng.alpha_count; ++i) {
        ng.alphas[i] = g.alphas[i];
        ng.alpha_times[i] = g.alpha_times[i];
    }
    return ng;
}

}  // namespace

intptr_t ParticleSystem::cached_gradient_handle(uint32_t slot, const Gradient& grad) const {
    const NativeGradient ng = to_native_gradient(grad);
    if (gradient_handles) {
        for (GradientHandleEntry& e : *gradient_handles) {
            if (e.slot != slot) continue;
            if (update_gradient(e.handle, ng)) return e.handle;
            e.handle = create_gradient(ng);
            return e.handle;
        }
    } else {
        gradient_handles = std::make_unique<std::vector<GradientHandleEntry>>();
    }
    const intptr_t h = create_gradient(ng);
    if (h) gradient_handles->push_back(GradientHandleEntry{slot, h});
    return h;
}

void ParticleSystem::sync_cached_gradient_handle(uint32_t slot, const Gradient& grad) const {
    if (!gradient_handles) return;
    const NativeGradient ng = to_native_gradient(grad);
    for (auto it = gradient_handles->begin(); it != gradient_handles->end(); ++it) {
        if (it->slot != slot) continue;
        if (!update_gradient(it->handle, ng)) gradient_handles->erase(it);
        return;
    }
}

void ParticleSystem::release_cached_gradient_handle(uint32_t slot) const {
    if (!gradient_handles) return;
    for (auto it = gradient_handles->begin(); it != gradient_handles->end(); ++it) {
        if (it->slot == slot) {
            destroy_gradient(it->handle);
            gradient_handles->erase(it);
            return;
        }
    }
}

void ParticleSystem::release_all_cached_gradient_handles() const {
    if (!gradient_handles) return;
    for (const GradientHandleEntry& e : *gradient_handles) destroy_gradient(e.handle);
    gradient_handles.reset();
}

SystemConfig& ParticleSystem::edit() {
    if (!config) config = std::make_shared<SystemConfig>();
    if (config.use_count() > 1 || config->interned) {
        auto copy = std::make_shared<SystemConfig>(*config);
        copy->interned = false;
        config = std::move(copy);
    }
    ++geometry_version;
    cached_cull_bounds = {};
    return *config;
}

void reset_auto_seed(uint32_t seed) {
    g_auto_base = seed;
    g_identity_plays.clear();
}

// --- Playback -----------------------------------------------------------------------------------------------------

std::vector<ParticleSystem*> hierarchy(ParticleSystem* ps, bool with_children) {
    std::vector<ParticleSystem*> out;
    if (!ps || ps->is_destroyed()) return out;
    out.push_back(ps);
    if (!with_children || !ps->game_object) return out;
    std::vector<const Transform*> stack;
    if (const Transform* t = ps->game_object->transform()) stack.assign(t->children.rbegin(), t->children.rend());
    while (!stack.empty()) {
        const Transform* t = stack.back();
        stack.pop_back();
        if (!t || t->is_destroyed() || !t->game_object) continue;
        for (Component* c : t->game_object->components)
            if (c && !c->is_destroyed() && c->class_id == ClassID::ParticleSystem)
                out.push_back(static_cast<ParticleSystem*>(c));
        for (auto it = t->children.rbegin(); it != t->children.rend(); ++it) stack.push_back(*it);
    }
    return out;
}

namespace {

// How deep `ps` sits in a chain of sub-emitters listed by the ParticleSystems above it: 0 when none lists it (Unity
// never plays a listed one on its own), 1 under a parent no one lists, and so on.
uint8_t listed_sub_depth(const ParticleSystem* ps, int guard = 0) {
    if (guard >= kMaxSubDepth) return kMaxSubDepth;
    const Transform* t = ps->game_object ? ps->game_object->transform() : nullptr;
    for (t = t ? t->parent : nullptr; t; t = t->parent) {
        if (!t->game_object) continue;
        for (const Component* c : t->game_object->components) {
            if (!c || c->is_destroyed() || c->class_id != ClassID::ParticleSystem) continue;
            const auto* parent = static_cast<const ParticleSystem*>(c);
            const auto& subs = parent->cfg().sub_emitters;
            if (!subs) continue;
            for (const SubEmitter& e : subs.raw()->emitters)
                if (e.system_id == ps->instance_id)
                    return uint8_t(std::min<int>(1 + listed_sub_depth(parent, guard + 1), kMaxSubDepth));
        }
    }
    return 0;
}

}  // namespace

bool play_on_awake_pending(const ParticleSystem* ps) {
    return ps && !ps->reconciled && simulated(ps) && ps->cfg().main.play_on_awake &&
           player::active_in_hierarchy(ps->game_object);
}

void reconcile(ParticleSystem* ps) {
    if (!simulated(ps)) return;
    const bool now = player::active_in_hierarchy(ps->game_object);
    if (!ps->reconciled) {
        ps->reconciled = true;
        if (ps->pending) {
            std::lock_guard<platform::Mutex> lock(g_pending_mutex);
            if (ps->pending_unreconciled) {
                ps->pending_unreconciled = false;
                g_pending_unreconciled.fetch_sub(1, std::memory_order_release);
            }
        }
        if (const uint8_t depth = listed_sub_depth(ps)) {
            ps->sub_emitter = true;
            ps->sub_depth = std::max(ps->sub_depth, depth);
            g_max_sub_depth = std::max(g_max_sub_depth, ps->sub_depth);
        }
        ps->was_active = now;
        set_listed_active(ps, now);
        if (now && ps->cfg().main.play_on_awake) play(ps);
        return;
    }
    if (now == ps->was_active) return;
    ps->was_active = now;
    set_listed_active(ps, now);
    ps->generation++;
    if (now) {
        if (ps->cfg().main.play_on_awake) play(ps);
    } else {
        // Deactivation stops and clears, preserving time/totalTime until next Play (as Unity does).
        ps->playing = ps->emitting = ps->paused = false;
        ps->cycle_started = false;
        ps->needs_prewarm = false;
        ps->culled_elapsed_time = 0.0f;
        ps->particles.clear();
        if (ps->physics_state) ps->physics_state->clear_frame();
        ps->has_nonzero_av = false;
        ++ps->geometry_version;
        set_listed_nonempty(ps, false);
        ps->sub_instances.clear();
        ps->has_last_pos = false;
        ps->has_frame_last_pos = false;
    }
}

bool has_unreconciled() { return g_pending_unreconciled.load(std::memory_order_acquire) != 0; }

void play(ParticleSystem* ps) {
    if (!simulated(ps)) return;
    if (ps->culled_elapsed_time > 0.0f) flush_culled_catchup(ps);
    if (ps->paused) {
        // A pause after the component stopped has no cycle to resume. Play leaves it paused while
        // inactive and starts a fresh cycle once active, including Play On Awake on a pooled object.
        if (!ps->playing && !ps->was_active) return;
        const bool was_playing = ps->playing;
        ps->paused = false;
        ps->playing = true;
        ps->emitting = true;
        if (!was_playing) {
            const float saved_time = ps->time;
            const float saved_total = ps->total_time;
            restart_cycle(ps);
            ps->cycle_started = false;
            ps->time = saved_time;
            ps->total_time = saved_total;
        }
        return;
    }
    // Replaying a live emitter rewinds the clock and bursts, but keeps the partial
    // emission interval and random stream. Before the first particle or after Clear,
    // Unity starts a fresh cycle instead. Resuming a pause above does neither, and a
    // system started only by Pause -> Play does not rewind on a subsequent Play.
    if (ps->playing && ps->emitting) {
        if (!ps->cycle_started) return;
        if (!ps->particles.empty()) {
            set_time(ps, 0);
            return;
        }
    }
    restart_cycle(ps);
    ps->playing = true;
    ps->emitting = true;
    // Defer prewarm to the first update/step (matching Unity) so pooled or instantiated objects
    // activated with Play On Awake before transform.position is set prewarm at their final position.
    ps->needs_prewarm = ps->cfg().main.prewarm && ps->cfg().main.looping && !ps->sub_emitter;
}

void stop(ParticleSystem* ps, int32_t behavior) {
    if (!simulated(ps)) return;
    if (behavior != 0) {
        if (ps->culled_elapsed_time > 0.0f) flush_culled_catchup(ps);
    } else {
        ps->culled_elapsed_time = 0.0f;
    }
    ps->emitting = false;
    ps->paused = false;
    ps->needs_prewarm = false;
    if (behavior == 0) {
        ps->particles.clear();
        if (ps->physics_state) ps->physics_state->clear_frame();
        ps->has_nonzero_av = false;
        ++ps->geometry_version;
        set_listed_nonempty(ps, false);
        ps->sub_instances.clear();
    }
    if (ps->particles.empty()) {
        const bool was_playing = ps->playing;
        ps->playing = false;
        ps->cycle_started = false;
        if (was_playing) queue_stop_action(ps);
    }
}

void pause(ParticleSystem* ps) {
    if (!simulated(ps)) return;
    if (ps->culled_elapsed_time > 0.0f) flush_culled_catchup(ps);
    ps->paused = true;
}

void clear(ParticleSystem* ps) {
    if (!simulated(ps)) return;
    ps->culled_elapsed_time = 0.0f;
    ps->particles.clear();
    if (ps->physics_state) ps->physics_state->clear_frame();
    ps->has_nonzero_av = false;
    ++ps->geometry_version;
    set_listed_nonempty(ps, false);
    ps->sub_instances.clear();
    if (ps->playing && !ps->emitting && !ps->paused) {
        ps->playing = false;
        ps->cycle_started = false;
        queue_stop_action(ps);
    }
}

bool is_alive(const ParticleSystem* ps) {
    if (!ps || ps->is_destroyed()) return false;
    if (ps->culled_elapsed_time > 0.0f) flush_culled_catchup(const_cast<ParticleSystem*>(ps));
    return ps->playing || ps->paused || !ps->particles.empty() || play_on_awake_pending(ps);
}

namespace {

void ensure_rng_seeded(ParticleSystem* ps) {
    if (ps->rng_seeded) return;
    const MainModule& m = ps->cfg().main;
    ps->rng.seed(m.auto_random_seed ? next_auto_seed(ps) : m.random_seed);
    ps->rng_seeded = true;
}

void mark_emitted_state(ParticleSystem* ps) {
    if (!ps->playing) {
        ps->playing = true;
        ps->emitting = false;
        ps->paused = false;
    } else if (ps->paused) {
        ps->paused = false;
        ps->emitting = false;
    }
}

}  // namespace

void emit(ParticleSystem* ps, int32_t count) {
    if (!simulated(ps) || count <= 0) return;
    if (ps->culled_elapsed_time > 0.0f) flush_culled_catchup(ps);
    Frame f;
    if (!make_frame(ps, f)) return;
    ensure_rng_seeded(ps);
    PreparedSpawn sp;
    const float tn = std::clamp(ps->time / std::max(ps->cfg().main.duration, 1e-4f), 0.0f, 1.0f);
    const int32_t max_p = ps->cfg().main.max_particles;
    for (int32_t k = 0; k < count; k++) {
        if (ps->particle_count() >= max_p) break;
        spawn(ps, f, sp, tn, 0, k, count, nullptr, 0xffffffffu, nullptr, nullptr);
    }
    mark_emitted_state(ps);
}

void emit(ParticleSystem* ps, const EmitParams& params, int32_t count) {
    if (!simulated(ps) || count <= 0) return;
    if (ps->culled_elapsed_time > 0.0f) flush_culled_catchup(ps);
    Frame f;
    if (!make_frame(ps, f)) return;
    ensure_rng_seeded(ps);
    PreparedSpawn sp;
    const float tn = std::clamp(ps->time / std::max(ps->cfg().main.duration, 1e-4f), 0.0f, 1.0f);
    const int32_t max_p = ps->cfg().main.max_particles;
    for (int32_t k = 0; k < count; k++) {
        if (ps->particle_count() >= max_p) break;
        spawn(ps, f, sp, tn, 0, k, count, nullptr, 0xffffffffu, nullptr, &params);
    }
    mark_emitted_state(ps);
}

void emit_particle(ParticleSystem* ps, const Particle& p) {
    if (!simulated(ps) || !(p.lifetime > 0.0f)) return;
    if (ps->culled_elapsed_time > 0.0f) flush_culled_catchup(ps);
    const int32_t max_p = ps->cfg().main.max_particles;
    if (ps->particle_count() >= max_p) return;
    Particle copy = p;
    if (!(copy.start_lifetime > 0.0f)) copy.start_lifetime = copy.lifetime;
    copy.fresh = true;
    copy.trigger_inside = false;
    grow_pool(ps, max_p);
    ps->particles.push_back(copy);
    ++ps->geometry_version;
    if (ps->nonempty_slot < 0) set_listed_nonempty(ps, true);
    ps->emitted_total++;
    mark_emitted_state(ps);
}

Vector3 current_size_3d(const ParticleSystem* ps, const Particle& p) {
    if (!ps || ps->is_destroyed()) return p.start_size;
    const SystemConfig& c = ps->cfg();
    Vector3 sz = p.start_size;
    const float t = (p.start_lifetime > 0.0f) ? std::clamp(1.0f - p.lifetime / p.start_lifetime, 0.0f, 1.0f) : 0.0f;
    const uint32_t s = p.seed;
    if (c.size && c.size.raw()->enabled) {
        const SizeModule& sm = *c.size.raw();
        const float mx = sm.x.eval(t, sm.x.needs_random() ? rand01(s, kSaltSizeX) : 0.0f);
        if (sm.separate_axes) {
            sz.x *= mx;
            sz.y *= sm.y.eval(t, sm.y.needs_random() ? rand01(s, kSaltSizeY) : 0.0f);
            sz.z *= sm.z.eval(t, sm.z.needs_random() ? rand01(s, kSaltSizeZ) : 0.0f);
        } else {
            sz = sz * mx;
        }
    }
    if (c.size_by_speed && c.size_by_speed.raw()->enabled) {
        const SizeBySpeedModule& sbs = *c.size_by_speed.raw();
        const float spd = length(p.velocity + p.animated_velocity);
        const float span = sbs.range.y - sbs.range.x;
        const float fr = span > 0.0f ? std::clamp((spd - sbs.range.x) / span, 0.0f, 1.0f) : 0.0f;
        const float mx = sbs.x.eval(fr, sbs.x.needs_random() ? rand01(s, kSaltSizeSpeedX) : 0.0f);
        if (sbs.separate_axes) {
            sz.x *= mx;
            sz.y *= sbs.y.eval(fr, sbs.y.needs_random() ? rand01(s, kSaltSizeSpeedY) : 0.0f);
            sz.z *= sbs.z.eval(fr, sbs.z.needs_random() ? rand01(s, kSaltSizeSpeedZ) : 0.0f);
        } else {
            sz = sz * mx;
        }
    }
    return sz;
}

float current_size(const ParticleSystem* ps, const Particle& p) { return current_size_3d(ps, p).x; }

uint32_t current_color(const ParticleSystem* ps, const Particle& p) {
    if (!ps || ps->is_destroyed()) return p.start_color;
    const SystemConfig& c = ps->cfg();
    const bool has_col = c.color && c.color.raw()->enabled;
    const bool has_cbs = c.color_by_speed && c.color_by_speed.raw()->enabled;
    if (!has_col && !has_cbs) return p.start_color;
    Color col{float(p.start_color & 255u) / 255.0f, float((p.start_color >> 8) & 255u) / 255.0f,
              float((p.start_color >> 16) & 255u) / 255.0f, float((p.start_color >> 24) & 255u) / 255.0f};
    const uint32_t s = p.seed;
    if (has_col) {
        const float t = (p.start_lifetime > 0.0f) ? std::clamp(1.0f - p.lifetime / p.start_lifetime, 0.0f, 1.0f) : 0.0f;
        const ColorModule& cm = *c.color.raw();
        const Color m = cm.gradient.eval(t, cm.gradient.needs_random() ? rand01(s, kSaltColorLife) : 0.0f);
        col = {col.r * m.r, col.g * m.g, col.b * m.b, col.a * m.a};
    }
    if (has_cbs) {
        const ColorBySpeedModule& cbs = *c.color_by_speed.raw();
        const float spd = length(p.velocity + p.animated_velocity);
        const float span = cbs.range.y - cbs.range.x;
        const float fr = span > 0.0f ? std::clamp((spd - cbs.range.x) / span, 0.0f, 1.0f) : 0.0f;
        const Color m = cbs.gradient.eval(fr, cbs.gradient.needs_random() ? rand01(s, kSaltColorSpeed) : 0.0f);
        col = {col.r * m.r, col.g * m.g, col.b * m.b, col.a * m.a};
    }
    return pack_color(col);
}

void simulate(ParticleSystem* ps, float t, bool restart, bool fixed_time_step) {
    if (!simulated(ps)) return;
    if (restart) {
        ps->culled_elapsed_time = 0.0f;
        ps->particles.clear();
        if (ps->physics_state) ps->physics_state->clear_frame();
        ps->has_nonzero_av = false;
        ++ps->geometry_version;
        set_listed_nonempty(ps, false);
        ps->sub_instances.clear();
        ps->playing = ps->emitting = ps->paused = false;
        ps->cycle_started = false;
        ps->needs_prewarm = false;
    } else if (ps->culled_elapsed_time > 0.0f) {
        flush_culled_catchup(ps);
    }
    if (!ps->playing) {
        restart_cycle(ps);
        ps->playing = true;
        ps->emitting = true;
    } else if (!ps->cycle_started && !ps->emitting) {
        // System was made playing solely by Emit() while stopped: Simulate advances its clock.
        ps->emitting = true;
        ps->cycle_started = true;
    }
    ps->paused = false;
    const float sim_t = t * ps->cfg().main.simulation_speed;
    if (std::isfinite(sim_t) && sim_t > 1e-6f) {
        if (ps->needs_prewarm) {
            ps->needs_prewarm = false;
            if (ps->playing && ps->emitting && ps->cfg().main.prewarm && ps->cfg().main.looping && !ps->sub_emitter)
                prewarm(ps);
        }
        if (fixed_time_step) {
            const float step_len = std::max(player::state.fixed_delta_time, 1e-3f);
            float rem = sim_t;
            int guard = 0;
            while (rem > 1e-6f && guard++ < 10000) {
                const float d = std::min(rem, step_len);
                step_impl(ps, d, nullptr, nullptr, false);
                rem -= d;
            }
        } else {
            const float max_step = std::max(assets::settings().maximum_particle_delta_time, 1e-3f);
            const float steps_f = std::min(std::ceil(sim_t / max_step - 1e-5f), 10000.0f);
            const int n = std::clamp(int(steps_f), 1, 10000);
            const float d = sim_t / float(n);
            for (int i = 0; i < n; i++) step_impl(ps, d, nullptr, nullptr, false);
        }
    }
    ps->paused = true;
}

void set_time(ParticleSystem* ps, float t) {
    if (!ps || !std::isfinite(t)) return;
    if (ps->culled_elapsed_time > 0.0f) flush_culled_catchup(ps);
    ps->needs_prewarm = false;
    const float dur = std::max(ps->cfg().main.duration, 1e-4f);
    if (t < 0.0f) {
        ps->time = t;
        ps->total_time = t;
    } else if (ps->cfg().main.looping) {
        ps->total_time = t;
        ps->time = std::fmod(t, dur);
    } else {
        const float clamped = std::min(t, dur);
        ps->time = clamped;
        ps->total_time = clamped;
    }
    // Bursts before the new time are done.
    const auto& bursts = ps->cfg().emission.bursts;
    ps->burst_cycles_done.assign(bursts.size(), 0);
    for (size_t b = 0; b < bursts.size(); b++) {
        int32_t n = 0;
        while ((bursts[b].cycles == 0 || n < bursts[b].cycles) && n < 4096 &&
               bursts[b].time + float(n) * std::max(bursts[b].interval, 1e-4f) < ps->time)
            n++;
        ps->burst_cycles_done[b] = n;
    }
}

// --- Per frame ----------------------------------------------------------------------------------------------------

namespace {

bool is_simple_no_mods(const SystemConfig& c) {
    const MainModule& m = c.main;
    return m.gravity_modifier.mode == kConstant && m.gravity_modifier.scalar == 0.0f &&
           (!c.velocity || !c.velocity.raw()->enabled) && (!c.limit_velocity || !c.limit_velocity.raw()->enabled) &&
           (!c.force || !c.force.raw()->enabled) && (!c.noise || !c.noise.raw()->enabled) &&
           (!c.rotation || !c.rotation.raw()->enabled) &&
           (!c.rotation_by_speed || !c.rotation_by_speed.raw()->enabled) &&
           (!c.sub_emitters || !c.sub_emitters.raw()->enabled) &&
           (!c.collision || !c.collision.raw()->enabled) &&
           (!c.trigger || !c.trigger.raw()->enabled);
}

void update_simple_no_mods_particles(ParticleSystem* ps, float dt, float flip_rot, bool defer_globals = false) {
    std::vector<Particle>& v = ps->particles;
    if (v.empty()) return;
    ++ps->geometry_version;
    const bool clear_av = ps->has_nonzero_av;
    for (size_t i = 0; i < v.size();) {
        if (i + 4 < v.size()) __builtin_prefetch(&v[i + 4], 1, 0);
        Particle& p = v[i];
        p.fresh = false;
        p.lifetime -= dt;
        if (!(p.lifetime > 0)) {
            p = v.back();
            v.pop_back();
            continue;
        }
        if (clear_av) p.animated_velocity = {0, 0, 0};
        p.position = p.position + p.velocity * dt;
        if (p.angular_velocity.x != 0.0f || p.angular_velocity.y != 0.0f || p.angular_velocity.z != 0.0f) {
            const float dir = flipped(p, flip_rot) ? -dt : dt;
            p.rotation = p.rotation + p.angular_velocity * dir;
        }
        i++;
    }
    if (clear_av) ps->has_nonzero_av = false;
    if (!defer_globals && v.empty()) set_listed_nonempty(ps, false);
}

// One step. frame_velocity: the emitter's velocity over the whole frame (update() splits a frame into sub-steps);
// null to take it from this step's movement. step_pos: the emitter's world position at the end of this sub-step;
// null to read the Transform's current position.
void step_impl(ParticleSystem* ps, float dt, const Vector3* frame_velocity, const Vector3* step_pos,
               bool record_callbacks) {
    if (!simulated(ps) || !(dt > 0)) return;
    const Transform* t = ps->game_object->transform();
    if (!t) return;
    const SystemConfig& c = ps->cfg();
    const MainModule& m = c.main;
    const bool simple_no_mods = is_simple_no_mods(c);

    if (simple_no_mods && ps->sub_instances.empty()) {
        const Vector3 emitter_pos = step_pos ? *step_pos : fast_transform_pos(t);
        const Vector3 prev_pos = ps->has_last_pos ? ps->last_world_pos : emitter_pos;
        const Vector3 moved = emitter_pos - prev_pos;
        const bool emitter_moved = moved.x != 0.0f || moved.y != 0.0f || moved.z != 0.0f;
        const float distance = emitter_moved ? length(moved) : 0.0f;
        if (m.emitter_velocity_mode == 2) ps->emitter_velocity = m.custom_emitter_velocity;
        else if (frame_velocity) ps->emitter_velocity = *frame_velocity;
        else ps->emitter_velocity = emitter_moved ? moved * (1.0f / dt) : Vector3{0, 0, 0};
        ps->last_world_pos = emitter_pos;
        ps->has_last_pos = true;

        update_simple_no_mods_particles(ps, dt, m.flip_rotation);
        if (ps->playing && ps->emitting) {
            // Only build Frame & PreparedSpawn if emission could advance and spawn; for the common
            // non-spawning step (rate_accum < 1, no burst due, no rate_over_distance), advance clock inline.
            const EmissionModule& e = c.emission;
            const bool can_fast_emit =
                !ps->sub_emitter && e.enabled && ps->delay_left <= 0.0f && e.bursts.empty() &&
                !(distance > 0.0f) && e.rate_over_time.mode == kConstant &&
                (ps->time + dt < std::max(m.duration, 1e-4f));
            if (can_fast_emit) {
                const float t0 = ps->time, t1 = t0 + dt;
                const float span = t1 - t0;
                const double next_accum =
                    span > 0.0f ? (ps->rate_accum + double(std::max(0.0f, e.rate_over_time.scalar)) * span)
                                : ps->rate_accum;
                if (!(span > 0.0f) || int32_t(next_accum + kAccumSlack) <= 0) {
                    if (span > 0.0f) ps->rng.next();  // match eval_with_rng(e.rate_over_time, ...) RNG draw
                    ps->rate_accum = next_accum;
                    ps->total_time += dt;
                    ps->time = t1;
                    check_finished(ps);
                    return;
                }
            }
            Frame f;
            if (!make_frame_at(ps, f, &emitter_pos)) return;
            f.prev_emitter_pos = prev_pos;
            f.step_dt = dt;
            f.emitter_moved = emitter_moved;
            PreparedSpawn sp;
            emit_step(ps, f, sp, dt, distance);
        } else if (ps->playing) {
            advance_clock_only(ps, dt);
        }
        check_finished(ps);
        return;
    }

    Frame f;
    if (!make_frame_at(ps, f, step_pos)) return;
    f.prev_emitter_pos = ps->has_last_pos ? ps->last_world_pos : f.emitter_pos;
    f.step_dt = dt;
    const Vector3 moved = f.emitter_pos - f.prev_emitter_pos;
    f.emitter_moved = moved.x != 0.0f || moved.y != 0.0f || moved.z != 0.0f;
    const float distance = f.emitter_moved ? length(moved) : 0.0f;
    if (m.emitter_velocity_mode == 2) ps->emitter_velocity = m.custom_emitter_velocity;
    else if (frame_velocity) ps->emitter_velocity = *frame_velocity;
    else ps->emitter_velocity = f.emitter_moved ? moved * (1.0f / dt) : Vector3{0, 0, 0};
    ps->last_world_pos = f.emitter_pos;
    ps->has_last_pos = true;
    if (!ps->particles.empty()) {
        PreparedUpdate pu;
        if (c.sub_emitters && c.sub_emitters.raw()->enabled) {
            SubTarget birth_buf[4], death_buf[4];
            prepare_update(ps, f, dt, pu, birth_buf, death_buf);
            pu.record_callbacks = record_callbacks;
            update_particles_prepared(ps, f, pu);
        } else {
            prepare_update(ps, f, dt, pu, nullptr, nullptr);
            pu.record_callbacks = record_callbacks;
            update_particles_prepared(ps, f, pu);
        }
    }
    if (!ps->sub_instances.empty() || (ps->playing && ps->emitting)) {
        PreparedSpawn sp;
        if (!ps->sub_instances.empty()) step_sub_instances(ps, f, sp, dt);
        if (ps->playing && ps->emitting) emit_step(ps, f, sp, dt, distance);
        else if (ps->playing) advance_clock_only(ps, dt);
    } else if (ps->playing) {
        advance_clock_only(ps, dt);
    }
    check_finished(ps);
}

template <bool HasSubs>
void step_substeps_general(ParticleSystem* ps, int n, float sub_dt, const Vector3& start_pos, const Vector3& end_pos,
                           Frame& f, bool space_follows_emitter) {
    PreparedUpdate pu;
    bool update_prepared = false;
    PreparedSpawn sp;
    struct EmptyBuf {};
    [[maybe_unused]] std::conditional_t<HasSubs, SubTarget[4], EmptyBuf> birth_buf;
    [[maybe_unused]] std::conditional_t<HasSubs, SubTarget[4], EmptyBuf> death_buf;
    SubTarget* birth_ptr = nullptr;
    SubTarget* death_ptr = nullptr;
    if constexpr (HasSubs) {
        birth_ptr = birth_buf;
        death_ptr = death_buf;
    }

    for (int i = 0; i < n; ++i) {
        if (i > 0) {
            const float u = float(i + 1) / float(n);
            const Vector3 sub_pos = (i + 1 == n) ? end_pos : (start_pos + (end_pos - start_pos) * u);
            f.emitter_pos = sub_pos;
            if (space_follows_emitter) f.space_pos = sub_pos;
        }
        f.prev_emitter_pos = ps->has_last_pos ? ps->last_world_pos : f.emitter_pos;
        const Vector3 moved = f.emitter_pos - f.prev_emitter_pos;
        f.emitter_moved = moved.x != 0.0f || moved.y != 0.0f || moved.z != 0.0f;
        const float distance = f.emitter_moved ? length(moved) : 0.0f;
        ps->last_world_pos = f.emitter_pos;
        ps->has_last_pos = true;

        if (!ps->particles.empty()) {
            if (!update_prepared) {
                prepare_update(ps, f, sub_dt, pu, birth_ptr, death_ptr);
                update_prepared = true;
            } else if (pu.vel_has_orb || pu.vel_has_rad) {
                pu.center = world_to_sim_point(f, f.emitter_pos);
                if (pu.vel_off_const) {
                    pu.center =
                        pu.center + Vector3{pu.vel->offset_x.scalar, pu.vel->offset_y.scalar, pu.vel->offset_z.scalar};
                }
            }
            pu.substep_index = i;
            update_particles_prepared(ps, f, pu);
        }
        if (!ps->sub_instances.empty()) step_sub_instances(ps, f, sp, sub_dt);
        if (ps->playing && ps->emitting) emit_step(ps, f, sp, sub_dt, distance);
        else if (ps->playing) advance_clock_only(ps, sub_dt);
        check_finished(ps);
        if (!ps->playing && ps->particles.empty() && ps->sub_instances.empty()) break;
    }
}

// Multi-substep driver (n > 1): hoists Frame, PreparedUpdate, SubTargets, and PreparedSpawn invariants out of
// the substep loop while preserving bit-exact parity with calling step_impl() once per substep.
void step_substeps(ParticleSystem* ps, int n, float sub_dt, const Vector3& start_pos, const Vector3& end_pos,
                   const Vector3& frame_velocity) {
    if (!simulated(ps) || !(sub_dt > 0.0f) || n <= 0) return;
    const Transform* t = ps->game_object->transform();
    if (!t) return;
    const SystemConfig& c = ps->cfg();
    const MainModule& m = c.main;
    const bool simple_no_mods = is_simple_no_mods(c);

    ps->emitter_velocity = (m.emitter_velocity_mode == 2) ? m.custom_emitter_velocity : frame_velocity;

    if (simple_no_mods && ps->sub_instances.empty()) {
        Frame f;
        bool frame_ready = false;
        bool space_follows_emitter = false;
        PreparedSpawn sp;
        const float flip_rot = m.flip_rotation;
        const EmissionModule& e = c.emission;
        const float dur = std::max(m.duration, 1e-4f);
        const bool fast_emit_eligible =
            !ps->sub_emitter && e.enabled && e.bursts.empty() && e.rate_over_time.mode == kConstant;

        for (int i = 0; i < n; ++i) {
            const float u = float(i + 1) / float(n);
            const Vector3 sub_pos = (i + 1 == n) ? end_pos : (start_pos + (end_pos - start_pos) * u);
            const Vector3 prev_pos = ps->has_last_pos ? ps->last_world_pos : sub_pos;
            const Vector3 moved = sub_pos - prev_pos;
            const bool emitter_moved = moved.x != 0.0f || moved.y != 0.0f || moved.z != 0.0f;
            const float distance = emitter_moved ? length(moved) : 0.0f;
            ps->last_world_pos = sub_pos;
            ps->has_last_pos = true;

            update_simple_no_mods_particles(ps, sub_dt, flip_rot);
            if (ps->playing && ps->emitting) {
                const bool can_fast_emit =
                    fast_emit_eligible && ps->delay_left <= 0.0f && !(distance > 0.0f) && (ps->time + sub_dt < dur);
                if (can_fast_emit) {
                    const float t0 = ps->time, t1 = t0 + sub_dt;
                    const float span = t1 - t0;
                    const double next_accum =
                        span > 0.0f ? (ps->rate_accum + double(std::max(0.0f, e.rate_over_time.scalar)) * span)
                                    : ps->rate_accum;
                    if (!(span > 0.0f) || int32_t(next_accum + kAccumSlack) <= 0) {
                        if (span > 0.0f) ps->rng.next();
                        ps->rate_accum = next_accum;
                        ps->total_time += sub_dt;
                        ps->time = t1;
                        check_finished(ps);
                        if (!ps->playing && ps->particles.empty() && ps->sub_instances.empty()) break;
                        continue;
                    }
                }
                if (!frame_ready) {
                    if (!make_frame_at(ps, f, &sub_pos, &space_follows_emitter)) return;
                    f.step_dt = sub_dt;
                    frame_ready = true;
                } else {
                    f.emitter_pos = sub_pos;
                    if (space_follows_emitter) f.space_pos = sub_pos;
                }
                f.prev_emitter_pos = prev_pos;
                f.emitter_moved = emitter_moved;
                emit_step(ps, f, sp, sub_dt, distance);
            } else if (ps->playing) {
                advance_clock_only(ps, sub_dt);
            }
            check_finished(ps);
            if (!ps->playing && ps->particles.empty() && ps->sub_instances.empty()) break;
        }
        return;
    }

    Frame f;
    bool space_follows_emitter = false;
    const Vector3 first_pos = (n == 1) ? end_pos : (start_pos + (end_pos - start_pos) * (1.0f / float(n)));
    if (!make_frame_at(ps, f, &first_pos, &space_follows_emitter)) return;
    f.step_dt = sub_dt;
    if (c.sub_emitters && c.sub_emitters.raw()->enabled) {
        step_substeps_general<true>(ps, n, sub_dt, start_pos, end_pos, f, space_follows_emitter);
    } else {
        step_substeps_general<false>(ps, n, sub_dt, start_pos, end_pos, f, space_follows_emitter);
    }
}

// --- ParticleSystem.cullingMode frustum culling & parallel FrameWorkers stepping ---------------------------------

int g_particles_cull_override = -1;
int g_particles_parallel_override = -1;
ParticleUpdateStats g_update_stats{};

bool particles_cull_enabled() {
    if (g_particles_cull_override >= 0) return g_particles_cull_override != 0;
    static int on = -1;
    if (on < 0) {
        on = env_switch("RADICAL_PARTICLES_CULL", true) ? 1 : 0;
        if (!on) RLOG("particles", "particle system cullingMode off (RADICAL_PARTICLES_CULL=0)");
    }
    return on != 0;
}

bool particles_parallel_enabled() {
    if (g_particles_parallel_override >= 0) return g_particles_parallel_override != 0;
    static int on = -1;
    if (on < 0) {
        on = env_switch("RADICAL_PARTICLES_PARALLEL", true) ? 1 : 0;
        if (!on) RLOG("particles", "parallel particle stepping off (RADICAL_PARTICLES_PARALLEL=0)");
    }
    return on != 0;
}

enum class EffectiveCullMode : uint8_t {
    AlwaysSimulate = 0,
    PauseAndCatchup = 1,
    Pause = 2,
};

// Effective culling policy for `ps`, applying Unity's Automatic eligibility rules and universal safety opt-outs
// for systems with physics/sub-emitter/stop-action side effects.
EffectiveCullMode effective_cull_mode(const ParticleSystem* ps) {
    if (!ps || ps->sub_emitter || ps->sub_depth != 0 || !ps->sub_instances.empty())
        return EffectiveCullMode::AlwaysSimulate;
    const SystemConfig& c = ps->cfg();
    const MainModule& m = c.main;
    if (m.culling_mode == 3) return EffectiveCullMode::AlwaysSimulate;  // AlwaysSimulate
    if ((c.collision && c.collision.raw()->enabled) || (c.trigger && c.trigger.raw()->enabled) ||
        (c.sub_emitters && c.sub_emitters.raw()->enabled))
        return EffectiveCullMode::AlwaysSimulate;
    if ((!m.looping || !ps->emitting) && m.stop_action != 0) return EffectiveCullMode::AlwaysSimulate;
    switch (m.culling_mode) {
        case 0:  // Automatic: PauseAndCatchup only for deterministic looping local systems with no stop action.
            if (m.looping && m.stop_action == 0 && m.simulation_space == 0)
                return EffectiveCullMode::PauseAndCatchup;
            return EffectiveCullMode::AlwaysSimulate;
        case 1:  // PauseAndCatchup
            return EffectiveCullMode::PauseAndCatchup;
        case 2:  // Pause
            return EffectiveCullMode::Pause;
        default:
            return EffectiveCullMode::AlwaysSimulate;
    }
}

struct CullPlane {
    float a = 0, b = 0, c = 0, d = 0;
    float ax = 0, ay = 0, az = 0;
};

struct CullCamera {
    uint32_t culling_mask = 0xffffffffu;
    bool valid = false;
    bool ortho_axis_aligned = false;
    float min_x = 0, max_x = 0;
    float min_y = 0, max_y = 0;
    float min_z = 0, max_z = 0;
    CullPlane planes[6] = {};

    bool intersects_aabb(const Vector3& c, const Vector3& e) const {
        if (!valid) return true;
        if (ortho_axis_aligned) {
            return !(c.x + e.x < min_x || c.x - e.x > max_x || c.y + e.y < min_y || c.y - e.y > max_y ||
                     c.z + e.z < min_z || c.z - e.z > max_z);
        }
        for (int i = 0; i < 6; ++i) {
            const CullPlane& p = planes[i];
            const float dist = p.a * c.x + p.b * c.y + p.c * c.z + p.d;
            const float rad = p.ax * e.x + p.ay * e.y + p.az * e.z;
            if (dist + rad < 0.0f) return false;
        }
        return true;
    }
};

std::vector<CullCamera> g_cull_cameras;

void build_cull_cameras(std::vector<CullCamera>& out) {
    out.clear();
    const auto& raw = objects_of_class_raw(ClassID::Camera);
    for (Object* o : raw) {
        auto* cam = static_cast<Camera*>(o);
        if (!camera_is_active_and_enabled(cam)) continue;
        CullCamera cc;
        cc.culling_mask = cam->culling_mask;
        const Transform* ct = cam->game_object->transform();
        if (!ct) {
            out.push_back(cc);
            continue;
        }
        if (cam->orthographic && !cam->has_custom_projection && !cam->has_custom_world_to_camera &&
            is_identity_quat(fast_transform_rot(ct))) {
            const Vector3 pos = fast_transform_pos(ct);
            const float s = cam->orthographic_size;
            const float aspect = render::camera_aspect(cam);
            const float n = cam->near_clip;
            const float fc = cam->far_clip;
            if (std::isfinite(s) && s != 0.0f && std::isfinite(aspect) && aspect != 0.0f && std::isfinite(n) &&
                std::isfinite(fc) && n != fc && std::isfinite(fc - n) && std::isfinite(pos.x) &&
                std::isfinite(pos.y) && std::isfinite(pos.z)) {
                const float hw = std::fabs(s * aspect);
                const float hh = std::fabs(s);
                const float x0 = pos.x - hw, x1 = pos.x + hw;
                const float y0 = pos.y - hh, y1 = pos.y + hh;
                const float z0 = pos.z + n, z1 = pos.z + fc;
                if (hw > 0.0f && hh > 0.0f && std::isfinite(x0) && std::isfinite(x1) && std::isfinite(y0) &&
                    std::isfinite(y1) && std::isfinite(z0) && std::isfinite(z1)) {
                    cc.valid = true;
                    cc.ortho_axis_aligned = true;
                    cc.min_x = x0;
                    cc.max_x = x1;
                    cc.min_y = y0;
                    cc.max_y = y1;
                    cc.min_z = std::min(z0, z1);
                    cc.max_z = std::max(z0, z1);
                    out.push_back(cc);
                    continue;
                }
            }
        }
        const render::Matrix4 vp = render::camera_projection(cam) * render::camera_world_to_camera(cam);
        const float r0[4] = {vp.at(0, 0), vp.at(0, 1), vp.at(0, 2), vp.at(0, 3)};
        const float r1[4] = {vp.at(1, 0), vp.at(1, 1), vp.at(1, 2), vp.at(1, 3)};
        const float r2[4] = {vp.at(2, 0), vp.at(2, 1), vp.at(2, 2), vp.at(2, 3)};
        const float r3[4] = {vp.at(3, 0), vp.at(3, 1), vp.at(3, 2), vp.at(3, 3)};
        if (r3[0] == 0.0f && r3[1] == 0.0f && r3[2] == 0.0f && r3[3] == 1.0f && r0[1] == 0.0f && r0[2] == 0.0f &&
            r1[0] == 0.0f && r1[2] == 0.0f && r2[0] == 0.0f && r2[1] == 0.0f && std::isfinite(r0[0]) &&
            std::isfinite(r1[1]) && std::isfinite(r2[2]) && r0[0] != 0.0f && r1[1] != 0.0f && r2[2] != 0.0f) {
            const float x0 = (-1.0f - r0[3]) / r0[0], x1 = (1.0f - r0[3]) / r0[0];
            const float y0 = (-1.0f - r1[3]) / r1[1], y1 = (1.0f - r1[3]) / r1[1];
            const float z0 = (-1.0f - r2[3]) / r2[2], z1 = (1.0f - r2[3]) / r2[2];
            if (std::isfinite(x0) && std::isfinite(x1) && std::isfinite(y0) && std::isfinite(y1) &&
                std::isfinite(z0) && std::isfinite(z1)) {
                cc.valid = true;
                cc.ortho_axis_aligned = true;
                cc.min_x = std::min(x0, x1);
                cc.max_x = std::max(x0, x1);
                cc.min_y = std::min(y0, y1);
                cc.max_y = std::max(y0, y1);
                cc.min_z = std::min(z0, z1);
                cc.max_z = std::max(z0, z1);
                out.push_back(cc);
                continue;
            }
        }
        auto make_plane = [](float a, float b, float c, float d) {
            return CullPlane{a, b, c, d, std::fabs(a), std::fabs(b), std::fabs(c)};
        };
        cc.planes[0] = make_plane(r3[0] + r2[0], r3[1] + r2[1], r3[2] + r2[2], r3[3] + r2[3]);  // Near
        cc.planes[1] = make_plane(r3[0] + r0[0], r3[1] + r0[1], r3[2] + r0[2], r3[3] + r0[3]);  // Left
        cc.planes[2] = make_plane(r3[0] - r0[0], r3[1] - r0[1], r3[2] - r0[2], r3[3] - r0[3]);  // Right
        cc.planes[3] = make_plane(r3[0] + r1[0], r3[1] + r1[1], r3[2] + r1[2], r3[3] + r1[3]);  // Bottom
        cc.planes[4] = make_plane(r3[0] - r1[0], r3[1] - r1[1], r3[2] - r1[2], r3[3] - r1[3]);  // Top
        cc.planes[5] = make_plane(r3[0] - r2[0], r3[1] - r2[1], r3[2] - r2[2], r3[3] - r2[3]);  // Far
        bool ok = true;
        for (const CullPlane& p : cc.planes) {
            if (!std::isfinite(p.a) || !std::isfinite(p.b) || !std::isfinite(p.c) || !std::isfinite(p.d) ||
                (p.ax == 0.0f && p.ay == 0.0f && p.az == 0.0f && p.d == 0.0f)) {
                ok = false;
                break;
            }
        }
        cc.valid = ok;
        out.push_back(cc);
    }
}

inline bool finite_vec3(const Vector3& v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

inline float safe_abs(float v) {
    return std::isfinite(v) ? std::fabs(v) : std::numeric_limits<float>::infinity();
}

inline float safe_max(float a, float b) {
    if (!std::isfinite(a) || !std::isfinite(b)) return std::numeric_limits<float>::infinity();
    return a > b ? a : b;
}

float max_abs_curve(const MinMaxCurve& cv) {
    constexpr float kInf = std::numeric_limits<float>::infinity();
    auto curve_max_abs = [](const Curve& cur) -> float {
        if (!std::isfinite(cur.first_value) || !std::isfinite(cur.last_value)) return kInf;
        float m = safe_max(safe_abs(cur.first_value), safe_abs(cur.last_value));
        for (const NativeKeyframe& k : cur.keys) {
            if (!std::isfinite(k.time) || !std::isfinite(k.value) || std::isnan(k.in_tangent) ||
                std::isnan(k.out_tangent))
                return kInf;
            m = safe_max(m, std::fabs(k.value));
        }
        // Each cubic Hermite segment evaluates c0 + u*(c1 + u*(c2 + u*c3)) for u in [0, 1],
        // so |c0| + |c1| + |c2| + |c3| is an exact upper bound over the entire segment (covering
        // tangent overshoot even when endpoint key values are 0).
        for (const Curve::Seg& s : cur.segs) {
            if (!std::isfinite(s.t0) || !std::isfinite(s.inv_dt) || !std::isfinite(s.c0) || !std::isfinite(s.c1) ||
                !std::isfinite(s.c2) || !std::isfinite(s.c3))
                return kInf;
            const float seg_bound = std::fabs(s.c0) + std::fabs(s.c1) + std::fabs(s.c2) + std::fabs(s.c3);
            m = safe_max(m, seg_bound);
        }
        return m;
    };
    switch (cv.mode) {
        case kConstant:
            return safe_abs(cv.scalar);
        case kTwoConstants:
            return safe_max(safe_abs(cv.scalar), safe_abs(cv.min_scalar));
        case kCurve: {
            const float sc = safe_abs(cv.scalar);
            if (!std::isfinite(sc)) return kInf;
            if (!cv.curves) return 0.0f;
            const float cm = curve_max_abs(cv.max_curve());
            if (!std::isfinite(cm)) return kInf;
            return cm * sc;
        }
        case kTwoCurves: {
            const float sc = safe_abs(cv.scalar);
            if (!std::isfinite(sc)) return kInf;
            if (!cv.curves) return 0.0f;
            const float cm = safe_max(curve_max_abs(cv.min_curve()), curve_max_abs(cv.max_curve()));
            if (!std::isfinite(cm)) return kInf;
            return cm * sc;
        }
        default:
            return safe_max(safe_abs(cv.scalar), safe_abs(cv.min_scalar));
    }
}

ParticleSystem::CullBoundsCache conservative_cull_bounds(const ParticleSystem* ps) {
    if (ps->cached_cull_bounds.motion_radius >= 0.0f) return ps->cached_cull_bounds;
    constexpr float kInf = std::numeric_limits<float>::infinity();
    auto mark_uncullable = [&]() {
        ps->cached_cull_bounds = {kInf, kInf, kInf};
        return ps->cached_cull_bounds;
    };
    const SystemConfig& c = ps->cfg();
    const MainModule& m = c.main;
    const ShapeModule& s = c.shape;
    if (s.enabled && (s.type == kMesh || s.type == kMeshRenderer || s.type == kSkinnedMeshRenderer ||
                      s.type == kSprite || s.type == kSpriteRenderer)) {
        return mark_uncullable();
    }

    float inherit_speed = 0.0f;
    if (c.inherit_velocity && c.inherit_velocity.raw()->enabled) {
        // Dynamic emitter velocity (Transform / Rigidbody) is unbounded statically: never falsely cull.
        if (m.emitter_velocity_mode != 2) return mark_uncullable();
        if (!finite_vec3(m.custom_emitter_velocity)) return mark_uncullable();
        const float iv_k = max_abs_curve(c.inherit_velocity.raw()->curve);
        if (!std::isfinite(iv_k)) return mark_uncullable();
        inherit_speed = length(m.custom_emitter_velocity) * iv_k;
        if (!std::isfinite(inherit_speed)) return mark_uncullable();
    }

    const float max_life = max_abs_curve(m.start_lifetime);
    const float max_speed = max_abs_curve(m.start_speed) + inherit_speed;
    float max_size = max_abs_curve(m.start_size);
    if (m.size3d) {
        max_size = safe_max(max_size, safe_max(max_abs_curve(m.start_size_y), max_abs_curve(m.start_size_z)));
    }
    if (c.size && c.size.raw()->enabled) {
        const SizeModule& sm = *c.size.raw();
        float ms = max_abs_curve(sm.x);
        if (sm.separate_axes) ms = safe_max(ms, safe_max(max_abs_curve(sm.y), max_abs_curve(sm.z)));
        max_size *= safe_max(1.0f, ms);
    }
    if (c.size_by_speed && c.size_by_speed.raw()->enabled) {
        const SizeBySpeedModule& sbs = *c.size_by_speed.raw();
        float ms = max_abs_curve(sbs.x);
        if (sbs.separate_axes) ms = safe_max(ms, safe_max(max_abs_curve(sbs.y), max_abs_curve(sbs.z)));
        max_size *= safe_max(1.0f, ms);
    }
    if (!std::isfinite(max_life) || !std::isfinite(max_speed) || !std::isfinite(max_size)) return mark_uncullable();

    float shape_r = 0.0f;
    if (s.enabled) {
        if (!finite_vec3(s.scale) || !finite_vec3(s.position) || !finite_vec3(s.rotation) ||
            !std::isfinite(s.random_position))
            return mark_uncullable();
        float base = 0.0f;
        switch (s.type) {
            case kSphere:
            case kSphereShell:
            case kHemisphere:
            case kHemisphereShell:
            case kCircle:
            case kCircleEdge:
            case kSingleSidedEdge:
                base = safe_abs(s.radius.value);
                break;
            case kDonut:
                base = safe_abs(s.radius.value) + safe_abs(s.donut_radius);
                break;
            case kCone:
            case kConeShell:
            case kConeVolume:
            case kConeVolumeShell:
                base = safe_abs(s.radius.value) + safe_abs(s.length);
                break;
            case kBox:
            case kBoxShell:
            case kBoxEdge:
            case kRectangle:
                base = 0.867f;  // sqrt(3) / 2
                break;
            default:
                base = safe_abs(s.radius.value);
                break;
        }
        const float max_ss = safe_max(safe_abs(s.scale.x), safe_max(safe_abs(s.scale.y), safe_abs(s.scale.z)));
        shape_r = base * max_ss + length(s.position) + (s.random_position > 0.0f ? s.random_position : 0.0f);
        if (!std::isfinite(shape_r)) return mark_uncullable();
    }

    float speed_mod_max = 1.0f;
    float vel_extra = 0.0f;
    float orb_extra = 0.0f;
    float orb_omega = 0.0f;
    if (c.velocity && c.velocity.raw()->enabled) {
        const VelocityModule& v = *c.velocity.raw();
        speed_mod_max = safe_max(1.0f, max_abs_curve(v.speed_modifier));
        const float vx = max_abs_curve(v.x), vy = max_abs_curve(v.y), vz = max_abs_curve(v.z);
        vel_extra += std::sqrt(vx * vx + vy * vy + vz * vz);
        vel_extra += max_abs_curve(v.radial);
        const float ox = max_abs_curve(v.offset_x), oy = max_abs_curve(v.offset_y), oz = max_abs_curve(v.offset_z);
        orb_extra = 2.0f * std::sqrt(ox * ox + oy * oy + oz * oz);
        const float wx = max_abs_curve(v.orbital_x), wy = max_abs_curve(v.orbital_y), wz = max_abs_curve(v.orbital_z);
        orb_omega = std::sqrt(wx * wx + wy * wy + wz * wz);
    }
    float accel = 9.81f * max_abs_curve(m.gravity_modifier);
    if (c.force && c.force.raw()->enabled) {
        const ForceModule& fm = *c.force.raw();
        const float fx = max_abs_curve(fm.x), fy = max_abs_curve(fm.y), fz = max_abs_curve(fm.z);
        accel += std::sqrt(fx * fx + fy * fy + fz * fz);
    }
    float noise_speed = 0.0f;
    if (c.noise && c.noise.raw()->enabled) {
        const NoiseModule& nm = *c.noise.raw();
        const float ns = nm.separate_axes ? safe_max(max_abs_curve(nm.strength), max_abs_curve(nm.strength_y))
                                          : max_abs_curve(nm.strength);
        noise_speed = 1.415f * ns * max_abs_curve(nm.position_amount);
    }
    if (!std::isfinite(speed_mod_max) || !std::isfinite(vel_extra) || !std::isfinite(orb_extra) ||
        !std::isfinite(orb_omega) || !std::isfinite(accel) || !std::isfinite(noise_speed)) {
        return mark_uncullable();
    }
    const float motion_r =
        ((max_speed + vel_extra + noise_speed) * max_life + 0.5f * accel * max_life * max_life) * speed_mod_max +
        orb_extra;
    const float local_motion_r = shape_r + motion_r;
    if (!std::isfinite(local_motion_r) || local_motion_r > 1e6f || max_size > 1e6f) return mark_uncullable();
    const float max_speed_bound =
        (max_speed + vel_extra + noise_speed + accel * max_life + orb_omega * local_motion_r) * speed_mod_max;
    ps->cached_cull_bounds = {local_motion_r, max_size, std::isfinite(max_speed_bound) ? max_speed_bound : kInf};
    return ps->cached_cull_bounds;
}

bool system_visible_for_culling(const ParticleSystem* ps, const Transform* t, const Vector3& emitter_pos,
                                const std::vector<CullCamera>& cams) {
    if (cams.empty() || !ps || !ps->game_object || !t) return true;
    if (!finite_vec3(emitter_pos)) return true;
    const ParticleSystemRenderer* psr = renderer_of(ps);
    // Renderer-less synthetic/script-driven systems are never culled; an attached disabled/None renderer is invisible.
    if (!psr) return true;
    if (!psr->enabled || psr->force_rendering_off || psr->render_mode == 5) return false;
    if (psr->render_mode != 4 && psr->min_particle_size > 0.0f) return true;
    if (!finite_vec3(psr->pivot)) return true;

    const uint32_t layer_bit = 1u << (ps->game_object->layer & 31);
    const ParticleSystem::CullBoundsCache cb = conservative_cull_bounds(ps);
    if (!std::isfinite(cb.motion_radius) || !std::isfinite(cb.max_size)) return true;

    const SystemConfig& c = ps->cfg();
    const MainModule& m = c.main;
    const Vector3 sc = (m.scaling_mode == 0 || m.scaling_mode == 2) ? fast_transform_lossy_scale(t) : t->local_scale;
    if (!finite_vec3(sc)) return true;
    float max_s = safe_max(1.0f, safe_max(safe_abs(sc.x), safe_max(safe_abs(sc.y), safe_abs(sc.z))));
    if (m.simulation_space == 2 && m.custom_space_id) {
        Object* co = find_object(m.custom_space_id);
        if (co && !co->is_destroyed() &&
            (co->class_id == ClassID::Transform || co->class_id == ClassID::RectTransform)) {
            const Vector3 csc = fast_transform_lossy_scale(static_cast<const Transform*>(co));
            if (!finite_vec3(csc)) return true;
            max_s = safe_max(max_s, safe_max(safe_abs(csc.x), safe_max(safe_abs(csc.y), safe_abs(csc.z))));
        }
    }
    if (!std::isfinite(max_s)) return true;

    // Conservative visual reach per particle covering renderer pivot, Sprites-mode TextureSheetModule aspect/pivot,
    // Stretched billboard lengthScale + velocityScale, and Mesh-mode local vertex extents.
    float max_ax = 1.0f, max_ay = 1.0f;
    float sprite_piv_x = 0.0f, sprite_piv_y = 0.0f;
    if (c.texture_sheet && c.texture_sheet.raw()->enabled && c.texture_sheet.raw()->mode == 1 &&
        !c.texture_sheet.raw()->sprite_ids.empty()) {
        const TextureSheetModule& ts = *c.texture_sheet.raw();
        ensure_sprite_sheet_cache(ts);
        if (!std::isfinite(ts.cache_max_ax) || !std::isfinite(ts.cache_max_ay) || !std::isfinite(ts.cache_min_px) ||
            !std::isfinite(ts.cache_max_px) || !std::isfinite(ts.cache_min_py) || !std::isfinite(ts.cache_max_py))
            return true;
        max_ax = ts.cache_max_ax;
        max_ay = ts.cache_max_ay;
        sprite_piv_x = safe_max(std::fabs(ts.cache_min_px - 0.5f), std::fabs(ts.cache_max_px - 0.5f));
        sprite_piv_y = safe_max(std::fabs(ts.cache_min_py - 0.5f), std::fabs(ts.cache_max_py - 0.5f));
    }

    float visual_world_r = 0.0f;
    if (psr->render_mode == 1) {  // Stretched billboard
        if (!std::isfinite(psr->length_scale) || !std::isfinite(psr->velocity_scale)) return true;
        const float abs_len = std::fabs(psr->length_scale);
        const float abs_vel = std::fabs(psr->velocity_scale);
        if (abs_vel > 0.0f && !std::isfinite(cb.max_speed)) return true;
        const float size_w = cb.max_size * max_s;
        const float speed_w = (abs_vel > 0.0f) ? (cb.max_speed * max_s) : 0.0f;
        const float piv_w = size_w * length(psr->pivot);
        const float hx = 0.5f * (size_w * max_ax * abs_len + speed_w * abs_vel) + size_w * max_ax * sprite_piv_x;
        const float hy = 0.5f * size_w * max_ay + size_w * max_ay * sprite_piv_y;
        visual_world_r = std::sqrt(hx * hx + hy * hy) + piv_w;
    } else if (psr->render_mode == 4) {  // Mesh
        Vector3 mesh_max_abs{0, 0, 0};
        if (!renderer_mesh_max_abs(psr, mesh_max_abs)) return true;
        const float reach_x = std::fabs(psr->pivot.x) + max_ax * (mesh_max_abs.x + sprite_piv_x);
        const float reach_y = std::fabs(psr->pivot.y) + max_ay * (mesh_max_abs.y + sprite_piv_y);
        const float reach_z = std::fabs(psr->pivot.z) + max_ax * mesh_max_abs.z;
        visual_world_r = cb.max_size * max_s * std::sqrt(reach_x * reach_x + reach_y * reach_y + reach_z * reach_z);
    } else {  // Billboard / HorizontalBillboard / VerticalBillboard
        const float reach_x = std::fabs(psr->pivot.x) + max_ax * (0.5f + sprite_piv_x);
        const float reach_y = std::fabs(psr->pivot.y) + max_ay * (0.5f + sprite_piv_y);
        const float reach_z = std::fabs(psr->pivot.z);
        visual_world_r = cb.max_size * max_s * std::sqrt(reach_x * reach_x + reach_y * reach_y + reach_z * reach_z);
    }

    const float world_r = (cb.motion_radius * max_s + visual_world_r) * 1.15f + 0.5f;
    if (!std::isfinite(world_r) || world_r > 1e7f) return true;
    const Vector3 emit_ext{world_r, world_r, world_r};

    for (const CullCamera& cc : cams) {
        if (!(cc.culling_mask & layer_bit)) continue;
        if (cc.intersects_aabb(emitter_pos, emit_ext)) return true;
    }
    if (!ps->particles.empty()) {
        Vector3 live_c{0, 0, 0}, live_e{0, 0, 0};
        // Conservatively treat uncomputable or non-finite live particle bounds as visible (never falsely cull).
        if (!renderer_world_bounds(psr, live_c, live_e, int64_t(player::state.frame_count))) return true;
        if (!finite_vec3(live_c) || !finite_vec3(live_e) || live_e.x < 0.0f || live_e.y < 0.0f || live_e.z < 0.0f)
            return true;
        for (const CullCamera& cc : cams) {
            if (!(cc.culling_mask & layer_bit)) continue;
            if (cc.intersects_aabb(live_c, live_e)) return true;
        }
    }
    return false;
}

void flush_culled_catchup_impl(ParticleSystem* ps, float max_step) {
    if (!ps || !(ps->culled_elapsed_time > 0.0f)) return;
    const float elapsed = ps->culled_elapsed_time;
    ps->culled_elapsed_time = 0.0f;
    if (!simulated(ps) || ps->paused) return;
    if (!ps->playing && ps->particles.empty() && ps->sub_instances.empty()) return;
    ++g_update_stats.catchup_flushes;
    const MainModule& m = ps->cfg().main;
    if (ps->needs_prewarm) {
        ps->needs_prewarm = false;
        if (ps->playing && ps->emitting && m.prewarm && m.looping && !ps->sub_emitter) prewarm(ps);
    }
    const Transform* t = ps->game_object->transform();
    if (!t) return;
    const Vector3 pos = fast_transform_pos(t);
    ps->has_last_pos = false;
    ps->has_frame_last_pos = false;
    const float step_cap =
        std::max(max_step > 0.0f ? max_step : assets::settings().maximum_particle_delta_time, 1e-3f);
    const int n = std::clamp(int(std::ceil(elapsed / step_cap - 1e-5f)), 1, 1000);
    const float sub_dt = elapsed / float(n);
    if (n == 1) {
        const Vector3 zero_vel{0, 0, 0};
        step_impl(ps, sub_dt, &zero_vel, &pos, false);
    } else {
        step_substeps(ps, n, sub_dt, pos, pos, Vector3{0, 0, 0});
    }
    ps->frame_last_pos = pos;
    ps->has_frame_last_pos = true;
}

// Pure systems that never touch shared mutable globals, Transform caches, object lookups, physics2d, or other
// ParticleSystems during stepping — safe to execute concurrently on FrameWorkers with bit-exact serial parity.
bool is_parallel_eligible(const ParticleSystem* ps) {
    if (!ps || ps->sub_depth != 0 || ps->sub_emitter || !ps->sub_instances.empty() || ps->needs_prewarm) return false;
    const SystemConfig& c = ps->cfg();
    if (c.main.simulation_space == 2) return false;  // Custom space calls find_object() + custom Transform
    if ((c.collision && c.collision.raw()->enabled) || (c.trigger && c.trigger.raw()->enabled) ||
        (c.sub_emitters && c.sub_emitters.raw()->enabled))
        return false;
    const ShapeModule& s = c.shape;
    if (s.enabled && (s.type == kSprite || s.type == kSpriteRenderer || s.type == kMesh || s.type == kMeshRenderer ||
                      s.type == kSkinnedMeshRenderer))
        return false;
    return true;
}

struct PureStepJob {
    ParticleSystem* ps = nullptr;
    Frame frame;
    Vector3 start_pos{0, 0, 0};
    Vector3 end_pos{0, 0, 0};
    Vector3 velocity{0, 0, 0};
    float sub_dt = 0.0f;
    int n = 0;
    uint32_t order = 0;
    uint32_t cost = 0;
    bool space_follows_emitter = false;
    bool queue_stop_action = false;
};

struct SerialStepJob {
    ParticleSystem* ps = nullptr;
    float d = 0.0f;
    uint32_t order = 0;
};

void run_pure_step_job(PureStepJob& job) {
    ParticleSystem* ps = job.ps;
    const SystemConfig& c = ps->cfg();
    const MainModule& m = c.main;
    const int n = job.n;
    const float sub_dt = job.sub_dt;
    const Vector3& start_pos = job.start_pos;
    const Vector3& end_pos = job.end_pos;
    ps->emitter_velocity = (m.emitter_velocity_mode == 2) ? m.custom_emitter_velocity : job.velocity;
    Frame f = job.frame;

    if (is_simple_no_mods(c)) {
        PreparedSpawn sp;
        sp.defer_globals = true;
        const float flip_rot = m.flip_rotation;
        const EmissionModule& e = c.emission;
        const float dur = std::max(m.duration, 1e-4f);
        const bool fast_emit_eligible =
            !ps->sub_emitter && e.enabled && e.bursts.empty() && e.rate_over_time.mode == kConstant;

        for (int i = 0; i < n; ++i) {
            const Vector3 sub_pos =
                (i == 0) ? f.emitter_pos
                         : ((i + 1 == n) ? end_pos : (start_pos + (end_pos - start_pos) * (float(i + 1) / float(n))));
            const Vector3 prev_pos = ps->has_last_pos ? ps->last_world_pos : sub_pos;
            const Vector3 moved = sub_pos - prev_pos;
            const bool emitter_moved = moved.x != 0.0f || moved.y != 0.0f || moved.z != 0.0f;
            const float distance = emitter_moved ? length(moved) : 0.0f;
            ps->last_world_pos = sub_pos;
            ps->has_last_pos = true;

            update_simple_no_mods_particles(ps, sub_dt, flip_rot, /*defer_globals=*/true);
            if (ps->playing && ps->emitting) {
                const bool can_fast_emit =
                    fast_emit_eligible && ps->delay_left <= 0.0f && !(distance > 0.0f) && (ps->time + sub_dt < dur);
                if (can_fast_emit) {
                    const float t0 = ps->time, t1 = t0 + sub_dt;
                    const float span = t1 - t0;
                    const double next_accum =
                        span > 0.0f ? (ps->rate_accum + double(std::max(0.0f, e.rate_over_time.scalar)) * span)
                                    : ps->rate_accum;
                    if (!(span > 0.0f) || int32_t(next_accum + kAccumSlack) <= 0) {
                        if (span > 0.0f) ps->rng.next();
                        ps->rate_accum = next_accum;
                        ps->total_time += sub_dt;
                        ps->time = t1;
                        check_finished(ps, &job.queue_stop_action);
                        if (!ps->playing && ps->particles.empty()) break;
                        continue;
                    }
                }
                if (i > 0) {
                    f.emitter_pos = sub_pos;
                    if (job.space_follows_emitter) f.space_pos = sub_pos;
                }
                f.prev_emitter_pos = prev_pos;
                f.emitter_moved = emitter_moved;
                emit_step(ps, f, sp, sub_dt, distance);
            } else if (ps->playing) {
                advance_clock_only(ps, sub_dt);
            }
            check_finished(ps, &job.queue_stop_action);
            if (!ps->playing && ps->particles.empty()) break;
        }
        return;
    }

    PreparedUpdate pu;
    bool update_prepared = false;
    PreparedSpawn sp;
    sp.defer_globals = true;
    for (int i = 0; i < n; ++i) {
        if (i > 0) {
            const float u = float(i + 1) / float(n);
            const Vector3 sub_pos = (i + 1 == n) ? end_pos : (start_pos + (end_pos - start_pos) * u);
            f.emitter_pos = sub_pos;
            if (job.space_follows_emitter) f.space_pos = sub_pos;
        }
        f.prev_emitter_pos = ps->has_last_pos ? ps->last_world_pos : f.emitter_pos;
        const Vector3 moved = f.emitter_pos - f.prev_emitter_pos;
        f.emitter_moved = moved.x != 0.0f || moved.y != 0.0f || moved.z != 0.0f;
        const float distance = f.emitter_moved ? length(moved) : 0.0f;
        ps->last_world_pos = f.emitter_pos;
        ps->has_last_pos = true;

        if (!ps->particles.empty()) {
            if (!update_prepared) {
                prepare_update(ps, f, sub_dt, pu, nullptr, nullptr);
                pu.defer_globals = true;
                pu.record_callbacks = false;
                update_prepared = true;
            } else if (pu.vel_has_orb || pu.vel_has_rad) {
                pu.center = world_to_sim_point(f, f.emitter_pos);
                if (pu.vel_off_const) {
                    pu.center =
                        pu.center + Vector3{pu.vel->offset_x.scalar, pu.vel->offset_y.scalar, pu.vel->offset_z.scalar};
                }
            }
            pu.substep_index = i;
            update_particles_prepared(ps, f, pu);
        }
        if (ps->playing && ps->emitting) {
            emit_step(ps, f, sp, sub_dt, distance);
        } else if (ps->playing) {
            advance_clock_only(ps, sub_dt);
        }
        check_finished(ps, &job.queue_stop_action);
        if (!ps->playing && ps->particles.empty()) break;
    }
}

struct PureBatch {
    std::vector<PureStepJob> jobs;
    std::vector<size_t> dispatch_order;
};
PureBatch g_pure_batch;
std::vector<SerialStepJob> g_serial_jobs;
std::vector<const ParticleSystem*> g_pending_sub_targets;
constexpr size_t kMinParallelSystems = 8;

void execute_pure_job(void* work, size_t index, uint32_t /*worker_id*/) {
    auto* batch = static_cast<PureBatch*>(work);
    run_pure_step_job(batch->jobs[batch->dispatch_order[index]]);
}

}  // namespace

void flush_culled_catchup(ParticleSystem* ps) { flush_culled_catchup_impl(ps, -1.0f); }

ParticleUpdateStats particle_update_stats() { return g_update_stats; }
void reset_particle_update_stats() { g_update_stats = {}; }
void set_particles_cull_for_test(int mode) { g_particles_cull_override = mode; }
void set_particles_parallel_for_test(int mode) { g_particles_parallel_override = mode; }

void step(ParticleSystem* ps, float dt) {
    if (ps && ps->culled_elapsed_time > 0.0f) flush_culled_catchup_impl(ps, -1.0f);
    if (ps && ps->needs_prewarm && dt > 0) {
        ps->needs_prewarm = false;
        if (ps->playing && ps->emitting && ps->cfg().main.prewarm && ps->cfg().main.looping && !ps->sub_emitter)
            prewarm(ps);
    }
    if (ps && ps->physics_state) ps->physics_state->clear_frame();
    step_impl(ps, dt, nullptr, nullptr, true);
    if (ps && !ps->is_destroyed() && ps->physics_state &&
        (!ps->physics_state->collision_notify_gos.empty() || ps->physics_state->trigger_callback_pending)) {
        dispatch_particle_physics_callbacks(ps->instance_id);
    }
}

size_t active_system_count() { return g_active.size(); }

const std::vector<ParticleSystem*>& nonempty_systems() { return g_nonempty; }

void sync_nonempty(ParticleSystem* ps) {
    if (!ps) return;
    ++ps->geometry_version;
    const bool nonempty = !ps->is_destroyed() && !ps->particles.empty();
    ps->has_nonzero_av = nonempty;
    set_listed_nonempty(ps, nonempty);
}

void update(float delta_time, float unscaled_delta_time, float max_step) {
    // Systems made since the last frame: Play On Awake for the active ones.
    // Fast-path steady-state frames when g_pending is empty without locking g_pending_mutex.
    if (g_pending_nonempty.load(std::memory_order_acquire)) {
        {
            std::lock_guard<platform::Mutex> lock(g_pending_mutex);
            g_pending_scratch.swap(g_pending);
            g_pending_nonempty.store(false, std::memory_order_release);
            for (ParticleSystem* ps : g_pending_scratch) {
                ps->pending = false;
                if (ps->pending_unreconciled) {
                    ps->pending_unreconciled = false;
                    g_pending_unreconciled.fetch_sub(1, std::memory_order_release);
                }
            }
        }
        std::vector<ParticleSystem*> defer_unattached;
        for (ParticleSystem* ps : g_pending_scratch) {
            if (simulated(ps)) {
                reconcile(ps);
            } else if (!ps->reconciled && !ps->is_destroyed() && !ps->persistent_asset && !ps->game_object) {
                // Made on a worker/loading thread before attachment: keep pending until attached or retired.
                defer_unattached.push_back(ps);
            }
        }
        g_pending_scratch.clear();
        if (!defer_unattached.empty()) {
            std::lock_guard<platform::Mutex> lock(g_pending_mutex);
            for (ParticleSystem* ps : defer_unattached) {
                if (!ps->reconciled && !ps->is_destroyed() && !ps->persistent_asset && !ps->pending) {
                    g_pending.push_back(ps);
                    ps->pending = true;
                    ps->pending_unreconciled = true;
                    g_pending_unreconciled.fetch_add(1, std::memory_order_release);
                }
            }
            if (!g_pending.empty()) g_pending_nonempty.store(true, std::memory_order_release);
        }
    }
    if (g_active.empty() && g_stop_actions.empty()) return;  // a game without live particles pays nothing more

    // A copy: a step can't change the list (stop actions wait), but reconcile() can drop the system it checks.
    if (g_max_sub_depth == 0) {
        g_active_scratch.assign(g_active.begin(), g_active.end());
    } else {
        // Parents before their sub-systems: by sub-emitter depth, in list order within one depth. Ordered before
        // stepping, so a depth a parent's step raises waits for the next frame instead of stepping a system twice.
        g_active_scratch.clear();
        for (uint8_t d = 0; d <= g_max_sub_depth; d++)
            for (ParticleSystem* ps : g_active)
                if (ps->sub_depth == d) g_active_scratch.push_back(ps);
    }

    const bool cull_on = particles_cull_enabled();
    bool cameras_built = false;
    g_pure_batch.jobs.clear();
    g_pure_batch.dispatch_order.clear();
    g_serial_jobs.clear();
    g_pending_sub_targets.clear();
    uint32_t order_seq = 0;

    for (ParticleSystem* ps : g_active_scratch) {
        if (ps->active_slot < 0 || !simulated(ps)) continue;
        reconcile(ps);
        if (!ps->was_active || ps->paused) continue;
        const bool is_sub =
            ps->sub_emitter || ps->sub_depth > 0 ||
            (!g_pending_sub_targets.empty() &&
             std::find(g_pending_sub_targets.begin(), g_pending_sub_targets.end(), ps) != g_pending_sub_targets.end());
        if (!is_sub && !ps->playing && ps->particles.empty() && ps->sub_instances.empty()) {
            if (ps->physics_state) ps->physics_state->clear_frame();
            ps->culled_elapsed_time = 0.0f;
            ps->has_frame_last_pos = false;
            ps->has_last_pos = false;
            continue;
        }
        const SystemConfig& cfg = ps->cfg();
        const MainModule& m = cfg.main;
        const float d = (m.use_unscaled_time ? unscaled_delta_time : delta_time) * m.simulation_speed;
        if (!(d > 0)) {
            if (ps->culled_elapsed_time > 0.0f) {
                bool visible = true;
                if (cull_on && !is_sub) {
                    const EffectiveCullMode cm = effective_cull_mode(ps);
                    if (cm != EffectiveCullMode::AlwaysSimulate) {
                        if (!cameras_built) {
                            build_cull_cameras(g_cull_cameras);
                            cameras_built = true;
                        }
                        if (!g_cull_cameras.empty()) {
                            const Transform* t0 = ps->game_object->transform();
                            const Vector3 pos0 = t0 ? fast_transform_pos(t0) : Vector3{0, 0, 0};
                            visible = system_visible_for_culling(ps, t0, pos0, g_cull_cameras);
                        }
                    }
                }
                if (visible) flush_culled_catchup_impl(ps, max_step);
            }
            continue;
        }
        if (cfg.sub_emitters && cfg.sub_emitters.raw()->enabled) {
            for (const SubEmitter& e : cfg.sub_emitters.raw()->emitters) {
                if (!e.system_id) continue;
                if (auto* sub = fast_object_cast<ParticleSystem>(find_object(e.system_id));
                    sub && !sub->is_destroyed() && sub != ps) {
                    g_pending_sub_targets.push_back(sub);
                }
            }
        }

        const Transform* t = ps->game_object->transform();
        const Vector3 pos = t ? fast_transform_pos(t) : Vector3{0, 0, 0};

        if (cull_on && !is_sub) {
            const EffectiveCullMode cm = effective_cull_mode(ps);
            if (cm != EffectiveCullMode::AlwaysSimulate) {
                if (!cameras_built) {
                    build_cull_cameras(g_cull_cameras);
                    cameras_built = true;
                }
                if (!g_cull_cameras.empty() && !system_visible_for_culling(ps, t, pos, g_cull_cameras)) {
                    if (ps->physics_state) ps->physics_state->clear_frame();
                    ps->has_frame_last_pos = false;
                    ps->has_last_pos = false;
                    if (cm == EffectiveCullMode::PauseAndCatchup) {
                        const float max_catchup = std::clamp(std::max(m.duration, 10.0f), 10.0f, 30.0f);
                        ps->culled_elapsed_time = std::min(ps->culled_elapsed_time + d, max_catchup);
                        ++g_update_stats.culled_catchup;
                    } else {
                        ps->culled_elapsed_time = 0.0f;
                        ++g_update_stats.culled_pause;
                    }
                    continue;
                }
            }
        }

        if (ps->culled_elapsed_time > 0.0f) {
            flush_culled_catchup_impl(ps, max_step);
            if (!is_sub && !ps->playing && ps->particles.empty() && ps->sub_instances.empty()) continue;
        }

        if (!is_sub && is_parallel_eligible(ps)) {
            if (ps->physics_state) ps->physics_state->clear_frame();
            const Vector3 start_pos = ps->has_frame_last_pos ? ps->frame_last_pos : pos;
            const Vector3 velocity = ps->has_frame_last_pos ? (pos - start_pos) * (1.0f / d) : Vector3{0, 0, 0};
            ps->frame_last_pos = pos;
            ps->has_frame_last_pos = true;
            int n = max_step > 0 ? int(std::ceil(d / max_step - 1e-4f)) : 1;
            n = std::clamp(n, 1, 8);
            const float sub_dt = d / float(n);

            PureStepJob job;
            const Vector3 first_pos = (n == 1) ? pos : (start_pos + (pos - start_pos) * (1.0f / float(n)));
            if (!make_frame_at(ps, job.frame, &first_pos, &job.space_follows_emitter)) continue;
            job.frame.step_dt = sub_dt;
            job.ps = ps;
            job.start_pos = start_pos;
            job.end_pos = pos;
            job.velocity = velocity;
            job.sub_dt = sub_dt;
            job.n = n;
            job.order = order_seq++;
            job.cost = uint32_t(ps->particles.size() + 1u) * uint32_t(n);
            g_pure_batch.jobs.push_back(job);
        } else {
            g_serial_jobs.push_back({ps, d, order_seq++});
        }
    }
    g_active_scratch.clear();

    const size_t pure_count = g_pure_batch.jobs.size();
    if (pure_count > 0) {
        const bool run_parallel =
            pure_count >= kMinParallelSystems && particles_parallel_enabled() && FrameWorkers::available();
        if (run_parallel) {
            g_pure_batch.dispatch_order.resize(pure_count);
            for (size_t i = 0; i < pure_count; ++i) g_pure_batch.dispatch_order[i] = i;
            // LPT scheduling: start heaviest particle systems first while keeping commit order deterministic.
            std::stable_sort(g_pure_batch.dispatch_order.begin(), g_pure_batch.dispatch_order.end(),
                             [](size_t a, size_t b) { return g_pure_batch.jobs[a].cost > g_pure_batch.jobs[b].cost; });
            ++g_update_stats.parallel_dispatches;
            g_update_stats.parallel_jobs += pure_count;
            FrameWorkers::dispatch(&g_pure_batch, pure_count, execute_pure_job);
        } else {
            g_update_stats.serial_jobs += pure_count;
            for (PureStepJob& job : g_pure_batch.jobs) run_pure_step_job(job);
        }
        // Main-thread post-pass: synchronize nonempty_systems() in deterministic original order.
        for (const PureStepJob& job : g_pure_batch.jobs) {
            set_listed_nonempty(job.ps, !job.ps->particles.empty());
        }
    }

    // Run non-pure serial systems and merge pure stop actions in deterministic original order.
    size_t pure_stop_cursor = 0;
    auto flush_pure_stops_before = [&](uint32_t limit_order) {
        while (pure_stop_cursor < pure_count && g_pure_batch.jobs[pure_stop_cursor].order < limit_order) {
            const PureStepJob& job = g_pure_batch.jobs[pure_stop_cursor++];
            if (job.queue_stop_action) queue_stop_action(job.ps);
        }
    };
    for (const SerialStepJob& sj : g_serial_jobs) {
        flush_pure_stops_before(sj.order);
        ParticleSystem* ps = sj.ps;
        if (!ps->playing && ps->particles.empty() && ps->sub_instances.empty()) {
            if (ps->physics_state) ps->physics_state->clear_frame();
            ps->has_frame_last_pos = false;
            ps->has_last_pos = false;
            continue;
        }
        ++g_update_stats.serial_jobs;
        const MainModule& m = ps->cfg().main;
        if (ps->needs_prewarm) {
            ps->needs_prewarm = false;
            if (ps->playing && ps->emitting && m.prewarm && m.looping && !ps->sub_emitter) prewarm(ps);
        }
        if (ps->physics_state) ps->physics_state->clear_frame();
        const Transform* t = ps->game_object->transform();
        const Vector3 pos = t ? fast_transform_pos(t) : Vector3{0, 0, 0};
        const Vector3 start_pos = ps->has_frame_last_pos ? ps->frame_last_pos : pos;
        const Vector3 velocity = ps->has_frame_last_pos ? (pos - start_pos) * (1.0f / sj.d) : Vector3{0, 0, 0};
        ps->frame_last_pos = pos;
        ps->has_frame_last_pos = true;
        int n = max_step > 0 ? int(std::ceil(sj.d / max_step - 1e-4f)) : 1;
        n = std::clamp(n, 1, 8);
        const float sub_dt = sj.d / float(n);
        if (n == 1) {
            step_impl(ps, sub_dt, &velocity, &pos, true);
        } else {
            step_substeps(ps, n, sub_dt, start_pos, pos, velocity);
        }
        if (ps->physics_state &&
            (!ps->physics_state->collision_notify_gos.empty() || ps->physics_state->trigger_callback_pending)) {
            g_physics_notify_systems.push_back(ps->instance_id);
        }
    }
    flush_pure_stops_before(UINT32_MAX);
    g_pure_batch.jobs.clear();
    g_pure_batch.dispatch_order.clear();
    g_serial_jobs.clear();

    run_particle_physics_callbacks();
    run_stop_actions();
}

HeapBytes identity_plays_memory() { return unordered_heap_bytes(g_identity_plays); }

HeapBytes mesh_shape_cache_memory() {
    HeapBytes h;
    for (const MeshShapeCache& c : g_mesh_shape_cache) {
        h.add(c.positions.capacity() * sizeof(Vector3));
        h.add(c.normals.capacity() * sizeof(Vector3));
        h.add(c.colors.capacity() * sizeof(Color));
        h.add(c.submesh_verts.capacity() * sizeof(uint32_t));
        h.add(c.tri_indices.capacity() * sizeof(uint32_t));
        h.add(c.tri_area_cdf.capacity() * sizeof(float));
        h.add(c.edge_len_cdf.capacity() * sizeof(float));
    }
    return h;
}

void forget_mesh_shape_cache(int32_t mesh_id) {
    if (!mesh_id) return;
    for (size_t i = 0; i < kMeshShapeCacheSlots; ++i) {
        if (g_mesh_shape_cache[i].mesh_id == mesh_id) {
            g_mesh_shape_cache[i] = MeshShapeCache{};
            g_mesh_shape_use[i] = 0;
        }
    }
}

void set_mesh_shape_cache_budget_for_test(size_t max_total_bytes) {
    g_mesh_shape_cache_budget_override = max_total_bytes;
}

void clear_mesh_shape_cache_for_test() {
    for (size_t i = 0; i < kMeshShapeCacheSlots; ++i) {
        g_mesh_shape_cache[i] = MeshShapeCache{};
        g_mesh_shape_use[i] = 0;
    }
}

}  // namespace radical::particles
