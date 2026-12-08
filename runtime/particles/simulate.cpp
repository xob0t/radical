// ParticleSystem playback and simulation (particles/particles.h).
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>

#include "core/log.h"
#include "particles/math.h"
#include "particles/internal.h"
#include "player/player.h"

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

bool make_frame_at(const ParticleSystem* ps, Frame& f, const Vector3* emitter_pos_override) {
    const GameObject* go = ps->game_object;
    const Transform* t = go ? go->transform() : nullptr;
    if (!t) return false;
    const MainModule& m = ps->cfg().main;
    f.emitter_pos = emitter_pos_override ? *emitter_pos_override : t->position();
    f.emitter_rot = Mat3::rotation(t->rotation());
    const Vector3 lossy = t->lossy_scale();
    switch (m.scaling_mode) {
        case 0: f.scale = lossy; f.shape_scale = lossy; break;                       // Hierarchy
        case 2: f.scale = {1, 1, 1}; f.shape_scale = lossy; break;                   // Shape
        default: f.scale = t->local_scale; f.shape_scale = t->local_scale; break;    // Local
    }
    const Mat3 emitter_linear = f.emitter_rot * Mat3::diagonal(f.scale);
    const Transform* custom = nullptr;
    if (m.simulation_space == 2 && m.custom_space_id) {
        Object* o = find_object(m.custom_space_id);
        custom = dynamic_cast<Transform*>(o);
        if (custom && custom->is_destroyed()) custom = nullptr;
    }
    if (m.simulation_space == 1) {  // World
        f.space_pos = {0, 0, 0};
        f.space_rot = Mat3();
        f.space_scale = {1, 1, 1};
        f.local_to_sim = emitter_linear;
        f.world_to_sim = Mat3();
        f.space_is_identity = true;
    } else if (custom) {  // Custom: the custom Transform's position and rotation
        f.space_pos = custom->position();
        f.space_rot = Mat3::rotation(custom->rotation());
        f.space_scale = {1, 1, 1};
        const Mat3 inv_rot = f.space_rot.transposed();
        f.local_to_sim = inv_rot * emitter_linear;
        f.world_to_sim = inv_rot;
        f.space_is_identity = false;
    } else {  // Local (and Custom without its Transform)
        f.space_pos = f.emitter_pos;
        f.space_rot = f.emitter_rot;
        f.space_scale = f.scale;
        f.local_to_sim = Mat3();
        f.world_to_sim = Mat3::diagonal(safe_inv(f.scale)) * f.emitter_rot.transposed();
        f.space_is_identity = false;
    }
    return true;
}

}  // namespace

bool make_frame(const ParticleSystem* ps, Frame& f) { return make_frame_at(ps, f, nullptr); }

Vector3 world_to_sim_point(const Frame& f, Vector3 wp) {
    Vector3 d = f.space_rot.transposed() * (wp - f.space_pos);
    return mul(d, safe_inv(f.space_scale));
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
    kSaltNoiseStrength, kSaltGravity,
};

Rand g_auto_seed;
bool g_auto_seed_init = false;

uint32_t next_auto_seed() {
    if (!g_auto_seed_init) {
        g_auto_seed.seed(0x5eed1234u);
        g_auto_seed_init = true;
    }
    return g_auto_seed.next();
}

// --- Noise --------------------------------------------------------------------------------------------------------

float lattice(int32_t x, int32_t y, uint32_t salt) {
    uint32_t h = uint32_t(x) * 0x8da6b343u ^ uint32_t(y) * 0xd8163841u ^ salt * 0xcb1ab31fu;
    h ^= h >> 13;
    h *= 0x85ebca6bu;
    h ^= h >> 16;
    return float(h & 0xffffu) * (2.0f / 65535.0f) - 1.0f;
}

float value_noise(float x, float y, uint32_t salt) {
    const float fx = std::floor(x), fy = std::floor(y);
    const int32_t ix = int32_t(fx), iy = int32_t(fy);
    float u = x - fx, v = y - fy;
    u = u * u * (3 - 2 * u);
    v = v * v * (3 - 2 * v);
    const float a = lattice(ix, iy, salt), b = lattice(ix + 1, iy, salt);
    const float c = lattice(ix, iy + 1, salt), d = lattice(ix + 1, iy + 1, salt);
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

float fbm_precomputed(const NoiseModule& n, int oct, float norm, float x, float y, uint32_t salt) {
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
bool is_identity_mat3(const Mat3& m) {
    return m.c0.x == 1.0f && m.c0.y == 0.0f && m.c0.z == 0.0f &&
           m.c1.x == 0.0f && m.c1.y == 1.0f && m.c1.z == 0.0f &&
           m.c2.x == 0.0f && m.c2.y == 0.0f && m.c2.z == 1.0f;
}

// --- Shapes -------------------------------------------------------------------------------------------------------

Vector3 random_unit(Rand& r) {
    const float z = r.value() * 2 - 1;
    const float a = r.value() * 2 * kPi;
    const float s = std::sqrt(std::max(0.0f, 1 - z * z));
    return {s * std::cos(a), s * std::sin(a), z};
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
        Quaternion q{0, 0, 0, std::cos(h)};
        (&q.x)[a] = std::sin(h);
        return q;
    };
    return axis(e.y, 1) * axis(e.x, 0) * axis(e.z, 2);
}

// A point and direction of the shape in emitter space (before the emitter's scale).
void sample_shape(ParticleSystem* ps, Rand& r, int32_t index, int32_t count, Vector3& pos, Vector3& dir) {
    const ShapeModule& s = ps->cfg().shape;
    pos = {0, 0, 0};
    dir = {0, 0, 1};
    if (!s.enabled) return;
    const float radius = s.radius.value;
    const float thick = std::clamp(s.radius_thickness, 0.0f, 1.0f);
    // A radius fraction, uniform over the shell's area (dim 2) or volume (dim 3) between 1 - thickness and 1.
    auto radial_fraction = [&](int dim, bool shell) {
        if (shell) return 1.0f;
        const float u = s.radius.mode == 0 ? r.value() : multi_mode(s.radius, r, ps, index, count);
        const float inner = std::pow(1 - thick, float(dim));
        return std::pow(inner + (1 - inner) * u, 1.0f / float(dim));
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
            const float ca = std::cos(a), sa = std::sin(a);
            const float tilt = std::clamp(s.angle, 0.0f, 90.0f) * kDeg2Rad * f;
            dir = {ca * std::sin(tilt), sa * std::sin(tilt), std::cos(tilt)};
            pos = {ca * radius * f, sa * radius * f, 0};
            if (s.type == kConeVolume || s.type == kConeVolumeShell) pos = pos + dir * (s.length * r.value());
            break;
        }
        case kCircle:
        case kCircleEdge: {
            const float a = arc_angle();
            const float f = radial_fraction(2, s.type == kCircleEdge);
            const Vector3 d{std::cos(a), std::sin(a), 0};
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
            const Vector3 ring{std::cos(a), std::sin(a), 0};
            const float b = r.value() * 2 * kPi;
            const float tube = s.donut_radius * radial_fraction(2, false);
            const Vector3 off = ring * (std::cos(b) * tube) + Vector3{0, 0, std::sin(b) * tube};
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
            const render::Sprite* sp = nullptr;
            if (s.type == kSprite && s.sprite_id) {
                sp = dynamic_cast<const render::Sprite*>(find_object(s.sprite_id));
            } else if (s.sprite_renderer_id) {
                if (auto* sr = dynamic_cast<const render::SpriteRenderer*>(find_object(s.sprite_renderer_id)))
                    sp = sr->sprite;
            }
            if (sp && !sp->is_destroyed()) {
                const float ppu = sp->pixels_per_unit > 0 ? sp->pixels_per_unit : 100.0f;
                const float w = sp->rect.width / ppu, h = sp->rect.height / ppu;
                pos = {(r.value() - sp->pivot_norm.x) * w, (r.value() - sp->pivot_norm.y) * h, 0};
            }
            dir = {0, 0, 1};
            break;
        }
        default: break;  // mesh shapes: the emitter's origin
    }
    // The shape's own transform.
    const bool identity_rot = s.rotation.x == 0 && s.rotation.y == 0 && s.rotation.z == 0;
    pos = mul(pos, s.scale);
    if (!identity_rot) {
        const Mat3 rot = Mat3::rotation(euler_deg(s.rotation));
        pos = rot * pos;
        dir = rot * dir;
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

void spawn(ParticleSystem* ps, const Frame& f, float tn, float age, int32_t index, int32_t count,
           const Vector3* world_origin, uint32_t inherit_color, const Vector3* inherit_size);

// What a sub-emitter passes on from its parent particle.
struct SubSource {
    Vector3 from, to;  // world positions at the start and end of the step
    float step_dt;     // the step's length (ages of what is emitted)
    uint32_t seed;
    uint32_t color;    // 0xffffffff: none
    Vector3 size;      // x < 0: none
};

// Emits what the sub-system's schedule has in [prev, now) of its time, placed along the source's path.
void run_schedule(ParticleSystem* sub, const Frame& sf, float prev, float now, const SubSource& src) {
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
        spawn(sub, sf, tn, src.step_dt * (1 - frac), k, n, &origin, src.color, size);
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

// The sub-systems of a parent's sub-emitters of one type, resolved once per step.
struct SubTarget {
    ParticleSystem* sys;
    const SubEmitter* entry;
    Frame frame;
};

int resolve_subs(ParticleSystem* parent, int32_t type, SubTarget* out, int max) {
    const SystemConfig& c = parent->cfg();
    if (!c.sub_emitters || !c.sub_emitters.raw()->enabled) return 0;
    int n = 0;
    for (const SubEmitter& e : c.sub_emitters.raw()->emitters) {
        if (n >= max) break;
        if (e.type != type || !e.system_id) continue;
        auto* sub = dynamic_cast<ParticleSystem*>(find_object(e.system_id));
        if (!sub || sub->is_destroyed() || sub == parent || !sub->game_object || sub->persistent_asset) continue;
        sub->sub_emitter = true;
        out[n].sys = sub;
        out[n].entry = &e;
        if (!make_frame(sub, out[n].frame)) continue;
        n++;
    }
    return n;
}

bool chosen(const SubEmitter& e, uint32_t seed, int index) {
    return e.probability >= 1 || rand01(seed, 0x50bu + uint32_t(index)) < e.probability;
}

SubSource source_of(const Particle& p, Vector3 from, Vector3 to, float dt, const SubEmitter& e) {
    return {from, to, dt, p.seed ^ (uint32_t(e.system_id) * 0x9e3779b9u),
            (e.properties & 1) ? p.start_color : 0xffffffffu,
            (e.properties & 2) ? p.start_size : Vector3{-1, -1, -1}};
}

// A particle died: its death sub-emitters start at its position (their time-0 bursts at once).
void start_death_subs(SubTarget* subs, int n, const Particle& p, Vector3 wp) {
    constexpr float kStart = 1e-6f;
    for (int i = 0; i < n; i++) {
        if (!chosen(*subs[i].entry, p.seed, 100 + i)) continue;
        ParticleSystem* sub = subs[i].sys;
        const SubSource src = source_of(p, wp, wp, 0, *subs[i].entry);
        run_schedule(sub, subs[i].frame, 0, kStart, src);
        if (sub->sub_instances.size() < kMaxSubInstances)
            sub->sub_instances.push_back({wp, kStart, src.seed, src.color, src.size});
    }
}

// A sub-system's running death sub-emitters advance by dt; finished ones (past one duration) are dropped.
void step_sub_instances(ParticleSystem* ps, const Frame& f, float dt) {
    std::vector<SubInstance>& v = ps->sub_instances;
    if (v.empty()) return;
    const float dur = std::max(ps->cfg().main.duration, 1e-4f);
    for (size_t i = 0; i < v.size();) {
        SubInstance& in = v[i];
        const SubSource src{in.world_pos, in.world_pos, dt, in.seed, in.color, in.size};
        const float prev = in.time;
        in.time += dt;
        run_schedule(ps, f, prev, std::min(in.time, dur), src);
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
void spawn(ParticleSystem* ps, const Frame& f, float tn, float age, int32_t index, int32_t count,
           const Vector3* world_origin, uint32_t inherit_color, const Vector3* inherit_size) {
    const SystemConfig& c = ps->cfg();
    const MainModule& m = c.main;
    if (ps->particle_count() >= m.max_particles) return;
    Rand& r = ps->rng;
    Particle p;
    p.seed = r.next();
    const float life = m.start_lifetime.eval(tn, r.value());
    if (!(life > 0)) return;
    Vector3 spos, sdir;
    sample_shape(ps, r, index, count, spos, sdir);
    const float speed = m.start_speed.eval(tn, r.value());
    if (m.size3d) {
        p.start_size = {m.start_size.eval(tn, r.value()), m.start_size_y.eval(tn, r.value()),
                        m.start_size_z.eval(tn, r.value())};
    } else {
        const float s = m.start_size.eval(tn, r.value());
        p.start_size = {s, s, s};
    }
    if (inherit_size) p.start_size = mul(p.start_size, *inherit_size);
    p.rotation = m.start_rotation.eval(tn, r.value());
    if (c.shape.enabled && c.shape.align_to_direction) p.rotation += std::atan2(sdir.x, sdir.y);
    Color col = m.start_color.eval(tn, r.value());
    if (inherit_color != 0xffffffffu) col = mul_color(col, inherit_color);
    p.start_color = pack_color(col);
    p.angular_velocity = 0;
    p.start_lifetime = life;
    p.lifetime = life;
    p.fresh = true;

    // Position: the shape point (scaled per scaling mode) at the emitter, in world, then into sim space. Outside local
    // space the emitter is where it was at the particle's birth within the step (a moving emitter leaves a trail).
    const Vector3 local = mul(spos, f.shape_scale);
    Vector3 origin = f.emitter_pos;
    if (world_origin) {
        origin = *world_origin;
    } else if (m.simulation_space != 0 && f.step_dt > 0) {
        const float frac = std::clamp(1 - age / f.step_dt, 0.0f, 1.0f);
        origin = f.prev_emitter_pos + (f.emitter_pos - f.prev_emitter_pos) * frac;
    }
    Vector3 wp = f.emitter_rot * local + origin;
    p.position = world_to_sim_point(f, wp);
    p.velocity = f.local_to_sim * (sdir * speed);
    if (c.inherit_velocity && c.inherit_velocity.raw()->enabled && !world_origin) {
        const float k = c.inherit_velocity.raw()->curve.eval(tn, r.value());
        p.velocity = p.velocity + f.world_to_sim * (ps->emitter_velocity * k);
    }
    p.animated_velocity = {0, 0, 0};
    if (flipped(p, m.flip_rotation)) p.rotation = -p.rotation;
    // Spread across the step: move it on by its age, as if born earlier.
    if (age > 0) {
        p.position = p.position + p.velocity * age;
        p.lifetime -= age;
        if (!(p.lifetime > 0)) return;
    }
    grow_pool(ps, m.max_particles);
    ps->particles.push_back(p);
    if (ps->nonempty_slot < 0) set_listed_nonempty(ps, true);
    ps->emitted_total++;
}

// Emission over [t0, t1] of the cycle: rate over time and distance, and bursts.
// `tail`: the step's time after t1 (a looping system's later cycle), added to every age.
void emit_range(ParticleSystem* ps, const Frame& f, float t0, float t1, float distance, float tail) {
    const SystemConfig& c = ps->cfg();
    const EmissionModule& e = c.emission;
    if (!e.enabled || ps->sub_emitter) return;
    const float dur = std::max(c.main.duration, 1e-4f);
    const float span = t1 - t0;
    const float tn = std::clamp(t0 / dur, 0.0f, 1.0f);
    if (span > 0) {
        const float rate = e.rate_over_time.eval(tn, ps->rng.value());
        ps->rate_accum += double(std::max(0.0f, rate)) * span;
        const int32_t n = int32_t(ps->rate_accum + kAccumSlack);
        ps->rate_accum -= n;
        for (int32_t k = 0; k < n; k++)
            spawn(ps, f, tn, tail + span * (float(k) + 0.5f) / float(n), k, n, nullptr, 0xffffffffu, nullptr);
    }
    if (distance > 0) {
        const float rate = e.rate_over_distance.eval(tn, ps->rng.value());
        ps->distance_accum += double(std::max(0.0f, rate)) * distance;
        const int32_t n = int32_t(ps->distance_accum + kAccumSlack);
        ps->distance_accum -= n;
        for (int32_t k = 0; k < n; k++)
            spawn(ps, f, tn, tail + span * (float(k) + 0.5f) / float(n), k, n, nullptr, 0xffffffffu, nullptr);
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
            const int32_t n = int32_t(std::max(0.0f, bu.count.eval(at / dur, ps->rng.value())));
            for (int32_t k = 0; k < n; k++)
                spawn(ps, f, at / dur, tail + std::max(0.0f, t1 - at), k, n, nullptr, 0xffffffffu, nullptr);
        }
    }
}

// --- Particle update ----------------------------------------------------------------------------------------------

void update_particles(ParticleSystem* ps, const Frame& f, float dt) {
    if (ps->particles.empty()) return;
    const SystemConfig& c = ps->cfg();
    const float dur = std::max(c.main.duration, 1e-4f);
    const float tsys = std::clamp(ps->time / dur, 0.0f, 1.0f);
    // Gravity: per particle when random between two values (fixed by its seed), else one value for the step.
    const MinMaxCurve& gm = c.main.gravity_modifier;
    const bool gravity_random = gm.mode == kTwoConstants || gm.mode == kTwoCurves;
    const float gravity_fixed = gravity_random ? 0 : gm.eval(tsys, 0);
    const bool gravity_on = gravity_random || gravity_fixed != 0;
    const Vector3 gravity_unit = gravity_on ? (f.world_to_sim * Vector3{0, -9.81f, 0}) : Vector3{0, 0, 0};
    const Vector3 gravity_fixed_step = (!gravity_random && gravity_on) ? (gravity_unit * (gravity_fixed * dt))
                                                                       : Vector3{0, 0, 0};
    const VelocityModule& vel = c.velocity.get();
    const LimitVelocityModule& lim = c.limit_velocity.get();
    const ForceModule& force = c.force.get();
    const NoiseModule& noise = c.noise.get();
    const RotationModule& rot = c.rotation.get();
    const RotationBySpeedModule& rbs = c.rotation_by_speed.get();
    SubTarget birth[4], death[4];
    const int n_birth = resolve_subs(ps, 0, birth, 4);
    const int n_death = resolve_subs(ps, 2, death, 4);

    // Hoist per-system module invariants out of the particle loop.
    const Mat3 vel_to_sim = vel.world_space ? f.world_to_sim : f.local_to_sim;
    const bool vel_to_sim_id = vel.enabled && is_identity_mat3(vel_to_sim);
    const bool vel_has_lin = vel.enabled && (!is_const_zero(vel.x) || !is_const_zero(vel.y) || !is_const_zero(vel.z));
    const bool vel_lin_const =
        vel_has_lin && vel.x.mode == kConstant && vel.y.mode == kConstant && vel.z.mode == kConstant;
    const Vector3 vel_const_av =
        vel_lin_const ? (vel_to_sim_id ? Vector3{vel.x.scalar, vel.y.scalar, vel.z.scalar}
                                       : vel_to_sim * Vector3{vel.x.scalar, vel.y.scalar, vel.z.scalar})
                      : Vector3{0, 0, 0};
    const bool vel_has_orb =
        vel.enabled && (!is_const_zero(vel.orbital_x) || !is_const_zero(vel.orbital_y) || !is_const_zero(vel.orbital_z));
    const bool vel_has_rad = vel.enabled && !is_const_zero(vel.radial);
    const bool vel_has_off =
        (vel_has_orb || vel_has_rad) &&
        (!is_const_zero(vel.offset_x) || !is_const_zero(vel.offset_y) || !is_const_zero(vel.offset_z));
    const bool vel_has_spd = vel.enabled && !is_const_one(vel.speed_modifier);
    const bool vel_spd_const = vel_has_spd && vel.speed_modifier.mode == kConstant;
    const float vel_const_spd = vel_spd_const ? vel.speed_modifier.scalar : 1.0f;
    // Orbits and radial speed turn about the emitter (plus the module's offset), in sim space.
    const Vector3 center = (vel_has_orb || vel_has_rad) ? world_to_sim_point(f, f.emitter_pos) : Vector3{0, 0, 0};

    const Mat3 force_to_sim = force.world_space ? f.world_to_sim : f.local_to_sim;
    const float limit_dampen = lim.enabled ? 1 - std::pow(1 - std::clamp(lim.dampen, 0.0f, 1.0f), dt * 30.0f) : 0;

    const float noise_scroll = noise.enabled ? noise.scroll_speed.eval(tsys, 0.5f) * ps->total_time : 0;
    const int noise_oct = noise.enabled ? std::clamp(noise.octaves, 1, 4) : 1;
    const float noise_norm = noise.enabled ? fbm_norm(noise, noise_oct) : 1.0f;
    const bool noise_str_const = noise.enabled && noise.strength.mode == kConstant;
    const bool noise_stry_const = noise.enabled && (!noise.separate_axes ? noise_str_const : noise.strength_y.mode == kConstant);
    const bool noise_amt_const = noise.enabled && noise.position_amount.mode == kConstant;
    const float noise_str_val = noise_str_const ? noise.strength.scalar : 0.0f;
    const float noise_stry_val = noise_stry_const ? (noise.separate_axes ? noise.strength_y.scalar : noise_str_val) : 0.0f;
    const float noise_amt_val = noise_amt_const ? noise.position_amount.scalar : 0.0f;

    const float flip_rotation = c.main.flip_rotation;
    const bool has_av = vel_has_lin || vel_has_rad || noise.enabled;
    const bool need_t =
        force.enabled || lim.enabled || rot.enabled ||
        (vel_has_lin && !vel_lin_const) || vel_has_off || vel_has_orb || vel_has_rad ||
        (vel_has_spd && !vel_spd_const) ||
        (noise.enabled && (!noise_str_const || !noise_stry_const || !noise_amt_const));

    std::vector<Particle>& v = ps->particles;
    for (size_t i = 0; i < v.size();) {
        Particle& p = v[i];
        const float age_before = (n_birth && !p.fresh) ? (p.start_lifetime - p.lifetime) : 0.0f;
        p.fresh = false;
        p.lifetime -= dt;
        if (!(p.lifetime > 0)) {
            if (n_death) start_death_subs(death, n_death, p, f.to_world(p.position));
            p = v.back();
            v.pop_back();
            continue;
        }
        const Vector3 pos_before = p.position;
        const float t = need_t ? std::clamp(1 - p.lifetime / p.start_lifetime, 0.0f, 1.0f) : 0.0f;
        const uint32_t s = p.seed;
        if (gravity_on) {
            if (gravity_random) {
                const float g = gm.eval(tsys, rand01(s, kSaltGravity));
                p.velocity = p.velocity + gravity_unit * (g * dt);
            } else {
                p.velocity = p.velocity + gravity_fixed_step;
            }
        }
        if (force.enabled) {
            const Vector3 fv{force.x.eval(t, force.x.needs_random() ? rand01(s, kSaltForceX) : 0.0f),
                             force.y.eval(t, force.y.needs_random() ? rand01(s, kSaltForceY) : 0.0f),
                             force.z.eval(t, force.z.needs_random() ? rand01(s, kSaltForceZ) : 0.0f)};
            p.velocity = p.velocity + (force_to_sim * fv) * dt;
        }
        Vector3 av{0, 0, 0};
        float speed_mod = vel_const_spd;
        if (vel.enabled) {
            if (vel_has_lin) {
                if (vel_lin_const) {
                    av = vel_const_av;
                } else {
                    const Vector3 lin{vel.x.eval(t, vel.x.needs_random() ? rand01(s, kSaltVelX) : 0.0f),
                                      vel.y.eval(t, vel.y.needs_random() ? rand01(s, kSaltVelY) : 0.0f),
                                      vel.z.eval(t, vel.z.needs_random() ? rand01(s, kSaltVelZ) : 0.0f)};
                    av = vel_to_sim_id ? lin : vel_to_sim * lin;
                }
            }
            if (vel_has_orb || vel_has_rad) {
                Vector3 ctr = center;
                if (vel_has_off) {
                    ctr = ctr + Vector3{vel.offset_x.eval(t, 0.5f), vel.offset_y.eval(t, 0.5f),
                                        vel.offset_z.eval(t, 0.5f)};
                }
                if (vel_has_orb) {
                    const float ox = vel.orbital_x.eval(t, vel.orbital_x.needs_random() ? rand01(s, kSaltOrbX) : 0.0f);
                    const float oy = vel.orbital_y.eval(t, vel.orbital_y.needs_random() ? rand01(s, kSaltOrbY) : 0.0f);
                    const float oz = vel.orbital_z.eval(t, vel.orbital_z.needs_random() ? rand01(s, kSaltOrbZ) : 0.0f);
                    if (ox != 0 || oy != 0 || oz != 0) {
                        Vector3 rel = p.position - ctr;
                        auto turn = [&](float a, int axis) {
                            if (a == 0) return;
                            const float ca = std::cos(a * dt), sa = std::sin(a * dt);
                            float* q = &rel.x;
                            const int i0 = (axis + 1) % 3, i1 = (axis + 2) % 3;
                            const float a0 = q[i0], a1 = q[i1];
                            q[i0] = a0 * ca - a1 * sa;
                            q[i1] = a0 * sa + a1 * ca;
                        };
                        turn(ox, 0);
                        turn(oy, 1);
                        turn(oz, 2);
                        p.position = ctr + rel;
                    }
                }
                if (vel_has_rad) {
                    const float radial = vel.radial.eval(t, vel.radial.needs_random() ? rand01(s, kSaltRadial) : 0.0f);
                    if (radial != 0) {
                        const Vector3 out = p.position - ctr;
                        const float len = length(out);
                        if (len > 1e-6f) av = av + out * (radial / len);
                    }
                }
            }
            if (vel_has_spd && !vel_spd_const) {
                speed_mod = vel.speed_modifier.eval(
                    t, vel.speed_modifier.needs_random() ? rand01(s, kSaltSpeedMod) : 0.0f);
            }
        }
        if (lim.enabled) {
            const float speed = length(p.velocity);
            const float limit = lim.magnitude.eval(t, lim.magnitude.needs_random() ? rand01(s, kSaltLimit) : 0.0f);
            if (speed > limit && speed > 0) {
                const float target = speed - (speed - limit) * limit_dampen;
                p.velocity = p.velocity * (target / speed);
            }
            const float drag = lim.drag.eval(t, lim.drag.needs_random() ? rand01(s, kSaltDrag) : 0.0f);
            if (drag > 0) {
                float k = drag;
                if (lim.multiply_drag_by_size) k *= std::max(p.start_size.x, p.start_size.y);
                if (lim.multiply_drag_by_velocity) k *= length(p.velocity);
                p.velocity = p.velocity * std::max(0.0f, 1 - k * dt);
            }
        }
        if (noise.enabled) {
            const float strength =
                noise_str_const ? noise_str_val
                                : noise.strength.eval(t, noise.strength.needs_random() ? rand01(s, kSaltNoiseStrength)
                                                                                       : 0.0f);
            const float sy =
                noise_stry_const
                    ? noise_stry_val
                    : (noise.separate_axes
                           ? noise.strength_y.eval(t, noise.strength_y.needs_random() ? rand01(s, kSaltNoiseStrength)
                                                                                      : 0.0f)
                           : strength);
            const float amount = noise_amt_const ? noise_amt_val : noise.position_amount.eval(t, 0.5f);
            if (amount != 0.0f && (strength != 0.0f || sy != 0.0f)) {
                const float fq = noise.frequency;
                const float nx = p.position.x * fq + noise_scroll, ny = p.position.y * fq;
                if (strength != 0.0f)
                    av.x += fbm_precomputed(noise, noise_oct, noise_norm, nx, ny, 17u) * strength * amount;
                if (sy != 0.0f)
                    av.y += fbm_precomputed(noise, noise_oct, noise_norm, nx + 31.4f, ny + 47.2f, 29u) * sy * amount;
            }
        }
        p.animated_velocity = av;
        if (has_av) {
            p.position = p.position + (p.velocity + av) * (speed_mod * dt);
        } else {
            p.position = p.position + p.velocity * (speed_mod * dt);
        }
        float angular = p.angular_velocity;
        if (rot.enabled) angular += rot.z.eval(t, rot.z.needs_random() ? rand01(s, kSaltRot) : 0.0f);
        if (rbs.enabled) {
            const float speed = has_av ? length(p.velocity + av) : length(p.velocity);
            const float span = rbs.range.y - rbs.range.x;
            const float fr = span > 0 ? std::clamp((speed - rbs.range.x) / span, 0.0f, 1.0f) : 0;
            angular += rbs.z.eval(fr, rbs.z.needs_random() ? rand01(s, kSaltRotSpeed) : 0.0f);
        }
        if (angular != 0) p.rotation += (flipped(p, flip_rotation) ? -angular : angular) * dt;
        if (n_birth) {
            // Birth sub-emitters follow the particle: their schedule over its age, along its path this step.
            const Vector3 from = f.to_world(pos_before), to = f.to_world(p.position);
            const float age_now = p.start_lifetime - p.lifetime;
            for (int k = 0; k < n_birth; k++) {
                if (!chosen(*birth[k].entry, s, k)) continue;
                run_schedule(birth[k].sys, birth[k].frame, age_before, age_now,
                             source_of(p, from, to, dt, *birth[k].entry));
            }
        }
        i++;
    }
    if (v.empty() && ps->particles.empty()) set_listed_nonempty(ps, false);
}

struct StopAction {
    int32_t ps_id;
    int32_t action;
    uint32_t generation;  // the system's Play generation when it stopped
};
std::vector<StopAction> g_stop_actions, g_stop_scratch;

void queue_stop_action(ParticleSystem* ps) {
    if (ps->sub_emitter) return;
    const int32_t action = ps->cfg().main.stop_action;
    if (action != 0) g_stop_actions.push_back({ps->instance_id, action, ps->generation});
}

// The system finished: no particles and nothing more to emit.
void check_finished(ParticleSystem* ps) {
    if (!ps->playing || ps->emitting || ps->paused || !ps->particles.empty()) return;
    ps->playing = false;
    queue_stop_action(ps);
}

void run_stop_actions() {
    if (g_stop_actions.empty()) return;
    g_stop_scratch.swap(g_stop_actions);  // actions may stop other systems: they queue for the next frame
    for (const StopAction& a : g_stop_scratch) {
        auto* ps = dynamic_cast<ParticleSystem*>(find_object(a.ps_id));
        if (!ps || ps->is_destroyed() || !ps->game_object || ps->game_object->is_destroyed()) continue;
        // Played again (Stop then Play in one frame, a pooled effect reactivated) or alive again: not stopped.
        if (ps->generation != a.generation || ps->playing || !ps->particles.empty()) continue;
        GameObject* go = ps->game_object;
        switch (a.action) {
            case 1: player::set_active(go, false); break;
            case 2: player::destroy(go); break;
            case 3: player::send_physics_message(go, "OnParticleSystemStopped", nullptr); break;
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
    ps->rng.seed(c.main.auto_random_seed ? next_auto_seed() : c.main.random_seed);
    ps->delay_left = std::max(0.0f, c.main.start_delay.eval(0, ps->rng.value()));
    ps->emitted_total = 0;
    ps->generation++;
    // Do not snapshot the Transform here: pooled and instantiated objects are routinely activated
    // (Play On Awake) or Play()'d before the caller sets transform.position. The first simulation
    // step establishes the emitter's baseline position so initial placement is not treated as motion.
    ps->has_last_pos = false;
    ps->has_frame_last_pos = false;
}

// Advance the emitter's clock by dt and emit; wraps or ends the cycle.
void emit_step(ParticleSystem* ps, const Frame& f, float dt, float distance) {
    const SystemConfig& c = ps->cfg();
    float t = dt;
    if (ps->delay_left > 0) {
        const float use = std::min(ps->delay_left, t);
        ps->delay_left -= use;
        t -= use;
        if (t <= 0) return;
    }
    ps->total_time += t;
    const float dur = std::max(c.main.duration, 1e-4f);
    float t0 = ps->time, t1 = ps->time + t;
    const float dist_per_sec = t > 0 ? distance / t : 0;
    for (int guard = 0; guard < 64; guard++) {
        const float end = std::min(t1, dur);
        emit_range(ps, f, t0, end, dist_per_sec * (end - t0), std::max(0.0f, t1 - end));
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
std::mutex g_pending_mutex;  // systems may be made by a loading thread
std::atomic<size_t> g_pending_unreconciled{0};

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
        std::lock_guard<std::mutex> lock(g_pending_mutex);
        g_pending.erase(std::remove(g_pending.begin(), g_pending.end(), ps), g_pending.end());
        ps->pending = false;
        if (ps->pending_unreconciled) {
            ps->pending_unreconciled = false;
            g_pending_unreconciled.fetch_sub(1, std::memory_order_release);
        }
    }
}

bool simulated(const ParticleSystem* ps) {
    return ps && !ps->is_destroyed() && !ps->persistent_asset && ps->game_object &&
           !ps->game_object->persistent_asset && !ps->game_object->is_destroyed();
}

void prewarm(ParticleSystem* ps) {
    const SystemConfig& c = ps->cfg();
    const float dur = std::max(c.main.duration, 1e-4f);
    const int steps = std::clamp(int(std::ceil(dur * 20)), 1, 200);
    const float d = dur / float(steps);
    ps->delay_left = 0;  // a prewarmed system ignores its start delay
    for (int i = 0; i < steps; i++) step(ps, d);
    ps->has_last_pos = false;
    ps->has_frame_last_pos = false;
}

}  // namespace

// --- ParticleSystem -----------------------------------------------------------------------------------------------

ParticleSystem::ParticleSystem() : Component(ClassID::ParticleSystem, DeferRegister{}) {
    config = std::make_shared<SystemConfig>();
    {
        std::lock_guard<std::mutex> lock(g_pending_mutex);
        g_pending.push_back(this);
        pending = true;
        pending_unreconciled = true;
        g_pending_unreconciled.fetch_add(1, std::memory_order_release);
    }
    register_object();
}

ParticleSystem::~ParticleSystem() {
    begin_destroy();
    unlink_cached_renderer();
    forget(this);
}

void ParticleSystem::on_retire() {
    unlink_cached_renderer();
    forget(this);
    particles.clear();
    particles.shrink_to_fit();
    sub_instances.clear();
    Component::on_retire();
}

SystemConfig& ParticleSystem::edit() {
    if (!config) config = std::make_shared<SystemConfig>();
    if (config.use_count() > 1) config = std::make_shared<SystemConfig>(*config);
    return *config;
}

void reset_auto_seed(uint32_t seed) {
    g_auto_seed.seed(seed);
    g_auto_seed_init = true;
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

// Whether a ParticleSystem above `ps` lists it among its sub-emitters (Unity never plays those on their own).
bool listed_as_sub_emitter(const ParticleSystem* ps) {
    const Transform* t = ps->game_object ? ps->game_object->transform() : nullptr;
    for (t = t ? t->parent : nullptr; t; t = t->parent) {
        if (!t->game_object) continue;
        for (const Component* c : t->game_object->components) {
            if (!c || c->class_id != ClassID::ParticleSystem) continue;
            const auto& subs = static_cast<const ParticleSystem*>(c)->cfg().sub_emitters;
            if (!subs) continue;
            for (const SubEmitter& e : subs.raw()->emitters)
                if (e.system_id == ps->instance_id) return true;
        }
    }
    return false;
}

}  // namespace

void reconcile(ParticleSystem* ps) {
    if (!simulated(ps)) return;
    const bool now = player::active_in_hierarchy(ps->game_object);
    if (!ps->reconciled) {
        ps->reconciled = true;
        if (ps->pending) {
            std::lock_guard<std::mutex> lock(g_pending_mutex);
            if (ps->pending_unreconciled) {
                ps->pending_unreconciled = false;
                g_pending_unreconciled.fetch_sub(1, std::memory_order_release);
            }
        }
        ps->sub_emitter = listed_as_sub_emitter(ps);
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
        // Deactivation stops and clears, as Unity's does.
        ps->playing = ps->emitting = ps->paused = false;
        ps->needs_prewarm = false;
        ps->particles.clear();
        set_listed_nonempty(ps, false);
        ps->sub_instances.clear();
        ps->time = 0;
        ps->has_last_pos = false;
        ps->has_frame_last_pos = false;
    }
}

bool has_unreconciled() { return g_pending_unreconciled.load(std::memory_order_acquire) != 0; }

void hierarchy_activity_changed(const std::vector<int32_t>& tree_ids) {
    for (int32_t id : tree_ids) {
        auto* go = dynamic_cast<GameObject*>(find_object(id));
        if (!go || go->is_destroyed()) continue;
        // A copy: play() may run nothing managed, but keep the loop independent of the component list.
        for (size_t i = 0; i < go->components.size(); i++) {
            Component* c = go->components[i];
            if (c && !c->is_destroyed() && c->class_id == ClassID::ParticleSystem)
                reconcile(static_cast<ParticleSystem*>(c));
        }
    }
}

void play(ParticleSystem* ps) {
    if (!simulated(ps)) return;
    if (ps->paused) {
        ps->paused = false;
        ps->playing = true;
        return;
    }
    if (ps->playing && ps->emitting) return;
    restart_cycle(ps);
    ps->playing = true;
    ps->emitting = true;
    // Defer prewarm to the first update/step (matching Unity) so pooled or instantiated objects
    // activated with Play On Awake before transform.position is set prewarm at their final position.
    ps->needs_prewarm = ps->cfg().main.prewarm && ps->cfg().main.looping && !ps->sub_emitter;
}

void stop(ParticleSystem* ps, int32_t behavior) {
    if (!simulated(ps)) return;
    ps->emitting = false;
    ps->paused = false;
    ps->needs_prewarm = false;
    if (behavior == 0) {
        ps->particles.clear();
        set_listed_nonempty(ps, false);
    }
    if (ps->particles.empty() && ps->playing) {
        ps->playing = false;
        queue_stop_action(ps);
    }
}

void pause(ParticleSystem* ps) {
    if (!simulated(ps)) return;
    if (ps->playing) ps->paused = true;
}

void clear(ParticleSystem* ps) {
    if (!simulated(ps)) return;
    ps->particles.clear();
    set_listed_nonempty(ps, false);
    ps->sub_instances.clear();
}

bool is_alive(const ParticleSystem* ps) {
    if (!ps || ps->is_destroyed()) return false;
    return (ps->playing && (ps->emitting || ps->paused)) || !ps->particles.empty();
}

void emit(ParticleSystem* ps, int32_t count) {
    if (!simulated(ps) || count <= 0) return;
    Frame f;
    if (!make_frame(ps, f)) return;
    const float tn = std::clamp(ps->time / std::max(ps->cfg().main.duration, 1e-4f), 0.0f, 1.0f);
    for (int32_t k = 0; k < count; k++) spawn(ps, f, tn, 0, k, count, nullptr, 0xffffffffu, nullptr);
}

void simulate(ParticleSystem* ps, float t, bool restart, bool fixed_time_step) {
    if (!simulated(ps)) return;
    if (restart) {
        ps->particles.clear();
        set_listed_nonempty(ps, false);
        ps->sub_instances.clear();
        ps->playing = ps->emitting = ps->paused = false;
        ps->needs_prewarm = false;
    }
    if (!ps->playing) {
        restart_cycle(ps);
        ps->playing = true;
        ps->emitting = true;
    }
    ps->paused = false;
    const float step_len = fixed_time_step ? std::max(player::state.fixed_delta_time, 1e-3f) : 1.0f / 30.0f;
    int guard = 0;
    while (t > 1e-6f && guard++ < 10000) {
        const float d = std::min(t, step_len);
        step(ps, d);
        t -= d;
    }
    ps->paused = ps->playing;
}

void set_time(ParticleSystem* ps, float t) {
    if (!ps) return;
    ps->needs_prewarm = false;
    const float dur = std::max(ps->cfg().main.duration, 1e-4f);
    ps->time = std::clamp(t, 0.0f, dur);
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

// One step. frame_velocity: the emitter's velocity over the whole frame (update() splits a frame into sub-steps);
// null to take it from this step's movement. step_pos: the emitter's world position at the end of this sub-step;
// null to read the Transform's current position.
void step_impl(ParticleSystem* ps, float dt, const Vector3* frame_velocity, const Vector3* step_pos) {
    if (!simulated(ps) || !(dt > 0)) return;
    Frame f;
    if (!make_frame_at(ps, f, step_pos)) return;
    float distance = 0;
    f.prev_emitter_pos = ps->has_last_pos ? ps->last_world_pos : f.emitter_pos;
    f.step_dt = dt;
    const Vector3 moved = f.emitter_pos - f.prev_emitter_pos;
    distance = length(moved);
    const MainModule& m = ps->cfg().main;
    if (m.emitter_velocity_mode == 2) ps->emitter_velocity = m.custom_emitter_velocity;
    else if (frame_velocity) ps->emitter_velocity = *frame_velocity;
    else ps->emitter_velocity = moved * (1.0f / dt);
    ps->last_world_pos = f.emitter_pos;
    ps->has_last_pos = true;
    update_particles(ps, f, dt);
    step_sub_instances(ps, f, dt);
    if (ps->playing && ps->emitting) emit_step(ps, f, dt, distance);
    check_finished(ps);
}

}  // namespace

void step(ParticleSystem* ps, float dt) {
    if (ps && ps->needs_prewarm && dt > 0) {
        ps->needs_prewarm = false;
        if (ps->playing && ps->emitting && ps->cfg().main.prewarm && ps->cfg().main.looping && !ps->sub_emitter)
            prewarm(ps);
    }
    step_impl(ps, dt, nullptr, nullptr);
}

size_t active_system_count() { return g_active.size(); }

const std::vector<ParticleSystem*>& nonempty_systems() { return g_nonempty; }

void sync_nonempty(ParticleSystem* ps) {
    if (!ps) return;
    set_listed_nonempty(ps, !ps->is_destroyed() && !ps->particles.empty());
}

void update(float delta_time, float unscaled_delta_time, float max_step) {
    // Systems made since the last frame: Play On Awake for the active ones.
    {
        std::lock_guard<std::mutex> lock(g_pending_mutex);
        g_pending_scratch.swap(g_pending);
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
        std::lock_guard<std::mutex> lock(g_pending_mutex);
        for (ParticleSystem* ps : defer_unattached) {
            if (!ps->reconciled && !ps->is_destroyed() && !ps->persistent_asset && !ps->pending) {
                g_pending.push_back(ps);
                ps->pending = true;
                ps->pending_unreconciled = true;
                g_pending_unreconciled.fetch_add(1, std::memory_order_release);
            }
        }
    }
    if (g_active.empty() && g_stop_actions.empty()) return;  // a game without live particles pays nothing more

    // A copy: a step can't change the list (stop actions wait), but reconcile() can drop the system it checks.
    g_active_scratch.assign(g_active.begin(), g_active.end());
    for (ParticleSystem* ps : g_active_scratch) {
        if (ps->active_slot < 0 || !simulated(ps)) continue;
        reconcile(ps);
        if (!ps->was_active || ps->paused) continue;
        if (!ps->playing && ps->particles.empty() && ps->sub_instances.empty()) {
            ps->has_frame_last_pos = false;
            ps->has_last_pos = false;
            continue;
        }
        const MainModule& m = ps->cfg().main;
        const float d = (m.use_unscaled_time ? unscaled_delta_time : delta_time) * m.simulation_speed;
        if (!(d > 0)) continue;
        if (ps->needs_prewarm) {
            ps->needs_prewarm = false;
            if (ps->playing && ps->emitting && m.prewarm && m.looping && !ps->sub_emitter) prewarm(ps);
        }
        // The emitter's velocity over the whole frame, shared by its sub-steps, with the emitter's
        // position stepped linearly from last frame's position to this frame's across the sub-steps.
        const Transform* t = ps->game_object->transform();
        const Vector3 pos = t ? t->position() : Vector3{0, 0, 0};
        const Vector3 start_pos = ps->has_frame_last_pos ? ps->frame_last_pos : pos;
        const Vector3 velocity = ps->has_frame_last_pos ? (pos - start_pos) * (1.0f / d) : Vector3{0, 0, 0};
        ps->frame_last_pos = pos;
        ps->has_frame_last_pos = true;
        int n = max_step > 0 ? int(std::ceil(d / max_step - 1e-4f)) : 1;
        n = std::clamp(n, 1, 8);
        const float sub_dt = d / float(n);
        for (int i = 0; i < n; i++) {
            const float u = float(i + 1) / float(n);
            // The last sub-step lands exactly on this frame's position (the lerp can be an ulp off).
            const Vector3 sub_pos = i + 1 == n ? pos : start_pos + (pos - start_pos) * u;
            step_impl(ps, sub_dt, &velocity, &sub_pos);
        }
    }
    g_active_scratch.clear();
    run_stop_actions();
}

}  // namespace radical::particles
