// CPU physics scene wrapper (optional worker pool on Vita or via RADICAL_PHYSICS_WORKERS).
// No SDK types or managed objects cross this boundary.
#pragma once

#include "core/math.h"
#include "physics3d/material.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

namespace radical::physics3d {

struct Pose {
    Vector3 position{};
    Quaternion rotation{0, 0, 0, 1};
};

struct Box { Vector3 half_extents; };
struct Sphere { float radius; };
struct Capsule { float radius, half_segment; };  // local Y, excluding the round ends

struct ConvexHull;
struct CookedTriangleMesh;
struct Convex {
    std::shared_ptr<const ConvexHull> hull;
    Vector3 scale{1, 1, 1};  // positive lengths along the hull's local axes
    bool valid() const;
};
using Shape = std::variant<Box, Sphere, Capsule, Convex>;

// Actor-local positions with scale already applied. Index triples define the front faces.
struct TriangleMesh {
    std::vector<Vector3> vertices;
    std::vector<uint32_t> indices;
    bool fast_midphase = false;
};

// PhysX 4.1.2 only implements BVH34 triangle-mesh queries on Intel SIMD targets
// (PX_INTEL_FAMILY && !defined(PX_SIMD_DISABLED)). Other targets (e.g. PS Vita ARM)
// must retain BVH33 while keeping MeshCollider.cookingOptions flag parity.
inline constexpr bool supports_fast_midphase() {
#if (defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)) && \
    !defined(__vita__) && !defined(PX_SIMD_DISABLED)
    return true;
#else
    return false;
#endif
}

enum class Motion { Static, Dynamic, Kinematic };
using BodyId = uint32_t;  // scene-local, never reused within a scene
constexpr BodyId no_body = 0;
struct DynamicHandle {
    void* ptr = nullptr;
    explicit operator bool() const { return ptr != nullptr; }
};

struct StaticHandle {
    void* ptr = nullptr;
    explicit operator bool() const { return ptr != nullptr; }
};

// Contact notification hint flags packed into simulation filter word2 (bits 8..9).
// Default (kContactListenAll) preserves full contact reporting when callers do not supply listener hints.
enum ContactListenBits : uint8_t {
    kContactListenNone      = 0,
    kContactListenEnterExit = 1u << 0,
    kContactListenStay      = 1u << 1,
    kContactListenAll       = kContactListenEnterExit | kContactListenStay,
};

struct Body {
    Shape shape;
    Pose pose{};
    Motion motion = Motion::Static;
    float mass = 1;  // kg, dynamic bodies
    unsigned layer = 0;  // 0..31
    uint32_t collision_mask = ~0u;  // both bodies must accept the other's layer
    uint32_t collider = 0;  // optional caller-owned identifier, returned with a hit
    bool trigger = false;
    Surface surface{};
    uint8_t contact_listen = kContactListenAll;
    bool trigger_listen = true;
};

// Local shapes on one actor. An empty list is valid for a moving body without a collider.
struct Attachment {
    Shape shape;
    Pose local{};
    unsigned layer = 0;
    uint32_t collision_mask = ~0u;
    uint32_t collider = 0;  // optional caller-owned identifier, returned with a hit
    bool trigger = false;
    Surface surface{};
    uint8_t contact_listen = kContactListenAll;
    bool trigger_listen = true;
};

// PhysX 4.1 defaults for unit scale, retained when the player has no PhysicsManager fields.
constexpr float kDefaultContactOffset = 0.02f;
constexpr float kDefaultBounceThreshold = 2.0f;

// Unity PhysicsManager::m_FrictionType values (matching PhysX PxFrictionType).
enum class FrictionType : int32_t { Patch = 0, OneDirectional = 1, TwoDirectional = 2 };

// Unity PhysicsManager::m_SolverType values (matching PhysX PxSolverType).
enum class SolverType : int32_t { PGS = 0, TGS = 1 };

struct SceneOptions {
    bool enable_pcm = true;                   // PhysicsManager::m_ContactsGeneration (0 = Legacy SAT, 1 = PCM)
    bool enable_adaptive_force = false;       // PhysicsManager::m_EnableAdaptiveForce
    bool enable_enhanced_determinism = false; // PhysicsManager::m_EnableEnhancedDeterminism
    FrictionType friction_type = FrictionType::Patch;
    SolverType solver_type = SolverType::PGS;
};
struct Dynamics {
    static constexpr int32_t freeze_rotation = 16 | 32 | 64;
    float mass = 1, drag = 0, angular_drag = 0.05f;
    float max_angular_velocity = 7, sleep_threshold = 0.005f;
    int32_t iterations = 6, velocity_iterations = 1;
    int32_t constraints = 0;  // translation XYZ bits 1..3, rotation XYZ bits 4..6
    int32_t collision_mode = 0;  // discrete, continuous, continuous dynamic, speculative
    bool use_gravity = true, kinematic = false;
    float max_depenetration_velocity = 1e32f;

    Vector3 unlocked_rotation(Vector3 v) const {
        if (constraints & 16) v.x = 0;
        if (constraints & 32) v.y = 0;
        if (constraints & 64) v.z = 0;
        return v;
    }
};

struct Velocity {
    Vector3 linear{}, angular{};
};

struct MassProperties {
    Vector3 center_of_mass{};
    Vector3 inertia_tensor{1, 1, 1};
    Quaternion inertia_rotation{0, 0, 0, 1};
};

enum class ForceMode : int32_t { Force = 0, Impulse = 1, VelocityChange = 2, Acceleration = 5 };

struct Forces {
    Velocity acceleration, velocity_change;
    bool pending = false;
};

enum class JointId : uint32_t {};
constexpr JointId no_joint{};

// Unity angular values are in degrees, including the limit contact distances.
struct JointLimit {
    float limit = 0, bounciness = 0, contact_distance = 0;
};
struct LimitSpring {
    float spring = 0, damper = 0;
};
struct CharacterConstraint {
    Vector3 anchor{}, connected_anchor{};  // metres in actor space, or world space for a null connection
    Vector3 axis{1, 0, 0}, swing_axis{0, 1, 0};
    JointLimit low{-20}, high{20}, swing1{20}, swing2{20};
    LimitSpring twist_spring, swing_spring;
    bool collision = false, preprocessing = true, projection = false;
    float projection_distance = 0.1f, projection_angle = 180;
    float mass_scale = 1, connected_mass_scale = 1;
};

struct Hit {
    BodyId body;
    float distance;
    Vector3 point, normal;
    uint32_t collider = 0;
};

// Keep solid and trigger layers separate so an ignored trigger never hides a solid farther along a cast.
struct QueryMask {
    uint32_t solids, triggers;
    QueryMask(uint32_t layers = ~0u) : solids(layers), triggers(layers) {}
    QueryMask(uint32_t solids, uint32_t triggers) : solids(solids), triggers(triggers) {}
};

using TriggerPair = std::pair<uint32_t, uint32_t>;  // ordered collider identifiers

struct Contact {
    Vector3 point, normal;  // world space, from the second collider towards the first
    float separation;
};

// One PhysX shape pair. No reports while both actors sleep. Removed actors
// never appear in a report, so callers can distinguish rebuilds from sleep by ID.
struct ContactReport {
    uint32_t first, second;
    BodyId actor_a, actor_b;
    bool lost;
    Vector3 relative_velocity, impulse;  // second minus first, and impulse on first
    std::vector<Contact> contacts;
};

enum class InitialOverlap { Include, Exclude };

enum class ControllerId : uint32_t {};  // scene-local, distinct from body IDs
constexpr ControllerId no_controller{};

struct CapsuleController {
    Vector3 position{};  // world centre, upright along Y
    float radius = 0.5f;
    float height = 2;  // total including both hemispheres, strictly greater than 2 * radius
    float skin_width = 0.05f;  // additional contact clearance
    float step_offset = 0.3f;
    float slope_limit_degrees = 45;
    unsigned layer = 0;
    uint32_t collision_mask = ~0u;
    uint32_t collider = 0;
    bool trigger_listen = true;
};

struct ControllerMove {
    enum Collision : uint8_t { Sides = 1, Above = 2, Below = 4 };
    Vector3 position;  // new centre
    uint8_t flags;  // collision bits for this move only
    bool grounded() const { return (flags & Below) != 0; }
};

class Scene {
public:
    static std::unique_ptr<Scene> create(Vector3 gravity = {0, -9.81f, 0},
                                         float contact_offset = kDefaultContactOffset,
                                         float bounce_threshold = kDefaultBounceThreshold,
                                         int worker_count = -1,
                                         SceneOptions options = {});
    ~Scene();
    Scene(const Scene&) = delete;
    Scene& operator=(const Scene&) = delete;

    uint32_t worker_count() const;
    // Bodies reported active by PhysX during the most recent Scene::step() call.
    const std::vector<BodyId>& step_active_bodies() const;
    // Diagnostic counters for tests (zero steady-state overhead).
    uint64_t pruner_rebuild_count_for_test() const;
    uint64_t dynamic_pose_writes_for_test() const;
    uint64_t moved_dynamic_marks_for_test() const;
    uint64_t triangle_mesh_cook_count_for_test() const;
    bool triangle_mesh_fast_midphase_for_test(BodyId id) const;
    uint64_t inline_step_count_for_test() const;
    uint64_t parallel_step_count_for_test() const;
    uint64_t controller_static_trigger_tests_for_test() const;
    uint64_t dynamic_trigger_full_evals_for_test() const;
    uint64_t direct_dynamic_sweeps_for_test() const;
    SceneOptions options_for_test() const;
    uint64_t mass_solves_for_test() const;
    uint64_t shape_pose_updates_for_test() const;
    void set_batch_compound_mass_for_test(bool enabled);

    bool empty() const;
    // True when PhysX simulate()+fetchResults() can have any observable effect (at least one
    // non-kinematic dynamic body, CharacterController, joint, pending kinematic MovePosition/
    // MoveRotation target or post-move velocity reset, or pending constraint-ID release).
    bool needs_simulation_step() const;
    size_t actor_count() const;
    bool has_moving_actors() const;
    BodyId add(const Body& body);  // no_body on invalid input or failure
    // Computes the convex envelope of the point cloud. Hulls can be shared by multiple actors.
    std::shared_ptr<const ConvexHull> cook_convex(const std::vector<Vector3>& points);
    // Cooks a triangle mesh in local space. Cooked meshes can be shared across static actors.
    std::shared_ptr<const CookedTriangleMesh> cook_triangle_mesh(const TriangleMesh& mesh);
    // Attaches a pre-cooked triangle mesh as a static solid with the given local axis scale.
    // Negative scale components mirror geometry and flip triangle winding automatically in PhysX.
    BodyId add_static_mesh(const std::shared_ptr<const CookedTriangleMesh>& mesh, Vector3 scale, Pose pose,
                           unsigned layer, uint32_t collision_mask, uint32_t collider,
                           const Surface& surface = {}, uint8_t contact_listen = kContactListenAll,
                           bool trigger_listen = true);
    // Cooks a static solid synchronously. The caller may discard the arrays on return.
    BodyId add_static_mesh(const TriangleMesh& mesh, Pose pose, unsigned layer, uint32_t collision_mask,
                           uint32_t collider, const Surface& surface = {},
                           uint8_t contact_listen = kContactListenAll, bool trigger_listen = true);
    BodyId add_moving(Pose pose, const Dynamics& dynamics, const std::vector<Attachment>& shapes);
    bool remove(BodyId id);
    uint64_t removal_epoch() const;
    bool has_joint(BodyId id) const;
    // Change kinematic and CCD modes, solver iterations and sleep threshold in place.
    bool set_motion(BodyId id, const Dynamics& dynamics);
    // Same shapes in attachment order, with new layers or collision masks.
    bool set_layers(BodyId id, const std::vector<Attachment>& shapes, bool enabled);
    // Same shapes in attachment order, updating only moved shape local poses in place.
    // Recomputes mass/inertia and wakes eligible affected dynamic bodies when a solid shape moves;
    // defers kinematic inertia refresh until move_kinematic(), mass_properties(), or set_motion().
    // Optional prev_actor_pose/next_actor_pose override the pre-sync/post-sync actor world poses
    // used for wake-up AABBs when parent actor and child shape poses move together.
    bool set_shape_local_poses(BodyId id, const std::vector<Attachment>& shapes, const Dynamics& dynamics,
                               bool* solid_changed = nullptr,
                               const Pose* prev_actor_pose = nullptr,
                               const Pose* next_actor_pose = nullptr,
                               bool update_geometry = false,
                               DynamicHandle handle = {},
                               uint64_t dirty_shape_mask = ~uint64_t(0));
    // Update contact listener hint bits on all shapes of an existing actor (static or dynamic).
    void set_contact_listen(BodyId id, uint8_t contact_listen);
    // Update trigger listener hint bit on all shapes of an actor, one shape of an actor, or a controller.
    void set_trigger_listen(BodyId id, bool trigger_listen);
    void set_trigger_listen_shape(BodyId id, uint32_t collider, bool trigger_listen);
    void set_controller_trigger_listen(ControllerId id, bool trigger_listen);
    // Discrete trigger overlaps involving one existing actor or controller (used when a listener is
    // dynamically added to an already-synced collider so existing overlaps stay in Stay rather than Enter).
    std::vector<TriggerPair> trigger_pairs_for_actor(BodyId id) const;
    std::vector<TriggerPair> trigger_pairs_for_controller(ControllerId id) const;
    // Keep the actor's mass properties and joints while hiding its shapes from simulation and queries.
    void set_detect_collisions(BodyId id, bool enabled);
    bool set_pose(BodyId id, Pose pose);  // teleport a moving body
    bool set_static_pose(BodyId id, Pose pose);  // move an existing static body in-place
    StaticHandle static_handle(BodyId id) const;
    bool set_static_pose_fast(StaticHandle handle, BodyId id, Pose pose, bool is_trigger);
    DynamicHandle dynamic_handle(BodyId id) const;
    bool set_pose_fast(DynamicHandle handle, Pose pose, bool autowake = true);
    Pose pose_fast(DynamicHandle handle) const;
    Velocity velocity_fast(DynamicHandle handle) const;
    bool sleeping_fast(DynamicHandle handle) const;
    std::optional<Velocity> velocity(BodyId id) const;
    std::optional<MassProperties> mass_properties(BodyId id) const;
    Quaternion inertia_rotation(BodyId id) const;  // principal axes relative to the actor
    bool set_angular_velocity(BodyId id, Vector3 velocity);  // dynamic, radians/s
    std::optional<Pose> pose(BodyId id) const;
    bool set_velocity(BodyId id, Vector3 velocity);  // dynamic, m/s
    // Resolve mass and inertia at the call site. Submit both accumulators once before simulation.
    bool accumulate(BodyId id, Forces& forces, ForceMode mode, Vector3 force, Vector3 torque,
                    const Vector3* position = nullptr) const;
    bool accumulate_explosion(BodyId id, Forces& forces, float explosion_force, Vector3 explosion_position,
                              float explosion_radius, float upwards_modifier, ForceMode mode) const;
    void apply(BodyId id, const Forces& forces);
    bool sleeping(BodyId id) const;
    void set_sleeping(BodyId id, bool sleep);
    bool move_kinematic(BodyId id, Pose target);    // reached on the next step
    bool set_gravity(Vector3 gravity);
    bool set_bounce_threshold(float threshold);
    // Symmetric pair-wise collision/trigger ignore by nonzero caller-owned collider identifier.
    void set_ignore_collision(uint32_t a, uint32_t b, bool ignore);
    bool is_collision_ignored(uint32_t a, uint32_t b) const;
    void clear_ignored_collisions(uint32_t collider);
    bool step(float seconds);  // one synchronous step, including fetchResults
    // Split asynchronous step for overlapping PxScene::simulate() on background worker(s)
    // with independent main-thread work (e.g. disjoint Physics2D). step_begin() returns false
    // when no background worker is available or seconds is invalid (leaving the scene unstepped).
    bool step_begin(float seconds);
    bool step_finish();
    bool step_in_flight() const;
    std::vector<ContactReport> take_contacts();  // reports from the last step, moved out for safe dispatch
    void take_contacts(std::vector<ContactReport>& out);
    bool has_body(BodyId id) const;

    // Rest rotation maps the owner's local axes to the connected body's space.
    // Removing either actor also releases its joints.
    JointId add_character_joint(BodyId owner, BodyId connected, Quaternion rest, const CharacterConstraint& joint);
    bool remove_joint(JointId id);

    ControllerId add_controller(const CapsuleController& capsule);  // no_controller on failure
    bool remove_controller(ControllerId id);
    std::optional<Vector3> controller_position(ControllerId id) const;
    // Immediate sweep and slide. Supply displacement in metres, including any gravity.
    // `ignored_colliders` lists collider IDs excluded from blocking this move (for example,
    // colliders attached to the controller's own GameObject or descendant Transform subtree).
    std::optional<ControllerMove> move_controller(ControllerId id, Vector3 displacement, float seconds,
                                                  float min_distance = 0.0001f,
                                                  const uint32_t* ignored_colliders = nullptr,
                                                  size_t ignored_collider_count = 0);

    // Optional worker-pool dispatcher (e.g., FrameWorkers::dispatch) for read-only parallel phases
    // such as sample_trigger_pairs(). Pass nullptr to disable parallel dispatch.
    using ParallelTask = void (*)(void* work, size_t index, uint32_t worker_id);
    using ParallelDispatch = void (*)(void* work, size_t count, ParallelTask task);
    void set_parallel_dispatch(ParallelDispatch dispatch, uint32_t worker_count);
    void set_force_parallel_triggers_for_test(bool force);
    uint64_t parallel_trigger_dispatches_for_test() const;
    uint64_t sq_flushes_before_parallel_for_test() const;

    // Discrete overlaps after a step, one per pair. Participants need unique collider identifiers.
    // The view is valid until the next sample. Copy before dispatching user callbacks.
    const std::vector<TriggerPair>& sample_trigger_pairs() const;
    std::vector<TriggerPair> trigger_pairs() const { return sample_trigger_pairs(); }

    // Query masks select layers independently of simulation filtering. Directions are normalized
    // internally. By default, hits include initial overlaps (distance zero, point unspecified).
    std::optional<Hit> raycast(Vector3 origin, Vector3 direction, float distance, QueryMask mask = {},
                               InitialOverlap initial = InitialOverlap::Include,
                               bool hit_backfaces = false) const;
    bool raycast_any(Vector3 origin, Vector3 direction, float distance, QueryMask mask = {},
                     InitialOverlap initial = InitialOverlap::Include,
                     bool hit_backfaces = false) const;
    std::optional<Hit> sweep(const Shape& shape, Pose start, Vector3 direction, float distance,
                             QueryMask mask = {}, InitialOverlap initial = InitialOverlap::Include,
                             bool hit_backfaces = false) const;
    std::vector<BodyId> overlap(const Shape& shape, Pose pose, QueryMask mask = {}) const;

    // Visit every matching shape in unspecified order. Return false to stop.
    // The visitor runs inside the query and must not mutate the scene.
    using Visitor = bool (*)(void*, const Hit&);
    void raycast_all(Vector3 origin, Vector3 direction, float distance, QueryMask mask,
                     InitialOverlap initial, Visitor visit, void* context,
                     bool hit_backfaces = false) const;
    void sweep_all(const Shape& shape, Pose start, Vector3 direction, float distance, QueryMask mask,
                   InitialOverlap initial, Visitor visit, void* context,
                   bool hit_backfaces = false) const;
    void overlap_all(const Shape& shape, Pose pose, QueryMask mask, Visitor visit, void* context) const;

private:
    BodyId add_actor(Pose pose, const Dynamics* dynamics, const Attachment* shapes, size_t count);
    Scene();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace radical::physics3d
