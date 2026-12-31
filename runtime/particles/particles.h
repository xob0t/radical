// ParticleSystem simulates Unity's Shuriken particles on the CPU. Consecutive compatible billboard renderers can
// share a transient draw. Each renderer in Mesh mode draws separately, repeating its mesh's submesh 0 per particle.
//
// The model follows Unity's:
// - A ParticleSystem holds its modules (SystemConfig) and its playback state; a ParticleSystemRenderer on the same
//   GameObject draws it. The config is shared, copy-on-write, between a prefab's instances: a script setter
//   (MainModule.duration, ...) gives the system its own copy first.
// - Systems update once per frame at PreLateUpdate.ParticleSystemBeginUpdateAll (after Animators, before LateUpdate),
//   using TimeManager's maximum particle timestep to choose up to eight substeps. Only active GameObjects are checked
//   (a list kept on activation changes; new systems wait in a pending list until the next update). A frame's sub-steps
//   share the emitter's velocity over the whole frame; outside local space, new particles start where the emitter was
//   at their birth within the step.
// - Play On Awake plays a system when its GameObject becomes active (scene load, SetActive, Instantiate); deactivating
//   it stops and clears it. Play, Stop, Pause, Clear, IsAlive and Simulate act on the system and, with children, on
//   every ParticleSystem below it, as Unity's do.
// - Fresh playback seeds the system's xorshift128 generator from main.randomSeed or, with useAutoRandomSeed,
//   from a fixed run seed, a cached hierarchy hash (names and ranks among same-named siblings) and a counter
//   shared by systems with that hash. Resuming keeps the generator state. Random blends between curves over
//   a particle's lifetime use its own seed. Sub-emission schedules use the parent particle's seed and the
//   sub-emitter entry index. Sub-systems step after the systems that emit into them.
// - Particles live in a per-system pool that grows (doubling) up to main.maxParticles and is never shrunk: no heap
//   allocation per particle. Dead particles are swap-removed, as Unity's are.
//
// What is simulated: the main module (duration, looping, prewarm, start delay, start lifetime/speed/size/rotation/
// color in all MinMaxCurve and MinMaxGradient modes, flip rotation, gravity modifier, simulation space local/world/
// custom, simulation speed, scaling mode, unscaled time, max particles, play on awake, stop action), emission (rate
// over time and distance, bursts with cycles and probability), shape (sphere, hemisphere, cone, cone volume, box,
// box shell and edge, circle, circle edge, single-sided edge, donut, rectangle; sprite shapes as their sprite's
// rectangle; arc and radius modes; shape transform; random direction, spherical direction, random position, align to
// direction), velocity over lifetime (linear, orbital, radial, speed modifier), limit velocity over lifetime, force
// over lifetime, inherit velocity (initial), color over lifetime and by speed, size over lifetime and by speed,
// rotation over lifetime and by speed, noise (a value-noise field, not Unity's exact one), texture sheet animation
// (grid and sprites), sub-emitters (birth: the sub-system's rate and bursts over the parent particle's age, along its
// path; death: the same schedule run from where it died, for one duration).
// Mesh, MeshRenderer and SkinnedMeshRenderer shapes sample vertices, edges and triangles with normal offset, submesh
// filtering and vertex colors. CollisionModule (2D World mode) and TriggerModule (2D colliders) simulate bounce,
// dampen, lifetime loss, overlap actions, event queries and OnParticleCollision / OnParticleTrigger dispatch.
// Unsupported features include 3D/plane collisions, external forces, lights, trails, custom data, lifetime by
// emitter speed, ring buffer mode and custom vertex streams. See docs/plan.md.
#pragma once

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include "core/animation_curve.h"
#include "core/heap_bytes.h"
#include "core/math.h"
#include "core/object.h"
#include "render/sprite.h"

namespace radical::render {
class Mesh;
}

namespace radical::particles {

// --- Curves and gradients ---------------------------------------------------------------------------------------

// Deep-copying 8-byte optional heap box: stays null until ensure() is called; get() returns a shared
// default-constructed singleton when null so disabled modules and constant curves cost 8 bytes.
template <class T>
struct OptionalBox {
    std::unique_ptr<T> ptr;

    OptionalBox() = default;
    OptionalBox(const OptionalBox& o) : ptr(o.ptr ? std::make_unique<T>(*o.ptr) : nullptr) {}
    OptionalBox& operator=(const OptionalBox& o) {
        if (this != &o) ptr = o.ptr ? std::make_unique<T>(*o.ptr) : nullptr;
        return *this;
    }
    OptionalBox(OptionalBox&&) noexcept = default;
    OptionalBox& operator=(OptionalBox&&) noexcept = default;

    explicit operator bool() const { return ptr != nullptr; }
    const T* raw() const { return ptr.get(); }
    const T& get() const {
        static const T kDefault{};
        return ptr ? *ptr : kDefault;
    }
    T& ensure() {
        if (!ptr) ptr = std::make_unique<T>();
        return *ptr;
    }
    void reset() { ptr.reset(); }
};

// An AnimationCurve over normalized time, turned into cubic segments when loaded (Hermite keys; weighted tangents are
// read as plain ones). Before the first key and after the last it holds the end values, as particle curves do.
struct Curve {
    struct Seg {
        float t0 = 0, inv_dt = 0;
        float c0 = 0, c1 = 0, c2 = 0, c3 = 0;  // value = c0 + u*(c1 + u*(c2 + u*c3)), u = (t - t0) * inv_dt
    };
    std::vector<NativeKeyframe> keys;  // as loaded or set (for AnimationCurve getters)
    std::vector<Seg> segs;
    float first_time = 0, last_time = 0, first_value = 0, last_value = 0;

    void set_keys(std::vector<NativeKeyframe> k);
    bool empty() const { return keys.empty(); }
    float eval(float t) const {
        if (keys.empty()) return 0;
        if (!(t > first_time)) return first_value;
        if (t >= last_time) return last_value;
        const size_t n = segs.size();
        if (n == 0) return first_value;
        size_t i = 0;
        if (n > 1) {
            while (i + 1 < n && t >= segs[i + 1].t0) i++;
        }
        const Seg& s = segs[i];
        const float u = (t - s.t0) * s.inv_dt;
        return s.c0 + u * (s.c1 + u * (s.c2 + u * s.c3));
    }
    float max_value() const;
};

// ParticleSystemCurveMode.
enum CurveMode : uint8_t { kConstant = 0, kCurve = 1, kTwoCurves = 2, kTwoConstants = 3 };

// ParticleSystem.MinMaxCurve: `scalar` is the constant (the larger one with two) and the curve multiplier.
// Curves are heap-allocated on demand so constant/two-constant curves stay 24 bytes instead of 144.
struct MinMaxCurve {
    struct Curves {
        Curve max_curve;
        OptionalBox<Curve> min_curve;
    };
    uint8_t mode = kConstant;
    float scalar = 0, min_scalar = 0;
    OptionalBox<Curves> curves;

    MinMaxCurve() = default;
    explicit MinMaxCurve(float v) : scalar(v), min_scalar(v) {}
    const Curve& max_curve() const {
        static const Curve kEmpty{};
        return curves ? curves.raw()->max_curve : kEmpty;
    }
    const Curve& min_curve() const {
        static const Curve kEmpty{};
        return curves ? curves.raw()->min_curve.get() : kEmpty;
    }
    Curve& edit_max_curve() { return curves.ensure().max_curve; }
    Curve& edit_min_curve() { return curves.ensure().min_curve.ensure(); }
    // t: normalized time; r: the particle's (or emission's) random in [0, 1).
    float eval(float t, float r) const {
        switch (mode) {
            case kConstant: return scalar;
            case kCurve: return curves ? curves.raw()->max_curve.eval(t) * scalar : 0.0f;
            case kTwoCurves: {
                if (!curves) return 0.0f;
                const Curves& cv = *curves.raw();
                const float a = cv.min_curve ? cv.min_curve.raw()->eval(t) : 0.0f;
                const float b = cv.max_curve.eval(t);
                return (a + (b - a) * r) * scalar;
            }
            default: return min_scalar + (scalar - min_scalar) * r;
        }
    }
    // Whether the value changes with time (a curve), so a per-step value has to be evaluated per particle.
    bool varies() const { return mode == kCurve || mode == kTwoCurves; }
    // Whether evaluation uses the per-particle random `r`.
    bool needs_random() const { return mode == kTwoCurves || (mode == kTwoConstants && min_scalar != scalar); }
    float max_value() const;
};

// Gradient: up to 8 colour and 8 alpha keys; mode 0 Blend, 1 Fixed, 2 PerceptualBlend (blended as Blend).
struct Gradient {
    Color colors[8] = {};
    float color_times[8] = {};
    float alphas[8] = {};
    float alpha_times[8] = {};
    uint8_t color_count = 2, alpha_count = 2;
    uint8_t mode = 0;
    Gradient();
    Color eval(float t) const;
};

// ParticleSystemGradientMode.
enum GradientMode : uint8_t { kColor = 0, kGradient = 1, kTwoColors = 2, kTwoGradients = 3, kRandomColor = 4 };

struct MinMaxGradient {
    struct Gradients {
        Gradient max_gradient;
        OptionalBox<Gradient> min_gradient;
    };
    uint8_t mode = kColor;
    Color min_color{1, 1, 1, 1}, max_color{1, 1, 1, 1};
    OptionalBox<Gradients> gradients;

    const Gradient& max_gradient() const {
        static const Gradient kDefault{};
        return gradients ? gradients.raw()->max_gradient : kDefault;
    }
    const Gradient& min_gradient() const {
        static const Gradient kDefault{};
        return gradients ? gradients.raw()->min_gradient.get() : kDefault;
    }
    Gradient& edit_max_gradient() { return gradients.ensure().max_gradient; }
    Gradient& edit_min_gradient() { return gradients.ensure().min_gradient.ensure(); }
    // Whether evaluation uses the per-particle random `r`.
    bool needs_random() const { return mode == kTwoColors || mode == kTwoGradients || mode == kRandomColor; }
    Color eval(float t, float r) const;
};

// --- Modules ----------------------------------------------------------------------------------------------------

struct Burst {
    float time = 0;
    MinMaxCurve count{30.0f};
    int32_t cycles = 1;  // 0: forever
    float interval = 0.01f;
    float probability = 1;
};

// ParticleSystemShapeType.
enum ShapeType : int32_t {
    kSphere = 0, kSphereShell = 1, kHemisphere = 2, kHemisphereShell = 3, kCone = 4, kBox = 5, kMesh = 6,
    kConeShell = 7, kConeVolume = 8, kConeVolumeShell = 9, kCircle = 10, kCircleEdge = 11, kSingleSidedEdge = 12,
    kMeshRenderer = 13, kSkinnedMeshRenderer = 14, kBoxShell = 15, kBoxEdge = 16, kDonut = 17, kRectangle = 18,
    kSprite = 19, kSpriteRenderer = 20,
};

// A shape's arc or radius distribution (ParticleSystemShapeMultiModeValue: 0 Random, 1 Loop, 2 PingPong,
// 3 BurstSpread).
struct MultiModeValue {
    float value = 0;
    int32_t mode = 0;
    float spread = 0;
    MinMaxCurve speed{1.0f};
};

struct MainModule {
    float duration = 5;
    bool looping = true, prewarm = false, play_on_awake = true, auto_random_seed = true, use_unscaled_time = false;
    bool size3d = false, rotation3d = false;
    MinMaxCurve start_delay{0.0f}, start_lifetime{5.0f}, start_speed{5.0f};
    MinMaxCurve start_size{1.0f}, start_size_y{1.0f}, start_size_z{1.0f};
    MinMaxCurve start_rotation_x{0.0f}, start_rotation_y{0.0f}, start_rotation{0.0f};  // radians
    float flip_rotation = 0;
    MinMaxGradient start_color;
    MinMaxCurve gravity_modifier{0.0f};
    int32_t max_particles = 1000;
    int32_t simulation_space = 0;  // ParticleSystemSimulationSpace: 0 Local, 1 World, 2 Custom
    int32_t custom_space_id = 0;   // its Transform, by instance id
    int32_t scaling_mode = 1;      // ParticleSystemScalingMode: 0 Hierarchy, 1 Local, 2 Shape
    float simulation_speed = 1;
    int32_t stop_action = 0;       // ParticleSystemStopAction: 0 None, 1 Disable, 2 Destroy, 3 Callback
    int32_t emitter_velocity_mode = 1;  // 0 Transform, 1 Rigidbody, 2 Custom (Rigidbody reads as Transform)
    Vector3 custom_emitter_velocity{0, 0, 0};
    int32_t culling_mode = 0;
    uint32_t random_seed = 0;
};

struct EmissionModule {
    bool enabled = true;
    MinMaxCurve rate_over_time{10.0f}, rate_over_distance{0.0f};
    std::vector<Burst> bursts;
};

struct ShapeModule {
    bool enabled = true;
    int32_t type = kCone;
    float angle = 25, length = 5;
    Vector3 box_thickness{0, 0, 0};
    float radius_thickness = 1, donut_radius = 0.2f;
    Vector3 position{0, 0, 0}, rotation{0, 0, 0}, scale{1, 1, 1};  // rotation in degrees
    MultiModeValue radius, arc;
    float random_direction = 0, spherical_direction = 0, random_position = 0;
    bool align_to_direction = false;
    int32_t sprite_id = 0, sprite_renderer_id = 0;  // Sprite / SpriteRenderer shapes, by instance id
    int32_t texture_id = 0;
    int32_t mesh_id = 0, mesh_renderer_id = 0, skinned_mesh_renderer_id = 0;  // Mesh / MeshRenderer / SkinnedMeshRenderer shapes, by instance id
    int32_t mesh_shape_type = 0;      // ParticleSystemMeshShapeType (serialized placementMode): 0 Vertex, 1 Edge, 2 Triangle
    int32_t mesh_material_index = 0;  // submesh index when use_mesh_material_index is true
    float mesh_normal_offset = 0;
    bool use_mesh_material_index = false;
    bool use_mesh_colors = true;      // Unity default: true
};

struct VelocityModule {
    bool enabled = false, world_space = false;
    MinMaxCurve x, y, z, orbital_x, orbital_y, orbital_z, offset_x, offset_y, offset_z, radial;
    MinMaxCurve speed_modifier{1.0f};
};

struct LimitVelocityModule {
    bool enabled = false, separate_axes = false, world_space = false;
    MinMaxCurve x{1.0f}, y{1.0f}, z{1.0f}, magnitude{1.0f}, drag;
    float dampen = 0;
    bool multiply_drag_by_size = true, multiply_drag_by_velocity = true;
};

struct ForceModule {
    bool enabled = false, world_space = false, randomize_per_frame = false;
    MinMaxCurve x, y, z;
};

struct InheritVelocityModule {
    bool enabled = false;
    int32_t mode = 0;  // 0 Initial, 1 Current (read as Initial)
    MinMaxCurve curve;
};

struct ColorModule {
    bool enabled = false;
    MinMaxGradient gradient;
};

struct ColorBySpeedModule {
    bool enabled = false;
    MinMaxGradient gradient;
    Vector2 range{0, 1};
};

struct SizeModule {
    bool enabled = false, separate_axes = false;
    MinMaxCurve x{1.0f}, y{1.0f}, z{1.0f};
};

struct SizeBySpeedModule {
    bool enabled = false, separate_axes = false;
    MinMaxCurve x{1.0f}, y{1.0f}, z{1.0f};
    Vector2 range{0, 1};
};

struct RotationModule {
    bool enabled = false, separate_axes = false;
    MinMaxCurve x, y, z;  // radians per second; z is the billboard's
};

struct RotationBySpeedModule {
    bool enabled = false, separate_axes = false;
    MinMaxCurve x, y, z;
    Vector2 range{0, 1};
};

struct NoiseModule {
    bool enabled = false, separate_axes = false, damping = true;
    MinMaxCurve strength{1.0f}, strength_y{1.0f}, strength_z{1.0f};
    float frequency = 0.5f;
    int32_t octaves = 1;
    float octave_multiplier = 0.5f, octave_scale = 2;
    MinMaxCurve scroll_speed;
    MinMaxCurve position_amount{1.0f}, rotation_amount, size_amount;
};

struct ResolvedSpriteFrame {
    float u0 = 0, v0 = 0, u1 = 1, v1 = 1;
    float px = 0.5f, py = 0.5f;
    float aspect_x = 1, aspect_y = 1;
    bool operator==(const ResolvedSpriteFrame& o) const {
        return u0 == o.u0 && v0 == o.v0 && u1 == o.u1 && v1 == o.v1 && px == o.px && py == o.py &&
               aspect_x == o.aspect_x && aspect_y == o.aspect_y;
    }
};

struct TextureSheetModule {
    bool enabled = false;
    int32_t mode = 0;       // ParticleSystemAnimationMode: 0 Grid, 1 Sprites
    int32_t time_mode = 0;  // 0 Lifetime, 1 Speed, 2 FPS
    float fps = 30;
    MinMaxCurve frame_over_time, start_frame;
    Vector2 speed_range{0, 1};
    int32_t tiles_x = 1, tiles_y = 1;
    int32_t animation_type = 0;  // 0 WholeSheet, 1 SingleRow
    int32_t row_mode = 1;        // 0 Custom, 1 Random, 2 MeshIndex
    int32_t row_index = 0;
    float cycles = 1;
    float flip_u = 0, flip_v = 0;
    std::vector<int32_t> sprite_ids;  // Sprites mode, by instance id

    // Cached Sprites-mode resolution (invalidated on object retire, texture state change, or sprite_ids change).
    mutable uint64_t cache_retire_epoch = ~uint64_t(0);
    mutable uint64_t cache_tex_gen = ~uint64_t(0);
    mutable uint64_t cache_content_version = 1;  // bumped only when resolved frames or first texture actually change
    mutable std::vector<int32_t> cache_ids;
    mutable std::vector<ResolvedSpriteFrame> cache_frames;
    mutable const render::Sprite* cache_first_sprite = nullptr;
    mutable render::Texture* cache_first_tex = nullptr;
    mutable int32_t cache_first_tex_id = 0;
    mutable float cache_max_ax = 1.0f, cache_max_ay = 1.0f;
    mutable float cache_min_px = 0.5f, cache_max_px = 0.5f;
    mutable float cache_min_py = 0.5f, cache_max_py = 0.5f;
};

struct SubEmitter {
    int32_t system_id = 0;  // ParticleSystem by instance id
    int32_t type = 0;       // ParticleSystemSubEmitterType: 0 Birth, 1 Collision, 2 Death, 3 Trigger, 4 Manual
    int32_t properties = 0; // ParticleSystemSubEmitterProperties: 1 color, 2 size, 4 rotation, 8 lifetime, 16 duration
    float probability = 1;
};

struct SubEmittersModule {
    bool enabled = false;
    std::vector<SubEmitter> emitters;
};

// ParticleSystemCollisionType: 0 Planes, 1 World.
// ParticleSystemCollisionMode: 0 Collision3D, 1 Collision2D.
// ParticleSystemCollisionQuality: 0 High, 1 Medium, 2 Low.
struct CollisionModule {
    bool enabled = false;
    int32_t type = 0;
    int32_t mode = 0;
    MinMaxCurve dampen{0.0f};
    MinMaxCurve bounce{1.0f};
    MinMaxCurve lifetime_loss{0.0f};
    float min_kill_speed = 0.0f;
    float max_kill_speed = 10000.0f;
    float radius_scale = 1.0f;
    uint32_t collides_with = 0xffffffffu;
    int32_t max_collision_shapes = 256;
    int32_t quality = 0;
    float voxel_size = 0.5f;
    bool send_collision_messages = false;
    bool enable_dynamic_colliders = true;
    bool interior_collisions = false;
    float collider_force = 0.0f;
    bool multiply_collider_force_by_particle_size = false;
    bool multiply_collider_force_by_particle_speed = false;
    bool multiply_collider_force_by_collision_angle = false;
    std::vector<int32_t> plane_ids;  // Transform by instance id
};

// ParticleSystemOverlapAction: 0 Ignore, 1 Kill, 2 Callback.
// ParticleSystemColliderQueryMode: 0 Disabled, 1 One, 2 All.
// ParticleSystemTriggerEventType: 0 Inside, 1 Outside, 2 Enter, 3 Exit.
struct TriggerModule {
    bool enabled = false;
    int32_t inside = 0;
    int32_t outside = 0;
    int32_t enter = 0;
    int32_t exit = 0;
    int32_t collider_query_mode = 0;
    float radius_scale = 1.0f;
    std::vector<int32_t> collider_ids;  // Component (Collider2D/Collider) by instance id
};

// Everything serialized on a ParticleSystem; shared between a prefab's instances until written.
// Optional modules are heap-allocated on demand so disabled modules cost only one pointer (8 bytes).
struct SystemConfig {
    MainModule main;
    EmissionModule emission;
    ShapeModule shape;
    OptionalBox<VelocityModule> velocity;
    OptionalBox<LimitVelocityModule> limit_velocity;
    OptionalBox<ForceModule> force;
    OptionalBox<InheritVelocityModule> inherit_velocity;
    OptionalBox<ColorModule> color;
    OptionalBox<ColorBySpeedModule> color_by_speed;
    OptionalBox<SizeModule> size;
    OptionalBox<SizeBySpeedModule> size_by_speed;
    OptionalBox<RotationModule> rotation;
    OptionalBox<RotationBySpeedModule> rotation_by_speed;
    OptionalBox<NoiseModule> noise;
    OptionalBox<TextureSheetModule> texture_sheet;
    OptionalBox<SubEmittersModule> sub_emitters;
    OptionalBox<CollisionModule> collision;
    OptionalBox<TriggerModule> trigger;
    bool trails_enabled = false;  // read for TrailModule.enabled; trails are not drawn
    bool interned = false;        // true while shared by default singleton or intern cache; edit() must COW-clone
};

// --- Particles and systems --------------------------------------------------------------------------------------

// One particle, in the system's simulation space (the emitter's local space, the world, or the custom Transform's).
struct Particle {
    Vector3 position;
    Vector3 velocity;           // start velocity plus gravity, forces and drag so far
    Vector3 animated_velocity;  // velocity over lifetime and noise, this step
    Vector3 start_size;
    Vector3 rotation;           // radians (x, y, z); z is 2D rotation
    Vector3 angular_velocity;   // radians per second (x, y, z), from start
    float lifetime;             // remaining seconds
    float start_lifetime;
    uint32_t start_color;       // RGBA8, r in the low byte
    uint32_t seed;              // the particle's randoms
    bool fresh;                 // not yet updated: its birth sub-emitters start from age 0
    bool trigger_inside;        // overlapping a TriggerModule collider on the previous step (fits in tail padding)
};

// One recorded particle collision event for ParticlePhysicsExtensions.GetCollisionEvents.
struct ParticleCollisionEvent {
    Vector3 intersection{0, 0, 0};
    Vector3 normal{0, 0, 0};
    Vector3 velocity{0, 0, 0};
    int32_t collider_instance_id = 0;
    int32_t collider_go_id = 0;
    int32_t target_go_id = 0;  // Rigidbody2D's GameObject when present, else the collider's GameObject
};

// One particle captured by a TriggerModule Callback action for GetTriggerParticles / SetTriggerParticles.
struct TriggerParticleEntry {
    Particle particle{};
    uint32_t live_index = 0;
    int32_t collider_id = 0;
};

// Per-system transient collision/trigger buffers; null when neither module has fired on this system.
struct ParticlePhysicsState {
    static constexpr uint32_t kInvalidTriggerLiveIndex = ~uint32_t(0);

    std::vector<ParticleCollisionEvent> collision_events;
    std::vector<int32_t> collision_notify_gos;       // unique target_go_ids to send OnParticleCollision to this frame
    std::vector<TriggerParticleEntry> trigger_events[4];  // indexed by ParticleSystemTriggerEventType (0..3)
    bool trigger_callback_pending = false;

    void clear_frame() {
        collision_events.clear();
        collision_notify_gos.clear();
        for (auto& v : trigger_events) v.clear();
        trigger_callback_pending = false;
    }

    // Keep recorded trigger live_index values synchronized when swap-removing a dead particle from ps->particles.
    void on_particle_swap_remove(uint32_t removed_index, uint32_t moved_from_index) {
        for (auto& list : trigger_events) {
            for (TriggerParticleEntry& e : list) {
                if (e.live_index == removed_index) {
                    e.live_index = kInvalidTriggerLiveIndex;
                } else if (e.live_index == moved_from_index) {
                    e.live_index = removed_index;
                }
            }
        }
    }
};

// ParticleSystem.EmitParams overrides for emit(ps, params, count).
struct EmitParams {
    Particle particle{};
    bool position_set = false;
    bool velocity_set = false;
    bool axis_of_rotation_set = false;
    bool rotation_set = false;
    bool angular_velocity_set = false;
    bool start_size_set = false;
    bool start_color_set = false;
    bool random_seed_set = false;
    bool start_lifetime_set = false;
    bool mesh_index_set = false;
    bool apply_shape_to_position = false;
};

// A death sub-emitter running at a fixed point: the sub-system's emission schedule (rate, bursts, duration) played
// from where a parent particle died, in the sub-system's own steps.
struct SubInstance {
    Vector3 world_pos;
    float time;                // seconds since the parent particle died
    uint32_t seed;             // its randoms (rate phase, burst probabilities)
    uint32_t color;            // inherited start colour (0xffffffff: none)
    Vector3 size;              // inherited start size (x < 0: none)
};

// The xorshift128 generator Unity's Random uses.
struct Rand {
    uint32_t x = 123456789u, y = 362436069u, z = 521288629u, w = 88675123u;
    void seed(uint32_t s);
    uint32_t next() {
        uint32_t t = x ^ (x << 11);
        x = y;
        y = z;
        z = w;
        w = w ^ (w >> 19) ^ t ^ (t >> 8);
        return w;
    }
    float value() { return float(next() >> 8) * (1.0f / 16777216.0f); }  // [0, 1)
};

class ParticleSystemRenderer;

class ParticleSystem final : public Component {
public:
    ParticleSystem();
    ~ParticleSystem() override;
    void on_retire() override;

    std::shared_ptr<SystemConfig> config;
    const SystemConfig& cfg() const { return *config; }
    // The config to write: the system's own copy (copied first while it is shared).
    SystemConfig& edit();

    // Playback (ParticleSystem.isPlaying / isEmitting / isPaused / isStopped).
    bool playing = false;       // playing or paused: time runs (unless paused) and particles move
    bool emitting = false;      // the emitter is still in its cycle (playing, not stopped)
    bool paused = false;
    bool cycle_started = false; // Play() started a cycle from stopped/non-emitting (not solely resumed from pause)
    bool rng_seeded = false;    // rng has been seeded for the current seed configuration
    float time = 0;             // seconds into the current cycle
    float total_time = 0;   // seconds since Play
    float delay_left = 0;   // start delay still to wait
    float culled_elapsed_time = 0;  // PauseAndCatchup / Automatic time accumulated while off-screen
    double rate_accum = 0, distance_accum = 0;
    std::vector<int32_t> burst_cycles_done;  // per burst, cycles emitted in this loop
    Rand rng;
    uint32_t emitted_total = 0;  // particles emitted since Play (arc Loop/PingPong modes)
    uint32_t step_counter = 0;   // simulation steps since Play (per-frame force randomization hash)
    bool sub_emitter = false;    // driven by a parent's sub-emitters module: emits nothing on its own
    uint8_t sub_depth = 0;       // sub-emitter nesting (0: not one): update() steps parents before their sub-systems
    uint32_t seed_identity = 0;  // hierarchy hash, cached on first automatic seed
    bool needs_prewarm = false;  // deferred from play() to the first update() so pooled objects can move first
    bool was_active = false;     // activeInHierarchy the last time it was reconciled
    bool reconciled = false;     // seen at least once (Play On Awake handled)
    uint8_t deactivation_depth = 0;  // the activity transition owns reconciliation during synchronous callbacks
    uint32_t generation = 0;     // bumped by every Play and (de)activation: a stop action queued before is stale
    int32_t active_slot = -1;    // place in the active-systems list (simulate.cpp), -1 when not in it
    int32_t nonempty_slot = -1;  // place in the non-empty-particles list (simulate.cpp), -1 when particles is empty
    bool pending = false;        // made but not yet reconciled (in the pending list)
    bool pending_unreconciled = false;  // still counted in g_pending_unreconciled (guarded by g_pending_mutex)
    bool has_nonzero_av = false; // true if any live particle may hold non-zero animated_velocity
    std::vector<SubInstance> sub_instances;  // death sub-emitters running on this system (bounded)
    // The emitter's world position at the end of the last frame (inherited velocity over whole frames).
    Vector3 frame_last_pos{0, 0, 0};
    bool has_frame_last_pos = false;
    // The emitter's world position at the last step (rate over distance, inherit velocity).
    Vector3 last_world_pos{0, 0, 0};
    bool has_last_pos = false;
    Vector3 emitter_velocity{0, 0, 0};
    struct CullBoundsCache {
        float motion_radius = -1.0f;  // <0: dirty; +inf: uncullable; >=0: conservative shape + motion local radius
        float max_size = 0.0f;        // conservative local max particle size
        float max_speed = 0.0f;       // conservative local max particle speed (+inf if unbounded)
    };
    mutable CullBoundsCache cached_cull_bounds;

    std::vector<Particle> particles;  // live particles; capacity grows to max particles
    std::unique_ptr<ParticlePhysicsState> physics_state;
    ParticlePhysicsState& ensure_physics_state() {
        if (!physics_state) physics_state = std::make_unique<ParticlePhysicsState>();
        return *physics_state;
    }
    uint64_t geometry_version = 1;    // bumped on every particle or config mutation (for same-frame render cache)
    mutable ParticleSystemRenderer* cached_renderer = nullptr;
    void unlink_cached_renderer();

    // Per-system cache of native AnimationCurve handles returned by MinMaxCurveBlittable getters
    // (ownMemory = false). Kept on ParticleSystem rather than shared SystemConfig so COW clones never
    // alias mutable handles, and refreshed from Curve::keys on every getter call.
    struct CurveHandleEntry {
        uint32_t slot = 0;
        intptr_t handle = 0;
    };
    mutable std::unique_ptr<std::vector<CurveHandleEntry>> curve_handles;
    intptr_t cached_curve_handle(uint32_t slot, const Curve& curve) const;
    void sync_cached_curve_handle(uint32_t slot, const Curve& curve) const;
    void release_cached_curve_handle(uint32_t slot) const;
    void release_cached_curve_handles_from(uint32_t min_slot) const;
    void release_all_cached_curve_handles() const;

    // Per-system cache of native Gradient handles returned by MinMaxGradientBlittable getters
    // (m_RequiresNativeCleanup = false). Same lifetime and COW guarantees as curve_handles.
    struct GradientHandleEntry {
        uint32_t slot = 0;
        intptr_t handle = 0;
    };
    mutable std::unique_ptr<std::vector<GradientHandleEntry>> gradient_handles;
    intptr_t cached_gradient_handle(uint32_t slot, const Gradient& grad) const;
    void sync_cached_gradient_handle(uint32_t slot, const Gradient& grad) const;
    void release_cached_gradient_handle(uint32_t slot) const;
    void release_all_cached_gradient_handles() const;

    int32_t particle_count() const { return int32_t(particles.size()); }
};

class ParticleSystemRenderer final : public render::Renderer {
public:
    ParticleSystemRenderer() : render::Renderer(ClassID::ParticleSystemRenderer, DeferRegister{}) { register_object(); }
    ~ParticleSystemRenderer() override;
    void on_retire() override;
    void unlink_cached_system();

    int32_t render_mode = 0;       // ParticleSystemRenderMode: 0 Billboard, 1 Stretch, 2 HorizontalBillboard,
                                   // 3 VerticalBillboard, 4 Mesh (submesh 0, triangles or quads), 5 None
    int32_t sort_mode = 0;         // ParticleSystemSortMode: 0 None, 1 Distance, 2 OldestInFront, 3 YoungestInFront,
                                   // 4 Depth
    int32_t render_alignment = 0;  // ParticleSystemRenderSpace: 0 View, 1 World, 2 Local, 3 Facing, 4 Velocity
    float min_particle_size = 0, max_particle_size = 0.5f;
    float camera_velocity_scale = 0, velocity_scale = 0, length_scale = 2;
    float sorting_fudge = 0, normal_direction = 1, shadow_bias = 0;
    Vector3 pivot{0, 0, 0}, flip{0, 0, 0};
    bool allow_roll = true, freeform_stretching = false, rotate_with_stretch_direction = true;
    bool enable_gpu_instancing = true, apply_active_color_space = true;
    int32_t mesh_id = 0;
    mutable ParticleSystem* cached_system = nullptr;
    // Per-frame world-bounds cache for multi-camera frustum culling (stamped by render frame).
    mutable int64_t bounds_cache_stamp = -1;
    mutable size_t bounds_cache_count = 0;
    mutable uint64_t bounds_cache_geom_ver = 0;
    // transform_change_generation() at store time: a camera callback that moves the emitter between two
    // cameras in one frame must not reuse the first camera's bounds.
    mutable uint64_t bounds_cache_tgen = 0;
    mutable int32_t bounds_cache_mesh_id = 0;
    mutable uint64_t bounds_cache_mesh_rev = 0;
    mutable bool bounds_cache_valid = false;
    mutable Vector3 bounds_cache_center{0, 0, 0}, bounds_cache_extents{0, 0, 0};
    // Per-frame multi-camera transient geometry cache hint (render.cpp).
    mutable uint32_t geom_cache_gen = 0;
    mutable uint16_t geom_cache_slot = 0xffffu;
    // Cross-frame persistent GPU vertex buffer cache slot (render.cpp, -1 when not tracked).
    mutable int32_t persistent_vb_slot = -1;

    void compute_local_bounds(Vector3& center, Vector3& extents) const override;
    void compute_world_bounds(Vector3& center, Vector3& extents) const override;
};

// --- Playback API -----------------------------------------------------------------------------------------------

// The systems ParticleSystem's withChildren methods act on: `ps` and every ParticleSystem in its children, parents
// first (only `ps` when !with_children).
std::vector<ParticleSystem*> hierarchy(ParticleSystem* ps, bool with_children);

// Play On Awake and deactivation: called when the GameObject's activeInHierarchy may have changed (SetActive,
// SetParent), on update and before script mutations.
void reconcile(ParticleSystem* ps);
// State queries in Awake see the pending start without consuming a seed or changing the active list.
bool play_on_awake_pending(const ParticleSystem* ps);
// True when at least one ParticleSystem has been created but not yet reconciled.
bool has_unreconciled();

void play(ParticleSystem* ps);
// ParticleSystemStopBehavior: 0 StopEmittingAndClear, 1 StopEmitting.
void stop(ParticleSystem* ps, int32_t behavior);
void pause(ParticleSystem* ps);
void clear(ParticleSystem* ps);
bool is_alive(const ParticleSystem* ps);
// Emits `count` particles now, as the emission module would (shape, start values).
void emit(ParticleSystem* ps, int32_t count);
// ParticleSystem.Emit(EmitParams, int): emits `count` particles with per-field overrides.
void emit(ParticleSystem* ps, const EmitParams& params, int32_t count);
// ParticleSystem.Emit(Particle): emits one explicit particle directly.
void emit_particle(ParticleSystem* ps, const Particle& p);
// Particle.GetCurrentSize / GetCurrentSize3D / GetCurrentColor evaluated against `ps`'s modules.
Vector3 current_size_3d(const ParticleSystem* ps, const Particle& p);
float current_size(const ParticleSystem* ps, const Particle& p);
uint32_t current_color(const ParticleSystem* ps, const Particle& p);
// ParticleSystem.Simulate: advance by t seconds (from the start when restart), then pause.
void simulate(ParticleSystem* ps, float t, bool restart, bool fixed_time_step);
// ParticleSystem.time setter.
void set_time(ParticleSystem* ps, float t);
// Flushes any accumulated PauseAndCatchup / Automatic culled simulation time on `ps` so subsequent reads or
// mutations observe up-to-date particle state. No-op when `ps` has no pending culled time.
void flush_culled_catchup(ParticleSystem* ps);

// --- Per frame ----------------------------------------------------------------------------------------------------

// PreLateUpdate.ParticleSystemBeginUpdateAll: every active system advances by its delta time (scaled or unscaled,
// times simulationSpeed) in up to eight equal substeps targeting max_step. Stop actions run afterwards.
void update(float delta_time, float unscaled_delta_time, float max_step);
// Advances one system by dt seconds (one step, no stop actions): tests, prewarm and Simulate.
void step(ParticleSystem* ps, float dt);

// Per-frame cullingMode and parallel FrameWorkers update statistics and test overrides (simulate.cpp).
struct ParticleUpdateStats {
    uint64_t culled_pause = 0;
    uint64_t culled_catchup = 0;
    uint64_t catchup_flushes = 0;
    uint64_t parallel_dispatches = 0;
    uint64_t parallel_jobs = 0;
    uint64_t serial_jobs = 0;
};
ParticleUpdateStats particle_update_stats();
void reset_particle_update_stats();
// Override RADICAL_PARTICLES_CULL in unit tests (-1: use env, 0: force off, 1: force on).
void set_particles_cull_for_test(int mode);
// Override RADICAL_PARTICLES_PARALLEL in unit tests (-1: use env, 0: force off, 1: force on).
void set_particles_parallel_for_test(int mode);

// Sets the run seed and clears the automatic seed counters for all hierarchy hashes.
void reset_auto_seed(uint32_t seed = 0x5eed1234u);
// Memory used by the automatic seed counters and mesh shape sampling cache (for the stats log).
HeapBytes identity_plays_memory();
HeapBytes mesh_shape_cache_memory();

// Systems that currently have at least one live particle (O(1) maintained in simulate.cpp).
const std::vector<ParticleSystem*>& nonempty_systems();
// Updates `ps`'s membership in nonempty_systems() after external mutations of `ps->particles` (e.g. SetParticles).
void sync_nonempty(ParticleSystem* ps);

// --- Drawing (render.cpp) ---------------------------------------------------------------------------------------

// The ParticleSystem a renderer draws (same GameObject), or null.
ParticleSystem* system_of(const ParticleSystemRenderer* r);
// The ParticleSystemRenderer that draws a ParticleSystem (same GameObject), or null.
ParticleSystemRenderer* renderer_of(const ParticleSystem* ps);
// Basic draw eligibility (active, enabled, has particles and a material). Camera, pass and mesh checks are separate.
bool renderer_visible(const ParticleSystemRenderer* r);
// Where the renderer sorts among scene renderers (its system's world position).
Vector3 renderer_sort_position(const ParticleSystemRenderer* r);
// Conservative world-space AABB for frustum culling; returns false if bounds cannot be safely bounded.
// Pass a non-negative `cache_stamp` (e.g. player frame count) to reuse results across cameras within one frame.
bool renderer_world_bounds(const ParticleSystemRenderer* r, Vector3& center, Vector3& extents,
                           int64_t cache_stamp = -1);
// O(1) world-space sample positions (up to 3 live particles: first, middle, last) for frustum early-accept
// before paying for a full per-particle renderer_world_bounds() scan. Returns false if unavailable or if
// a cached world-bounds result for `cache_stamp` already exists.
bool renderer_sample_world_points(const ParticleSystemRenderer* r, Vector3 out[3], int& count,
                                  int64_t cache_stamp = -1);
// Draws a renderer's particles for the current camera (render::current_camera()).
void draw_renderer(const ParticleSystemRenderer* r);
// Billboard batch key. Nonempty property blocks rule out batching. The scene also checks material and stencil state.
struct ParticleBatchKey {
    render::Material* mat = nullptr;
    render::Texture* override_tex = nullptr;
    int32_t mask_interaction = 0;
    bool ok = false;
};
ParticleBatchKey particle_batch_key(const ParticleSystemRenderer* r);
// Draws consecutive compatible billboard renderers in order, up to 16,383 quads per draw.
void draw_renderer_batch(const ParticleSystemRenderer* const* list, size_t count,
                         const ParticleBatchKey* precomputed_key = nullptr);
// Same-frame multi-camera particle geometry cache statistics (render.cpp).
struct MulticamCacheStats {
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t quads_saved = 0;
    uint64_t mesh_particles_saved = 0;
    uint64_t batch_hits = 0;
};
MulticamCacheStats multicam_cache_stats();
void reset_multicam_cache_stats();
// Cross-frame persistent GPU vertex buffer cache statistics and test overrides (render.cpp).
struct ParticleVBCacheStats {
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t promotions = 0;
    uint64_t updates = 0;
    uint64_t demotions = 0;
    uint64_t evictions = 0;
    uint64_t verts_saved = 0;
    uint64_t bytes_saved = 0;
    size_t resident_buffers = 0;
    size_t resident_bytes = 0;
};
ParticleVBCacheStats particle_vb_cache_stats();
void reset_particle_vb_cache_stats();
// Override RADICAL_PARTICLE_VB_CACHE in unit tests (-1: use env, 0: force off, 1: force on).
void set_particle_vb_cache_for_test(int mode);
// Override total byte budget in unit tests (0: restore platform default).
void set_particle_vb_cache_budget_for_test(size_t max_total_bytes);
// Per-particle frustum culling statistics and test override (render.cpp).
struct ParticleCullStats {
    uint64_t tested = 0;
    uint64_t culled = 0;
    uint64_t frustum_rebuilds = 0;
    uint64_t frustum_ortho_fast = 0;
    uint64_t frustum_cache_hits = 0;
};
ParticleCullStats particle_cull_stats();
void reset_particle_cull_stats();
// Override RADICAL_PARTICLE_FRUSTUM_CULL in unit tests (-1: use env, 0: force off, 1: force on).
void set_particle_frustum_cull_for_test(int mode);
// BakeMesh writes billboard or mesh particles as one triangle list (positions, Color32, UV0), even when disabled.
// The camera supplies the view (null defaults to orthographic along +Z) without frustum culling. Options are
// BakeRotationAndScale (1) and BakePosition (2). No flags give local space. Both flags give world space.
// None mode and Mesh mode without a usable mesh bake an empty mesh. Returns false only if `out` is null.
bool bake_mesh(const ParticleSystemRenderer* r, const Camera* camera, int32_t options, render::Mesh* out);

// Releases cached MeshTemplate GPU index buffers for a retired/destroyed Mesh (called by render::forget_mesh).
void forget_mesh(const render::Mesh* m);
// Releases all cached GPU resources held by particle rendering (device switch / shutdown).
void release_gpu_resources();

// Components for AddComponent and Instantiate.
Component* clone_component(const Component* src);
// Instantiate: references into the cloned hierarchy (sub-emitters, custom simulation space, shape sprite renderer)
// moved from the original's objects to their clones (instance id -> instance id).
void remap_references(ParticleSystem* ps, int32_t (*remap)(int32_t, void*), void* ctx);
void remap_references(ParticleSystem* ps, const std::unordered_map<int32_t, int32_t>& ids);

// Shared default-constructed SystemConfig singleton used by newly constructed ParticleSystems until edit()
// or load_system() replaces it.
std::shared_ptr<SystemConfig> default_system_config();
// Content-hashed weak-reference interning for loaded SystemConfigs (trims excess vector capacity first).
std::shared_ptr<SystemConfig> intern_system_config(SystemConfig&& cfg);
struct SystemConfigCacheStats {
    size_t live_entries = 0;
    size_t expired_entries = 0;
    size_t bucket_count = 0;
    uint64_t hits = 0;
    uint64_t misses = 0;
};
SystemConfigCacheStats system_config_cache_stats();
HeapBytes system_config_cache_memory();
void prune_system_config_cache();
void clear_system_config_cache_for_test();
// Override RADICAL_PARTICLES_INTERN_CONFIG in unit tests (-1: use env, 0: force off, 1: force on).
void set_system_config_intern_for_test(int mode);

}  // namespace radical::particles

namespace radical {
RADICAL_OBJECT_CAST_CLASS_ID(particles::ParticleSystem, ClassID::ParticleSystem);
RADICAL_OBJECT_CAST_CLASS_ID(particles::ParticleSystemRenderer, ClassID::ParticleSystemRenderer);
}  // namespace radical
