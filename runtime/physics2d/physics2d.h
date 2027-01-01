// Physics2D: Unity's 2D physics over Box2D v2.4 (MIT, fetched at a pinned commit; runtime/physics2d/physics2d.cmake).
//
// The model follows Unity's:
// - One world, the default PhysicsScene2D (local physics scenes are not modelled: every scene's handle is it).
//   Physics2DSettings (globalgamemanagers) gives gravity, iterations, the layer collision matrix and the query and
//   callback switches; Physics2D's static properties change them at run time.
// - A Rigidbody2D is a b2Body; its colliders (its GameObject's and its children's, up to the next Rigidbody2D) are
//   fixtures on it. A collider with no Rigidbody2D above it gets a static body of its own at its Transform.
// - Transforms and bodies are reconciled at sync points: before each simulation step, and before queries when
//   Physics2D.autoSyncTransforms is on (Physics2D.SyncTransforms on demand). A Transform moved since the last sync
//   teleports its body; a collider whose shape, scale or place on its body changed is rebuilt. After a step, moved
//   bodies write their pose back to their Transforms.
// - Colliders and bodies join or leave the world as they become active and enabled. Structural changes (SetActive,
//   enabled, SetParent, new or destroyed components) mark the world dirty, so queries see them right away, as in
//   Unity, while pose changes wait for a sync when autoSyncTransforms is off.
// - Triggers never enter Box2D's contact solver: each step tests trigger overlaps itself, which gives Unity's
//   rules (a kinematic body against a static trigger fires; Box2D would make no contact). Collisions come from
//   Box2D's touching, enabled contacts, grouped per collider pair. Messages go out after the step: every Exit, then
//   every Enter, then every Stay, triggers before collisions in each. A pair whose kind changed (a collider made a
//   trigger) is an Exit and a new Enter. Before each message both colliders are checked again: a message whose
//   collider an earlier handler destroyed (or disabled, for Enter and Stay) is dropped; once one side got it, the
//   other side gets it too while its collider exists. Collision Stay is not sent while both bodies sleep.
// - A collider disabled, deactivated or destroyed (Object.Destroy included, which Unity carries out later) leaves the
//   world at once, and its contacts end then (colliders_leaving): with Physics2D.callbacksOnDisable, each gets its
//   Exit in that call, both sides alive; during a dispatch the Exits wait until the messages of the current kind are
//   out. Rigidbody2D.simulated = false is not a leave: its contacts end at the next step, whatever the switch.
// - A Rigidbody2D frozen on both X and Y (RigidbodyConstraints2D) is a kinematic body to Box2D: immovable to
//   others, as Unity's solver treats it. MovePosition's step ignores gravity and damping.
// - PlatformEffector2D's one-way and side rules run in Box2D's PreSolve; a one-way contact disabled on first touch
//   stays disabled until the colliders part, so a body passes through from below.
//
// Every object the world points at is a live native object: Rigidbody2D and Collider2D leave the world in
// on_retire() (core/object.h's graveyard), before anything can free them, and events name objects by instance id.
#pragma once

#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

#include "core/heap_bytes.h"
#include "core/object.h"

class b2Body;
class b2Fixture;
class b2Joint;

namespace radical::physics2d {

// x' = a*x + c*y + tx, y' = b*x + d*y + ty: a 2D affine transform (the XY part of a Transform's matrix).
struct Affine {
    float a = 1, b = 0, c = 0, d = 1, tx = 0, ty = 0;
    Vector2 apply(Vector2 p) const { return {a * p.x + c * p.y + tx, b * p.x + d * p.y + ty}; }
};

// A body's pose: position and angle (radians).
struct Pose {
    float x = 0, y = 0, angle = 0;
};

// PhysicsMaterialCombine2D.
enum Combine : int32_t { Average = 0, Mean = 1, Multiply = 2, Minimum = 3, Maximum = 4 };

class PhysicsMaterial2D final : public Object {
public:
    PhysicsMaterial2D() : Object(ClassID::PhysicsMaterial2D, DeferRegister{}) { register_object(); }
    ~PhysicsMaterial2D() override;
    void on_retire() override;
    float friction = 0.4f;
    float bounciness = 0.0f;
    int32_t friction_combine = Mean;
    int32_t bounce_combine = Maximum;
};

class Rigidbody2D final : public Component {
public:
    Rigidbody2D();
    ~Rigidbody2D() override;
    void on_retire() override;

    // Serialized (Rigidbody2D), Unity's defaults.
    int32_t body_type = 0;  // RigidbodyType2D: 0 Dynamic, 1 Kinematic, 2 Static
    bool simulated = true;
    bool use_full_kinematic_contacts = false;
    bool use_auto_mass = false;
    float mass = 1.0f;
    float linear_damping = 0.0f;
    float angular_damping = 0.05f;
    float gravity_scale = 1.0f;
    int32_t material_id = 0;  // PhysicsMaterial2D by instance id
    uint32_t include_layers = 0;
    uint32_t exclude_layers = 0;
    int32_t interpolation = 0;        // RigidbodyInterpolation2D: 0 None, 1 Interpolate, 2 Extrapolate
    int32_t sleep_mode = 1;           // RigidbodySleepMode2D: 0 NeverSleep, 1 StartAwake, 2 StartAsleep
    int32_t collision_detection = 0;  // CollisionDetectionMode2D: 0 Discrete, 1 Continuous (a Box2D bullet)
    int32_t constraints = 0;          // RigidbodyConstraints2D: 1 FreezePositionX, 2 FreezePositionY, 4 FreezeRotation

    // Run time.
    b2Body* body = nullptr;
    // Velocity and angular velocity (degrees per second) kept while there is no body, applied when one is made.
    Vector2 velocity{0, 0};
    float angular_velocity = 0;
    // The Transform's pose at the last sync, or as the last step wrote it.
    Pose synced;
    bool has_synced = false;
    // The exact transform_pose(t) observed after our last sync / write_pose / write_visual_pose /
    // set_body_position / set_body_angle: separates genuine external Transform edits (at any magnitude)
    // from float32 parent-chain round-trip noise or write_pose() sub-tolerance skips.
    Pose synced_transform_pose;
    bool has_synced_transform_pose = false;
    uint64_t synced_transform_version = 0;
    uint32_t synced_pose_seq = 0;
    // The body's own writes (write_pose) as pose_sync sees them: the world version of its Transform chain that
    // pose_sync accounted for, moved on by each own write (0: not known); the version right after the last own write
    // (0: none, or a write that found an edit pose_sync hadn't seen); and what its colliders compare instead of
    // synced_pose_seq and the Transform's world version, which own writes leave alone (pose_sync).
    uint64_t accounted_version = 0;
    uint64_t written_version = 0;
    uint64_t pose_written_version = 0;  // Transform chain version after last write_pose() (regardless of rigid/own)
    uint64_t collider_version = 0;
    uint64_t collider_version_epoch = 0;
    uint32_t collider_pose_seq = 0;
    // MovePosition / MoveRotation, applied by the next step.
    bool move_position = false, move_rotation = false;
    Vector2 move_target{0, 0};
    float move_angle = 0;  // radians
    uint32_t move_position_prep = 0, move_rotation_prep = 0;  // steps begun when each was asked (note_move)
    // Interpolation: the body's poses before and after the last step, and any visual pose currently on Transform.
    Pose interp_from, interp_to;
    Pose interp_displayed_pose;
    bool interp_valid = false;
    bool interp_displayed = false;
    uint64_t interp_written_version = 0;
    // Set by set_body_position / set_body_angle so step() writes back even Static bodies.
    bool body_pose_dirty = false;
    // Per-step writeback tracking for nested Rigidbody2Ds (world.cpp's step()):
    // step_driver_serial matches g_write_driver_serial when this awake non-static body wrote its Transform this step,
    // driving simulated Kinematic children unless they applied MovePosition / MoveRotation this step.
    bool step_moved_pos = false;
    bool step_moved_rot = false;
    bool step_held = false;
    uint32_t step_driver_serial = 0;
    float inertia_override = -1;  // Rigidbody2D.inertia set by script (-1: from the shapes)
    bool center_of_mass_set = false;
    Vector2 center_of_mass{0, 0};
    bool has_live_joint = false;  // attached to >= 1 joint in g_live_joints
    // Last unrotated 2D linear basis (R(-angle) * [w.a, w.b, w.c, w.d]) synced for live joint anchors;
    // body_anchor() is invariant to pure translation and rigid 2D rotation, so unchanged basis skips redundant
    // sync_joints() calls. joint_anchor_version tracks the last non-own Transform chain version reflected in
    // synced_joint_basis so own write_pose() writes do not invalidate Joint2D::synced_ver_a/b.
    bool has_synced_joint_basis = false;
    float synced_joint_basis[4] = {};
    uint64_t joint_anchor_version = 0;
    // Last unrotated 2D linear basis (R(-angle) * [col_x, col_y, col_z].xy) synced for attached colliders;
    // relative_to(host_pose, collider_world_affine) is invariant to rigid body translation/rotation, so an
    // unchanged body basis (including local-Z XY projection for 3D-tilted bodies) lets rigidly-attached child
    // colliders skip world_affine/relative_to in pose_sync().
    bool has_synced_body_basis = false;
    float synced_body_basis[6] = {};
    // Cached check that this body's Transform subtree contains no other Rigidbody2D, no child Joint2D, no
    // RectTransform, and no Collider2D hosted on a different b2Body (valid while live/reparent/move gens and
    // physics_subtree_count match), allowing own write_pose() writes to suppress redundant physics_dirty marks.
    bool subtree_self_owned = false;
    uint32_t subtree_check_phys_count = 0;
    uint64_t subtree_check_live_gen = 0;
    uint64_t subtree_check_reparent_gen = 0;
    uint64_t subtree_check_move_gen = 0;
    // Cached ancestor-chain properties above this body's Transform (for write_pose / write_visual_pose),
    // keyed on ancestor transform_versions (depth <= 3) or physics_transform_change_generation (depth >= 4)
    // and physics2d_reparent_generation().
    struct ParentChainCache {
        const Transform* parent = nullptr;
        const Transform* grandparent = nullptr;
        const Transform* great_grandparent = nullptr;
        uint64_t reparent_gen = 0;
        uint64_t phys_gen = 0;
        uint64_t parent_ver = 0;
        uint64_t grandparent_ver = 0;
        uint64_t great_grandparent_ver = 0;
        uint64_t max_version = 0;
        Vector3 trans_pos[4] = {};
        bool valid = false;
        uint8_t depth = 0;
        bool rigid_2d = false;
        bool uniform_pos_3d = false;
        bool any_3d_rot = false;
        bool pure_trans = false;
        bool has_zero_below = false;
        bool has_zero_above = false;
        uint8_t nonzero_pos_count = 0;
    } parent_chain;
    int32_t synced_go_id = 0;     // game_object->instance_id at last body sync (detects add_component moves)
    size_t registry_index = SIZE_MAX;
};

// UnityEngine.ColliderErrorState2D.
enum class ColliderErrorState : int32_t {
    None = 0,
    NoShapes = 1,
    RemovedShapes = 2,
};

class Collider2D final : public Behaviour {
public:
    explicit Collider2D(ClassID shape);
    ~Collider2D() override;
    void on_retire() override;

    // Collider2D's serialized fields.
    float density = 1.0f;
    int32_t material_id = 0;  // PhysicsMaterial2D by instance id
    uint32_t include_layers = 0;
    uint32_t exclude_layers = 0;
    int32_t layer_override_priority = 0;
    uint32_t force_send_layers = 0xffffffffu, force_receive_layers = 0xffffffffu;
    uint32_t contact_capture_layers = 0xffffffffu, callback_layers = 0xffffffffu;
    bool is_trigger = false;
    bool used_by_effector = false;
    int32_t composite_operation = 0;
    int32_t composite_order = 0;
    Vector2 offset{0, 0};
    // Shapes, by class.
    Vector2 size{1, 1};           // Box, Capsule
    float edge_radius = 0;        // Box, Edge
    float radius = 0.5f;          // Circle
    int32_t direction = 0;        // Capsule: CapsuleDirection2D 0 Vertical, 1 Horizontal
    std::vector<std::vector<Vector2>> paths;  // Polygon
    std::vector<Vector2> points;              // Edge
    bool use_adjacent_start = false, use_adjacent_end = false;
    Vector2 adjacent_start{0, 0}, adjacent_end{0, 0};
    bool auto_tiling = false;
    bool use_delaunay_mesh = false;

    // Run time.
    b2Body* host = nullptr;          // the body its fixtures are on
    bool own_body = false;           // host is a static body of its own (no Rigidbody2D)
    int32_t attached_id = 0;         // its Rigidbody2D, by instance id (0: none)
    int32_t synced_go_id = 0;        // game_object->instance_id at last sync (detects add_component moves)
    std::vector<b2Fixture*> fixtures;
    // More than one fixture, or one whose shape has several children (an edge chain): set with the fixtures, so the
    // step's snapshot doesn't read every fixture's shape.
    bool multi_fixture = false;
    // How far its shapes reach from its body's origin, when they are all circles and polygons (-1 otherwise), and
    // whether they are all polygons: set with the fixtures, for world.cpp's overlap certificates.
    float reach = -1.0f;
    bool all_polygons = false;
    Affine built_relative;           // collider space to host body space when the fixtures were made
    bool built_pose_valid = false;   // false when last build had a non-finite pose/affine or invalid AABB
    uint32_t built_version = 0;      // shape_version when the fixtures were made
    uint32_t shape_version = 1;      // bumped by every shape or material change
    // Bumped when the collider leaves the world or is enabled or disabled: a pair seen before and after such a change
    // is a new contact (Exit, then Enter), even when no step saw it apart.
    uint32_t epoch = 0;
    // Object.Destroy was called on it (or its GameObject): out of the world until the destroy point retires it.
    bool doomed = false;
    // Participated in an IgnoreCollision(..., true) pair: on_retire() purges g_ignored entries for this collider.
    bool has_ignored = false;
    // Queued in world.cpp's g_shape_dirty_colliders for incremental pose_sync().
    bool shape_dirty = false;
    int32_t built_layer = -1;
    // The material in force (collider's, else the body's, else the project default), resolved at build.
    float friction = 0.4f, bounciness = 0.0f;
    int32_t friction_combine = Mean, bounce_combine = Maximum;
    size_t registry_index = SIZE_MAX;
    int32_t step_idx = -1;  // transient index into world.cpp's per-step flat collider cache
    ColliderErrorState error_state = ColliderErrorState::None;
    uint64_t synced_transform_version = 0;
    uint32_t synced_host_pose_seq = 0;
    uint32_t build_seq = 0;
    // pose_sync's world_affine walk from the collider's Transform up to (not into) its body's Transform, kept while
    // those Transforms are the same, in the same chain, with the same locals (world.cpp, collider_world_affine).
    struct BelowBody {
        const Transform* body_t = nullptr;
        uint64_t version = 0;      // the greatest transform_version among them
        uint64_t reparent_gen = 0;  // physics2d_reparent_generation() when kept
        Vector3 p{}, ex{}, ey{};
        bool valid = false;
    } below_body;
    // query.cpp's per-query marks: in this query's results already (query_slot: where), or skipped by it.
    uint32_t query_mark = 0, query_slot = 0, skip_mark = 0;
    struct TriggerCache {
        b2Body* host = nullptr;
        float px = 0, py = 0, s = 0, c = 1;
        float min_x = 0, min_y = 0, max_x = 0, max_y = 0;
        float aa_min_x = 0, aa_min_y = 0, aa_max_x = 0, aa_max_y = 0;
        float aa_radius = 0;
        uint32_t build_seq = 0;
        uint32_t epoch = 0;
        uint32_t include_layers = 0;
        uint32_t exclude_layers = 0;
        int32_t priority = 0;
        uint8_t layer = 0;
        bool own_body = false;
        bool moving = false;
        bool is_trigger = false;
        bool is_aa_box = false;
        bool aabb_valid = false;
        bool valid = false;
    } trigger_cache;

    void changed();
};

class PlatformEffector2D final : public Behaviour {
public:
    PlatformEffector2D();
    ~PlatformEffector2D() override;
    void on_retire() override;
    bool use_collider_mask = true;
    uint32_t collider_mask = 0xffffffffu;
    float rotational_offset = 0;  // degrees
    bool use_one_way = true;
    bool use_one_way_grouping = false;
    float surface_arc = 180;  // degrees
    bool use_side_friction = false;
    bool use_side_bounce = false;
    float side_arc = 1;  // degrees
};

// 2D joints (SpringJoint2D, HingeJoint2D, TargetJoint2D, RelativeJoint2D):
// - SpringJoint2D: b2DistanceJoint between its GameObject's Rigidbody2D and the connected one (or static ground),
//   soft at `frequency` (Hz) and `damping_ratio`, rigid at frequency 0.
// - HingeJoint2D: b2RevoluteJoint constraining two bodies at anchor/connectedAnchor with optional motor and angle limits
//   (degrees, using Unity's bodyA=attached / bodyB=connected convention).
// - TargetJoint2D: b2MouseJoint pulling a local anchor on its GameObject's Rigidbody2D toward a world-space `target`
//   with a damped spring (`frequency`, `damping_ratio`, `max_force`).
// - RelativeJoint2D: b2MotorJoint driving a body to maintain `linear_offset` and `angular_offset` relative to its
//   connected body (or world origin), bounded by `max_force`, `max_torque`, and `correction_scale`.
// A joint joins the world when it is enabled, active and its required bodies are in it, and leaves before either body
// does. A change of its bodies or of enableCollision remakes the Box2D joint at the next sync; anchors and per-joint
// parameters change in place. Breaking checks reaction force/torque against breakForce/breakTorque after each step.
// Marks joint structural/parameter state dirty so the next sync_joints() re-evaluates g_joints.
void mark_joints_dirty();

class Joint2D final : public Behaviour {
public:
    explicit Joint2D(ClassID kind);
    ~Joint2D() override;
    void on_retire() override;
    void changed() {
        config_version++;
        mark_joints_dirty();
    }  // remade at the next sync
    void params_changed() {
        params_version++;
        mark_joints_dirty();
    }  // changed in place at the next sync

    // Joint2D base serialized fields, Unity's defaults.
    bool enable_collision = false;
    int32_t connected_body_id = 0;  // Rigidbody2D by instance id; 0: the joint holds to a point of the world
    float break_force = std::numeric_limits<float>::infinity();
    float break_torque = std::numeric_limits<float>::infinity();
    int32_t break_action = 3;  // JointBreakAction2D: Ignore, CallbackOnly, Disable, Destroy

    // AnchoredJoint2D (SpringJoint2D, HingeJoint2D) and TargetJoint2D (`anchor`).
    bool auto_configure_connected_anchor = false;  // Unity's for a joint made at run time (AddComponent)
    Vector2 anchor{0, 0};            // in the joint's body's Transform's space
    Vector2 connected_anchor{0, 0};  // in the connected body's Transform's space, or the world's

    // SpringJoint2D and TargetJoint2D (`damping_ratio`, `frequency`).
    bool auto_configure_distance = true;
    float distance = 1;
    float damping_ratio = 0;  // 1.0f for TargetJoint2D (set in ctor)
    float frequency = 1;

    // HingeJoint2D.
    bool use_connected_anchor = true;
    bool use_motor = false;
    float motor_speed = 0;          // degrees / second
    float motor_max_torque = 10000;
    bool use_limits = false;
    float limits_min = 0;           // degrees
    float limits_max = 359;         // degrees

    // TargetJoint2D.
    Vector2 target{0, 0};
    bool auto_configure_target = true;

    // TargetJoint2D and RelativeJoint2D (`max_force`).
    float max_force = 10000;

    // RelativeJoint2D.
    float max_torque = 10000;
    float correction_scale = 0.3f;
    bool auto_configure_offset = true;
    Vector2 linear_offset{0, 0};
    float angular_offset = 0;       // degrees

    // Run time.
    b2Joint* joint = nullptr;
    b2Body* joint_a = nullptr;
    b2Body* joint_b = nullptr;
    uint32_t config_version = 1, built_version = 0;
    uint32_t params_version = 1, built_params = 0;
    bool broken = false;      // broke with breakAction Destroy: out of the world until its destruction
    struct ReconfigureSlot {
        bool value = true;
        bool operator=(bool v) {
            value = v;
            if (v) mark_joints_dirty();
            return v;
        }
        operator bool() const noexcept { return value; }
    } reconfigure;            // auto configuration again at the next sync (made, or an anchor or body set)
    Vector2 built_anchor_a{0, 0}, built_anchor_b{0, 0};  // the bodies' local anchors given to Box2D
    uint64_t synced_ver_a = 0, synced_ver_b = 0;         // effective_world_version of ta/tb at last anchor check
    size_t registry_index = SIZE_MAX;
};

// Unity's auto configuration, now: primary (connectedAnchor / target / offset), then secondary (SpringJoint2D distance).
void configure_joint(Joint2D* j, bool anchor, bool distance);
// Live Box2D joint queries for HingeJoint2D and RelativeJoint2D.
int32_t hinge_limit_state(const Joint2D* j);  // JointLimitState2D: 0 Inactive, 1 LowerLimit, 2 UpperLimit, 3 EqualLimits
float hinge_reference_angle(const Joint2D* j);
float hinge_joint_angle(const Joint2D* j);
float hinge_joint_speed(const Joint2D* j);
float hinge_motor_torque(const Joint2D* j, float time_step);
Vector2 relative_target(const Joint2D* j);
// What a joint's breaking does beyond Box2D: OnJointBreak2D (bindings/physics2d.cpp sets it); a test replaces it.
using JointBreakSink = void (*)(Joint2D* j);
void set_joint_break_sink(JointBreakSink sink);
void set_default_joint_break_sink(JointBreakSink sink);

bool is_collider(ClassID id);
Rigidbody2D* rigidbody_of(const Collider2D* c);  // attached Rigidbody2D, null if none or gone
PhysicsMaterial2D* material(int32_t id);

// --- Settings ---------------------------------------------------------------------------------------------------

struct Settings {
    Vector2 gravity{0, -9.81f};
    int32_t default_material_id = 0;
    int32_t velocity_iterations = 8;
    int32_t position_iterations = 3;
    float bounce_threshold = 1.0f;
    float max_linear_correction = 0.2f, max_angular_correction = 8.0f;
    float max_translation_speed = 100.0f, max_rotation_speed = 360.0f;
    float baumgarte_scale = 0.2f, baumgarte_toi_scale = 0.75f;
    float time_to_sleep = 0.5f, linear_sleep_tolerance = 0.01f, angular_sleep_tolerance = 2.0f;
    float default_contact_offset = 0.01f, contact_threshold = 0.0f;
    int32_t simulation_mode = 0;  // SimulationMode2D: 0 FixedUpdate, 1 Update, 2 Script
    uint32_t simulation_layers = 0xffffffffu;
    int32_t max_sub_step_count = 4;
    float min_sub_step_fps = 30;
    bool use_sub_stepping = false, use_sub_step_contacts = false;
    bool queries_hit_triggers = true;
    bool queries_start_in_colliders = true;
    bool callbacks_on_disable = true;
    bool reuse_collision_callbacks = true;
    bool auto_sync_transforms = false;
    uint32_t layer_collision[32];  // bit j of [i]: layers i and j collide
    Settings() {
        for (uint32_t& m : layer_collision) m = 0xffffffffu;
    }
};
// The project's Physics2DSettings, read from globalgamemanagers on first use (defaults without game data).
Settings& settings();
// Layer matrix and IgnoreCollision changes: existing contacts are filtered again at the next step.
void layer_matrix_changed();
void set_ignore_collision(Collider2D* a, Collider2D* b, bool ignore);
bool ignore_collision(const Collider2D* a, const Collider2D* b);
// Gravity and other settings that live in Box2D's world.
void settings_changed();

// --- Simulation -------------------------------------------------------------------------------------------------

// The FixedUpdate step (Physics2DFixedUpdate), the per-frame step (Physics2DUpdate) when simulationMode is Update,
// and Physics2D.Simulate (any mode; false if the world is stepping already). Each dispatches the step's messages.
// fixed_update takes the step's start time (Time.fixedTime); frame_update the frame's time, at which interpolated
// bodies (Rigidbody2D.interpolation) are placed between their last two step poses (or extrapolated forward).
// reset_interpolation restores displayed visual poses to interp_to before FixedUpdate without corrupting rb->synced
// or clobbering external script edits to Transform.
void reset_interpolation();
void fixed_update(float dt, double fixed_time = 0);
// Split FixedUpdate helpers for overlapping disjoint Physics2D simulation on the main thread
// while Physics3D runs PxScene::simulate() asynchronously on a background worker.
bool has_fixed_step_work();
bool shares_transform_with_3d_rigidbody();
bool fixed_update_step_only(float dt, double fixed_time = 0);
void fixed_update_dispatch_only();
void frame_update(float dt, double time = 0);
bool simulate(float dt, uint32_t layers = 0xffffffffu);
// Physics2D.SyncTransforms: Transforms to bodies now.
void sync_transforms();
// Before a query or a read of physics state: structural changes always, poses too with autoSyncTransforms.
void prepare_query();
// Marks the world's set of bodies and colliders as changed: all of it, or the bodies and colliders under `root`
// (SetActive, SetParent). New components mark themselves; only what changed is looked at again by the next sync.
void mark_dirty();
void mark_dirty(GameObject* root);
// Behaviour.enabled changed (the player calls it for every Behaviour; only colliders matter).
void behaviour_enabled_changed(Behaviour* b);
// Colliders leave the world now (Unity's rule, conformance probe physics2d-exit): `o` is a GameObject (every collider
// on it and below it: SetActive(false), a deactivating SetParent, Destroy, DestroyImmediate) or a Collider2D (Destroy,
// DestroyImmediate). `destroyed`: a Destroy, which keeps them out until the object is retired. Their contacts end, and
// with Physics2D.callbacksOnDisable each contact the scripts saw begin gets its Exit, to both sides, before this
// returns (during a dispatch, after the messages of the current kind). Other objects are ignored.
// Only synchronous Exits can interleave with other native components in an activity transition.
// The caller may schedule this batch, using the same delivery function and liveness checks for each Exit.
struct Event;
using EventSink = void (*)(const Event& e);
using ExitBatch = std::function<void(const std::vector<Event>&, EventSink)>;
void colliders_leaving(Object* o, bool destroyed, const ExitBatch& batch = {});
// The physics world, made on first use; null before (no physics object yet).
bool has_world();

// A Rigidbody2D's pose as Box2D has it (its Transform's when it has no body).
Pose body_pose(Rigidbody2D* rb);
void set_body_position(Rigidbody2D* rb, Vector2 p);
void set_body_angle(Rigidbody2D* rb, float radians);
Vector2 body_velocity(Rigidbody2D* rb);
void set_body_velocity(Rigidbody2D* rb, Vector2 v);
float body_angular_velocity(Rigidbody2D* rb);  // degrees per second
void set_body_angular_velocity(Rigidbody2D* rb, float deg);
// Mass properties, flags and every serialized setting re-applied to its body (after a script changed one). With
// `material`, its colliders also take up the body's new PhysicsMaterial2D (rebuilt at the next sync).
// Rigidbody2D.MovePosition / MoveRotation set the body's move flags: call this with them, so the next step applies them
// (a step the body isn't in the world for drops them).
void note_move(Rigidbody2D* rb, bool position, bool rotation);
void body_changed(Rigidbody2D* rb, bool material = false);
// Collider changed (shape, trigger, material, offset): rebuilt now, or with `now` false at the next sync, query or mass
// read (apply_pending_shapes). A rebuild wakes the collider's body and the bodies its old and new shapes overlap.
void collider_changed(Collider2D* c, bool now = true, bool from_animator = false);
// The rebuilds collider_changed(c, false) left pending, now (every sync and query does this first).
void apply_pending_shapes();

// --- Events -----------------------------------------------------------------------------------------------------

enum class EventKind : uint8_t { TriggerEnter, TriggerStay, TriggerExit, CollisionEnter, CollisionStay, CollisionExit };

struct ContactPoint {
    Vector2 point{0, 0};
    Vector2 normal{0, 0};  // from collider B to collider A (A's view: "pushes A away from B")
    float separation = 0;
    float normal_impulse = 0, tangent_impulse = 0;
    bool enabled = true;
};

struct Event {
    EventKind kind = EventKind::TriggerEnter;
    int32_t collider_a = 0, collider_b = 0;    // instance ids
    int32_t body_a = 0, body_b = 0;            // their Rigidbody2Ds' instance ids (0: none)
    Vector2 velocity_a{0, 0}, velocity_b{0, 0};
    float friction = 0, bounciness = 0;
    bool enabled = true;
    bool presolve_velocity = false;            // velocity_a/b are the bodies' velocities before the solve
    std::vector<ContactPoint> contacts;        // collisions
};

// The events of the last step, before dispatch (tests).
const std::vector<Event>& last_events();
// What dispatches events: player::send_physics_message by default; a test replaces it.
void set_event_sink(EventSink sink);
// Default dispatch: each event to the scripts of both sides' GameObjects (and their Rigidbody2Ds' GameObjects),
// Unity's message names, a Collider2D or Collision2D argument (bindings/physics2d.cpp sets it).
void set_default_event_sink(EventSink sink);

// Whether two colliders touch (a touching collision or an overlapping trigger at the last step).
bool touching(const Collider2D* a, const Collider2D* b);
// Every collider `c` touches at the last step, with whether it was a trigger pair.
void touching_colliders(const Collider2D* c, std::vector<int32_t>& out);

// --- Queries (query.cpp) ----------------------------------------------------------------------------------------

// ContactFilter2D, Unity's layout (28 bytes).
struct ContactFilter {
    bool use_triggers = true;
    bool use_layer_mask = false;
    bool use_depth = false;
    bool use_outside_depth = false;
    bool use_normal_angle = false;
    bool use_outside_normal_angle = false;
    uint8_t pad_[2] = {0, 0};
    int32_t layer_mask = -1;
    float min_depth = -std::numeric_limits<float>::infinity(), max_depth = std::numeric_limits<float>::infinity();
    float min_normal_angle = 0, max_normal_angle = 359.9999f;
};
static_assert(sizeof(ContactFilter) == 28, "UnityEngine.ContactFilter2D layout");

struct Hit {
    Collider2D* collider = nullptr;
    Vector2 centroid{0, 0}, point{0, 0}, normal{0, 0};
    float distance = 0, fraction = 0;
};

// Stack-allocated buffer with transparent heap spillover past N elements: zero heap allocations for typical
// Physics2D queries (<= N hits/colliders) while staying reentrant and safe across any call depth or overflow.
template <class T, size_t N = 32>
class SmallBuf {
    static_assert(std::is_trivially_copyable_v<T>, "SmallBuf requires trivially copyable elements");

public:
    SmallBuf() = default;
    SmallBuf(const SmallBuf&) = delete;
    SmallBuf& operator=(const SmallBuf&) = delete;

    void clear() noexcept {
        size_ = 0;
        if (!heap_.empty()) heap_.clear();
        data_ = inline_;
    }
    void push_back(const T& v) {
        if (data_ == inline_) {
            if (size_ < N) {
                inline_[size_++] = v;
                return;
            }
            heap_.reserve(N * 2);
            heap_.assign(inline_, inline_ + N);
        }
        heap_.push_back(v);
        data_ = heap_.data();
        size_ = heap_.size();
    }
    void truncate(size_t n) noexcept {
        if (n >= size_) return;
        size_ = n;
        if (data_ != inline_) heap_.resize(n);
    }
    T* data() noexcept { return data_; }
    const T* data() const noexcept { return data_; }
    size_t size() const noexcept { return size_; }
    bool empty() const noexcept { return size_ == 0; }
    T& operator[](size_t i) noexcept { return data_[i]; }
    const T& operator[](size_t i) const noexcept { return data_[i]; }
    T& front() noexcept { return data_[0]; }
    const T& front() const noexcept { return data_[0]; }
    T* begin() noexcept { return data_; }
    T* end() noexcept { return data_ + size_; }
    const T* begin() const noexcept { return data_; }
    const T* end() const noexcept { return data_ + size_; }

private:
    T inline_[N];
    std::vector<T> heap_;
    T* data_ = inline_;
    size_t size_ = 0;
};

// Collider passes the filter (triggers, layer mask, depth); normals are filtered with filter_normal.
bool filter_collider(const Collider2D* c, const ContactFilter& f);
bool filter_normal(Vector2 n, const ContactFilter& f);

// Each query also comes as one that fills `out` (cleared first), either a std::vector or a stack SmallBuf<..., 32>.
std::vector<Hit> raycast(Vector2 origin, Vector2 dir, float distance, const ContactFilter& f,
                         int start_in_colliders_override = -1);
void raycast(Vector2 origin, Vector2 dir, float distance, const ContactFilter& f, std::vector<Hit>& out,
             int start_in_colliders_override = -1);
void raycast(Vector2 origin, Vector2 dir, float distance, const ContactFilter& f, SmallBuf<Hit, 32>& out,
             int start_in_colliders_override = -1);
// Bounded-count raycast: fills up to the first `max_hits` nearest hits in sorted order, clipping BVH maxFraction
// once `max_hits` hits are found (used by RaycastNonAlloc / RaycastArray_Internal_Injected).
void raycast_limited(Vector2 origin, Vector2 dir, float distance, const ContactFilter& f, size_t max_hits,
                     SmallBuf<Hit, 32>& out, int start_in_colliders_override = -1);
// The first hit of raycast() (false: none), the ray clipped at the nearest hit so far.
bool raycast_first(Vector2 origin, Vector2 dir, float distance, const ContactFilter& f, Hit& hit,
                   int start_in_colliders_override = -1);
// Linecast from `a` to `b` (computes segment length once, single BVH walk).
void linecast(Vector2 a, Vector2 b, const ContactFilter& f, SmallBuf<Hit, 32>& out);
void linecast_limited(Vector2 a, Vector2 b, const ContactFilter& f, size_t max_hits, SmallBuf<Hit, 32>& out);
bool linecast_first(Vector2 a, Vector2 b, const ContactFilter& f, Hit& hit);
// Shapes cast along dir: kind 0 circle (size.x radius), 1 box (size, angle degrees), 2 capsule (size, direction).
std::vector<Hit> shape_cast(int kind, Vector2 origin, Vector2 size, float angle, int capsule_direction, Vector2 dir,
                            float distance, const ContactFilter& f, int start_in_colliders_override = -1);
void shape_cast(int kind, Vector2 origin, Vector2 size, float angle, int capsule_direction, Vector2 dir, float distance,
                const ContactFilter& f, std::vector<Hit>& out, int start_in_colliders_override = -1);
void shape_cast(int kind, Vector2 origin, Vector2 size, float angle, int capsule_direction, Vector2 dir, float distance,
                const ContactFilter& f, SmallBuf<Hit, 32>& out, int start_in_colliders_override = -1);
// A collider's (or a body's colliders') shapes cast from where they are; `ignore_siblings` skips the colliders on
// the same body.
std::vector<Hit> collider_cast(const std::vector<Collider2D*>& casters, Vector2 dir, float distance,
                               const ContactFilter& f, bool ignore_siblings);
void collider_cast(Collider2D* const* casters, size_t caster_count, Vector2 dir, float distance,
                   const ContactFilter& f, bool ignore_siblings, SmallBuf<Hit, 32>& out);
// 3D ray against colliders at their Transform's z (Physics2D.GetRayIntersection).
std::vector<Hit> ray_intersection(Vector3 origin, Vector3 dir, float distance, int32_t layer_mask);
void ray_intersection(Vector3 origin, Vector3 dir, float distance, int32_t layer_mask, SmallBuf<Hit, 32>& out);
std::vector<Collider2D*> overlap_point(Vector2 p, const ContactFilter& f);
void overlap_point(Vector2 p, const ContactFilter& f, std::vector<Collider2D*>& out);
void overlap_point(Vector2 p, const ContactFilter& f, SmallBuf<Collider2D*, 32>& out);
Collider2D* overlap_point_first(Vector2 p, const ContactFilter& f);
std::vector<Collider2D*> overlap_shape(int kind, Vector2 center, Vector2 size, float angle, int capsule_direction,
                                       const ContactFilter& f);
void overlap_shape(int kind, Vector2 center, Vector2 size, float angle, int capsule_direction, const ContactFilter& f,
                   std::vector<Collider2D*>& out);
void overlap_shape(int kind, Vector2 center, Vector2 size, float angle, int capsule_direction, const ContactFilter& f,
                   SmallBuf<Collider2D*, 32>& out);
Collider2D* overlap_shape_first(int kind, Vector2 center, Vector2 size, float angle, int capsule_direction,
                                const ContactFilter& f);
std::vector<Collider2D*> overlap_collider(const Collider2D* c, const ContactFilter& f);
void overlap_collider(const Collider2D* c, const ContactFilter& f, std::vector<Collider2D*>& out);
void overlap_collider(const Collider2D* c, const ContactFilter& f, SmallBuf<Collider2D*, 32>& out);
bool collider_overlap_point(const Collider2D* c, Vector2 p);
// The collider's world AABB (false when it has no shapes in the world).
bool collider_bounds(const Collider2D* c, Vector2& lo, Vector2& hi);
// Closest point on the collider to p (p itself when inside).
Vector2 closest_point(const Collider2D* c, Vector2 p);
struct Distance {
    Vector2 point_a{0, 0}, point_b{0, 0}, normal{0, 0};
    float distance = 0;
    bool valid = false;
};
Distance collider_distance(const Collider2D* a, const Collider2D* b);

// Contact point returned by Physics2D/Collider2D/Rigidbody2D.GetContacts (matches Unity 6 ContactPoint2D, 64 bytes).
struct ContactResult {
    Vector2 point{0, 0};
    Vector2 normal{0, 0};             // from collider (other) toward other_collider (self)
    Vector2 relative_velocity{0, 0};  // velocity of collider (other) minus velocity of other_collider (self)
    float friction = 0.0f;
    float bounciness = 0.0f;
    float separation = 0.0f;
    float normal_impulse = 0.0f;
    float tangent_impulse = 0.0f;
    int32_t collider = 0;             // incoming / other collider instance id
    int32_t other_collider = 0;       // queried / self collider instance id
    int32_t rigidbody = 0;            // incoming / other rigidbody instance id (0 if none)
    int32_t other_rigidbody = 0;      // queried / self rigidbody instance id (0 if none)
    int32_t enabled = 0;              // 1 if contact response is enabled, 0 if disabled
};
static_assert(sizeof(ContactResult) == 64, "UnityEngine.ContactPoint2D layout");

// Active contact points (solid non-trigger contacts) and contacting colliders (solid + trigger when permitted).
void collider_contacts(const Collider2D* c, const ContactFilter& f, SmallBuf<ContactResult, 32>& out);
void collider_pair_contacts(const Collider2D* a, const Collider2D* b, const ContactFilter& f,
                            SmallBuf<ContactResult, 32>& out);
void rigidbody_contacts(const Rigidbody2D* rb, const ContactFilter& f, SmallBuf<ContactResult, 32>& out);
void collider_contact_colliders(const Collider2D* c, const ContactFilter& f, SmallBuf<Collider2D*, 32>& out);
void rigidbody_contact_colliders(const Rigidbody2D* rb, const ContactFilter& f, SmallBuf<Collider2D*, 32>& out);

// --- Helpers for the bindings and the loader --------------------------------------------------------------------

// The 2D affine of a Transform (its world matrix's XY part) and its pose (position, z-rotation).
Affine world_affine(const Transform* t);
Pose transform_pose(const Transform* t);

// Native components for AddComponent and Instantiate (registered with player::register_component_maker).
Component* clone_component(const Component* src);

// TEST-ONLY: drops the world and every setting (tests/physics2d/physics2d_test.cpp).
void reset_for_test();
// TEST-ONLY: override RADICAL_PHYSICS2D_SUBSTEP_CACHE at runtime (tests/physics2d/physics2d_test.cpp).
void set_substep_cache_enabled_for_test(bool enabled);
// TEST-ONLY: override RADICAL_PHYSICS2D_EVENT_HASH mode (-1: env, 0/1/2: forced mode).
void set_event_hash_mode_for_test(int mode);
// TEST-ONLY: resets cached Collision2D layout and reused Collision2D pool (when unit tests swap fake IL2CPP tables).
void reset_collision_cache_for_test();
// TEST-ONLY: counters for pose_sync(), sync_joints(), write_pose(), step saved bodies, and trigger bucket builds (tests/physics2d/physics2d_test.cpp).
uint64_t pose_sync_walks_for_test();
uint64_t pose_sync_full_walks_for_test();
uint64_t pose_sync_dirty_visits_for_test();
uint64_t joint_sync_calls_for_test();
uint64_t joint_basis_recomputes_for_test();
uint64_t start_in_aabb_walks_for_test();
uint64_t write_pose_calls_for_test();
uint64_t step_saved_bodies_for_test();
uint64_t trigger_bucket_builds_for_test();
uint64_t live_refresh_count_for_test();
uint64_t b2_step_calls_for_test();
uint64_t step_cols_full_rebuilds_for_test();
// TEST-ONLY: number of active IgnoreCollision pairs in g_ignored (tests/physics2d/physics2d_test.cpp).
size_t ignored_pair_count_for_test();
// Logs the cumulative RADICAL_PHYSICS2D_EVENT_HASH summary if enabled (no-op by default).
void log_event_hash_summary();
// Debug-only RADICAL_PHYSICS2D_EVENT_HASH=1|2 helpers (cached flag, zero work when off).
bool event_hash_enabled();
void note_delivered_callback(EventKind kind, int32_t self_col_id, int32_t other_col_id, int32_t target_go_id);

// The step's caches kept between steps: the overlap certificates, the sorted pairs and the deferred Exits (for the
// stats log's breakdown).
HeapBytes step_cache_memory();

// Read-only C-heap estimate for Box2D world internals + physics2d registries (for stats.cpp).
struct WorldMemoryStats {
    HeapBytes heap;
    int bodies = 0;
    int fixtures = 0;
    int joints = 0;
    int contacts = 0;
    int proxies = 0;
};
WorldMemoryStats world_memory_stats();

}  // namespace radical::physics2d

namespace radical {
RADICAL_OBJECT_CAST_CLASS_ID(physics2d::PhysicsMaterial2D, ClassID::PhysicsMaterial2D);
RADICAL_OBJECT_CAST_CLASS_ID(physics2d::Rigidbody2D, ClassID::Rigidbody2D);
inline bool class_is_collider2d_base(ClassID id) {
    const uint32_t d = uint32_t(id) - uint32_t(ClassID::CircleCollider2D);
    return d <= 12u && ((1u << d) & 0x150Du) != 0;
}
RADICAL_OBJECT_CAST_PRED(physics2d::Collider2D, class_is_collider2d_base);
RADICAL_OBJECT_CAST_CLASS_ID(physics2d::PlatformEffector2D, ClassID::PlatformEffector2D);
inline bool class_is_joint2d_base(ClassID id) noexcept {
    return id == ClassID::SpringJoint2D || id == ClassID::HingeJoint2D ||
           id == ClassID::RelativeJoint2D || id == ClassID::TargetJoint2D;
}
RADICAL_OBJECT_CAST_PRED(physics2d::Joint2D, class_is_joint2d_base);
}  // namespace radical
