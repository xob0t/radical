// The Physics2D world: registries, Box2D bodies and fixtures, syncing with Transforms, the step and its events.
#include <algorithm>
#include <cstddef>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <limits>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "assets/assets.h"
#include "box2d/b2_distance.h"
#include "box2d/box2d.h"
#include "core/det_math.h"
#include "core/log.h"
#include "core/profile.h"
#include "core/unity_math.h"
#include "physics2d/geometry.h"
#include "physics2d/physics2d.h"
#include "physics2d/world_internal.h"
#include "player/player.h"
#include "serialize/asset_db.h"
#include "serialize/classes.h"

namespace radical::physics2d {

namespace {

using unity_math::kPi;
constexpr float kDeg = unity_math::kDeg2Rad;

b2World* g_world = nullptr;
// What the next sync looks at again: everything, the bodies and colliders under these GameObjects (by id), and new or
// re-hosted components.
bool g_dirty_all = true;
std::unordered_set<int32_t> g_dirty_roots;
std::unordered_set<Object*> g_pending;
bool g_stepping = false;  // inside a step or its dispatch: Physics2D.Simulate refuses
std::vector<Rigidbody2D*> g_bodies;
std::vector<Collider2D*> g_colliders;
std::vector<Joint2D*> g_joints;
b2Body* g_ground = nullptr;  // the static body world-anchored joints hold to (Box2D's joints join two bodies)
// Joints in the world with enableCollision off: the contact rule joint_separates applies only while there are any.
int32_t g_separating_joints = 0;
// Joints whose reaction exceeded their break force or torque in the last step, with the breakAction they broke with
// (a contact handler that runs before their dispatch may change it), for dispatch.
struct BrokenJoint {
    int32_t id;
    int32_t action;
};
std::vector<BrokenJoint> g_broken_joints;
JointBreakSink g_break_sink = nullptr;
JointBreakSink g_default_break_sink = nullptr;
uint64_t g_joint_transform_gen = 0;  // transform_change_generation() at the last anchor check
// The registries' members that are in the Box2D world (a body with its b2Body, a collider with a host), in registry
// order: the per-step passes walk these instead of every registered component. A pooled game keeps hundreds or
// thousands of inactive Rigidbody2Ds and Collider2Ds registered (Rubinite's PlagueRootLevel: ~1,050 bodies and ~1,870
// colliders against ~25 bodies and ~100 colliders in the world), and each pass over the registries touched every one
// of them. Rebuilt (refresh_live) at the start of a pass when a body or host was made or destroyed, or the registries
// changed, never inside a pass.
std::vector<Rigidbody2D*> g_live_bodies;
std::vector<Collider2D*> g_live_colliders;
bool g_live_dirty = true;
uint64_t g_live_gen = 0;  // bumped each time refresh_live() rebuilds the live lists
// Steps begun (step's prep): a MovePosition/MoveRotation requested before a step its body missed (no b2Body then) is
// dropped, as that step's prep would have dropped it.
uint32_t g_prep_serial = 0;
Settings g_settings;
bool g_settings_read = false;
EventSink g_sink = nullptr;
EventSink g_default_sink = nullptr;
std::vector<Event> g_events;
std::unordered_set<uint64_t> g_ignored;  // IgnoreCollision pairs, by instance ids

// Pairs touching at the last step, sorted by key = (lower id, higher id).
struct Pair {
    uint64_t key = 0;
    int32_t a = 0, b = 0;  // collider ids, a < b
    int32_t step_idx_a = -1, step_idx_b = -1;  // transient indices into g_step_cols for current step
    Collider2D* col_a = nullptr;  // valid while g_pairs_retire_gen == g_collider_retire_gen
    Collider2D* col_b = nullptr;
    uint32_t epoch_a = 0, epoch_b = 0;  // the colliders' epochs when seen
    bool trigger = false;
    Event info;            // contacts etc. of this step (collisions)
};
std::vector<Pair> g_pairs;
std::vector<Pair> g_pairs_next;
std::vector<uint8_t> g_before_continued;
std::vector<uint8_t> g_now_continued;
uint64_t g_collider_retire_gen = 0;
uint64_t g_pairs_retire_gen = 0;

// Flat per-step snapshot of active in-world colliders (resolved once per step; zero mutex locks during pair finding).
struct StepCol {
    Collider2D* col = nullptr;
    Rigidbody2D* rb = nullptr;
    b2Body* host = nullptr;
    int32_t id = 0;
    int32_t attached_id = 0;
    uint32_t epoch = 0;
    uint32_t include_layers = 0;
    uint32_t exclude_layers = 0;
    int32_t priority = 0;
    float min_x = 0, min_y = 0, max_x = 0, max_y = 0;
    float aa_min_x = 0, aa_min_y = 0, aa_max_x = 0, aa_max_y = 0;
    float aa_radius = 0;
    uint8_t layer = 0;
    // The physics messages its GameObject (and its Rigidbody2D's) can receive (player::physics_message_mask), read
    // when make_events first needs it (step_msg_mask): nothing between the snapshot and make_events runs scripts.
    uint8_t msg_mask = 0;
    bool msg_ready = false;
    bool own_body = false;
    bool moving = false;
    bool is_trigger = false;
    bool has_override = false;
    bool asleep = true;
    bool multi_fixture = false;
    bool is_aa_box = false;
    bool aabb_ready = false;
    bool trigger_dirty = true;
    // A collider counted unchanged by its motion certificate: how far its AABB can be from its AABB at the epoch's start
    // (below 0: not one). The scan's buckets take that AABB grown by it, and the exact one only when that one passes.
    float tref_grow = -1.0f;
    float tref_allowance = 0.0f;  // on an epoch's first step: tref_allowance at its body's transform
};
std::vector<StepCol> g_step_cols;

struct FlatAabb {
    float min_x, min_y, max_x, max_y;
    int32_t step_idx;
    bool grown = false;  // a bound on the AABB (StepCol::tref_grow): test the exact one when it passes
};

// Cross-frame / sub-step dirty-tracking caches (toggleable via RADICAL_PHYSICS2D_SUBSTEP_CACHE=0 for A/B).
int g_substep_cache_override = -1;  // -1: read env, 0: off, 1: on
bool substep_cache_enabled() {
    if (g_substep_cache_override >= 0) return g_substep_cache_override != 0;
    static const bool on = [] {
        const char* v = std::getenv("RADICAL_PHYSICS2D_SUBSTEP_CACHE");
        return !v || *v != '0';
    }();
    return on;
}
uint64_t g_shape_change_gen = 1;
uint64_t g_last_pose_transform_gen = 0;
uint64_t g_last_pose_layer_gen = 0;
uint64_t g_last_pose_shape_gen = 0;
uint64_t g_world_version_epoch = 0;
bool g_pose_sync_dirty = true;

bool g_trigger_cache_dirty = true;
bool g_layer_matrix_cached = false;
bool g_layer_matrix_symmetric = true;
uint32_t g_cached_layer_collision[32] = {};
uint32_t g_layer_trig_mask[32] = {};  // symmetric: row[i]; asymmetric: row[i] | col[i]
uint32_t g_layer_rev_mask[32] = {};   // col[i]: layers j where row[j] allows i
size_t g_step_dirty_count = 0;
size_t g_step_clean_trigger_count = 0;
size_t g_step_clean_moving_trigger_count = 0;
uint32_t g_step_normal_layers = 0;
uint32_t g_step_normal_moving_layers = 0;
uint32_t g_step_clean_trig_layers = 0;
uint32_t g_step_clean_mov_trig_layers = 0;
uint32_t g_layer_all_count[32] = {};
uint32_t g_layer_ct_count[32] = {};
uint32_t g_layer_all_start[32] = {};
uint32_t g_layer_ct_start[32] = {};
uint32_t g_override_all_count = 0;
uint32_t g_override_ct_count = 0;
uint32_t g_override_ct_moving_count = 0;
std::vector<FlatAabb> g_layer_all_buf;
std::vector<FlatAabb> g_layer_ct_buf;
std::vector<FlatAabb> g_override_all_buf;
std::vector<FlatAabb> g_override_ct_buf;
std::vector<int32_t> g_step_dirty_indices;
std::vector<int32_t> g_dirty_trig_todo;
std::vector<int32_t> g_dirty_solid_todo;
bool g_trigger_used_tree_query = false;

// Motion certificates for the trigger pass (find_trigger_pairs, "Motion certificates"). An epoch's first step tests
// every moved collider's trigger pairs, as any step does, and gives each of them a slack; on the epoch's later steps a
// collider that moved less than half its slack since then counts as unchanged.
uint32_t g_tref_epoch = 0;
bool g_tref_active = false;     // g_tref_epoch's references hold
bool g_tref_recording = false;  // this step is g_tref_epoch's first: the tests give the slacks
uint32_t g_tref_backoff = 0, g_tref_backoff_left = 0;
uint32_t g_tref_epoch_cert = 0;  // colliders counted unchanged by their certificate, in this epoch
uint32_t g_tref_step_cert = 0;   // and in the last step
uint64_t g_tref_total_cert = 0;  // and in all (motion_certified_for_test)
uint32_t g_tref_step_extra = 0;  // colliders the last step tested only because an earlier step in the epoch moved them
float g_tref_allowance_max = 0.0f;  // the largest StepCol::tref_allowance on the epoch's first step
uint32_t g_tref_step_dirty = 0;  // colliders the last step tested for having moved past their slacks, or without one
// Colliders retired since the epoch began (close pairs name others by pointer; one in here is gone). An epoch that
// sees more ends. A plain array: colliders are destroyed at exit too.
constexpr size_t kTrefMaxRetired = 64;
const Collider2D* g_tref_retired[kTrefMaxRetired];
size_t g_tref_retired_n = 0;
float collider_motion(const b2Transform& from, const b2Transform& to, float reach);
// A collider's motion is scaled by this against its slack: the certificates' own (1 + 1e-4) and how much the rounding
// allowance can grow with the motion (tref_allowance).
constexpr float kTrefMotionScale = 1.001f;
// An epoch's first step notes the AABB gaps of the colliders a scan skips only when they are nearer than this; every
// slack is capped at what the gap to a farther one gives (tref_finish).
constexpr float kTrefGapReach = 0.5f;
int g_motion_certs_override = -1;  // -1: read env, 0: off, 1: on
bool motion_certificates_enabled() {
    if (g_motion_certs_override >= 0) return g_motion_certs_override != 0;
    static const bool on = [] {
        const char* v = std::getenv("RADICAL_PHYSICS2D_MOTION_CERTS");
        return !v || *v != '0';
    }();
    return on;
}

constexpr float kTriggerAabbPad = 1e-4f;
constexpr uint32_t kLinearScanThreshold = 128;

inline uint32_t ctz32(uint32_t x) {
#if defined(__GNUC__) || defined(__clang__)
    return uint32_t(__builtin_ctz(x));
#else
    uint32_t n = 0;
    while ((x & 1u) == 0u) {
        x >>= 1;
        n++;
    }
    return n;
#endif
}

uint64_t effective_world_version(const Transform* t, uint64_t epoch) {
    if (!t) return 0;
    if (t->cached_world_epoch == epoch) return t->cached_world_version;
    const Transform* small[64];
    std::vector<const Transform*> big;
    const Transform** chain = small;
    size_t n = 0;
    uint64_t acc = 0;
    for (const Transform* cur = t; cur; cur = cur->parent) {
        if (cur->cached_world_epoch == epoch) {
            acc = cur->cached_world_version;
            break;
        }
        if (n == 64) {
            big.assign(small, small + 64);
            for (const Transform* up = cur; up; up = up->parent) {
                if (up->cached_world_epoch == epoch) {
                    acc = up->cached_world_version;
                    break;
                }
                big.push_back(up);
            }
            chain = big.data();
            n = big.size();
            break;
        }
        small[n++] = cur;
    }
    for (size_t i = n; i-- > 0;) {
        const Transform* node = chain[i];
        if (node->transform_version > acc) acc = node->transform_version;
        node->cached_world_version = acc;
        node->cached_world_epoch = epoch;
    }
    return acc;
}

std::vector<Event> g_dispatch_events;
std::vector<std::pair<int, Rigidbody2D*>> g_write_order;
// g_write_order holds every live body, sorted by depth, for this live list and these parents: it is made again only
// when either changes (refresh_live, a reparent), not on every step. Filtering it keeps the stable sort's order, so
// the bodies written each step and their order are those of sorting the filtered list.
bool g_write_order_valid = false;
uint64_t g_write_order_live_gen = 0, g_write_order_parent_gen = 0;

inline profile::Counter* physics_counter(profile::Counter*& slot, const char* name) {
    if (!profile::enabled()) return nullptr;
    if (!slot) slot = profile::counter(name);
    return slot;
}

uint64_t pair_key(int32_t a, int32_t b) {
    if (a > b) std::swap(a, b);
    return (uint64_t(uint32_t(a)) << 32) | uint32_t(b);
}

template <class T>
void registry_add(std::vector<T*>& v, T* o) {
    g_live_dirty = true;
    o->registry_index = v.size();
    v.push_back(o);
}
template <class T>
void registry_remove(std::vector<T*>& v, T* o) {
    const size_t i = o->registry_index;
    if (i >= v.size() || v[i] != o) return;
    g_live_dirty = true;
    v[i] = v.back();
    v[i]->registry_index = i;
    v.pop_back();
    o->registry_index = SIZE_MAX;
}

void refresh_live() {
    if (!g_live_dirty) return;
    g_live_dirty = false;
    g_live_gen++;
    g_live_bodies.clear();
    for (Rigidbody2D* rb : g_bodies)
        if (rb->body) g_live_bodies.push_back(rb);
    g_live_colliders.clear();
    for (Collider2D* c : g_colliders)
        if (c->host) g_live_colliders.push_back(c);
}

float wrap_angle(float a) {
    a = std::fmod(a + kPi, 2 * kPi);
    if (a < 0) a += 2 * kPi;
    return a - kPi;
}

bool pose_differs(const Pose& p, const Pose& q) {
    const float tol = 1e-5f;
    return std::fabs(p.x - q.x) > tol * (1 + std::fabs(p.x)) || std::fabs(p.y - q.y) > tol * (1 + std::fabs(p.y)) ||
           std::fabs(wrap_angle(p.angle - q.angle)) > 1e-5f;
}

bool affine_differs(const Affine& p, const Affine& q) {
    auto d = [](float u, float v) { return std::fabs(u - v) > 1e-5f * (1 + std::fabs(u)); };
    return d(p.a, q.a) || d(p.b, q.b) || d(p.c, q.c) || d(p.d, q.d) || d(p.tx, q.tx) || d(p.ty, q.ty);
}

// inverse(pose) * m: m expressed in the pose's frame. The last angle's cosine and sine are kept (by its bits): the
// colliders of one body, and bodies that don't turn, ask for the same angle again.
Affine relative_to(const Pose& pose, const Affine& m) {
    static bool have = false;
    static uint32_t last_bits = 0;
    static float last_c = 1, last_s = 0;
    uint32_t bits;
    std::memcpy(&bits, &pose.angle, sizeof(bits));
    if (!have || bits != last_bits) {
        detmath::sincos(pose.angle, last_s, last_c);
        last_bits = bits;
        have = true;
    }
    const float c = last_c, s = last_s;
    Affine r;
    // R^T * (linear), R^T * (t - p)
    r.a = c * m.a + s * m.b;
    r.b = -s * m.a + c * m.b;
    r.c = c * m.c + s * m.d;
    r.d = -s * m.c + c * m.d;
    const float dx = m.tx - pose.x, dy = m.ty - pose.y;
    r.tx = c * dx + s * dy;
    r.ty = -s * dx + c * dy;
    return r;
}

bool alive(const Object* o) { return o && !o->destroyed && !o->destroying; }

GameObject* go_of(const Component* c) { return c && c->game_object && alive(c->game_object) ? c->game_object : nullptr; }

bool scene_object(const Component* c) {
    GameObject* go = go_of(c);
    return go && !c->persistent_asset && !go->persistent_asset;
}

void read_settings_once();

b2World* ensure_world();

// --- Settings ---------------------------------------------------------------------------------------------------

namespace ser = serialize;
namespace u = serialize::unity;

struct SettingsData {
    u::Vector2 gravity{0, -9.81f};
    u::PPtr default_material;
    int32_t velocity_iterations = 8, position_iterations = 3;
    float bounce_threshold = 1, max_linear_correction = 0.2f, max_angular_correction = 8;
    float max_translation_speed = 100, max_rotation_speed = 360, baumgarte = 0.2f, baumgarte_toi = 0.75f;
    float time_to_sleep = 0.5f, linear_sleep = 0.01f, angular_sleep = 2, contact_offset = 0.01f, contact_threshold = 0;
    int32_t simulation_mode = -1;
    bool auto_simulation = true;
    uint32_t simulation_layers = 0xffffffffu;
    int32_t max_sub_steps = 4;
    float min_sub_step_fps = 30;
    bool use_sub_stepping = false, use_sub_step_contacts = false;
    bool queries_hit_triggers = true, queries_start_in_colliders = true, callbacks_on_disable = true;
    bool reuse_callbacks = true, auto_sync = true;
    std::vector<uint32_t> matrix;
};

#define SF(path, kind, member) \
    ser::Field { path, ser::FieldKind::kind, static_cast<uint32_t>(offsetof(SettingsData, member)), nullptr, nullptr, true }
const ser::Field kU32ElemFields[] = {{"", ser::FieldKind::U32, 0}};
const ser::FieldTable kU32Elem = {"unsigned int", kU32ElemFields, 1};
const ser::ArrayOps kU32Vec = {&kU32Elem, ser::vec_resize<std::vector<uint32_t>>, ser::vec_at<std::vector<uint32_t>>};
const ser::Field kSettingsFields[] = {
    {"m_Gravity", ser::FieldKind::Struct, static_cast<uint32_t>(offsetof(SettingsData, gravity)), &u::Vector2::kFields,
     nullptr, true},
    {"m_DefaultMaterial", ser::FieldKind::Struct, static_cast<uint32_t>(offsetof(SettingsData, default_material)),
     &u::PPtr::kFields, nullptr, true},
    SF("m_VelocityIterations", I32, velocity_iterations),
    SF("m_PositionIterations", I32, position_iterations),
    SF("m_BounceThreshold|m_VelocityThreshold", F32, bounce_threshold),
    SF("m_MaxLinearCorrection", F32, max_linear_correction),
    SF("m_MaxAngularCorrection", F32, max_angular_correction),
    SF("m_MaxTranslationSpeed", F32, max_translation_speed),
    SF("m_MaxRotationSpeed", F32, max_rotation_speed),
    SF("m_BaumgarteScale", F32, baumgarte),
    SF("m_BaumgarteTimeOfImpactScale", F32, baumgarte_toi),
    SF("m_TimeToSleep", F32, time_to_sleep),
    SF("m_LinearSleepTolerance", F32, linear_sleep),
    SF("m_AngularSleepTolerance", F32, angular_sleep),
    SF("m_DefaultContactOffset", F32, contact_offset),
    SF("m_ContactThreshold", F32, contact_threshold),
    SF("m_SimulationMode", I32, simulation_mode),
    SF("m_AutoSimulation", Bool, auto_simulation),
    SF("m_SimulationLayers.m_Bits", U32, simulation_layers),
    SF("m_MaxSubStepCount", I32, max_sub_steps),
    SF("m_MinSubStepFPS", F32, min_sub_step_fps),
    SF("m_UseSubStepping", Bool, use_sub_stepping),
    SF("m_UseSubStepContacts", Bool, use_sub_step_contacts),
    SF("m_QueriesHitTriggers", Bool, queries_hit_triggers),
    SF("m_QueriesStartInColliders", Bool, queries_start_in_colliders),
    SF("m_CallbacksOnDisable", Bool, callbacks_on_disable),
    SF("m_ReuseCollisionCallbacks", Bool, reuse_callbacks),
    SF("m_AutoSyncTransforms", Bool, auto_sync),
    {"m_LayerCollisionMatrix", ser::FieldKind::Array, static_cast<uint32_t>(offsetof(SettingsData, matrix)), nullptr,
     &kU32Vec, true},
};
#undef SF
const ser::FieldTable kSettingsTable = {"Physics2DSettings", kSettingsFields,
                                        sizeof(kSettingsFields) / sizeof(kSettingsFields[0])};
constexpr int32_t kPhysics2DSettingsClassId = 19;

void read_settings_once() {
    if (g_settings_read) return;
    g_settings_read = true;
    if (!assets::is_open()) return;
    ser::SerializedFile* ggm = assets::db().file("globalgamemanagers");
    if (!ggm) return;
    for (const ser::ObjectInfo& o : ggm->objects()) {
        if (ggm->object_class_id(o) != kPhysics2DSettingsClassId) continue;
        SettingsData d;
        if (!assets::db().load_into(ser::ObjectHandle{ggm, &o}, kSettingsTable, &d)) {
            RWARN("physics2d", "Physics2DSettings did not load; Unity's defaults are used");
            return;
        }
        Settings& s = g_settings;
        s.gravity = {d.gravity.x, d.gravity.y};
        if (Object* m = assets::load(ggm, d.default_material)) s.default_material_id = m->instance_id;
        s.velocity_iterations = std::max(1, d.velocity_iterations);
        s.position_iterations = std::max(1, d.position_iterations);
        s.bounce_threshold = d.bounce_threshold;
        s.max_linear_correction = d.max_linear_correction;
        s.max_angular_correction = d.max_angular_correction;
        s.max_translation_speed = d.max_translation_speed;
        s.max_rotation_speed = d.max_rotation_speed;
        s.baumgarte_scale = d.baumgarte;
        s.baumgarte_toi_scale = d.baumgarte_toi;
        s.time_to_sleep = d.time_to_sleep;
        s.linear_sleep_tolerance = d.linear_sleep;
        s.angular_sleep_tolerance = d.angular_sleep;
        s.default_contact_offset = d.contact_offset;
        s.contact_threshold = d.contact_threshold;
        s.simulation_mode = d.simulation_mode >= 0 ? d.simulation_mode : (d.auto_simulation ? 0 : 2);
        s.simulation_layers = d.simulation_layers;
        s.max_sub_step_count = d.max_sub_steps;
        s.min_sub_step_fps = d.min_sub_step_fps;
        s.use_sub_stepping = d.use_sub_stepping;
        s.use_sub_step_contacts = d.use_sub_step_contacts;
        s.queries_hit_triggers = d.queries_hit_triggers;
        s.queries_start_in_colliders = d.queries_start_in_colliders;
        s.callbacks_on_disable = d.callbacks_on_disable;
        s.reuse_collision_callbacks = d.reuse_callbacks;
        s.auto_sync_transforms = d.auto_sync;
        for (size_t i = 0; i < 32 && i < d.matrix.size(); i++) s.layer_collision[i] = d.matrix[i];
        RLOG("physics2d",
             "Physics2DSettings: gravity (%g, %g), iterations %d/%d, simulation mode %d, queriesHitTriggers %d, "
             "queriesStartInColliders %d, callbacksOnDisable %d, autoSyncTransforms %d, %zu matrix rows",
             s.gravity.x, s.gravity.y, s.velocity_iterations, s.position_iterations, s.simulation_mode,
             int(s.queries_hit_triggers), int(s.queries_start_in_colliders), int(s.callbacks_on_disable),
             int(s.auto_sync_transforms), d.matrix.size());
        // Box2D's tuning constants are compile-time; Unity's defaults equal them. Say so when a project differs.
        if (std::fabs(s.default_contact_offset - b2_polygonRadius) > 1e-6f || std::fabs(s.baumgarte_scale - b2_baumgarte) > 1e-6f ||
            std::fabs(s.time_to_sleep - b2_timeToSleep) > 1e-6f || s.use_sub_stepping)
            RWARN("physics2d", "Physics2DSettings tunes Box2D constants Radical builds in (contact offset %g, "
                  "Baumgarte %g, time to sleep %g, sub-stepping %d); the built-in values are used",
                  s.default_contact_offset, s.baumgarte_scale, s.time_to_sleep, int(s.use_sub_stepping));
        return;
    }
}

}  // namespace

Settings& settings() {
    read_settings_once();
    return g_settings;
}

// --- Objects ----------------------------------------------------------------------------------------------------

PhysicsMaterial2D::~PhysicsMaterial2D() { begin_destroy(); }
void PhysicsMaterial2D::on_retire() { Object::on_retire(); }

namespace {
void destroy_body(Rigidbody2D* rb);
void destroy_fixtures(Collider2D* c);
void destroy_joint(Joint2D* j);
}  // namespace

Rigidbody2D::Rigidbody2D() : Component(ClassID::Rigidbody2D, DeferRegister{}) {
    registry_add(g_bodies, this);
    g_pending.insert(this);
    register_object();
}
Rigidbody2D::~Rigidbody2D() {
    begin_destroy();
    destroy_body(this);
    registry_remove(g_bodies, this);
    g_pending.erase(this);
}
void Rigidbody2D::on_retire() {
    destroy_body(this);
    registry_remove(g_bodies, this);
    g_pending.erase(this);
    Component::on_retire();
}

Collider2D::Collider2D(ClassID shape) : Behaviour(shape, DeferRegister{}) {
    registry_add(g_colliders, this);
    g_pending.insert(this);
    register_object();
}
void tref_retired(const Collider2D* c) {
    if (!g_tref_active) return;
    if (g_tref_retired_n >= kTrefMaxRetired) {
        g_tref_active = false;
        return;
    }
    g_tref_retired[g_tref_retired_n++] = c;
}

Collider2D::~Collider2D() {
    begin_destroy();
    g_collider_retire_gen++;
    tref_retired(this);
    destroy_fixtures(this);
    registry_remove(g_colliders, this);
    g_pending.erase(this);
}
void Collider2D::on_retire() {
    g_collider_retire_gen++;
    tref_retired(this);
    destroy_fixtures(this);
    step_idx = -1;
    epoch++;
    trigger_cache.valid = false;
    g_pose_sync_dirty = true;
    registry_remove(g_colliders, this);
    g_pending.erase(this);
    Behaviour::on_retire();
}

void Collider2D::changed() {
    shape_version++;
    g_shape_change_gen++;
}

PlatformEffector2D::PlatformEffector2D() : Behaviour(ClassID::PlatformEffector2D, DeferRegister{}) { register_object(); }
PlatformEffector2D::~PlatformEffector2D() { begin_destroy(); }
void PlatformEffector2D::on_retire() { Behaviour::on_retire(); }

Joint2D::Joint2D(ClassID kind) : Behaviour(kind, DeferRegister{}) {
    registry_add(g_joints, this);
    register_object();
}
Joint2D::~Joint2D() {
    begin_destroy();
    destroy_joint(this);
    registry_remove(g_joints, this);
}
void Joint2D::on_retire() {
    destroy_joint(this);
    registry_remove(g_joints, this);
    Behaviour::on_retire();
}

bool is_collider(ClassID id) {
    switch (id) {
        case ClassID::CircleCollider2D:
        case ClassID::PolygonCollider2D:
        case ClassID::BoxCollider2D:
        case ClassID::CompositeCollider2D:
        case ClassID::EdgeCollider2D:
        case ClassID::CapsuleCollider2D:
            return true;
        default:
            return false;
    }
}

Rigidbody2D* rigidbody_of(const Collider2D* c) {
    if (!c || !c->attached_id) return nullptr;
    // Fast path: when fixtures live on a Rigidbody2D's b2Body, its userData points directly to that live Rigidbody2D
    // (destroy_body clears c->host on all attached colliders before destroying the b2Body).
    if (!c->own_body && c->host) {
        auto* rb = reinterpret_cast<Rigidbody2D*>(c->host->GetUserData().pointer);
        if (rb && rb->instance_id == c->attached_id) return rb;
    }
    Object* o = find_object(c->attached_id);
    return o && o->class_id == ClassID::Rigidbody2D ? static_cast<Rigidbody2D*>(o) : nullptr;
}

PhysicsMaterial2D* material(int32_t id) {
    if (!id) return nullptr;
    Object* o = find_object(id);
    return o && o->class_id == ClassID::PhysicsMaterial2D ? static_cast<PhysicsMaterial2D*>(o) : nullptr;
}

// --- Transforms -------------------------------------------------------------------------------------------------

namespace {

// world_affine's walk, in pieces: what it has after its Transform and some of the ancestors, which it carries up into
// the next ancestor's parent space. Every way of walking a chain does the same operations in the same order, so a walk
// resumed from a kept AffineWalk gives the bits the whole walk gives.
struct AffineWalk {
    Vector3 p, ex, ey;
};

inline AffineWalk affine_walk_start(const Transform* t) {
    AffineWalk w;
    w.p = (t->class_id == ClassID::Transform) ? t->local_position : t->effective_local_position();
    w.ex = rotate(t->local_rotation, {1.0f * t->local_scale.x, 0.0f * t->local_scale.y, 0.0f * t->local_scale.z});
    w.ey = rotate(t->local_rotation, {0.0f * t->local_scale.x, 1.0f * t->local_scale.y, 0.0f * t->local_scale.z});
    return w;
}

inline void affine_walk_up(AffineWalk& w, const Transform* cur) {
    const Vector3& s = cur->local_scale;
    const Quaternion& r = cur->local_rotation;
    w.p.x *= s.x;
    w.p.y *= s.y;
    w.p.z *= s.z;
    if (r.x != 0.0f || r.y != 0.0f || r.z != 0.0f) w.p = rotate(r, w.p);
    const Vector3 lp = (cur->class_id == ClassID::Transform) ? cur->local_position : cur->effective_local_position();
    w.p.x += lp.x;
    w.p.y += lp.y;
    w.p.z += lp.z;
    w.ex = rotate(r, {w.ex.x * s.x, w.ex.y * s.y, w.ex.z * s.z});
    w.ey = rotate(r, {w.ey.x * s.x, w.ey.y * s.y, w.ey.z * s.z});
}

inline Affine affine_walk_finish(AffineWalk w, const Transform* from) {
    for (const Transform* cur = from; cur; cur = cur->parent) affine_walk_up(w, cur);
    return {w.ex.x, w.ex.y, w.ey.x, w.ey.y, w.p.x, w.p.y};
}

}  // namespace

Affine world_affine(const Transform* t) {
    if (!t) return {};
    // Match Transform::position() and Transform::transform_vector({1,0,0}/{0,1,0}) bit-for-bit in one parent walk.
    return affine_walk_finish(affine_walk_start(t), t->parent);
}

Pose transform_pose(const Transform* t) {
    const Vector3 p = t->position();
    const Vector3 x = rotate(t->rotation(), {1, 0, 0});
    return {p.x, p.y, (x.x == 0 && x.y == 0) ? 0.0f : detmath::atan2(x.y, x.x)};
}

namespace {

Transform* transform_of(const Component* c) {
    GameObject* go = go_of(c);
    return go ? go->transform() : nullptr;
}

// The Transforms from `t` up to `body_t` (not body_t itself), when body_t is above t and every one of them is a plain
// Transform (a RectTransform's local position can follow its parent's rect): their greatest transform_version. Every
// change to a Transform's locals gives it a transform_version above every earlier one, so this is unchanged exactly
// while none of them changed.
bool below_body_version(const Transform* t, const Transform* body_t, uint64_t& version) {
    if (!t || !body_t || t == body_t) return false;
    version = 0;
    for (const Transform* cur = t;; cur = cur->parent) {
        if (!cur || cur->class_id != ClassID::Transform) return false;
        if (cur->transform_version > version) version = cur->transform_version;
        if (cur->parent == body_t) return true;
    }
}

// world_affine(t) for a collider on a body whose Transform `body_t` is above `t` (below_body_version gave `version`).
// The walk below body_t is kept with the collider: in a FixedUpdate catch-up the body moves every step, but what sits
// under it mostly doesn't. It is used only while it is provably what the walk would give again: the same Transforms in
// the same chain (no reparent since: transform_reparent_generation), with the same locals (the same greatest
// transform_version). The walk then resumes at body_t with the same operations in the same order (affine_walk_up), so
// the result is world_affine(t)'s, bit for bit.
Affine collider_world_affine(Collider2D* c, const Transform* t, const Transform* body_t, uint64_t version) {
    Collider2D::BelowBody& k = c->below_body;
    const uint64_t rgen = transform_reparent_generation();
    if (!k.valid || k.body_t != body_t || k.version != version || k.reparent_gen != rgen) {
        AffineWalk w = affine_walk_start(t);
        for (const Transform* cur = t->parent; cur != body_t; cur = cur->parent) affine_walk_up(w, cur);
        k.body_t = body_t;
        k.version = version;
        k.reparent_gen = rgen;
        k.p = w.p;
        k.ex = w.ex;
        k.ey = w.ey;
        k.valid = true;
    }
    return affine_walk_finish({k.p, k.ex, k.ey}, body_t);
}

// A body's pose to its Transform, compared with where the Transform actually is (a parent body written before may
// have moved it). The written pose becomes the synced one.
void write_pose(Rigidbody2D* rb, const b2Vec2& p, float angle) {
    Transform* t = transform_of(rb);
    if (!t) return;
    const Pose now = transform_pose(t);
    if (std::fabs(p.x - now.x) > 1e-6f * (1 + std::fabs(p.x)) || std::fabs(p.y - now.y) > 1e-6f * (1 + std::fabs(p.y))) {
        const float z = t->position().z;
        t->set_position({p.x, p.y, z});
    }
    const float delta = wrap_angle(angle - now.angle);
    if (std::fabs(delta) > 1e-6f) {
        const detmath::SinCos h = detmath::sincos(delta * 0.5f);
        const Quaternion q{0, 0, h.s, h.c};
        t->set_rotation(q * t->rotation());
    }
    const Pose next_synced{p.x, p.y, wrap_angle(angle)};
    const bool synced_changed = !rb->has_synced || next_synced.x != rb->synced.x || next_synced.y != rb->synced.y ||
                                next_synced.angle != rb->synced.angle;
    rb->synced = next_synced;
    rb->has_synced = true;
    if (synced_changed) {
        rb->synced_transform_version = 0;
        rb->synced_pose_seq++;
        g_pose_sync_dirty = true;
    }
}

// How deep a Transform sits (parents are written before their children's bodies).
int depth_of(const Transform* t) {
    int d = 0;
    for (; t && t->parent; t = t->parent) d++;
    return d;
}

// --- Fixtures ---------------------------------------------------------------------------------------------------

// A dynamic body frozen on both X and Y is kinematic to Box2D: immovable to the solver, as Unity treats it.
b2BodyType box2d_type(const Rigidbody2D* rb) {
    if (rb->body_type == 1) return b2_kinematicBody;
    if (rb->body_type == 2) return b2_staticBody;
    return (rb->constraints & 3) == 3 ? b2_kinematicBody : b2_dynamicBody;
}

void resolve_material(Collider2D* c, Rigidbody2D* rb) {
    PhysicsMaterial2D* m = material(c->material_id);
    if (!m && rb) m = material(rb->material_id);
    if (!m) m = material(g_settings.default_material_id);
    c->friction = m ? m->friction : 0.4f;
    c->bounciness = m ? m->bounciness : 0.0f;
    c->friction_combine = m ? m->friction_combine : Mean;
    c->bounce_combine = m ? m->bounce_combine : Maximum;
}

float scale_of(const Affine& m, bool x) { return x ? detmath::hypot(m.a, m.b) : detmath::hypot(m.c, m.d); }

b2Vec2 to_b2(Vector2 v) { return {v.x, v.y}; }

// The collider's shapes in its host body's space.
// Each shape with the share of the collider's density it carries (a capsule's end circles overlap its box).
struct Shape {
    std::unique_ptr<b2Shape> shape;
    float density = 1;
};

void make_shapes(const Collider2D* c, const Affine& m, std::vector<Shape>& out, bool* any_dropped = nullptr) {
    const float weld = 0.5f * b2_linearSlop;
    const float min_area = b2_linearSlop * b2_linearSlop;
    bool dropped = false;
    auto polygon = [&](const geom::Path& pts, float extra_radius) -> bool {
        geom::Path hull = geom::convex_hull(pts, weld);
        if (hull.size() < 3 || geom::signed_area(hull) < min_area || hull.size() > size_t(b2_maxPolygonVertices))
            return false;
        b2Vec2 v[b2_maxPolygonVertices];
        for (size_t i = 0; i < hull.size(); i++) v[i] = {hull[i].x, hull[i].y};
        auto s = std::make_unique<b2PolygonShape>();
        // Box2D's b2ComputeHull welds at 4*b2_linearSlop and drops nearly-collinear points within 2*b2_linearSlop;
        // when it rejects a sliver, Set() returns false and leaves m_count == 0 with uninitialized m_vertices/m_normals.
        if (!s->Set(v, int32(hull.size())) || s->m_count < 3) return false;
        s->m_radius = b2_polygonRadius + std::max(0.0f, extra_radius);
        out.push_back({std::move(s), 1.0f});
        return true;
    };
    auto circle = [&](Vector2 center, float r, float density = 1.0f) -> bool {
        if (!(r > 0) || !std::isfinite(r) || !std::isfinite(center.x) || !std::isfinite(center.y)) return false;
        auto s = std::make_unique<b2CircleShape>();
        s->m_p = to_b2(center);
        s->m_radius = r;
        out.push_back({std::move(s), density});
        return true;
    };
    const float sx = scale_of(m, true), sy = scale_of(m, false);
    switch (c->class_id) {
        case ClassID::BoxCollider2D: {
            const float hx = c->size.x * 0.5f, hy = c->size.y * 0.5f;
            geom::Path pts;
            for (Vector2 corner : {Vector2{-hx, -hy}, Vector2{hx, -hy}, Vector2{hx, hy}, Vector2{-hx, hy}}) {
                Vector2 p = m.apply({c->offset.x + corner.x, c->offset.y + corner.y});
                pts.push_back({p.x, p.y});
            }
            if (!polygon(pts, c->edge_radius * std::max(sx, sy))) dropped = true;
            break;
        }
        case ClassID::CircleCollider2D:
            if (!circle(m.apply(c->offset), c->radius * std::max(sx, sy))) dropped = true;
            break;
        case ClassID::CapsuleCollider2D: {
            const float w = std::fabs(c->size.x) * sx, h = std::fabs(c->size.y) * sy;
            const bool vertical = c->direction == 0;
            const float r = (vertical ? w : h) * 0.5f;
            const float half = std::max(0.0f, (vertical ? h : w) * 0.5f - r);
            const Vector2 center = m.apply(c->offset);
            // The capsule's axis in body space: the collider's local Y (vertical) or X, normalized.
            Vector2 axis = vertical ? Vector2{m.c, m.d} : Vector2{m.a, m.b};
            const float len = detmath::hypot(axis.x, axis.y);
            if (len > 0) axis = {axis.x / len, axis.y / len};
            if (half <= b2_linearSlop) {
                if (!circle(center, r)) dropped = true;
                break;
            }
            const Vector2 p0{center.x - axis.x * half, center.y - axis.y * half};
            const Vector2 p1{center.x + axis.x * half, center.y + axis.y * half};
            // Half of each end circle lies inside the box: at half density the three add up to the capsule's area.
            if (!circle(p0, r, 0.5f)) dropped = true;
            if (!circle(p1, r, 0.5f)) dropped = true;
            const Vector2 n{-axis.y * r, axis.x * r};
            if (!polygon({{p0.x + n.x, p0.y + n.y}, {p0.x - n.x, p0.y - n.y}, {p1.x - n.x, p1.y - n.y}, {p1.x + n.x, p1.y + n.y}}, -1))
                dropped = true;
            break;
        }
        case ClassID::PolygonCollider2D: {
            std::vector<geom::Path> paths;
            for (const std::vector<Vector2>& path : c->paths) {
                geom::Path p;
                p.reserve(path.size());
                for (Vector2 v : path) {
                    Vector2 w = m.apply({v.x + c->offset.x, v.y + c->offset.y});
                    p.push_back({w.x, w.y});
                }
                paths.push_back(std::move(p));
            }
            geom::DecomposeStats st;
            for (const geom::Path& piece : geom::decompose(paths, b2_maxPolygonVertices, weld, min_area, &st))
                if (!polygon(piece, -1)) st.dropped++;
            if (st.dropped > 0) dropped = true;
            if (st.dropped || st.forced_ears || st.self_crossings) {
                static LogOnceLimit logged;
                if (log_once_take(logged, 32) < 32)
                    RLOG("physics2d", "PolygonCollider2D %d '%s': %d loops, %d crossing splits, %d holes, %d forced ears, "
                         "%d pieces dropped", c->instance_id, c->game_object ? c->game_object->name.c_str() : "",
                         st.loops, st.self_crossings, st.holes, st.forced_ears, st.dropped);
            }
            break;
        }
        case ClassID::EdgeCollider2D: {
            std::vector<b2Vec2> pts;
            for (Vector2 v : c->points) {
                Vector2 w = m.apply({v.x + c->offset.x, v.y + c->offset.y});
                if (!std::isfinite(w.x) || !std::isfinite(w.y)) {
                    dropped = true;
                    continue;
                }
                if (!pts.empty() && b2DistanceSquared(pts.back(), to_b2(w)) <= b2_linearSlop * b2_linearSlop) {
                    dropped = true;
                    continue;
                }
                pts.push_back(to_b2(w));
            }
            const float radius = std::max(b2_polygonRadius, c->edge_radius * std::max(sx, sy));
            // Unity's edges collide from both sides, so they are two-sided Box2D edges (Box2D's one-sided chains
            // with ghost vertices would let bodies through from behind). Adjacent points are not modelled.
            for (size_t i = 0; i + 1 < pts.size(); i++) {
                auto s = std::make_unique<b2EdgeShape>();
                s->SetTwoSided(pts[i], pts[i + 1]);
                s->m_radius = radius;
                out.push_back({std::move(s), 1.0f});
            }
            break;
        }
        default:  // CompositeCollider2D: not modelled (its children keep their own shapes)
            break;
    }
    if (any_dropped) *any_dropped = dropped;
}

void apply_mass(Rigidbody2D* rb) {
    b2Body* b = rb->body;
    if (!b || b->GetType() != b2_dynamicBody) return;
    b->ResetMassData();
    b2MassData md = b->GetMassData();
    const float auto_mass = md.mass;
    // No shape with density (no colliders, or triggers only): Rigidbody2D.mass, and an inertia of mass x 1.
    const bool shapeless = !(auto_mass > 0);
    if (rb->use_auto_mass && !shapeless && rb->inertia_override < 0 && !rb->center_of_mass_set) return;
    const float target = rb->use_auto_mass && !shapeless ? auto_mass : std::max(rb->mass, 0.0001f);
    float i_center = shapeless ? target : (md.I - md.mass * b2Dot(md.center, md.center)) * (target / auto_mass);
    if (shapeless) md.center = b2Vec2(0, 0);
    if (rb->center_of_mass_set) md.center = to_b2(rb->center_of_mass);
    if (rb->inertia_override >= 0) i_center = rb->inertia_override;
    md.mass = target;
    md.I = i_center + target * b2Dot(md.center, md.center);
    b->SetMassData(&md);
}

void destroy_fixtures(Collider2D* c) {
    c->step_idx = -1;
    c->error_state = ColliderErrorState::None;
    c->synced_transform_version = 0;
    c->synced_host_pose_seq = 0;
    c->trigger_cache.valid = false;
    c->trigger_cache.aabb_valid = false;  // as build_step_cols leaves a collider out of the world
    g_pose_sync_dirty = true;
    c->multi_fixture = false;
    c->reach = -1.0f;
    c->all_polygons = false;
    if (!c->host) {
        c->fixtures.clear();
        return;
    }
    g_live_dirty = true;
    b2Body* host = c->host;
    for (b2Fixture* f : c->fixtures) host->DestroyFixture(f);
    c->fixtures.clear();
    c->host = nullptr;
    if (c->own_body) {
        g_world->DestroyBody(host);
        c->own_body = false;
    } else if (Rigidbody2D* rb = rigidbody_of(c); rb && rb->body == host) {
        apply_mass(rb);
    }
}

// How far a collider's shapes reach from its body's origin (-1 when one isn't a circle or polygon).
float collider_reach(const Collider2D* c) {
    float reach = 0.0f;
    for (const b2Fixture* f : c->fixtures) {
        const b2Shape* s = f->GetShape();
        float r = 0.0f;
        if (s->GetType() == b2Shape::e_circle) {
            r = static_cast<const b2CircleShape*>(s)->m_p.Length();
        } else if (s->GetType() == b2Shape::e_polygon) {
            const auto* poly = static_cast<const b2PolygonShape*>(s);
            for (int32 i = 0; i < poly->m_count; i++) r = std::max(r, poly->m_vertices[i].Length());
        } else {
            return -1.0f;
        }
        reach = std::max(reach, r + s->m_radius);
    }
    return reach;
}

// `known`: the Transform's world_affine and, for a collider without a body, its transform_pose, when the caller has them
// for this very state of the Transforms (pose_sync's check computed them just before).
struct KnownPose {
    Affine world;
    Pose own_pose;
    bool has_own_pose = false;
};

void build_fixtures(Collider2D* c, Rigidbody2D* rb, const KnownPose* known = nullptr) {
    Transform* t = transform_of(c);
    if (!t) return;
    g_live_dirty = true;
    const Affine w = known ? known->world : world_affine(t);
    Pose host_pose;
    if (rb && rb->body) {
        c->host = rb->body;
        c->own_body = false;
        host_pose = rb->synced;
    } else {
        host_pose = known && known->has_own_pose ? known->own_pose : transform_pose(t);
        b2BodyDef bd;
        bd.type = b2_staticBody;
        bd.position = {host_pose.x, host_pose.y};
        bd.angle = host_pose.angle;
        c->host = g_world->CreateBody(&bd);
        c->own_body = true;
    }
    c->built_relative = relative_to(host_pose, w);
    c->built_version = c->shape_version;
    c->built_layer = c->game_object->layer;
    c->attached_id = rb ? rb->instance_id : 0;
    c->build_seq++;
    c->synced_transform_version = 0;
    c->synced_host_pose_seq = 0;
    c->trigger_cache.valid = false;
    g_pose_sync_dirty = true;
    resolve_material(c, rb);
    bool any_dropped = false;
    std::vector<Shape> shapes;
    make_shapes(c, c->built_relative, shapes, &any_dropped);
    if (c->class_id == ClassID::CompositeCollider2D) {
        c->error_state = ColliderErrorState::None;
    } else if (shapes.empty()) {
        c->error_state = ColliderErrorState::NoShapes;
    } else if (any_dropped) {
        c->error_state = ColliderErrorState::RemovedShapes;
    } else {
        c->error_state = ColliderErrorState::None;
    }
    const bool dynamic = c->host->GetType() == b2_dynamicBody;
    for (const Shape& s : shapes) {
        b2FixtureDef fd;
        fd.shape = s.shape.get();
        fd.isSensor = c->is_trigger;
        // The collider's layer, for queries to reject a fixture without reading its collider (detail::fixture_layer).
        // Contacts never read it: Filter::ShouldCollide decides them.
        fd.filter.groupIndex = int16(detail::layer_of(c) & 31);
        fd.density =
            c->is_trigger ? 0.0f : s.density * (rb && rb->use_auto_mass ? std::max(0.0f, c->density) : 1.0f);
        fd.friction = c->friction;
        fd.restitution = c->bounciness;
        fd.restitutionThreshold = g_settings.bounce_threshold;
        fd.userData.pointer = reinterpret_cast<uintptr_t>(c);
        c->fixtures.push_back(c->host->CreateFixture(&fd));
    }
    c->multi_fixture =
        c->fixtures.size() > 1 || (c->fixtures.size() == 1 && c->fixtures[0]->GetShape()->GetChildCount() > 1);
    c->reach = collider_reach(c);
    c->all_polygons = !c->fixtures.empty();
    for (const b2Fixture* f : c->fixtures)
        if (f->GetShape()->GetType() != b2Shape::e_polygon) c->all_polygons = false;
    if (dynamic && rb) apply_mass(rb);
}

// --- Bodies -----------------------------------------------------------------------------------------------------

void apply_body_settings(Rigidbody2D* rb) {
    b2Body* b = rb->body;
    if (!b) return;
    if (b->GetType() != box2d_type(rb)) b->SetType(box2d_type(rb));
    b->SetLinearDamping(rb->linear_damping);
    b->SetAngularDamping(rb->angular_damping);
    b->SetGravityScale(rb->gravity_scale);
    b->SetFixedRotation((rb->constraints & 4) != 0);
    b->SetBullet(rb->collision_detection == 1);
    b->SetSleepingAllowed(rb->sleep_mode != 0);
    if (b->IsEnabled() != rb->simulated) b->SetEnabled(rb->simulated);
    apply_mass(rb);
}

void create_body(Rigidbody2D* rb) {
    Transform* t = transform_of(rb);
    if (!t) return;
    const Pose p = transform_pose(t);
    b2BodyDef bd;
    bd.type = box2d_type(rb);
    bd.position = {p.x, p.y};
    bd.angle = p.angle;
    bd.linearVelocity = to_b2(rb->velocity);
    bd.angularVelocity = rb->angular_velocity * kDeg;
    bd.linearDamping = rb->linear_damping;
    bd.angularDamping = rb->angular_damping;
    bd.gravityScale = rb->gravity_scale;
    bd.fixedRotation = (rb->constraints & 4) != 0;
    bd.bullet = rb->collision_detection == 1;
    bd.allowSleep = rb->sleep_mode != 0;
    bd.awake = rb->sleep_mode != 2;
    bd.enabled = rb->simulated;
    bd.userData.pointer = reinterpret_cast<uintptr_t>(rb);
    rb->body = g_world->CreateBody(&bd);
    g_live_dirty = true;
    rb->synced = p;
    rb->has_synced = true;
    rb->synced_transform_version = 0;
    rb->synced_pose_seq++;
    g_pose_sync_dirty = true;
    rb->interp_valid = false;
    apply_mass(rb);
}

void destroy_body(Rigidbody2D* rb) {
    if (!rb->body) return;
    b2Body* b = rb->body;
    // Its colliders become static colliders of their own at the next sync. Only colliders in the world can be on it.
    refresh_live();
    for (Collider2D* c : g_live_colliders)
        if (c->host == b) {
            destroy_fixtures(c);
            g_pending.insert(c);
        }
    rb->velocity = {b->GetLinearVelocity().x, b->GetLinearVelocity().y};
    rb->angular_velocity = b->GetAngularVelocity() / kDeg;
    // Box2D destroys a body's joints with it: ours leave first, so none is left pointing at a freed joint.
    for (Joint2D* j : g_joints)
        if (j->joint && (j->joint_a == b || j->joint_b == b)) destroy_joint(j);
    g_world->DestroyBody(b);
    rb->body = nullptr;
    g_live_dirty = true;
    rb->interp_valid = false;  // as write_pose leaves a body out of the world
    rb->has_synced = false;
    rb->synced_transform_version = 0;
    rb->synced_pose_seq++;
    g_pose_sync_dirty = true;
}

bool body_wanted(const Rigidbody2D* rb) {
    return scene_object(rb) && !rb->destroying && player::active_in_hierarchy(rb->game_object);
}

bool collider_wanted(const Collider2D* c) {
    return scene_object(c) && !c->destroying && c->enabled && player::active_in_hierarchy(c->game_object);
}

Rigidbody2D* find_attached(const Collider2D* c) {
    for (Transform* t = transform_of(c); t; t = t->parent) {
        GameObject* go = t->game_object;
        if (!go) break;
        for (Component* comp : go->components)
            if (comp && comp->class_id == ClassID::Rigidbody2D && alive(comp)) return static_cast<Rigidbody2D*>(comp);
    }
    return nullptr;
}

void update_body(Rigidbody2D* rb) {
    const bool want = body_wanted(rb);
    if (want && !rb->body) create_body(rb);
    else if (!want && rb->body) destroy_body(rb);
}

void update_collider(Collider2D* c) {
    if (!collider_wanted(c)) {
        if (c->host) {
            destroy_fixtures(c);
            c->epoch++;  // left the world: a contact after it comes back is a new one
        }
        c->attached_id = 0;
        return;
    }
    Rigidbody2D* rb = find_attached(c);
    b2Body* want_host = rb && rb->body ? rb->body : nullptr;
    if (c->host && ((want_host && c->host != want_host) || (!want_host && !c->own_body) ||
                    c->attached_id != (rb ? rb->instance_id : 0)))
        destroy_fixtures(c);
    if (!c->host) build_fixtures(c, rb);
}

// The bodies and colliders on `go` and below it.
void collect(GameObject* go, std::vector<Rigidbody2D*>& bodies, std::vector<Collider2D*>& colliders) {
    if (!go || !alive(go)) return;
    for (Component* comp : go->components) {
        if (!comp || !alive(comp)) continue;
        if (comp->class_id == ClassID::Rigidbody2D) bodies.push_back(static_cast<Rigidbody2D*>(comp));
        else if (is_collider(comp->class_id)) colliders.push_back(static_cast<Collider2D*>(comp));
    }
    if (Transform* t = go->transform())
        for (Transform* ch : t->children)
            if (ch) collect(ch->game_object, bodies, colliders);
}

// Bodies and colliders join or leave the world as they became active or inactive: all of them after a full mark,
// else only those under the GameObjects marked and the components new or re-hosted since the last sync.
void structural() {
    if (g_dirty_all) {
        g_dirty_all = false;
        g_dirty_roots.clear();
        g_pending.clear();
        for (Rigidbody2D* rb : std::vector<Rigidbody2D*>(g_bodies)) update_body(rb);
        for (Collider2D* c : std::vector<Collider2D*>(g_colliders)) update_collider(c);
        g_pending.clear();  // what destroy_body queued is covered by the pass over every collider
        return;
    }
    if (g_dirty_roots.empty() && g_pending.empty()) return;
    std::vector<Rigidbody2D*> bodies;
    std::vector<Collider2D*> colliders;
    for (int32_t id : g_dirty_roots) {
        Object* o = find_object(id);
        if (o && o->class_id == ClassID::GameObject) collect(static_cast<GameObject*>(o), bodies, colliders);
    }
    g_dirty_roots.clear();
    for (Object* o : g_pending) {
        if (!alive(o)) continue;
        if (o->class_id == ClassID::Rigidbody2D) {
            // A body that comes or goes changes which body the colliders under it attach to.
            bodies.push_back(static_cast<Rigidbody2D*>(o));
            collect(static_cast<Rigidbody2D*>(o)->game_object, bodies, colliders);
        } else if (is_collider(o->class_id)) {
            colliders.push_back(static_cast<Collider2D*>(o));
        }
    }
    g_pending.clear();
    // In creation order (Object::creation), not by address or instance_id (runtime ids are negative and decreasing):
    // the order bodies and fixtures enter the world is the order Box2D solves their contacts in, and heap addresses
    // differ from run to run.
    const auto by_creation = [](const Object* a, const Object* b) { return a->creation < b->creation; };
    std::sort(bodies.begin(), bodies.end(), by_creation);
    bodies.erase(std::unique(bodies.begin(), bodies.end()), bodies.end());
    for (Rigidbody2D* rb : bodies) update_body(rb);
    // destroy_body re-queues its colliders: take them in this pass.
    for (Object* o : g_pending)
        if (alive(o) && is_collider(o->class_id)) colliders.push_back(static_cast<Collider2D*>(o));
    g_pending.clear();
    std::sort(colliders.begin(), colliders.end(), by_creation);
    colliders.erase(std::unique(colliders.begin(), colliders.end()), colliders.end());
    for (Collider2D* c : colliders) update_collider(c);
}

// --- Joints -----------------------------------------------------------------------------------------------------

// Contacts were filtered with a separating joint in place: the body's fixtures look for their pairs again (Box2D
// otherwise re-pairs them only when a proxy leaves its fat AABB).
void refilter(b2Body* b) {
    if (b)
        for (b2Fixture* f = b->GetFixtureList(); f; f = f->GetNext()) f->Refilter();
}

void destroy_joint(Joint2D* j) {
    if (j->joint && g_world) {
        const bool separating = !j->joint->GetCollideConnected();
        b2Body* a = j->joint_a;
        g_world->DestroyJoint(j->joint);
        if (separating) {
            g_separating_joints--;
            refilter(a);
            g_trigger_cache_dirty = true;  // trigger pairs it kept apart: found again by a full pass
        }
    }
    j->joint = nullptr;
    j->joint_a = j->joint_b = nullptr;
}

// Unity's rule for a joint with enableCollision off: its two bodies make no contacts, solid or trigger; with no
// connected body it holds to the static ground body, which every collider without a Rigidbody2D is on in Unity, so
// the joint's body makes none with those. A collider's body here is its host, or the ground for a collider of its
// own (own_body: no Rigidbody2D).
bool separated_bodies(const b2Body* a, const b2Body* b) {
    if (!a || !b || a == b) return false;
    if (a == g_ground) std::swap(a, b);  // the ground's joint list is every world-anchored joint: walk the other's
    for (const b2JointEdge* e = a->GetJointList(); e; e = e->next)
        if (e->other == b && !e->joint->GetCollideConnected()) return true;
    return false;
}
inline bool joint_separates(b2Body* host_a, bool own_a, b2Body* host_b, bool own_b) {
    if (g_separating_joints == 0 || (own_a && own_b)) return false;
    return separated_bodies(own_a ? g_ground : host_a, own_b ? g_ground : host_b);
}

Rigidbody2D* body_on(GameObject* go) {
    if (!go) return nullptr;
    for (Component* comp : go->components)
        if (comp && comp->class_id == ClassID::Rigidbody2D && alive(comp)) return static_cast<Rigidbody2D*>(comp);
    return nullptr;
}

Rigidbody2D* connected_body(const Joint2D* j) {
    if (!j->connected_body_id) return nullptr;
    Object* o = find_object(j->connected_body_id);
    return o && o->class_id == ClassID::Rigidbody2D && alive(o) ? static_cast<Rigidbody2D*>(o) : nullptr;
}

b2Body* ground_body() {
    if (!g_ground) {
        b2BodyDef bd;
        bd.type = b2_staticBody;
        g_ground = g_world->CreateBody(&bd);
    }
    return g_ground;
}

Vector2 sub(Vector2 a, Vector2 b) { return {a.x - b.x, a.y - b.y}; }

// Transform.InverseTransformPoint in the plane.
Vector2 inverse_apply(const Affine& m, Vector2 p) {
    const float det = m.a * m.d - m.c * m.b;
    if (det == 0) return {0, 0};
    const float x = p.x - m.tx, y = p.y - m.ty;
    return {(m.d * x - m.c * y) / det, (-m.b * x + m.a * y) / det};
}

// A point of a Transform's space in its body's frame (Box2D's local anchor): the Transform's scale, shear and
// mirroring applied, its rotation taken out (the body has the Transform's position and angle).
Vector2 body_anchor(const Transform* t, Vector2 p) {
    const Affine w = world_affine(t);
    const float angle = transform_pose(t).angle;
    const float x = w.a * p.x + w.c * p.y, y = w.b * p.x + w.d * p.y;
    const detmath::SinCos sc = detmath::sincos(angle);
    const float c = sc.c, s = sc.s;
    return {c * x + s * y, -s * x + c * y};
}

// The joint's Box2D anchors from its anchors: in its body's frame, and the connected body's (or the world's).
void joint_anchors(const Joint2D* j, const Rigidbody2D* other, b2Vec2& la, b2Vec2& lb) {
    const Transform* ta = transform_of(j);
    const Transform* tb = other ? transform_of(other) : nullptr;
    const Vector2 a = ta ? body_anchor(ta, j->anchor) : j->anchor;
    const Vector2 b = tb ? body_anchor(tb, j->connected_anchor) : j->connected_anchor;
    la = {a.x, a.y};
    lb = {b.x, b.y};
}

// Unity 6's SpringJoint2D: the spring at frequency and damping ratio, from each step's effective mass (physics2d.cmake's
// b2DistanceJoint::SetSpringFrequency), free between Box2D's smallest length and b2_huge; rigid at frequency 0.
void apply_joint_params(Joint2D* j, b2DistanceJoint* dj) {
    const float length = std::max(j->distance, b2_linearSlop);
    if (dj->GetLength() != length) dj->SetLength(length);  // SetLength also clears the joint's accumulated impulse
    if (j->frequency > 0) {
        dj->SetMaxLength(100000.0f * b2_lengthUnitsPerMeter);  // b2_huge
        dj->SetMinLength(0);
        dj->SetSpringFrequency(j->frequency, j->damping_ratio);
    } else {
        dj->SetSpringFrequency(0, 0);
        dj->SetStiffness(0);
        dj->SetDamping(0);
        dj->SetMaxLength(100000.0f * b2_lengthUnitsPerMeter);
        dj->SetMinLength(length);
        dj->SetMaxLength(length);
    }
    j->built_params = j->params_version;
}

// Each joint is in the world exactly when it is enabled and active and both its bodies are. A joint whose bodies
// changed (a body left and came back, connectedBody set) or whose enableCollision changed is made again, and auto
// configured again as Unity does when it makes a joint; anchors, distance and spring change in place.
void sync_joints() {
    if (g_joints.empty()) return;
    const uint64_t tgen = transform_change_generation();
    const bool transforms_moved = tgen != g_joint_transform_gen;
    g_joint_transform_gen = tgen;
    for (Joint2D* j : g_joints) {
        Rigidbody2D* rb = nullptr;
        Rigidbody2D* other = nullptr;
        bool want = !j->broken && scene_object(j) && !j->destroying && j->enabled &&
                    player::active_in_hierarchy(j->game_object);
        if (want) {
            rb = body_on(j->game_object);
            want = rb && rb->body;
        }
        if (want && j->connected_body_id) {
            other = connected_body(j);
            want = other && other->body && other != rb;
        }
        b2Body* a = want ? rb->body : nullptr;
        b2Body* b = want ? (other ? other->body : ground_body()) : nullptr;
        if (j->joint && (!want || j->joint_a != a || j->joint_b != b || j->built_version != j->config_version))
            destroy_joint(j);
        if (!want) continue;
        if (j->joint) {
            // In place: what a script set (params_changed), or anchors a Transform's scale changed.
            if (!j->reconfigure && j->built_params == j->params_version && !transforms_moved) continue;
            const bool by_script = j->built_params != j->params_version;
            if (j->reconfigure) {
                configure_joint(j, true, true);
                j->reconfigure = false;
            }
            auto* dj = static_cast<b2DistanceJoint*>(j->joint);
            b2Vec2 la, lb;
            joint_anchors(j, other, la, lb);
            // Beyond rounding: a turning body's anchors come back a few ulps apart.
            const auto differs = [](float u, float v) { return std::fabs(u - v) > 1e-5f * (1 + std::fabs(u)); };
            const bool anchors_moved = differs(la.x, j->built_anchor_a.x) || differs(la.y, j->built_anchor_a.y) ||
                                       differs(lb.x, j->built_anchor_b.x) || differs(lb.y, j->built_anchor_b.y);
            if (anchors_moved) {
                dj->SetLocalAnchors(la, lb);
                j->built_anchor_a = {la.x, la.y};
                j->built_anchor_b = {lb.x, lb.y};
            }
            if (by_script) apply_joint_params(j, dj);
            if (by_script || anchors_moved) {
                a->SetAwake(true);
                b->SetAwake(true);
            }
            continue;
        }
        configure_joint(j, true, true);  // Unity configures a joint when it makes it
        j->reconfigure = false;
        b2DistanceJointDef def;
        def.bodyA = a;
        def.bodyB = b;
        joint_anchors(j, other, def.localAnchorA, def.localAnchorB);
        def.collideConnected = j->enable_collision;
        def.length = std::max(j->distance, b2_linearSlop);
        def.minLength = def.maxLength = def.length;
        def.userData.pointer = reinterpret_cast<uintptr_t>(j);
        j->joint = g_world->CreateJoint(&def);
        j->joint_a = a;
        j->joint_b = b;
        j->built_anchor_a = {def.localAnchorA.x, def.localAnchorA.y};
        j->built_anchor_b = {def.localAnchorB.x, def.localAnchorB.y};
        j->built_version = j->config_version;
        apply_joint_params(j, static_cast<b2DistanceJoint*>(j->joint));
        if (!j->enable_collision) {
            // Box2D drops the two bodies' contacts itself; the ground's are colliders without a body (joint_separates).
            g_separating_joints++;
            if (b == g_ground) refilter(a);
            g_trigger_cache_dirty = true;
        }
        a->SetAwake(true);
        b->SetAwake(true);
    }
}

// Joints whose last step's reaction force or torque exceeded their breakForce or breakTorque (Unity checks after
// each simulation step). Ignore: nothing; CallbackOnly: OnJointBreak2D, the joint stays; Disable and Destroy: the
// joint leaves the world now, then OnJointBreak2D, then the component is disabled or destroyed at once
// (dispatch_joint_breaks).
void find_joint_breaks(float dt) {
    g_broken_joints.clear();
    if (!(dt > 0)) return;
    for (Joint2D* j : g_joints) {
        if (!j->joint || j->break_action == 0) continue;
        if (!(j->break_force < std::numeric_limits<float>::infinity()) &&
            !(j->break_torque < std::numeric_limits<float>::infinity()))
            continue;
        const float force = j->joint->GetReactionForce(1.0f / dt).Length();
        const float torque = std::fabs(j->joint->GetReactionTorque(1.0f / dt));
        if (!(force > j->break_force) && !(torque > j->break_torque)) continue;
        g_broken_joints.push_back({j->instance_id, j->break_action});
        if (j->break_action >= 2) {
            destroy_joint(j);
            j->broken = true;  // out of the world until its action (dispatch) disables or destroys it
        }
    }
}

void dispatch_joint_breaks() {
    if (g_broken_joints.empty()) return;
    const std::vector<BrokenJoint> broken = std::move(g_broken_joints);
    g_broken_joints.clear();
    JointBreakSink sink = g_break_sink ? g_break_sink : g_default_break_sink;
    for (const BrokenJoint& bj : broken) {
        Object* o = find_object(bj.id);
        if (!o || o->class_id != ClassID::SpringJoint2D || !alive(o)) continue;
        auto* j = static_cast<Joint2D*>(o);
        if (sink) sink(j);
        o = find_object(bj.id);  // a handler may have destroyed it
        if (!o || !alive(o)) continue;
        j = static_cast<Joint2D*>(o);
        if (bj.action < 2) continue;  // CallbackOnly
        if (bj.action == 2) {
            j->broken = false;  // disabled: enabling it again puts it back
            player::set_behaviour_enabled(j, false);
        } else {
            // Gone before the next step, as Unity's: with two FixedUpdates in a frame (Unity's first frame, a
            // catch-up), the second already finds the joint null (tests/conformance joint-break), so not a Destroy
            // deferred to the frame's end.
            player::destroy_immediate(j);
        }
    }
}

// Wakes the collider's body and every body whose fixtures overlap its fixtures: a contact that a shape change makes
// or breaks (a trigger made solid, a hitbox grown or shrunk) only happens between awake bodies in Box2D.
void wake_overlapping(Collider2D* c) {
    if (!c->host || !g_world) return;
    if (c->host->GetType() != b2_staticBody) c->host->SetAwake(true);
    struct Cb final : b2QueryCallback {
        b2Body* self = nullptr;
        bool ReportFixture(b2Fixture* f) override {
            b2Body* b = f->GetBody();
            if (b != self && b->GetType() != b2_staticBody) b->SetAwake(true);
            return true;
        }
    } cb;
    cb.self = c->host;
    for (b2Fixture* f : c->fixtures)
        for (int32 i = 0; i < f->GetShape()->GetChildCount(); i++) g_world->QueryAABB(&cb, f->GetAABB(i));
}

// A collider's fixtures made again for its new shape, waking what its old and new shapes touch.
void rebuild_shape(Collider2D* c) {
    if (!c->host || !g_world) return;
    wake_overlapping(c);
    Rigidbody2D* rb = rigidbody_of(c);
    destroy_fixtures(c);
    build_fixtures(c, rb);
    wake_overlapping(c);
}

// Colliders whose shape changed without a rebuild yet (an animated hitbox), by instance id.
std::vector<int32_t> g_shape_pending;

void pose_sync() {
    static profile::Counter* p_pose = nullptr;
    profile::Scope timed(physics_counter(p_pose, "physics2d: sync (pose)"));
    const bool cache_on = substep_cache_enabled();
    const uint64_t tgen = cache_on ? transform_change_generation() : 0;
    const uint64_t lgen = cache_on ? layer_generation() : 0;
    const uint64_t sgen = cache_on ? g_shape_change_gen : 0;
    if (cache_on && !g_pose_sync_dirty && tgen == g_last_pose_transform_gen && lgen == g_last_pose_layer_gen &&
        sgen == g_last_pose_shape_gen) {
        return;
    }
    const uint64_t epoch = cache_on ? ++g_world_version_epoch : 0;
    refresh_live();
    for (Rigidbody2D* rb : g_live_bodies) {
        if (!rb->body) continue;
        Transform* t = transform_of(rb);
        if (!t) continue;
        const uint64_t wv = cache_on ? effective_world_version(t, epoch) : 0;
        if (cache_on && rb->has_synced && rb->synced_transform_version == wv) continue;
        const Pose p = transform_pose(t);
        if (!rb->has_synced || pose_differs(p, rb->synced)) {
            rb->body->SetTransform({p.x, p.y}, p.angle);
            if (rb->body->GetType() != b2_staticBody) rb->body->SetAwake(true);
            rb->synced = p;
            rb->has_synced = true;
            rb->synced_pose_seq++;
        }
        if (cache_on) rb->synced_transform_version = wv;
    }
    for (Collider2D* c : g_live_colliders) {
        if (!c->host) continue;
        Transform* t = transform_of(c);
        if (!t) continue;
        Rigidbody2D* rb = nullptr;
        if (!c->own_body) {
            rb = rigidbody_of(c);
            if (!rb) continue;
        }
        // Under a body, the world version is the greater of the Transforms' below the body (walked once here, for the
        // kept walk too) and the body's Transform's (already worked out this pass, by the loop over the bodies).
        const Transform* body_t = rb ? transform_of(rb) : nullptr;
        uint64_t below_version = 0;
        const bool below = cache_on && below_body_version(t, body_t, below_version);
        const uint64_t wv = !cache_on ? 0
                            : below   ? std::max(below_version, effective_world_version(body_t, epoch))
                                      : effective_world_version(t, epoch);
        const uint32_t host_seq = rb ? rb->synced_pose_seq : 0;
        if (cache_on && c->built_version == c->shape_version && c->game_object->layer == c->built_layer &&
            c->synced_transform_version == wv && (c->own_body || c->synced_host_pose_seq == host_seq)) {
            continue;
        }
        const Affine w = below ? collider_world_affine(c, t, body_t, below_version) : world_affine(t);
        Pose host_pose;
        if (c->own_body) {
            host_pose = transform_pose(t);
            const b2Vec2 bp = c->host->GetPosition();
            if (pose_differs(host_pose, {bp.x, bp.y, c->host->GetAngle()}))
                c->host->SetTransform({host_pose.x, host_pose.y}, host_pose.angle);
        } else {
            host_pose = rb->synced;
        }
        const bool reshaped = c->built_version != c->shape_version;
        if (reshaped || affine_differs(relative_to(host_pose, w), c->built_relative)) {
            // Its own counter: these rebuilds are what an animated hitbox costs (Box2D's fixtures and proxies made again).
            static profile::Counter* p_rebuild = nullptr;
            profile::Scope rebuilding(physics_counter(p_rebuild, "physics2d: sync (pose) rebuilds"));
            if (reshaped) {
                rebuild_shape(c);
            } else {
                // Nothing between here and the build moves a Transform: what was just computed is what it would compute.
                const KnownPose known{w, host_pose, c->own_body};
                destroy_fixtures(c);
                build_fixtures(c, rb, &known);
            }
        } else if (c->game_object->layer != c->built_layer) {
            c->built_layer = c->game_object->layer;
            for (b2Fixture* f : c->fixtures) f->Refilter();
        }
        if (cache_on && c->host) {
            c->synced_transform_version = wv;
            c->synced_host_pose_seq = host_seq;
        }
    }
    if (cache_on) {
        g_last_pose_transform_gen = tgen;
        g_last_pose_layer_gen = lgen;
        g_last_pose_shape_gen = sgen;
        g_pose_sync_dirty = false;
    }
}

void sync(bool poses) {
    if (!g_world) {
        if (g_bodies.empty() && g_colliders.empty()) return;
        ensure_world();
    }
    {
        static profile::Counter* p_struct = nullptr;
        profile::Scope timed(physics_counter(p_struct, "physics2d: sync (structural)"));
        structural();
        apply_pending_shapes();
        sync_joints();
    }
    if (poses) pose_sync();
}

// --- Contacts ---------------------------------------------------------------------------------------------------

uint32_t include_of(const Collider2D* c) {
    Rigidbody2D* rb = rigidbody_of(c);
    return c->include_layers | (rb ? rb->include_layers : 0u);
}
uint32_t exclude_of(const Collider2D* c) {
    Rigidbody2D* rb = rigidbody_of(c);
    return c->exclude_layers | (rb ? rb->exclude_layers : 0u);
}

// What one collider's own layer overrides say about contacting `layer`: -1 nothing, 0 exclude, 1 include.
int override_decision(const Collider2D* c, int32_t layer) {
    if ((exclude_of(c) >> layer) & 1u) return 0;
    if ((include_of(c) >> layer) & 1u) return 1;
    return -1;
}

// Unity's rule: the layer matrix, unless a collider's includeLayers/excludeLayers (with its Rigidbody2D's) decide.
// When both colliders decide and disagree, the higher layerOverridePriority wins; at equal priority, no contact.
bool may_contact(const Collider2D* a, const Collider2D* b) {
    if (!a || !b || a == b) return false;
    if (!g_ignored.empty() && g_ignored.count(pair_key(a->instance_id, b->instance_id))) return false;
    if (joint_separates(a->host, a->own_body, b->host, b->own_body)) return false;
    const int32_t la = detail::layer_of(a) & 31, lb = detail::layer_of(b) & 31;
    const int da = override_decision(a, lb), db = override_decision(b, la);
    if (da < 0 && db < 0) return ((g_settings.layer_collision[la] >> lb) & 1u) != 0;
    if (da < 0) return db == 1;
    if (db < 0 || da == db) return da == 1;
    if (a->layer_override_priority != b->layer_override_priority)
        return (a->layer_override_priority > b->layer_override_priority ? da : db) == 1;
    return false;
}

float mix(float x, float y, int32_t mode) {
    switch (mode) {
        case Average: return (x + y) * 0.5f;
        case Multiply: return x * y;
        case Minimum: return std::min(x, y);
        case Maximum: return std::max(x, y);
        default: return std::sqrt(std::max(0.0f, x * y));
    }
}

PlatformEffector2D* effector_of(const Collider2D* c) {
    if (!c->used_by_effector || !c->game_object) return nullptr;
    for (Component* comp : c->game_object->components)
        if (comp && comp->class_id == ClassID::PlatformEffector2D && alive(comp) &&
            static_cast<PlatformEffector2D*>(comp)->enabled)
            return static_cast<PlatformEffector2D*>(comp);
    return nullptr;
}

std::unordered_map<const b2Contact*, bool> g_one_way;  // one-way decision per contact: true = passes through
// The bodies' velocities (fixture A's, fixture B's) before the solve of the contact's last step: Collision2D's
// relativeVelocity is the impact's, not what is left after the bodies were stopped.
std::unordered_map<const b2Contact*, std::pair<b2Vec2, b2Vec2>> g_presolve;

class Filter final : public b2ContactFilter {
public:
    bool ShouldCollide(b2Fixture* fa, b2Fixture* fb) override {
        // Triggers: overlap tests of our own. (Their proxies make no pairs either: ensure_world's SetSensorPairs.)
        if (fa->IsSensor() || fb->IsSensor()) return false;
        return may_contact(detail::collider_of(fa), detail::collider_of(fb));
    }
};

class Listener final : public b2ContactListener {
public:
    void EndContact(b2Contact* ct) override {
        g_one_way.erase(ct);
        g_presolve.erase(ct);
    }

    void PreSolve(b2Contact* ct, const b2Manifold*) override {
        g_presolve[ct] = {ct->GetFixtureA()->GetBody()->GetLinearVelocity(),
                          ct->GetFixtureB()->GetBody()->GetLinearVelocity()};
        Collider2D* a = detail::collider_of(ct->GetFixtureA());
        Collider2D* b = detail::collider_of(ct->GetFixtureB());
        if (!a || !b) return;
        ct->SetFriction(mix(a->friction, b->friction, std::max(a->friction_combine, b->friction_combine)));
        ct->SetRestitution(mix(a->bounciness, b->bounciness, std::max(a->bounce_combine, b->bounce_combine)));
        for (int side = 0; side < 2; side++) {
            Collider2D* plat = side == 0 ? a : b;
            Collider2D* other = side == 0 ? b : a;
            PlatformEffector2D* e = effector_of(plat);
            if (!e) continue;
            if (e->use_collider_mask && !((e->collider_mask >> (detail::layer_of(other) & 31)) & 1u)) continue;
            if (ct->GetManifold()->pointCount <= 0) continue;
            b2WorldManifold wm{};
            ct->GetWorldManifold(&wm);
            const b2Vec2 out = side == 0 ? wm.normal : -wm.normal;  // from the platform toward the other collider
            Transform* t = transform_of(plat);
            const float up_angle = (t ? transform_pose(t).angle : 0.0f) + (e->rotational_offset + 90.0f) * kDeg;
            const detmath::SinCos ua = detmath::sincos(up_angle);
            const b2Vec2 up{ua.c, ua.s};
            const float ang = detmath::acos(std::clamp(b2Dot(out, up), -1.0f, 1.0f)) / kDeg;
            if (e->use_one_way) {
                // Decided at first touch and kept until the colliders part: a body coming up from below passes all
                // the way through instead of being pushed out half way.
                auto it = g_one_way.find(ct);
                const bool pass = it != g_one_way.end() ? it->second : (ang > e->surface_arc * 0.5f);
                if (it == g_one_way.end()) g_one_way.emplace(ct, pass);
                if (pass) {
                    ct->SetEnabled(false);
                    return;
                }
            }
            const b2Vec2 right{up.y, -up.x};
            const float to_side = std::min(detmath::acos(std::clamp(b2Dot(out, right), -1.0f, 1.0f)),
                                           detmath::acos(std::clamp(-b2Dot(out, right), -1.0f, 1.0f))) / kDeg;
            if (to_side <= e->side_arc * 0.5f) {
                if (!e->use_side_friction) ct->SetFriction(0);
                if (!e->use_side_bounce) ct->SetRestitution(0);
            }
        }
    }
};

Filter g_filter;
Listener g_listener;

b2World* ensure_world() {
    if (g_world) return g_world;
    read_settings_once();
    g_world = new b2World(b2Vec2(g_settings.gravity.x, g_settings.gravity.y));
    g_world->SetContactFilter(&g_filter);
    // Filter rejects every pair with a trigger (trigger_pairs tests their overlaps): their broad-phase proxies stay
    // in the tree for queries and ray casts but out of Box2D's pair finding (physics2d.cmake).
    g_world->SetSensorPairs(false);
    g_world->SetContactListener(&g_listener);
    g_world->SetAutoClearForces(true);
    g_dirty_all = true;
    return g_world;
}

// --- The step ---------------------------------------------------------------------------------------------------

bool log_all_events() {
    static const bool all = [] {
        const char* v = std::getenv("RADICAL_PHYSICS2D_LOG");
        return v && *v == '1';
    }();
    return all;
}

inline int override_decision_step(const StepCol& c, uint8_t other_layer) {
    if ((c.exclude_layers >> other_layer) & 1u) return 0;
    if ((c.include_layers >> other_layer) & 1u) return 1;
    return -1;
}

inline bool may_contact_step(const StepCol& a, const StepCol& b) {
    if (!g_ignored.empty() && g_ignored.count(pair_key(a.id, b.id))) return false;
    if (joint_separates(a.host, a.own_body, b.host, b.own_body)) return false;
    if (!a.has_override && !b.has_override) return ((g_settings.layer_collision[a.layer] >> b.layer) & 1u) != 0;
    const int da = a.has_override ? override_decision_step(a, b.layer) : -1;
    const int db = b.has_override ? override_decision_step(b, a.layer) : -1;
    if (da < 0 && db < 0) return ((g_settings.layer_collision[a.layer] >> b.layer) & 1u) != 0;
    if (da < 0) return db == 1;
    if (db < 0 || da == db) return da == 1;
    if (a.priority != b.priority) return (a.priority > b.priority ? da : db) == 1;
    return false;
}

void refresh_layer_matrix_cache() {
    if (g_layer_matrix_cached &&
        std::memcmp(g_cached_layer_collision, g_settings.layer_collision, sizeof(g_cached_layer_collision)) == 0) {
        return;
    }
    std::memcpy(g_cached_layer_collision, g_settings.layer_collision, sizeof(g_cached_layer_collision));
    bool symmetric = true;
    for (int i = 0; i < 32; i++) g_layer_rev_mask[i] = 0;
    for (int i = 0; i < 32; i++) {
        const uint32_t row = g_settings.layer_collision[i];
        for (int j = 0; j < 32; j++) {
            const uint32_t bit_ij = (row >> j) & 1u;
            if (bit_ij) g_layer_rev_mask[j] |= (1u << i);
            if (j > i && bit_ij != ((g_settings.layer_collision[j] >> i) & 1u)) symmetric = false;
        }
    }
    for (int i = 0; i < 32; i++) {
        g_layer_trig_mask[i] = symmetric ? g_settings.layer_collision[i]
                                         : (g_settings.layer_collision[i] | g_layer_rev_mask[i]);
    }
    g_layer_matrix_symmetric = symmetric;
    g_layer_matrix_cached = true;
    g_trigger_cache_dirty = true;
}

// A bound on one collider's share of certificate_margin at its body's transform `xf`: certificate_margin(a, b) is at
// most tref_allowance(a) + tref_allowance(b), and moving a body by m raises its share by less than 3e-4 m.
float tref_allowance(const b2Transform& xf, float reach) {
    return 1e-4f * (0.5f + reach + std::fabs(xf.p.x) + std::fabs(xf.p.y)) +
           32.0f * b2_epsilon * (std::max(std::fabs(xf.p.x), std::fabs(xf.p.y)) + reach);
}

// A bound on collider_motion without its square roots: |d| <= |dx| + |dy|.
inline float collider_motion_l1(const b2Transform& from, const b2Transform& to, float reach) {
    return std::fabs(to.p.x - from.p.x) + std::fabs(to.p.y - from.p.y) +
           (std::fabs(to.q.c - from.q.c) + std::fabs(to.q.s - from.q.s)) * reach;
}

// Whether a referenced collider's pairs still have the verdicts they had at its epoch's start, its body now at `xf`
// ("Motion certificates", at find_trigger_pairs); `moved` is a bound on how far it moved since. Each test tries the
// bound without square roots first: it is never below collider_motion, so it passes only where that passes.
bool tref_holds(const Collider2D* c, const b2Transform& xf, float& moved) {
    const Collider2D::TriggerRef& ref = c->trigger_ref;
    if (c->reach < 0.0f) return false;
    b2Transform from;
    from.p.Set(ref.px, ref.py);
    from.q.s = ref.s;
    from.q.c = ref.c;
    const float budget = 0.5f * ref.slack;
    moved = collider_motion_l1(from, xf, c->reach);
    if (!(moved * kTrefMotionScale < budget)) {
        moved = collider_motion(from, xf, c->reach);
        if (!(moved * kTrefMotionScale < budget)) return false;
    }
    if (ref.close_count == 0) return true;
    const float own = tref_allowance(xf, c->reach);
    for (int i = 0; i < ref.close_count; i++) {
        const Collider2D::TriggerRef::Close& cl = ref.close[i];
        const Collider2D* o = cl.other;
        if (g_tref_retired_n > 0 &&
            std::find(g_tref_retired, g_tref_retired + g_tref_retired_n, o) != g_tref_retired + g_tref_retired_n)
            continue;  // gone: no pair
        if (!o->host) continue;  // out of the world: no pair
        // How far its points moved in the other's body's frame: their distance or depth changed by no more.
        b2Transform rel_from;
        rel_from.p.Set(cl.px, cl.py);
        rel_from.q.s = cl.s;
        rel_from.q.c = cl.c;
        const b2Transform& o_xf = o->host->GetTransform();
        const b2Transform rel_now = b2MulT(o_xf, xf);
        const float allowance = 2.0f * (own + tref_allowance(o_xf, o->reach));
        if (cl.room - collider_motion_l1(rel_from, rel_now, c->reach) * kTrefMotionScale > allowance) continue;
        if (!(cl.room - collider_motion(rel_from, rel_now, c->reach) * kTrefMotionScale > allowance)) return false;
    }
    return true;
}

void build_step_cols() {
    static profile::Counter* p_cols = nullptr;
    profile::Scope timed(physics_counter(p_cols, "physics2d: step colliders"));
    refresh_layer_matrix_cache();
    g_step_cols.clear();
    g_step_dirty_indices.clear();
    g_step_dirty_count = 0;
    g_step_clean_trigger_count = 0;
    g_step_clean_moving_trigger_count = 0;
    g_step_normal_layers = 0;
    g_step_normal_moving_layers = 0;
    g_step_clean_trig_layers = 0;
    g_step_clean_mov_trig_layers = 0;
    std::memset(g_layer_all_count, 0, sizeof(g_layer_all_count));
    std::memset(g_layer_ct_count, 0, sizeof(g_layer_ct_count));
    g_override_all_count = 0;
    g_override_ct_count = 0;
    g_override_ct_moving_count = 0;
    const bool cache_on = substep_cache_enabled();
    const bool check_msgs = !g_sink && g_default_sink != nullptr;
    // The motion certificates' epoch. An epoch ends when its last step counted no collider unchanged by a certificate
    // or tested more colliders only for having moved earlier in it than it saved. One that saved nothing waits a few
    // steps (up to 8) before the next.
    if (!cache_on || g_trigger_cache_dirty || !motion_certificates_enabled()) {
        g_tref_active = false;
        g_tref_recording = false;
    } else {
        if (g_tref_active && !g_tref_recording &&
            (g_tref_step_cert == 0 || 4 * (g_tref_step_extra + g_tref_step_dirty) > g_tref_step_cert)) {
            g_tref_backoff = g_tref_epoch_cert == 0 ? std::min<uint32_t>(g_tref_backoff * 2 + 1, 8) : 0;
            g_tref_backoff_left = g_tref_backoff;
            g_tref_active = false;
        }
        g_tref_recording = false;
        if (!g_tref_active) {
            if (g_tref_backoff_left > 0) {
                g_tref_backoff_left--;
            } else {
                g_tref_epoch++;
                g_tref_active = true;
                g_tref_recording = true;
                g_tref_epoch_cert = 0;
                g_tref_retired_n = 0;
            }
        }
    }
    g_tref_step_cert = 0;
    g_tref_step_extra = 0;
    g_tref_step_dirty = 0;
    g_tref_allowance_max = 0.0f;
    const bool tref_check = g_tref_active && !g_tref_recording;
    // A collider out of the world was left with step_idx -1 and its trigger cache invalid when its fixtures went
    // (destroy_fixtures): only the ones in it are walked.
    refresh_live();
    for (Collider2D* c : g_live_colliders) {
        if (!c || !c->host || c->fixtures.empty() || !c->host->IsEnabled()) {
            if (c) {
                c->step_idx = -1;
                c->trigger_cache.valid = false;
                c->trigger_cache.aabb_valid = false;
            }
            continue;
        }
        const int32_t idx = int32_t(g_step_cols.size());
        c->step_idx = idx;
        Rigidbody2D* rb = !c->own_body ? rigidbody_of(c) : nullptr;
        GameObject* go = c->game_object;
        const uint32_t inc = c->include_layers | (rb ? rb->include_layers : 0u);
        const uint32_t exc = c->exclude_layers | (rb ? rb->exclude_layers : 0u);
        const b2BodyType bt = c->host->GetType();
        StepCol sc;
        sc.col = c;
        sc.rb = rb;
        sc.host = c->host;
        sc.id = c->instance_id;
        sc.attached_id = c->attached_id;
        sc.epoch = c->epoch;
        sc.include_layers = inc;
        sc.exclude_layers = exc;
        sc.priority = c->layer_override_priority;
        sc.layer = uint8_t((go ? go->layer : 0) & 31);
        if (!check_msgs) {
            sc.msg_mask = 0xffu;
            sc.msg_ready = true;
        }
        sc.own_body = c->own_body;
        sc.moving = !c->own_body && bt != b2_staticBody;
        sc.is_trigger = c->is_trigger;
        sc.has_override = (inc | exc) != 0;
        sc.asleep = !c->host->IsAwake() || bt == b2_staticBody;
        sc.multi_fixture = c->multi_fixture;
        const b2Transform& xf = sc.host->GetTransform();
        Collider2D::TriggerCache& tc = c->trigger_cache;
        const bool same_kind =
            cache_on && !g_trigger_cache_dirty && tc.valid && tc.host == sc.host && tc.build_seq == c->build_seq &&
            tc.epoch == sc.epoch && tc.include_layers == sc.include_layers && tc.exclude_layers == sc.exclude_layers &&
            tc.priority == sc.priority && tc.layer == sc.layer && tc.own_body == sc.own_body &&
            tc.moving == sc.moving && tc.is_trigger == sc.is_trigger;
        const bool same_place = tc.px == xf.p.x && tc.py == xf.p.y && tc.s == xf.q.s && tc.c == xf.q.c;
        Collider2D::TriggerRef& ref = c->trigger_ref;
        bool unchanged = same_kind && same_place;
        bool certified = false;
        if (tref_check) {
            if (ref.dirty_epoch == g_tref_epoch) {
                // It moved past its slack, or changed, earlier in this epoch: tested every step until the epoch ends.
                if (unchanged) g_tref_step_extra++;
                else if (same_kind) g_tref_step_dirty++;
                unchanged = false;
            } else if (ref.epoch == g_tref_epoch) {
                // Referenced: checked every step, moved or not (a close pair's other collider may have moved).
                float moved = 0.0f;
                if (same_kind && tref_holds(c, xf, moved)) {
                    if (!unchanged) {
                        certified = true;
                        if (ref.aabb_set) sc.tref_grow = moved * kTrefMotionScale + tref_allowance(xf, c->reach);
                        g_tref_step_cert++;
                        g_tref_epoch_cert++;
                        g_tref_total_cert++;
                    }
                } else {
                    ref.dirty_epoch = g_tref_epoch;
                    if (same_kind) g_tref_step_dirty++;
                    unchanged = false;
                }
            } else if (!unchanged) {
                // Changed, or moved without a reference in this epoch (it was unchanged at its start, or is new).
                ref.dirty_epoch = g_tref_epoch;
                if (same_kind) g_tref_step_dirty++;
            }
        }
        // An epoch's first step also tests the colliders on awake bodies that didn't move since the last step (a hit-stop
        // holds some still), so that they have references when they move again.
        if (g_tref_recording && unchanged && sc.moving && !sc.asleep) unchanged = false;
        sc.trigger_dirty = !unchanged && !certified;
        if (g_tref_recording) {
            sc.tref_allowance = tref_allowance(xf, c->reach);
            g_tref_allowance_max = std::max(g_tref_allowance_max, sc.tref_allowance);
        }
        if (g_tref_recording && sc.trigger_dirty) {
            // Referenced: its tests this step give its slack.
            ref.epoch = g_tref_epoch;
            ref.dirty_epoch = 0;
            ref.px = xf.p.x;
            ref.py = xf.p.y;
            ref.s = xf.q.s;
            ref.c = xf.q.c;
            ref.slack = c->reach >= 0.0f ? std::numeric_limits<float>::max() : -1.0f;
            ref.close_count = 0;
            ref.aabb_set = false;
        }
        if (unchanged) {
            if (tc.aabb_valid) {
                sc.min_x = tc.min_x;
                sc.min_y = tc.min_y;
                sc.max_x = tc.max_x;
                sc.max_y = tc.max_y;
                sc.is_aa_box = tc.is_aa_box;
                sc.aa_min_x = tc.aa_min_x;
                sc.aa_min_y = tc.aa_min_y;
                sc.aa_max_x = tc.aa_max_x;
                sc.aa_max_y = tc.aa_max_y;
                sc.aa_radius = tc.aa_radius;
                sc.aabb_ready = true;
            }
        } else {
            tc.host = sc.host;
            tc.px = xf.p.x;
            tc.py = xf.p.y;
            tc.s = xf.q.s;
            tc.c = xf.q.c;
            tc.build_seq = c->build_seq;
            tc.epoch = sc.epoch;
            tc.include_layers = sc.include_layers;
            tc.exclude_layers = sc.exclude_layers;
            tc.priority = sc.priority;
            tc.layer = sc.layer;
            tc.own_body = sc.own_body;
            tc.moving = sc.moving;
            tc.is_trigger = sc.is_trigger;
            tc.aabb_valid = false;
            tc.valid = true;
        }
        const uint32_t lbit = 1u << sc.layer;
        if (sc.has_override) {
            g_override_all_count++;
        } else {
            g_step_normal_layers |= lbit;
            if (sc.moving) g_step_normal_moving_layers |= lbit;
            g_layer_all_count[sc.layer]++;
        }
        if (sc.trigger_dirty) {
            g_step_dirty_count++;
            g_step_dirty_indices.push_back(idx);
        } else if (sc.is_trigger) {
            g_step_clean_trigger_count++;
            if (sc.moving) g_step_clean_moving_trigger_count++;
            if (sc.has_override) {
                g_override_ct_count++;
                if (sc.moving) g_override_ct_moving_count++;
            } else {
                g_step_clean_trig_layers |= lbit;
                if (sc.moving) g_step_clean_mov_trig_layers |= lbit;
                g_layer_ct_count[sc.layer]++;
            }
        }
        g_step_cols.push_back(sc);
    }
}

inline void ensure_step_aabb(StepCol& sc) {
    if (sc.aabb_ready) return;
    Collider2D* c = sc.col;
    const b2Transform& xf = sc.host->GetTransform();
    b2AABB total_aabb{{0.0f, 0.0f}, {0.0f, 0.0f}};
    bool has_aabb = false;
    for (b2Fixture* f : c->fixtures) {
        const b2Shape* s = f->GetShape();
        const int32 nchild = s->GetChildCount();
        for (int32 ch = 0; ch < nchild; ch++) {
            b2AABB a;
            s->ComputeAABB(&a, xf, ch);
            if (!has_aabb) {
                total_aabb = a;
                has_aabb = true;
            } else {
                total_aabb.Combine(a);
            }
        }
    }
    sc.min_x = total_aabb.lowerBound.x - kTriggerAabbPad;
    sc.min_y = total_aabb.lowerBound.y - kTriggerAabbPad;
    sc.max_x = total_aabb.upperBound.x + kTriggerAabbPad;
    sc.max_y = total_aabb.upperBound.y + kTriggerAabbPad;
    sc.is_aa_box = false;
    if (!sc.multi_fixture && c->fixtures.size() == 1) {
        const b2Shape* s = c->fixtures[0]->GetShape();
        if (s->GetType() == b2Shape::e_polygon) {
            const auto* poly = static_cast<const b2PolygonShape*>(s);
            if (poly->m_count == 4) {
                const float span = std::max(total_aabb.upperBound.x - total_aabb.lowerBound.x,
                                            total_aabb.upperBound.y - total_aabb.lowerBound.y) +
                                   1.0f;
                bool aa = true;
                for (int32 i = 0; i < 4; i++) {
                    const b2Vec2 wn = b2Mul(xf.q, poly->m_normals[i]);
                    const float err = std::min(std::fabs(wn.x), std::fabs(wn.y));
                    if (err * span > 1e-6f) {
                        aa = false;
                        break;
                    }
                }
                if (aa) {
                    sc.is_aa_box = true;
                    sc.aa_radius = poly->m_radius;
                    sc.aa_min_x = total_aabb.lowerBound.x + poly->m_radius;
                    sc.aa_min_y = total_aabb.lowerBound.y + poly->m_radius;
                    sc.aa_max_x = total_aabb.upperBound.x - poly->m_radius;
                    sc.aa_max_y = total_aabb.upperBound.y - poly->m_radius;
                }
            }
        }
    }
    sc.aabb_ready = true;
    Collider2D::TriggerCache& tc = c->trigger_cache;
    tc.min_x = sc.min_x;
    tc.min_y = sc.min_y;
    tc.max_x = sc.max_x;
    tc.max_y = sc.max_y;
    tc.is_aa_box = sc.is_aa_box;
    tc.aa_min_x = sc.aa_min_x;
    tc.aa_min_y = sc.aa_min_y;
    tc.aa_max_x = sc.aa_max_x;
    tc.aa_max_y = sc.aa_max_y;
    tc.aa_radius = sc.aa_radius;
    tc.aabb_valid = true;
}

Vector2 velocity_of(const Collider2D* c) {
    if (!c || !c->host || c->own_body) return {0, 0};
    const b2Vec2 v = c->host->GetLinearVelocity();
    return {v.x, v.y};
}

Collider2D* live_collider(int32_t id);

inline bool b2_test_overlap_dir(const b2Shape* sA, int32 chA, const b2Transform& xfA,
                                const b2Shape* sB, int32 chB, const b2Transform& xfB,
                                float* out_dist) {
    b2DistanceInput input;
    input.proxyA.Set(sA, chA);
    input.proxyB.Set(sB, chB);
    input.transformA = xfA;
    input.transformB = xfB;
    input.useRadii = true;
    b2SimplexCache cache;
    cache.count = 0;
    b2DistanceOutput output;
    b2Distance(&output, &cache, &input);
    if (out_dist) *out_dist = output.distance;
    return output.distance < 10.0f * b2_epsilon;
}

// Box2D's GJK transforms local vertices into world space (b2Mul(xf, v)), rounding at |coord| * 2^-23 (b2_epsilon).
// Adding a coordinate-magnitude margin ensures fast local-space / single-direction tests fall back to exact
// b2TestOverlap whenever world-coordinate rounding could change the boundary verdict.
inline float world_coord_margin(float ax, float ay, float bx, float by) {
    const float mag = std::max(std::max(std::fabs(ax), std::fabs(ay)),
                               std::max(std::fabs(bx), std::fabs(by)));
    return 32.0f * b2_epsilon * mag;
}

// Exact match for `(ab_ok && b2TestOverlap(sA, sB)) || (ba_ok && b2TestOverlap(sB, sA))`, skipping GJK for clearly
// separated / clearly overlapping circle-circle and circle-polygon pairs and avoiding redundant reverse GJK calls
// outside the grazing floating-point boundary.
bool shapes_overlap_fast(const b2Shape* sA, int32 chA, const b2Transform& xfA,
                         const b2Shape* sB, int32 chB, const b2Transform& xfB,
                         bool ab_ok, bool ba_ok) {
    const b2Shape::Type ta = sA->GetType();
    const b2Shape::Type tb = sB->GetType();
    if (ta == b2Shape::e_circle && tb == b2Shape::e_circle) {
        const auto* cA = static_cast<const b2CircleShape*>(sA);
        const auto* cB = static_cast<const b2CircleShape*>(sB);
        const b2Vec2 pA = b2Mul(xfA, cA->m_p);
        const b2Vec2 pB = b2Mul(xfB, cB->m_p);
        const float dx = pB.x - pA.x;
        const float dy = pB.y - pA.y;
        const float d2 = dx * dx + dy * dy;
        const float rsum = cA->m_radius + cB->m_radius;
        const float margin = 1e-4f * (1.0f + rsum) + world_coord_margin(pA.x, pA.y, pB.x, pB.y);
        const float hi = rsum + margin;
        if (d2 > hi * hi) return false;
        const float lo = rsum - margin;
        if (lo > 0.0f && d2 < lo * lo) return true;
    } else if ((ta == b2Shape::e_circle && tb == b2Shape::e_polygon) ||
               (ta == b2Shape::e_polygon && tb == b2Shape::e_circle)) {
        const bool a_cir = (ta == b2Shape::e_circle);
        const auto* cir = static_cast<const b2CircleShape*>(a_cir ? sA : sB);
        const auto* poly = static_cast<const b2PolygonShape*>(a_cir ? sB : sA);
        const b2Transform& xfC = a_cir ? xfA : xfB;
        const b2Transform& xfP = a_cir ? xfB : xfA;
        const b2Vec2 cW = b2Mul(xfC, cir->m_p);
        const b2Vec2 cL = b2MulT(xfP, cW);
        const float rsum = cir->m_radius + poly->m_radius;
        const int32 n = poly->m_count;
        float v_mag = 0.0f;
        for (int32 i = 0; i < n; i++) {
            v_mag = std::max(v_mag, std::max(std::fabs(poly->m_vertices[i].x), std::fabs(poly->m_vertices[i].y)));
        }
        const float margin = 1e-4f * (1.0f + rsum + std::fabs(cL.x) + std::fabs(cL.y)) +
                             world_coord_margin(cW.x, cW.y, xfP.p.x, xfP.p.y) + 32.0f * b2_epsilon * v_mag;
        float max_sep = -std::numeric_limits<float>::max();
        int32 best = 0;
        for (int32 i = 0; i < n; i++) {
            const float sep = b2Dot(poly->m_normals[i], cL - poly->m_vertices[i]);
            if (sep > rsum + margin) return false;
            if (sep > max_sep) {
                max_sep = sep;
                best = i;
            }
        }
        if (max_sep <= -margin) return true;
        const b2Vec2 v1 = poly->m_vertices[best];
        const b2Vec2 v2 = poly->m_vertices[(best + 1 < n) ? best + 1 : 0];
        const b2Vec2 e = v2 - v1;
        const float ee = b2Dot(e, e);
        b2Vec2 closest = v1;
        if (ee > 0.0f) {
            const float t = std::clamp(b2Dot(cL - v1, e) / ee, 0.0f, 1.0f);
            closest = v1 + t * e;
        }
        const float d2 = b2DistanceSquared(cL, closest);
        const float lo = rsum - margin;
        if (lo > 0.0f && d2 < lo * lo) return true;
    }
    if (ab_ok) {
        float dist = 0.0f;
        if (b2_test_overlap_dir(sA, chA, xfA, sB, chB, xfB, &dist)) return true;
        if (!ba_ok) return false;
        const float scale = 1.0f + sA->m_radius + sB->m_radius +
                            std::fabs(xfA.p.x - xfB.p.x) + std::fabs(xfA.p.y - xfB.p.y);
        const float thresh = 1e-4f * scale + world_coord_margin(xfA.p.x, xfA.p.y, xfB.p.x, xfB.p.y);
        if (dist > thresh) return false;
        return b2_test_overlap_dir(sB, chB, xfB, sA, chA, xfA, nullptr);
    }
    return ba_ok && b2_test_overlap_dir(sB, chB, xfB, sA, chA, xfA, nullptr);
}

inline bool colliders_overlap_fast(const StepCol& sa, const b2Transform& xfA,
                                   const StepCol& sb, const b2Transform& xfB,
                                   bool ab_ok, bool ba_ok) {
    if (sa.is_aa_box && sb.is_aa_box) {
        const float dx = std::max(0.0f, std::max(sa.aa_min_x - sb.aa_max_x, sb.aa_min_x - sa.aa_max_x));
        const float dy = std::max(0.0f, std::max(sa.aa_min_y - sb.aa_max_y, sb.aa_min_y - sa.aa_max_y));
        const float rsum = sa.aa_radius + sb.aa_radius;
        const float margin = 1e-4f * (1.0f + rsum +
                                      std::fabs(sa.aa_min_x) + std::fabs(sa.aa_max_x) +
                                      std::fabs(sa.aa_min_y) + std::fabs(sa.aa_max_y) +
                                      std::fabs(sb.aa_min_x) + std::fabs(sb.aa_max_x) +
                                      std::fabs(sb.aa_min_y) + std::fabs(sb.aa_max_y));
        const float d2 = dx * dx + dy * dy;
        const float hi = rsum + margin;
        if (d2 > hi * hi) return false;
        const float lo = rsum - margin;
        if (lo > 0.0f && d2 < lo * lo) return true;
    }
    if (!sa.multi_fixture && !sb.multi_fixture) {
        return shapes_overlap_fast(sa.col->fixtures[0]->GetShape(), 0, xfA,
                                   sb.col->fixtures[0]->GetShape(), 0, xfB, ab_ok, ba_ok);
    }
    for (b2Fixture* fa : sa.col->fixtures) {
        const b2Shape* sA = fa->GetShape();
        const int32 na = sA->GetChildCount();
        for (int32 ca = 0; ca < na; ca++) {
            const b2AABB& aabbA = fa->GetAABB(ca);
            for (b2Fixture* fb : sb.col->fixtures) {
                const b2Shape* sB = fb->GetShape();
                const int32 nb = sB->GetChildCount();
                for (int32 cb = 0; cb < nb; cb++) {
                    if (!b2TestOverlap(aabbA, fb->GetAABB(cb))) continue;
                    if (shapes_overlap_fast(sA, ca, xfA, sB, cb, xfB, ab_ok, ba_ok)) return true;
                }
            }
        }
    }
    return false;
}

// --- Overlap certificates ---------------------------------------------------------------------------------------
//
// A trigger pair tested again after its colliders moved only a little keeps its last verdict when that test left a
// certificate the motion can't undo. For colliders that overlapped: one of their sub-shape pairs overlapped by more
// than any point of either collider has moved since. For colliders apart: every sub-shape pair was further apart than
// that. Moving every point of two convex shapes by at most m changes their distance, and the depth of the origin in
// their Minkowski difference, by at most m; so they are still apart (or overlapping) by more than the rounding margin,
// where Box2D's GJK and the fixtures' AABB prefilter give the verdict they gave before. A FixedUpdate catch-up (a
// hit-stop's tiny steps) moves a collider a fraction of a millimetre per step, and a trigger deep inside a large area
// or clear of a wall keeps its verdict for many steps instead of testing every sub-shape again.

// How far into each other (depth) or apart (clearance) two sub-shapes are, at the given transforms: both 0 when this
// can't bound them. Shapes are Box2D's rounded convex shapes (cores with skins, m_radius).
struct ShapeBound {
    float depth = 0;
    float clear = 0;
};

// The largest separation of `b`'s vertices from one of `a`'s faces, in `a`'s frame (`xf`: b's frame in a's). For
// convex polygons, the largest over both polygons' faces is their cores' distance's lower bound when positive, and
// minus their cores' penetration depth when not.
float polygon_face_separation(const b2PolygonShape& a, const b2PolygonShape& b, const b2Transform& xf) {
    b2Vec2 v[b2_maxPolygonVertices];
    for (int32 j = 0; j < b.m_count; j++) v[j] = b2Mul(xf, b.m_vertices[j]);
    float best = -std::numeric_limits<float>::max();
    for (int32 i = 0; i < a.m_count; i++) {
        float lo = std::numeric_limits<float>::max();
        for (int32 j = 0; j < b.m_count; j++) lo = std::min(lo, b2Dot(a.m_normals[i], v[j] - a.m_vertices[i]));
        best = std::max(best, lo);
    }
    return best;
}

// A point's distance to a convex polygon's core (`c` in the polygon's frame): minus the depth when inside.
float point_polygon_distance(const b2PolygonShape& poly, b2Vec2 c) {
    float sep = -std::numeric_limits<float>::max();
    for (int32 i = 0; i < poly.m_count; i++) sep = std::max(sep, b2Dot(poly.m_normals[i], c - poly.m_vertices[i]));
    if (sep <= 0.0f) return sep;
    float d2 = std::numeric_limits<float>::max();
    for (int32 i = 0; i < poly.m_count; i++) {
        const b2Vec2 v1 = poly.m_vertices[i];
        const b2Vec2 e = poly.m_vertices[i + 1 < poly.m_count ? i + 1 : 0] - v1;
        const float ee = b2Dot(e, e);
        const float t = ee > 0.0f ? std::clamp(b2Dot(c - v1, e) / ee, 0.0f, 1.0f) : 0.0f;
        d2 = std::min(d2, b2DistanceSquared(c, v1 + t * e));
    }
    return std::sqrt(d2);
}

ShapeBound shape_bound(const b2Shape* sA, const b2Transform& xfA, const b2Shape* sB, const b2Transform& xfB) {
    ShapeBound r;
    const b2Shape::Type ta = sA->GetType(), tb = sB->GetType();
    const float rsum = sA->m_radius + sB->m_radius;
    float signed_gap = 0;  // the rounded shapes' distance, or minus their depth
    if (ta == b2Shape::e_circle && tb == b2Shape::e_circle) {
        const b2Vec2 pA = b2Mul(xfA, static_cast<const b2CircleShape*>(sA)->m_p);
        const b2Vec2 pB = b2Mul(xfB, static_cast<const b2CircleShape*>(sB)->m_p);
        signed_gap = b2Distance(pA, pB) - rsum;
    } else if (ta == b2Shape::e_circle || tb == b2Shape::e_circle) {
        if ((ta == b2Shape::e_circle ? tb : ta) != b2Shape::e_polygon) return r;
        const bool a_cir = ta == b2Shape::e_circle;
        const auto* cir = static_cast<const b2CircleShape*>(a_cir ? sA : sB);
        const auto* poly = static_cast<const b2PolygonShape*>(a_cir ? sB : sA);
        const b2Vec2 cW = b2Mul(a_cir ? xfA : xfB, cir->m_p);
        signed_gap = point_polygon_distance(*poly, b2MulT(a_cir ? xfB : xfA, cW)) - rsum;
    } else if (ta == b2Shape::e_polygon && tb == b2Shape::e_polygon) {
        const auto& pa = *static_cast<const b2PolygonShape*>(sA);
        const auto& pb = *static_cast<const b2PolygonShape*>(sB);
        const float sep = std::max(polygon_face_separation(pa, pb, b2MulT(xfA, xfB)),
                                   polygon_face_separation(pb, pa, b2MulT(xfB, xfA)));
        // Cores apart but closer than their skins: the face separation doesn't bound the rounded shapes' depth.
        if (sep > 0.0f && sep <= rsum) return r;
        signed_gap = sep - rsum;
    } else {
        return r;  // edges and chains: no certificate
    }
    if (signed_gap > 0.0f) r.clear = signed_gap;
    else r.depth = -signed_gap;
    return r;
}

// How far any point of a collider reaching `reach` from its body's origin moved between two of the body's transforms.
float collider_motion(const b2Transform& from, const b2Transform& to, float reach) {
    if (from.p.x == to.p.x && from.p.y == to.p.y && from.q.c == to.q.c && from.q.s == to.q.s) return 0.0f;
    const float chord = std::sqrt((to.q.c - from.q.c) * (to.q.c - from.q.c) + (to.q.s - from.q.s) * (to.q.s - from.q.s));
    return b2Distance(from.p, to.p) + chord * reach;
}

// Rounding allowance for a certificate of colliders reaching ra and rb at these places: as shapes_overlap_fast's.
float certificate_margin(const b2Transform& xfA, float ra, const b2Transform& xfB, float rb) {
    return 1e-4f * (1.0f + ra + rb + std::fabs(xfA.p.x - xfB.p.x) + std::fabs(xfA.p.y - xfB.p.y)) +
           world_coord_margin(xfA.p.x, xfA.p.y, xfB.p.x, xfB.p.y) + 32.0f * b2_epsilon * (ra + rb);
}

struct OverlapCert {
    uint32_t creation_lo = 0, creation_hi = 0;  // the colliders (Object::creation: ids can be reused)
    uint32_t seq_lo = 0, seq_hi = 0;            // and their fixtures (build_seq)
    b2Transform xf_lo, xf_hi;                   // their bodies' transforms at the test
    float reach_lo = 0, reach_hi = 0;
    float value = 0;   // the depth (verdict true) or clearance (false); 0: no certificate
    float margin = 0;  // rounding allowance at the test
    uint32_t used = 0;  // g_prep_serial when last used
    bool verdict = false;
};
// Pair keys hold two ids: std::hash keeps only the low 32 bits on a 32-bit size_t (the Vita), so every pair of one
// collider would share a bucket.
struct PairKeyHash {
    size_t operator()(uint64_t k) const {
        const uint64_t x = k * 0x9E3779B97F4A7C15ull;
        return size_t(x >> 32) ^ size_t(x);
    }
};
std::unordered_map<uint64_t, OverlapCert, PairKeyHash> g_certs;
uint32_t g_certs_pruned_at = 0;

// A certificate's value for colliders `lo` and `hi` at these transforms, given the test's verdict: the deepest
// overlapping sub-shape pair, or the closest pair's clearance; 0 when that is within the rounding margin or there is
// none (a pair within the margin has neither).
float certificate_value(const StepCol& lo, const b2Transform& xf_lo, const StepCol& hi, const b2Transform& xf_hi,
                        bool verdict, float margin) {
    // Sub-shapes whose fixtures' AABBs are apart: the AABBs' gap (they hold the shapes where they are now). Others:
    // their shapes' depth or clearance.
    float depth = 0.0f, clear = std::numeric_limits<float>::max();
    for (const b2Fixture* fl : lo.col->fixtures) {
        const b2AABB& al = fl->GetAABB(0);
        for (const b2Fixture* fh : hi.col->fixtures) {
            const b2AABB& ah = fh->GetAABB(0);
            const float gap = std::max(std::max(al.lowerBound.x - ah.upperBound.x, ah.lowerBound.x - al.upperBound.x),
                                       std::max(al.lowerBound.y - ah.upperBound.y, ah.lowerBound.y - al.upperBound.y));
            if (gap > 0.0f) {
                clear = std::min(clear, gap);
                continue;
            }
            const ShapeBound b = shape_bound(fl->GetShape(), xf_lo, fh->GetShape(), xf_hi);
            depth = std::max(depth, b.depth);
            clear = std::min(clear, b.clear);
        }
    }
    // Only a certificate that agrees with the test is kept.
    if (verdict && depth > margin) return depth;
    if (!verdict && clear > margin && clear < std::numeric_limits<float>::max()) return clear;
    return 0.0f;
}

// colliders_overlap_fast's verdict, from the pair's certificate when it still holds. With `room`, on a motion
// certificates' epoch's first step (g_tref_recording): how much further the pair can move apart from or into each other
// before the verdict could change, less the certificate's rounding allowance where it was made; or below 0 when there is
// no certificate.
bool certified_overlap(const StepCol& sa, const b2Transform& xfA, const StepCol& sb, const b2Transform& xfB, bool ab_ok,
                       bool ba_ok, float* room = nullptr) {
    // Pairs with a circle and no other shapes have their own quick tests (shapes_overlap_fast).
    const bool reach_ok = sa.col->reach >= 0.0f && sb.col->reach >= 0.0f;
    const bool worth = reach_ok && (sa.multi_fixture || sb.multi_fixture || (sa.col->all_polygons && sb.col->all_polygons));
    const bool a_lo = sa.id < sb.id;
    const StepCol& lo = a_lo ? sa : sb;
    const StepCol& hi = a_lo ? sb : sa;
    const b2Transform& xf_lo = a_lo ? xfA : xfB;
    const b2Transform& xf_hi = a_lo ? xfB : xfA;
    if (!worth || !substep_cache_enabled()) {
        const bool verdict = colliders_overlap_fast(sa, xfA, sb, xfB, ab_ok, ba_ok);
        if (room) {
            *room = -1.0f;
            if (reach_ok) {
                const float margin = certificate_margin(xf_lo, lo.col->reach, xf_hi, hi.col->reach);
                const float value = certificate_value(lo, xf_lo, hi, xf_hi, verdict, margin);
                if (value > 0.0f) *room = value - margin;
            }
        }
        return verdict;
    }
    OverlapCert& cert = g_certs[pair_key(sa.id, sb.id)];
    cert.used = g_prep_serial;
    if (cert.value > 0.0f && cert.creation_lo == lo.col->creation && cert.creation_hi == hi.col->creation &&
        cert.seq_lo == lo.col->build_seq && cert.seq_hi == hi.col->build_seq) {
        const float moved = collider_motion(cert.xf_lo, xf_lo, cert.reach_lo) +
                            collider_motion(cert.xf_hi, xf_hi, cert.reach_hi);
        const float allowance = cert.margin + certificate_margin(xf_lo, cert.reach_lo, xf_hi, cert.reach_hi);
        if (cert.value - moved * (1.0f + 1e-4f) > allowance) {
            if (room) *room = cert.value - moved * (1.0f + 1e-4f) - cert.margin;
            return cert.verdict;
        }
    }
    const bool verdict = colliders_overlap_fast(sa, xfA, sb, xfB, ab_ok, ba_ok);
    cert.creation_lo = lo.col->creation;
    cert.creation_hi = hi.col->creation;
    cert.seq_lo = lo.col->build_seq;
    cert.seq_hi = hi.col->build_seq;
    cert.xf_lo = xf_lo;
    cert.xf_hi = xf_hi;
    cert.verdict = verdict;
    cert.reach_lo = lo.col->reach;
    cert.reach_hi = hi.col->reach;
    cert.margin = certificate_margin(xf_lo, cert.reach_lo, xf_hi, cert.reach_hi);
    cert.value = certificate_value(lo, xf_lo, hi, xf_hi, verdict, cert.margin);
    if (room) *room = cert.value > 0.0f ? cert.value - cert.margin : -1.0f;
    return verdict;
}

// Certificates of pairs no longer tested are dropped now and then.
void prune_certificates() {
    if (g_prep_serial - g_certs_pruned_at < 1024) return;
    g_certs_pruned_at = g_prep_serial;
    for (auto it = g_certs.begin(); it != g_certs.end();) {
        if (g_prep_serial - it->second.used > 1024) it = g_certs.erase(it);
        else ++it;
    }
}

// --- Motion certificates --------------------------------------------------------------------------------------------
//
// In a FixedUpdate catch-up every moving collider moves a little each step, so each step tested all of their trigger
// pairs again (mostly from their overlap certificates, above). An epoch's first step tests them as any step does, and
// also the colliders on awake bodies that didn't move. For each collider it tested it keeps where its body was and the
// room of each of its pairs: certified_overlap's room for the pairs it tested, and for the colliders it could pair with
// whose AABBs it skipped, their AABBs' gap; both less both colliders' rounding allowances twice. The kClose pairs with
// the least room are its close pairs; the least room among the rest, capped at what a gap of kTrefGapReach gives (gaps
// that wide aren't noted), is its slack.
//
// On the epoch's later steps a referenced collider counts as unchanged when it moved less than half its slack (scaled
// by kTrefMotionScale) and, for each close pair, it moved less than the pair's room relative to the other collider's
// body. Its pairs with other unchanged colliders are carried from the last step, and moved colliders still test it.
//
// Why that is the full test's result. A pair's verdict holds while the two shapes move less, relative to each other,
// than its room (the overlap certificates' argument). For two unchanged colliders x and y: if the pair is a close pair
// of either, that one checked the relative motion. Otherwise it is in both slacks: x and y moved m_x < s_x / 2 and
// m_y < s_y / 2, so m_x + m_y < (s_x + s_y) / 2 <= the pair's room, and the relative motion is at most m_x + m_y. Both
// were unchanged on every step since the epoch began (a collider that fails its checks is tested every step until the
// epoch ends), so each step carried the verdict the first step found. A collider without a reference in the epoch
// counts as unchanged only while it has not moved since the epoch began (it is then in the slacks and close pairs of
// the colliders that moved), and a collider made in the epoch is tested every step.

// One of `self`'s pairs: among its close pairs when it has less slack than the closest kept so far, else into its slack.
inline void tref_add(Collider2D* self, const StepCol& other, float room, float v) {
    Collider2D::TriggerRef& r = self->trigger_ref;
    if (r.epoch != g_tref_epoch) return;
    if (!(v < r.slack)) return;
    Collider2D::TriggerRef::Close* slot = nullptr;
    if (r.close_count < Collider2D::TriggerRef::kClose) {
        slot = &r.close[r.close_count++];
    } else {
        slot = &r.close[0];
        for (int i = 1; i < Collider2D::TriggerRef::kClose; i++)
            if (r.close[i].slack > slot->slack) slot = &r.close[i];
        if (!(v < slot->slack)) {
            r.slack = v;
            return;
        }
        r.slack = std::min(r.slack, slot->slack);  // the one it replaces
    }
    // Where `self`'s body was in the other's body's frame.
    const b2Transform rel = b2MulT(other.host->GetTransform(), self->host->GetTransform());
    slot->other = other.col;
    slot->px = rel.p.x;
    slot->py = rel.p.y;
    slot->c = rel.q.c;
    slot->s = rel.q.s;
    slot->room = room;
    slot->slack = v;
}

// A pair's room (certified_overlap's) into both colliders' references.
inline void tref_note(const StepCol& a, const StepCol& b, float room) {
    const float v = room - 2.0f * (a.tref_allowance + b.tref_allowance);
    tref_add(a.col, b, room, v);
    tref_add(b.col, a, room, v);
}

// Whether a dirty trigger and a collider it scans could ever be a trigger pair (test_dirty_trig_candidate's tests that
// don't depend on where they are).
inline bool trig_may_pair(const StepCol& self_s, const StepCol& os, bool symmetric) {
    if (os.col == self_s.col) return false;
    if (!self_s.own_body && self_s.host == os.host) return false;
    if (!self_s.moving && !os.moving) return false;
    const bool ab_ok = may_contact_step(self_s, os);
    const bool ba_ok = os.is_trigger ? (symmetric ? ab_ok : may_contact_step(os, self_s)) : false;
    return ab_ok || ba_ok;
}

// The same for a dirty solid and a clean trigger it scans (test_dirty_solid_candidate).
inline bool solid_may_pair(const StepCol& self_s, const StepCol& os) {
    if (os.col == self_s.col) return false;
    if (!self_s.own_body && self_s.host == os.host) return false;
    if (!self_s.moving && !os.moving) return false;
    return may_contact_step(os, self_s);
}

// A collider the scan skipped for its AABB: their AABBs' gap, less the rounding (the AABBs hold the shapes, as the
// fixtures' do in certificate_value), is its room. Only colliders that could pair count.
inline void tref_note_gap(const StepCol& self_s, const StepCol& os, float gap, bool symmetric, bool solid) {
    if (gap >= kTrefGapReach) return;  // tref_finish's cap covers it
    if (!(solid ? solid_may_pair(self_s, os) : trig_may_pair(self_s, os, symmetric))) return;
    tref_note(self_s, os, gap - self_s.tref_allowance - os.tref_allowance);
}

inline float aabb_gap(const FlatAabb& p, float ax0, float ay0, float ax1, float ay1) {
    return std::max(std::max(p.min_x - ax1, ax0 - p.max_x), std::max(p.min_y - ay1, ay0 - p.max_y));
}


// A bucket's entry for a collider: its AABB, or for one counted unchanged by its motion certificate, a bound on it from
// its AABB at the epoch's start, so that its shapes' AABB is made only when a scan comes near.
inline FlatAabb bucket_aabb(StepCol& sc, int32_t si) {
    if (sc.tref_grow >= 0.0f) {
        const Collider2D::TriggerRef& r = sc.col->trigger_ref;
        const float g = sc.tref_grow;
        return FlatAabb{r.min_x - g, r.min_y - g, r.max_x + g, r.max_y + g, si, true};
    }
    ensure_step_aabb(sc);
    return FlatAabb{sc.min_x, sc.min_y, sc.max_x, sc.max_y, si, false};
}

// Whether a bucket entry that passed a scan's AABB test is near the scanning AABB with its exact AABB too.
inline bool exact_near(const FlatAabb& p, float ax0, float ay0, float ax1, float ay1) {
    if (!p.grown) return true;
    StepCol& os = g_step_cols[size_t(p.step_idx)];
    ensure_step_aabb(os);
    return !(os.max_x < ax0 || os.min_x > ax1 || os.max_y < ay0 || os.min_y > ay1);
}

inline void push_trigger_pair(std::vector<Pair>& out, const StepCol& sa, int32_t idx_a,
                              const StepCol& sb, int32_t idx_b) {
    const bool a_first = sa.id < sb.id;
    const StepCol& lo = a_first ? sa : sb;
    const StepCol& hi = a_first ? sb : sa;
    Pair p;
    p.key = (uint64_t(uint32_t(lo.id)) << 32) | uint32_t(hi.id);
    p.a = lo.id;
    p.b = hi.id;
    p.step_idx_a = a_first ? idx_a : idx_b;
    p.step_idx_b = a_first ? idx_b : idx_a;
    p.col_a = lo.col;
    p.col_b = hi.col;
    p.epoch_a = lo.epoch;
    p.epoch_b = hi.epoch;
    p.trigger = true;
    out.push_back(std::move(p));
}

inline void test_dirty_trig_candidate(const StepCol& self_s, int32_t self_idx, const b2Transform& self_xf,
                                      const StepCol& os, int32_t o_idx, bool symmetric, std::vector<Pair>& out) {
    if (o_idx == self_idx) return;
    if (os.is_trigger && os.trigger_dirty && self_s.id >= os.id) return;
    if (!self_s.own_body && self_s.host == os.host) return;
    if (!self_s.moving && !os.moving) return;
    const bool ab_ok = may_contact_step(self_s, os);
    const bool ba_ok = os.is_trigger ? (symmetric ? ab_ok : may_contact_step(os, self_s)) : false;
    if (!ab_ok && !ba_ok) return;
    float room = 0.0f;
    const bool hit = certified_overlap(self_s, self_xf, os, os.host->GetTransform(), ab_ok, ba_ok,
                                       g_tref_recording ? &room : nullptr);
    if (g_tref_recording) tref_note(self_s, os, room);
    if (hit) push_trigger_pair(out, self_s, self_idx, os, o_idx);
}

inline void test_dirty_solid_candidate(const StepCol& self_s, int32_t self_idx, const b2Transform& self_xf,
                                       const StepCol& os, int32_t o_idx, std::vector<Pair>& out) {
    if (!self_s.own_body && self_s.host == os.host) return;
    if (!self_s.moving && !os.moving) return;
    if (!may_contact_step(os, self_s)) return;
    float room = 0.0f;
    const bool hit = certified_overlap(os, os.host->GetTransform(), self_s, self_xf, true, false,
                                       g_tref_recording ? &room : nullptr);
    if (g_tref_recording) tref_note(self_s, os, room);
    if (hit) push_trigger_pair(out, self_s, self_idx, os, o_idx);
}

struct TriggerQuery final : b2QueryCallback {
    const StepCol* self_s = nullptr;
    int32_t self_idx = -1;
    b2Fixture* fixture = nullptr;
    int32 child = 0;
    b2Transform self_xf;
    bool layer_matrix_symmetric = true;
    bool incremental = false;
    std::vector<Pair>* out = nullptr;
    bool ReportFixture(b2Fixture* g) override {
        Collider2D* o = detail::collider_of(g);
        if (!o || o == self_s->col || o->step_idx < 0) return true;
        const StepCol& os = g_step_cols[o->step_idx];
        // Visit each unordered trigger-trigger pair once among querying triggers (smaller id queries larger id).
        // In incremental mode, clean triggers do not query, so dirty triggers must still visit clean triggers
        // regardless of id order.
        if (os.is_trigger && (!incremental || os.trigger_dirty) && self_s->id >= os.id) return true;
        // Colliders on one Rigidbody2D never meet; two static colliders never do either.
        if (!self_s->own_body && self_s->host == os.host) return true;
        if (!self_s->moving && !os.moving) return true;
        const bool ab_ok = may_contact_step(*self_s, os);
        const bool ba_ok = os.is_trigger ? (layer_matrix_symmetric ? ab_ok : may_contact_step(os, *self_s)) : false;
        if (!ab_ok && !ba_ok) return true;
        if (incremental) {
            StepCol& os_mut = g_step_cols[size_t(o->step_idx)];
            ensure_step_aabb(os_mut);
            if (os_mut.max_x < self_s->min_x || os_mut.min_x > self_s->max_x ||
                os_mut.max_y < self_s->min_y || os_mut.min_y > self_s->max_y)
                return true;
        }
        const b2Shape* self_shape = fixture->GetShape();
        const b2Shape* oshape = g->GetShape();
        const b2Transform& oxf = g->GetBody()->GetTransform();
        const int32 ochildren = oshape->GetChildCount();
        for (int32 gc = 0; gc < ochildren; gc++) {
            // Match querying from both directions: if (A,B) misses on a grazing pair or asymmetric matrix row,
            // test (B,A) when both colliders are triggers and B's direction allows contact.
            const bool hit = incremental
                                 ? shapes_overlap_fast(self_shape, child, self_xf, oshape, gc, oxf, ab_ok, ba_ok)
                                 : ((ab_ok && b2TestOverlap(self_shape, child, oshape, gc, self_xf, oxf)) ||
                                    (ba_ok && b2TestOverlap(oshape, gc, self_shape, child, oxf, self_xf)));
            if (hit) {
                push_trigger_pair(*out, *self_s, self_idx, os, o->step_idx);
                break;
            }
        }
        return true;
    }
};

// Incremental reverse query fallback: a dirty solid collider queries only clean triggers (dirty triggers already cover
// dirtyTrigger-vs-dirtySolid in TriggerQuery). Tests contact and overlap in exact (trigger, solid) order.
struct DirtySolidTriggerQuery final : b2QueryCallback {
    const StepCol* self_s = nullptr;
    int32_t self_idx = -1;
    b2Fixture* fixture = nullptr;
    int32 child = 0;
    b2Transform self_xf;
    std::vector<Pair>* out = nullptr;
    bool ReportFixture(b2Fixture* g) override {
        Collider2D* o = detail::collider_of(g);
        if (!o || o == self_s->col || o->step_idx < 0) return true;
        const StepCol& os = g_step_cols[o->step_idx];
        if (!os.is_trigger || os.trigger_dirty) return true;
        if (!self_s->own_body && self_s->host == os.host) return true;
        if (!self_s->moving && !os.moving) return true;
        if (!may_contact_step(os, *self_s)) return true;
        StepCol& os_mut = g_step_cols[size_t(o->step_idx)];
        ensure_step_aabb(os_mut);
        if (os_mut.max_x < self_s->min_x || os_mut.min_x > self_s->max_x ||
            os_mut.max_y < self_s->min_y || os_mut.min_y > self_s->max_y)
            return true;
        const b2Shape* self_shape = fixture->GetShape();
        const b2Shape* oshape = g->GetShape();
        const b2Transform& oxf = g->GetBody()->GetTransform();
        const int32 ochildren = oshape->GetChildCount();
        for (int32 gc = 0; gc < ochildren; gc++) {
            if (shapes_overlap_fast(oshape, gc, oxf, self_shape, child, self_xf, true, false)) {
                push_trigger_pair(*out, *self_s, self_idx, os, o->step_idx);
                break;
            }
        }
        return true;
    }
};

// Overlapping trigger pairs across frames and sub-steps.
// Clean-clean trigger pairs are carried forward without broadphase queries or object-table locks; dirty colliders
// check per-layer presence masks first and scan compact layer-bucketed tight AABBs (falling back to Box2D's dynamic
// tree when the compatible candidate count exceeds kLinearScanThreshold).
void find_trigger_pairs(std::vector<Pair>& out) {
    static profile::Counter* p_trig = nullptr;
    profile::Scope timed(physics_counter(p_trig, "physics2d: trigger_pairs"));
    const bool symmetric = g_layer_matrix_symmetric;
    const bool incremental = substep_cache_enabled() && !g_trigger_cache_dirty;
    g_trigger_cache_dirty = false;
    prune_certificates();
    g_trigger_used_tree_query = false;

    if (!incremental) {
        g_trigger_used_tree_query = true;
        for (size_t si = 0; si < g_step_cols.size(); si++) {
            const StepCol& sc = g_step_cols[si];
            if (!sc.is_trigger) continue;
            Collider2D* c = sc.col;
            const b2Transform& xf = sc.host->GetTransform();
            for (b2Fixture* f : c->fixtures) {
                const int32 nchild = f->GetShape()->GetChildCount();
                for (int32 child = 0; child < nchild; child++) {
                    TriggerQuery q;
                    q.self_s = &sc;
                    q.self_idx = int32_t(si);
                    q.fixture = f;
                    q.child = child;
                    q.self_xf = xf;
                    q.layer_matrix_symmetric = symmetric;
                    q.incremental = false;
                    q.out = &out;
                    g_world->QueryAABB(&q, f->GetAABB(child));
                }
            }
        }
        return;
    }

    const bool ptrs_safe = (g_pairs_retire_gen == g_collider_retire_gen);
    for (const Pair& prev : g_pairs) {
        if (!prev.trigger) continue;
        Collider2D* ca = ptrs_safe ? prev.col_a : live_collider(prev.a);
        Collider2D* cb = ptrs_safe ? prev.col_b : live_collider(prev.b);
        if (!ca || !cb || ca->step_idx < 0 || cb->step_idx < 0) continue;
        const StepCol& sa = g_step_cols[size_t(ca->step_idx)];
        const StepCol& sb = g_step_cols[size_t(cb->step_idx)];
        if (sa.trigger_dirty || sb.trigger_dirty) continue;
        if (sa.epoch != prev.epoch_a || sb.epoch != prev.epoch_b) continue;
        Pair p;
        p.key = prev.key;
        p.a = prev.a;
        p.b = prev.b;
        p.col_a = ca;
        p.col_b = cb;
        p.step_idx_a = ca->step_idx;
        p.step_idx_b = cb->step_idx;
        p.epoch_a = sa.epoch;
        p.epoch_b = sb.epoch;
        p.trigger = true;
        out.push_back(std::move(p));
    }

    if (g_step_dirty_count == 0) return;

    // Collect dirty colliders that have at least one potentially compatible candidate in the world, along with the
    // union of normal layers we actually need to bucket for linear AABB scans.
    g_dirty_trig_todo.clear();
    g_dirty_solid_todo.clear();
    uint32_t needed_all_layers = 0;
    uint32_t needed_ct_layers = 0;
    bool need_override_all = false;
    bool need_override_ct = false;

    for (int32_t si : g_step_dirty_indices) {
        const StepCol& sc = g_step_cols[size_t(si)];
        if (sc.is_trigger) {
            const uint32_t target_layers = sc.moving ? g_step_normal_layers : g_step_normal_moving_layers;
            const uint32_t base_mask =
                sc.has_override ? (g_layer_trig_mask[sc.layer] | sc.include_layers) : g_layer_trig_mask[sc.layer];
            const uint32_t compat = base_mask & target_layers;
            if (compat == 0 && g_override_all_count == 0) continue;
            if (g_override_all_count == 0 && !sc.has_override && compat == (1u << sc.layer) &&
                g_layer_all_count[sc.layer] <= 1)
                continue;
            g_dirty_trig_todo.push_back(si);
            needed_all_layers |= compat;
            if (g_override_all_count > 0) need_override_all = true;
        } else {
            if (g_step_clean_trigger_count == 0) continue;
            if (!sc.moving && g_step_clean_moving_trigger_count == 0) continue;
            const uint32_t target_layers = sc.moving ? g_step_clean_trig_layers : g_step_clean_mov_trig_layers;
            const uint32_t target_ovr = sc.moving ? g_override_ct_count : g_override_ct_moving_count;
            const uint32_t base_mask =
                sc.has_override ? (g_layer_rev_mask[sc.layer] | sc.include_layers) : g_layer_rev_mask[sc.layer];
            const uint32_t compat = base_mask & target_layers;
            if (compat == 0 && target_ovr == 0) continue;
            g_dirty_solid_todo.push_back(si);
            needed_ct_layers |= compat;
            if (target_ovr > 0) need_override_ct = true;
        }
    }

    if (g_dirty_trig_todo.empty() && g_dirty_solid_todo.empty()) return;

    // Ensure tight AABBs are populated for active querying colliders before building buckets / scanning.
    for (int32_t si : g_dirty_trig_todo) ensure_step_aabb(g_step_cols[size_t(si)]);
    for (int32_t si : g_dirty_solid_todo) ensure_step_aabb(g_step_cols[size_t(si)]);

    // Build compact flat tight-AABB buckets ONLY for the layers needed this step.
    uint32_t all_cursor[32] = {};
    uint32_t ct_cursor[32] = {};
    if (needed_all_layers) {
        uint32_t off = 0;
        for (uint32_t m = needed_all_layers; m; m &= m - 1) {
            const uint32_t lay = ctz32(m);
            g_layer_all_start[lay] = off;
            all_cursor[lay] = off;
            off += g_layer_all_count[lay];
        }
        g_layer_all_buf.resize(off);
    }
    if (needed_ct_layers) {
        uint32_t off = 0;
        for (uint32_t m = needed_ct_layers; m; m &= m - 1) {
            const uint32_t lay = ctz32(m);
            g_layer_ct_start[lay] = off;
            ct_cursor[lay] = off;
            off += g_layer_ct_count[lay];
        }
        g_layer_ct_buf.resize(off);
    }
    if (need_override_all) {
        g_override_all_buf.clear();
        g_override_all_buf.reserve(g_override_all_count);
    }
    if (need_override_ct) {
        g_override_ct_buf.clear();
        g_override_ct_buf.reserve(g_override_ct_count);
    }
    const uint32_t any_needed = needed_all_layers | needed_ct_layers;
    if (any_needed || need_override_all || need_override_ct) {
        for (size_t si = 0; si < g_step_cols.size(); si++) {
            StepCol& sc = g_step_cols[si];
            if (sc.has_override) {
                const bool put_all = need_override_all;
                const bool put_ct = need_override_ct && !sc.trigger_dirty && sc.is_trigger;
                if (!put_all && !put_ct) continue;
                const FlatAabb fa = bucket_aabb(sc, int32_t(si));
                if (put_all) g_override_all_buf.push_back(fa);
                if (put_ct) g_override_ct_buf.push_back(fa);
            } else {
                const uint32_t lbit = 1u << sc.layer;
                if ((any_needed & lbit) == 0) continue;
                const bool put_all = (needed_all_layers & lbit) != 0;
                const bool put_ct = (needed_ct_layers & lbit) != 0 && !sc.trigger_dirty && sc.is_trigger;
                if (!put_all && !put_ct) continue;
                const FlatAabb fa = bucket_aabb(sc, int32_t(si));
                if (put_all) g_layer_all_buf[all_cursor[sc.layer]++] = fa;
                if (put_ct) g_layer_ct_buf[ct_cursor[sc.layer]++] = fa;
            }
        }
    }

    // 1. Dirty triggers vs compatible colliders.
    for (int32_t si : g_dirty_trig_todo) {
        const StepCol& sc = g_step_cols[size_t(si)];
        const uint32_t target_layers = sc.moving ? g_step_normal_layers : g_step_normal_moving_layers;
        const uint32_t base_mask =
            sc.has_override ? (g_layer_trig_mask[sc.layer] | sc.include_layers) : g_layer_trig_mask[sc.layer];
        const uint32_t compat = base_mask & target_layers;
        uint32_t cand_count = g_override_all_count;
        for (uint32_t m = compat; m; m &= m - 1) cand_count += g_layer_all_count[ctz32(m)];
        const b2Transform& xf = sc.host->GetTransform();
        if (cand_count <= kLinearScanThreshold) {
            const float ax0 = sc.min_x, ay0 = sc.min_y, ax1 = sc.max_x, ay1 = sc.max_y;
            for (uint32_t m = compat; m; m &= m - 1) {
                const uint32_t lay = ctz32(m);
                const FlatAabb* p = g_layer_all_buf.data() + g_layer_all_start[lay];
                const FlatAabb* end = p + g_layer_all_count[lay];
                for (; p != end; ++p) {
                    if (p->max_x < ax0 || p->min_x > ax1 || p->max_y < ay0 || p->min_y > ay1) {
                        if (g_tref_recording) {
                            const StepCol& os = g_step_cols[size_t(p->step_idx)];
                            tref_note_gap(sc, os, aabb_gap(*p, ax0, ay0, ax1, ay1), symmetric, false);
                        }
                        continue;
                    }
                    if (!exact_near(*p, ax0, ay0, ax1, ay1)) continue;
                    test_dirty_trig_candidate(sc, si, xf, g_step_cols[size_t(p->step_idx)], p->step_idx, symmetric, out);
                }
            }
            if (need_override_all) {
                for (const FlatAabb& fa : g_override_all_buf) {
                    if (fa.max_x < ax0 || fa.min_x > ax1 || fa.max_y < ay0 || fa.min_y > ay1) {
                        if (g_tref_recording) {
                            const StepCol& os = g_step_cols[size_t(fa.step_idx)];
                            tref_note_gap(sc, os, aabb_gap(fa, ax0, ay0, ax1, ay1), symmetric, false);
                        }
                        continue;
                    }
                    if (!exact_near(fa, ax0, ay0, ax1, ay1)) continue;
                    test_dirty_trig_candidate(sc, si, xf, g_step_cols[size_t(fa.step_idx)], fa.step_idx, symmetric, out);
                }
            }
        } else {
            g_trigger_used_tree_query = true;
            g_tref_active = false;  // the tree's queries give no slacks
            Collider2D* c = sc.col;
            const b2AABB tight{{sc.min_x, sc.min_y}, {sc.max_x, sc.max_y}};
            for (b2Fixture* f : c->fixtures) {
                const int32 nchild = f->GetShape()->GetChildCount();
                for (int32 child = 0; child < nchild; child++) {
                    TriggerQuery q;
                    q.self_s = &sc;
                    q.self_idx = si;
                    q.fixture = f;
                    q.child = child;
                    q.self_xf = xf;
                    q.layer_matrix_symmetric = symmetric;
                    q.incremental = true;
                    q.out = &out;
                    g_world->QueryAABB(&q, sc.multi_fixture ? f->GetAABB(child) : tight);
                }
            }
        }
    }

    // 2. Dirty solids vs compatible clean triggers.
    for (int32_t si : g_dirty_solid_todo) {
        const StepCol& sc = g_step_cols[size_t(si)];
        const uint32_t target_layers = sc.moving ? g_step_clean_trig_layers : g_step_clean_mov_trig_layers;
        const uint32_t base_mask =
            sc.has_override ? (g_layer_rev_mask[sc.layer] | sc.include_layers) : g_layer_rev_mask[sc.layer];
        const uint32_t compat = base_mask & target_layers;
        uint32_t cand_count = g_override_ct_count;
        for (uint32_t m = compat; m; m &= m - 1) cand_count += g_layer_ct_count[ctz32(m)];
        const b2Transform& xf = sc.host->GetTransform();
        if (cand_count <= kLinearScanThreshold) {
            const float ax0 = sc.min_x, ay0 = sc.min_y, ax1 = sc.max_x, ay1 = sc.max_y;
            for (uint32_t m = compat; m; m &= m - 1) {
                const uint32_t lay = ctz32(m);
                const FlatAabb* p = g_layer_ct_buf.data() + g_layer_ct_start[lay];
                const FlatAabb* end = p + g_layer_ct_count[lay];
                for (; p != end; ++p) {
                    if (p->max_x < ax0 || p->min_x > ax1 || p->max_y < ay0 || p->min_y > ay1) {
                        if (g_tref_recording) {
                            const StepCol& os = g_step_cols[size_t(p->step_idx)];
                            tref_note_gap(sc, os, aabb_gap(*p, ax0, ay0, ax1, ay1), false, true);
                        }
                        continue;
                    }
                    if (!exact_near(*p, ax0, ay0, ax1, ay1)) continue;
                    test_dirty_solid_candidate(sc, si, xf, g_step_cols[size_t(p->step_idx)], p->step_idx, out);
                }
            }
            if (need_override_ct) {
                for (const FlatAabb& fa : g_override_ct_buf) {
                    if (fa.max_x < ax0 || fa.min_x > ax1 || fa.max_y < ay0 || fa.min_y > ay1) {
                        if (g_tref_recording) {
                            const StepCol& os = g_step_cols[size_t(fa.step_idx)];
                            tref_note_gap(sc, os, aabb_gap(fa, ax0, ay0, ax1, ay1), false, true);
                        }
                        continue;
                    }
                    if (!exact_near(fa, ax0, ay0, ax1, ay1)) continue;
                    test_dirty_solid_candidate(sc, si, xf, g_step_cols[size_t(fa.step_idx)], fa.step_idx, out);
                }
            }
        } else {
            g_trigger_used_tree_query = true;
            g_tref_active = false;  // the tree's queries give no slacks
            Collider2D* c = sc.col;
            const b2AABB tight{{sc.min_x, sc.min_y}, {sc.max_x, sc.max_y}};
            for (b2Fixture* f : c->fixtures) {
                const int32 nchild = f->GetShape()->GetChildCount();
                for (int32 child = 0; child < nchild; child++) {
                    DirtySolidTriggerQuery q;
                    q.self_s = &sc;
                    q.self_idx = si;
                    q.fixture = f;
                    q.child = child;
                    q.self_xf = xf;
                    q.out = &out;
                    g_world->QueryAABB(&q, sc.multi_fixture ? f->GetAABB(child) : tight);
                }
            }
        }
    }
}

struct CollisionContactRef {
    uint64_t key = 0;
    uint32_t seq = 0;
    b2Contact* ct = nullptr;
    Collider2D* ca = nullptr;
    Collider2D* cb = nullptr;
};
std::vector<CollisionContactRef> g_coll_refs;

// Touching, enabled contacts of Box2D, grouped per collider pair.
void find_collision_pairs(std::vector<Pair>& out) {
    static profile::Counter* p_coll = nullptr;
    profile::Scope timed(physics_counter(p_coll, "physics2d: collision_pairs"));
    g_coll_refs.clear();
    uint32_t seq = 0;
    for (b2Contact* ct = g_world->GetContactList(); ct; ct = ct->GetNext()) {
        if (!ct->IsTouching() || !ct->IsEnabled()) continue;
        Collider2D* ca = detail::collider_of(ct->GetFixtureA());
        Collider2D* cb = detail::collider_of(ct->GetFixtureB());
        if (!ca || !cb || ca == cb) continue;
        g_coll_refs.push_back({pair_key(ca->instance_id, cb->instance_id), seq++, ct, ca, cb});
    }
    if (g_coll_refs.size() > 1) {
        std::sort(g_coll_refs.begin(), g_coll_refs.end(),
                  [](const CollisionContactRef& x, const CollisionContactRef& y) {
                      return x.key != y.key ? x.key < y.key : x.seq < y.seq;
                  });
    }
    uint64_t cur_key = 0;
    bool has_cur = false;
    for (const CollisionContactRef& ref : g_coll_refs) {
        b2Contact* ct = ref.ct;
        Collider2D* ca = ref.ca;
        Collider2D* cb = ref.cb;
        if (!has_cur || ref.key != cur_key) {
            cur_key = ref.key;
            has_cur = true;
            out.emplace_back();
            Pair& p = out.back();
            p.key = ref.key;
            const bool a_first = ca->instance_id < cb->instance_id;
            p.a = a_first ? ca->instance_id : cb->instance_id;
            p.b = a_first ? cb->instance_id : ca->instance_id;
            p.col_a = a_first ? ca : cb;
            p.col_b = a_first ? cb : ca;
            p.step_idx_a = a_first ? ca->step_idx : cb->step_idx;
            p.step_idx_b = a_first ? cb->step_idx : ca->step_idx;
            p.epoch_a = a_first ? ca->epoch : cb->epoch;
            p.epoch_b = a_first ? cb->epoch : ca->epoch;
            p.trigger = false;
        }
        Pair& p = out.back();
        const bool a_first = ca->instance_id == p.a;
        if (!p.info.presolve_velocity) {
            auto pv = g_presolve.find(ct);
            if (pv != g_presolve.end()) {
                const b2Vec2 va = a_first ? pv->second.first : pv->second.second;
                const b2Vec2 vb = a_first ? pv->second.second : pv->second.first;
                p.info.velocity_a = {va.x, va.y};
                p.info.velocity_b = {vb.x, vb.y};
                p.info.presolve_velocity = true;
            }
        }
        p.info.friction = ct->GetFriction();
        p.info.bounciness = ct->GetRestitution();
        const b2Manifold* m = ct->GetManifold();
        if (m->pointCount <= 0) continue;
        b2WorldManifold wm{};
        ct->GetWorldManifold(&wm);
        // Box2D's normal points from fixture A to fixture B; ours from collider b (higher id) to collider a.
        const b2Vec2 n = ca->instance_id == p.a ? -wm.normal : wm.normal;
        for (int32 i = 0; i < m->pointCount; i++) {
            ContactPoint cp;
            cp.point = {wm.points[i].x, wm.points[i].y};
            cp.normal = {n.x, n.y};
            cp.separation = wm.separations[i];
            cp.normal_impulse = m->points[i].normalImpulse;
            cp.tangent_impulse = m->points[i].tangentImpulse;
            p.info.contacts.push_back(cp);
        }
    }
}

Collider2D* live_collider(int32_t id) {
    Object* o = find_object(id);
    return o && is_collider(o->class_id) && alive(o) ? static_cast<Collider2D*>(o) : nullptr;
}

void fill_event_from_live(Event& e, const Pair& p, Collider2D* a, Collider2D* b) {
    e.collider_a = p.a;
    e.collider_b = p.b;
    e.body_a = a ? a->attached_id : 0;
    e.body_b = b ? b->attached_id : 0;
    if (!e.presolve_velocity) {
        e.velocity_a = velocity_of(a);
        e.velocity_b = velocity_of(b);
    }
}

void fill_event_from_step(Event& e, const Pair& p, const StepCol* sa, const StepCol* sb) {
    e.collider_a = p.a;
    e.collider_b = p.b;
    e.body_a = sa ? sa->attached_id : 0;
    e.body_b = sb ? sb->attached_id : 0;
    if (!e.presolve_velocity) {
        e.velocity_a = (sa && !sa->own_body && sa->host)
                           ? Vector2{sa->host->GetLinearVelocity().x, sa->host->GetLinearVelocity().y}
                           : Vector2{0, 0};
        e.velocity_b = (sb && !sb->own_body && sb->host)
                           ? Vector2{sb->host->GetLinearVelocity().x, sb->host->GetLinearVelocity().y}
                           : Vector2{0, 0};
    }
}

bool same_contact(const Pair& before, const Pair& now) {
    return before.trigger == now.trigger && before.epoch_a == now.epoch_a && before.epoch_b == now.epoch_b;
}

// A snapshot entry's physics messages (StepCol::msg_mask), read on first use: what build_step_cols read for every
// collider, only for the colliders of the pairs make_events asks about.
uint8_t step_msg_mask(StepCol& sc) {
    if (!sc.msg_ready) {
        GameObject* go = sc.col->game_object;
        GameObject* rb_go = (sc.rb && sc.rb->game_object != go) ? sc.rb->game_object : nullptr;
        sc.msg_mask = uint8_t(player::physics_message_mask(go) | (rb_go ? player::physics_message_mask(rb_go) : 0u));
        sc.msg_ready = true;
    }
    return sc.msg_mask;
}

bool asleep(const Collider2D* c) { return !c || !c->host || !c->host->IsAwake() || c->host->GetType() == b2_staticBody; }

// `now` by key. The pairs found this step come mostly in order already (the carried ones in last step's order, then
// the new trigger pairs, then the collision pairs by key), and a Pair is large (its Event's contacts): the keys are
// sorted with their places, and the pairs moved once. Pairs with one key are identical (one pair reached through two
// of a collider's fixtures), so their order among themselves doesn't matter.
std::vector<std::pair<uint64_t, uint32_t>> g_sort_keys;
std::vector<Pair> g_pairs_sorted;
void sort_pairs(std::vector<Pair>& now) {
    if (std::is_sorted(now.begin(), now.end(), [](const Pair& x, const Pair& y) { return x.key < y.key; })) return;
    g_sort_keys.clear();
    for (size_t i = 0; i < now.size(); i++) g_sort_keys.emplace_back(now[i].key, uint32_t(i));
    std::sort(g_sort_keys.begin(), g_sort_keys.end());
    g_pairs_sorted.clear();
    for (const auto& k : g_sort_keys) g_pairs_sorted.push_back(std::move(now[k.second]));
    now.swap(g_pairs_sorted);
}

// Exits, then Enters, then Stays; triggers before collisions in each. A pair whose kind or epochs changed is an Exit
// of the old contact and an Enter of the new one. Sorts `now` by key in place so g_pairs stays sorted after swap.
void make_events(std::vector<Pair>& now) {
    static profile::Counter* p_ev = nullptr;
    profile::Scope timed(physics_counter(p_ev, "physics2d: make_events"));
    g_events.clear();
    sort_pairs(now);
    if (g_trigger_used_tree_query && now.size() > 1) {
        size_t w = 1;
        for (size_t r = 1; r < now.size(); r++) {
            if (now[r].key != now[w - 1].key) {
                if (w != r) now[w] = std::move(now[r]);
                w++;
            }
        }
        now.resize(w);
    }

    g_before_continued.assign(g_pairs.size(), 0);
    g_now_continued.assign(now.size(), 0);

    size_t bi = 0, ni = 0;
    while (bi < g_pairs.size() && ni < now.size()) {
        if (g_pairs[bi].key < now[ni].key) {
            bi++;
        } else if (now[ni].key < g_pairs[bi].key) {
            ni++;
        } else {
            if (same_contact(g_pairs[bi], now[ni])) {
                g_before_continued[bi] = 1;
                g_now_continued[ni] = 1;
            }
            bi++;
            ni++;
        }
    }

    auto step_col = [](int32_t idx) -> StepCol* {
        return (idx >= 0 && size_t(idx) < g_step_cols.size()) ? &g_step_cols[size_t(idx)] : nullptr;
    };
    const bool use_default_only = !g_sink && g_default_sink != nullptr;
    // If any Exit or Enter callback can execute managed code before Stay in this step, it could add an
    // OnTriggerStay2D handler mid-step; in that rare case keep TriggerStay events so dispatch sees the new handler.
    bool any_early_callback = false;

    for (int pass = 0; pass < 2; pass++) {  // Exit
        const bool triggers = pass == 0;
        const uint8_t exit_bit = triggers ? player::kPhysicsTriggerExit2D : player::kPhysicsCollisionExit2D;
        for (size_t i = 0; i < g_pairs.size(); i++) {
            const Pair& p = g_pairs[i];
            if (p.trigger != triggers || g_before_continued[i]) continue;
            Collider2D* a = live_collider(p.a);
            Collider2D* b = live_collider(p.b);
            if (!g_settings.callbacks_on_disable) {
                // Disabled, destroyed or re-enabled: no Exit. An enabled collider whose shape is empty (a hitbox
                // animated to zero size has no fixtures) still ends its contacts with an Exit.
                auto present = [](const Collider2D* c) { return c && c->host && c->host->IsEnabled(); };
                if (!present(a) || !present(b) || a->epoch != p.epoch_a || b->epoch != p.epoch_b)
                    continue;
            }
            if (use_default_only && !any_early_callback) {
                auto has_bit = [exit_bit](Collider2D* c) {
                    if (!c) return false;
                    if (player::physics_message_mask(c->game_object) & exit_bit) return true;
                    if (Rigidbody2D* rb = rigidbody_of(c))
                        if (rb->game_object != c->game_object && (player::physics_message_mask(rb->game_object) & exit_bit))
                            return true;
                    return false;
                };
                if (has_bit(a) || has_bit(b)) any_early_callback = true;
            }
            Event e;
            e.kind = triggers ? EventKind::TriggerExit : EventKind::CollisionExit;
            fill_event_from_live(e, p, a, b);
            g_events.push_back(std::move(e));
        }
    }
    for (int pass = 0; pass < 2; pass++) {  // Enter
        const bool triggers = pass == 0;
        const uint8_t enter_bit = triggers ? player::kPhysicsTriggerEnter2D : player::kPhysicsCollisionEnter2D;
        for (size_t i = 0; i < now.size(); i++) {
            const Pair& p = now[i];
            if (p.trigger != triggers || g_now_continued[i]) continue;
            StepCol* sa = step_col(p.step_idx_a);
            StepCol* sb = step_col(p.step_idx_b);
            if (use_default_only && !any_early_callback) {
                const uint8_t mask = (!sa || !sb) ? 0xffu : uint8_t(step_msg_mask(*sa) | step_msg_mask(*sb));
                if (mask & enter_bit) any_early_callback = true;
            }
            Event e = p.info;
            e.kind = triggers ? EventKind::TriggerEnter : EventKind::CollisionEnter;
            if (sa && sb) fill_event_from_step(e, p, sa, sb);
            else fill_event_from_live(e, p, live_collider(p.a), live_collider(p.b));
            g_events.push_back(std::move(e));
        }
    }
    const bool may_skip_trigger_stay = use_default_only && !log_all_events();
    // Once any earlier handler (Exit, Enter, or an earlier TriggerStay) can execute managed code in this step, it
    // could install an OnTriggerStay2D receiver on a later continuing pair; keep all later TriggerStays so dispatch
    // resolves them live.
    bool any_prior_callback = any_early_callback;
    for (int pass = 0; pass < 2; pass++) {  // Stay
        const bool triggers = pass == 0;
        for (size_t i = 0; i < now.size(); i++) {
            const Pair& p = now[i];
            if (p.trigger != triggers || !g_now_continued[i]) continue;
            StepCol* sa = step_col(p.step_idx_a);
            StepCol* sb = step_col(p.step_idx_b);
            if (triggers) {
                const bool has_stay =
                    !sa || !sb || (((step_msg_mask(*sa) | step_msg_mask(*sb)) & player::kPhysicsTriggerStay2D) != 0);
                if (!has_stay) {
                    if (may_skip_trigger_stay && !any_prior_callback) continue;
                } else {
                    any_prior_callback = true;
                }
            } else {
                // As Unity: no collision Stay while both bodies sleep.
                const bool a_sleep = sa ? sa->asleep : asleep(live_collider(p.a));
                const bool b_sleep = sb ? sb->asleep : asleep(live_collider(p.b));
                if (a_sleep && b_sleep) continue;
            }
            Event e = p.info;
            e.kind = triggers ? EventKind::TriggerStay : EventKind::CollisionStay;
            if (sa && sb) fill_event_from_step(e, p, sa, sb);
            else fill_event_from_live(e, p, live_collider(p.a), live_collider(p.b));
            g_events.push_back(std::move(e));
        }
    }
}

const char* kind_name(EventKind k) {
    switch (k) {
        case EventKind::TriggerEnter: return "TriggerEnter";
        case EventKind::TriggerStay: return "TriggerStay";
        case EventKind::TriggerExit: return "TriggerExit";
        case EventKind::CollisionEnter: return "CollisionEnter";
        case EventKind::CollisionStay: return "CollisionStay";
        case EventKind::CollisionExit: return "CollisionExit";
    }
    return "?";
}

std::string collider_label(int32_t id) {
    Object* o = find_object(id);
    if (!o || !is_collider(o->class_id)) return "(gone " + std::to_string(id) + ")";
    auto* c = static_cast<Collider2D*>(o);
    return std::string(class_id_name(c->class_id)) + " '" + (c->game_object ? c->game_object->name : std::string()) +
           "' layer " + std::to_string(detail::layer_of(c));
}

// Enter and Exit events go to the log: the first 64, or all with RADICAL_PHYSICS2D_LOG=1 (Stay too).
void log_events() {
    const bool all = log_all_events();
    static LogOnceLimit logged;
    for (const Event& e : g_events) {
        const bool stay = e.kind == EventKind::TriggerStay || e.kind == EventKind::CollisionStay;
        if (stay && !all) continue;
        if (!all) {
            const uint32_t n = log_once_take(logged, 64);
            if (n >= 64) return;
            if (n == 63) RLOG("physics2d", "(further events not logged; RADICAL_PHYSICS2D_LOG=1 logs all)");
        }
        RLOG("physics2d", "%s: %s / %s%s", kind_name(e.kind), collider_label(e.collider_a).c_str(),
             collider_label(e.collider_b).c_str(),
             e.contacts.empty() ? "" : (", normal (" + std::to_string(e.contacts[0].normal.x) + ", " +
                                        std::to_string(e.contacts[0].normal.y) + ")").c_str());
    }
}

// A line about the world every 1000 steps.
void log_summary() {
    static uint64_t steps = 0;
    if (++steps % 1000 != 1) return;
    size_t bodies = 0, awake = 0, colliders = 0, fixtures = 0, touching = 0, triggers = 0;
    for (Rigidbody2D* rb : g_bodies)
        if (rb->body) {
            bodies++;
            if (rb->body->IsAwake()) awake++;
        }
    for (Collider2D* c : g_colliders)
        if (c->host) {
            colliders++;
            fixtures += c->fixtures.size();
        }
    for (const Pair& p : g_pairs) (p.trigger ? triggers : touching)++;
    RLOG("physics2d", "step %llu: %zu bodies (%zu awake), %zu colliders (%zu fixtures), %zu touching pairs, "
         "%zu trigger pairs", static_cast<unsigned long long>(steps), bodies, awake, colliders, fixtures, touching,
         triggers);
}

// Debug-only per-step hash of active pairs and observable event stream (RADICAL_PHYSICS2D_EVENT_HASH=1|2, off by default).
int event_hash_mode() {
    static const int mode = [] {
        const char* v = std::getenv("RADICAL_PHYSICS2D_EVENT_HASH");
        if (!v || !*v || *v == '0') return 0;
        return *v == '2' ? 2 : 1;
    }();
    return mode;
}

uint64_t g_hash_steps = 0;
uint64_t g_cum_pairs_hash = 14695981039346656037ULL;
uint64_t g_cum_events_hash = 14695981039346656037ULL;
uint64_t g_total_hashed_events = 0;
uint64_t g_step_delivered_hash = 14695981039346656037ULL;
uint32_t g_step_delivered_count = 0;
uint64_t g_cum_delivered_hash = 14695981039346656037ULL;
uint64_t g_total_delivered_callbacks = 0;

inline uint64_t fnv1a_u32(uint64_t h, uint32_t v) {
    for (int i = 0; i < 4; i++) {
        h ^= (v >> (i * 8)) & 0xffu;
        h *= 1099511628211ULL;
    }
    return h;
}

inline uint64_t fnv1a_u64(uint64_t h, uint64_t v) {
    h = fnv1a_u32(h, uint32_t(v & 0xffffffffu));
    return fnv1a_u32(h, uint32_t(v >> 32));
}

bool trigger_stay_has_receiver(const Event& e) {
    if (g_sink) return true;
    auto side_has = [](int32_t col_id, int32_t body_id) {
        if (Collider2D* c = live_collider(col_id)) {
            if (player::has_physics_message(c->game_object, "OnTriggerStay2D")) return true;
        }
        if (body_id) {
            if (Object* o = find_object(body_id); o && o->class_id == ClassID::Rigidbody2D) {
                if (player::has_physics_message(static_cast<Rigidbody2D*>(o)->game_object, "OnTriggerStay2D"))
                    return true;
            }
        }
        return false;
    };
    return side_has(e.collider_a, e.body_a) || side_has(e.collider_b, e.body_b);
}

void record_event_hash(int mode) {
    g_hash_steps++;
    uint64_t ph = 14695981039346656037ULL;
    for (const Pair& p : g_pairs) {
        ph = fnv1a_u32(ph, uint32_t(p.a));
        ph = fnv1a_u32(ph, uint32_t(p.b));
        ph = fnv1a_u32(ph, uint32_t(p.trigger ? 1u : 0u));
        ph = fnv1a_u32(ph, p.epoch_a);
        ph = fnv1a_u32(ph, p.epoch_b);
    }
    uint64_t eh = 14695981039346656037ULL;
    uint32_t cnt = 0;
    for (const Event& e : g_events) {
        if (e.kind == EventKind::TriggerStay && !trigger_stay_has_receiver(e)) continue;
        eh = fnv1a_u32(eh, uint32_t(e.kind));
        eh = fnv1a_u32(eh, uint32_t(e.collider_a));
        eh = fnv1a_u32(eh, uint32_t(e.collider_b));
        cnt++;
    }
    g_cum_pairs_hash = fnv1a_u64(g_cum_pairs_hash, ph);
    g_cum_events_hash = fnv1a_u64(g_cum_events_hash, eh);
    g_total_hashed_events += cnt;
    if (mode >= 2 || cnt > 0) {
        RLOG("physics2d-hash", "step=%llu pairs=%016llx events=%016llx n=%u",
             static_cast<unsigned long long>(g_hash_steps),
             static_cast<unsigned long long>(ph),
             static_cast<unsigned long long>(eh), cnt);
    }
}

void finish_delivered_hash(int mode) {
    g_cum_delivered_hash = fnv1a_u64(g_cum_delivered_hash, g_step_delivered_hash);
    g_total_delivered_callbacks += g_step_delivered_count;
    if (mode >= 2 || g_step_delivered_count > 0) {
        RLOG("physics2d-delivered", "step=%llu hash=%016llx n=%u",
             static_cast<unsigned long long>(g_hash_steps),
             static_cast<unsigned long long>(g_step_delivered_hash),
             g_step_delivered_count);
    }
}

void dispatch() {
    static profile::Counter* p_disp = nullptr;
    profile::Scope timed(physics_counter(p_disp, "physics2d: dispatch"));
    const int hash_mode = event_hash_mode();
    if (hash_mode) {
        record_event_hash(hash_mode);
        g_step_delivered_hash = 14695981039346656037ULL;
        g_step_delivered_count = 0;
    }
    log_events();
    log_summary();
    EventSink sink = g_sink ? g_sink : g_default_sink;
    if (sink && !g_events.empty()) {
        g_dispatch_events = g_events;  // a handler may query, or try to step (refused)
        for (const Event& e : g_dispatch_events) {
            // An earlier handler may have destroyed or disabled a collider of this pair: never deliver a gone side.
            Collider2D* a = live_collider(e.collider_a);
            Collider2D* b = live_collider(e.collider_b);
            if (!a || !b) continue;
            const bool exit = e.kind == EventKind::TriggerExit || e.kind == EventKind::CollisionExit;
            if (!exit && (!detail::in_world(a) || !detail::in_world(b))) continue;
            sink(e);
        }
    }
    if (hash_mode) finish_delivered_hash(hash_mode);
    dispatch_joint_breaks();
}

struct SavedBody {
    Rigidbody2D* rb;
    b2Vec2 pos, vel;
    float angle, ang_vel, gravity_scale, linear_damping, angular_damping;
    bool restore_vel, restore_ang, held;
};
std::vector<SavedBody> g_saved_bodies;

void step(float dt, uint32_t layers) {
    b2World* w = g_world;
    // Before the step: MovePosition/MoveRotation as velocities (without gravity and damping for that step), frozen
    // axes, bodies outside the simulated layers held still.
    g_saved_bodies.clear();
    {
        static profile::Counter* p_prep = nullptr;
        profile::Scope timed(physics_counter(p_prep, "physics2d: step prep/post"));
        refresh_live();
        for (Rigidbody2D* rb : g_live_bodies) {
            b2Body* b = rb->body;
            // Asked before a step this body wasn't in the world for: that step dropped it (a body out of the world
            // keeps its flags here until it comes back).
            if (rb->move_position_prep != g_prep_serial) rb->move_position = false;
            if (rb->move_rotation_prep != g_prep_serial) rb->move_rotation = false;
            if (!b || !b->IsEnabled() || b->GetType() == b2_staticBody) {
                rb->move_position = rb->move_rotation = false;
                continue;
            }
            SavedBody s{rb, b->GetPosition(), b->GetLinearVelocity(), b->GetAngle(), b->GetAngularVelocity(),
                        b->GetGravityScale(), b->GetLinearDamping(), b->GetAngularDamping(), false, false, false};
            rb->interp_from = {s.pos.x, s.pos.y, s.angle};
            if (layers != 0xffffffffu && !((layers >> (rb->game_object ? rb->game_object->layer & 31 : 0)) & 1u)) {
                // Not simulated this step (Physics2D.simulationLayers): it doesn't move. Moves wait for a step that runs it,
                // so carry their requests over to the next step's serial.
                if (rb->move_position) rb->move_position_prep = g_prep_serial + 1;
                if (rb->move_rotation) rb->move_rotation_prep = g_prep_serial + 1;
                s.held = true;
                b->SetLinearVelocity({0, 0});
                b->SetAngularVelocity(0);
                g_saved_bodies.push_back(s);
                continue;
            }
            if (rb->move_position && dt > 0) {
                b->SetLinearVelocity({(rb->move_target.x - s.pos.x) / dt, (rb->move_target.y - s.pos.y) / dt});
                b->SetGravityScale(0);
                b->SetLinearDamping(0);
                s.restore_vel = true;
            }
            if (rb->move_rotation && dt > 0) {
                b->SetAngularVelocity(wrap_angle(rb->move_angle - s.angle) / dt);
                b->SetAngularDamping(0);
                s.restore_ang = true;
            }
            rb->move_position = rb->move_rotation = false;
            if (rb->constraints & 3) {
                b2Vec2 v = b->GetLinearVelocity();
                if (rb->constraints & 1) v.x = 0;
                if (rb->constraints & 2) v.y = 0;
                b->SetLinearVelocity(v);
            }
            if (rb->constraints & 4) b->SetAngularVelocity(0);
            g_saved_bodies.push_back(s);
        }
        g_prep_serial++;
    }
    {
        static profile::Counter* p_b2 = nullptr;
        profile::Scope timed(physics_counter(p_b2, "physics2d: b2World::Step"));
        w->Step(dt, g_settings.velocity_iterations, g_settings.position_iterations);
    }
    find_joint_breaks(dt);
    {
        static profile::Counter* p_prep = nullptr;
        profile::Scope timed(physics_counter(p_prep, "physics2d: step prep/post"));
        for (const SavedBody& s : g_saved_bodies) {
            b2Body* b = s.rb->body;
            if (!b) continue;
            if (s.held) {
                b->SetTransform(s.pos, s.angle);
                b->SetLinearVelocity(s.vel);
                b->SetAngularVelocity(s.ang_vel);
                continue;
            }
            if (s.rb->constraints & 3) {
                b2Vec2 p = b->GetPosition(), v = b->GetLinearVelocity();
                if (s.rb->constraints & 1) p.x = s.pos.x, v.x = 0;
                if (s.rb->constraints & 2) p.y = s.pos.y, v.y = 0;
                b->SetTransform(p, b->GetAngle());
                b->SetLinearVelocity(v);
            }
            if (s.restore_vel) {
                b->SetLinearVelocity(s.vel);
                b->SetGravityScale(s.gravity_scale);
                b->SetLinearDamping(s.linear_damping);
            }
            if (s.restore_ang) {
                b->SetAngularVelocity(s.ang_vel);
                b->SetAngularDamping(s.angular_damping);
            }
        }
    }
    // Moved bodies write their poses back to their Transforms, parents before children: a child body keeps its own
    // pose when its parent's body moved it.
    {
        static profile::Counter* p_write = nullptr;
        profile::Scope timed(physics_counter(p_write, "physics2d: write_pose"));
        // A body out of the world had interp_valid cleared when its b2Body went (destroy_body).
        refresh_live();
        const uint64_t parent_gen = transform_reparent_generation();
        if (!g_write_order_valid || g_write_order_live_gen != g_live_gen || g_write_order_parent_gen != parent_gen) {
            g_write_order.clear();
            for (Rigidbody2D* rb : g_live_bodies) g_write_order.push_back({depth_of(transform_of(rb)), rb});
            std::stable_sort(g_write_order.begin(), g_write_order.end(),
                             [](const auto& x, const auto& y) { return x.first < y.first; });
            g_write_order_valid = true;
            g_write_order_live_gen = g_live_gen;
            g_write_order_parent_gen = parent_gen;
        }
        auto skipped = [](const Rigidbody2D* rb) {
            const b2Body* b = rb->body;
            return !b || b->GetType() == b2_staticBody || !b->IsEnabled();
        };
        for (Rigidbody2D* rb : g_live_bodies)
            if (skipped(rb)) rb->interp_valid = false;
        for (const auto& [depth, rb] : g_write_order) {
            if (skipped(rb)) continue;
            b2Body* b = rb->body;
            write_pose(rb, b->GetPosition(), b->GetAngle());
            rb->interp_to = {b->GetPosition().x, b->GetPosition().y, b->GetAngle()};
            rb->interp_valid = rb->interpolation != 0;
        }
    }
    build_step_cols();
    g_pairs_next.clear();
    find_trigger_pairs(g_pairs_next);
    if (g_tref_recording && g_tref_active) {
        // tref_finish: every referenced collider's slack is capped at what the gap to a collider farther than
        // kTrefGapReach gives (those weren't noted), and its AABB at the epoch's start is kept for the buckets' bounds
        // (bucket_aabb).
        for (StepCol& sc : g_step_cols) {
            Collider2D::TriggerRef& r = sc.col->trigger_ref;
            if (r.epoch != g_tref_epoch) continue;
            r.slack = std::min(r.slack, kTrefGapReach - 3.0f * (sc.tref_allowance + g_tref_allowance_max));
            ensure_step_aabb(sc);
            r.min_x = sc.min_x;
            r.min_y = sc.min_y;
            r.max_x = sc.max_x;
            r.max_y = sc.max_y;
            r.aabb_set = true;
        }
    }
    find_collision_pairs(g_pairs_next);
    make_events(g_pairs_next);
    g_pairs.swap(g_pairs_next);
    g_pairs_retire_gen = g_collider_retire_gen;
}

}  // namespace

// --- Public API -------------------------------------------------------------------------------------------------

bool simulate(float dt, uint32_t layers) {
    if (g_stepping) {
        RWARN("physics2d", "Physics2D.Simulate called while the world is stepping; ignored");
        return false;
    }
    if (!g_world && g_bodies.empty() && g_colliders.empty()) return false;
    if (!(dt > 0)) return false;
    ensure_world();
    g_stepping = true;
    sync(true);
    step(dt, layers);
    dispatch();
    g_stepping = false;
    return true;
}

namespace {
double g_step_time = 0;  // Time.fixedTime of the last FixedUpdate step
float g_step_dt = 0;

// Interpolated bodies between their last two step poses, at `time` (Unity's Rigidbody2D.interpolation).
void interpolate(double time) {
    if (!(g_step_dt > 0)) return;
    static profile::Counter* p_interp = nullptr;
    profile::Scope timed(physics_counter(p_interp, "physics2d: interpolate"));
    const float t = float(std::clamp((time - g_step_time) / g_step_dt, 0.0, 1.0));
    refresh_live();
    for (Rigidbody2D* rb : g_live_bodies) {
        if (!rb->interp_valid || !rb->body || !rb->body->IsEnabled()) continue;
        const Pose& a = rb->interp_from;
        const Pose& b = rb->interp_to;
        write_pose(rb, {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t}, a.angle + wrap_angle(b.angle - a.angle) * t);
    }
}
}  // namespace

void fixed_update(float dt, double fixed_time) {
    if (settings().simulation_mode != 0) return;
    static profile::Counter* p_fixed = nullptr;
    profile::Scope timed(physics_counter(p_fixed, "physics2d: fixed_update"));
    if (simulate(dt, g_settings.simulation_layers)) {
        g_step_time = fixed_time;
        g_step_dt = dt;
    }
}

void frame_update(float dt, double time) {
    if (settings().simulation_mode == 1) simulate(dt, g_settings.simulation_layers);
    else if (settings().simulation_mode == 0 && g_world) interpolate(time);
}

void sync_transforms() { sync(true); }

void prepare_query() {
    sync(settings().auto_sync_transforms);
    detail::sync_fixture_layers();
}

void mark_dirty() { g_dirty_all = true; }

void mark_dirty(GameObject* root) {
    if (root && !root->persistent_asset) g_dirty_roots.insert(root->instance_id);
}

void behaviour_enabled_changed(Behaviour* b) {
    if (!b || !is_collider(b->class_id)) return;
    auto* c = static_cast<Collider2D*>(b);
    c->epoch++;  // disabled and enabled again between two steps: still an Exit and a new Enter
    g_pending.insert(c);
}

bool has_world() { return g_world != nullptr; }

void settings_changed() {
    if (g_world) g_world->SetGravity({g_settings.gravity.x, g_settings.gravity.y});
}

void layer_matrix_changed() {
    g_layer_matrix_cached = false;
    g_trigger_cache_dirty = true;
    for (Collider2D* c : g_colliders)
        for (b2Fixture* f : c->fixtures) f->Refilter();
}

void set_ignore_collision(Collider2D* a, Collider2D* b, bool ignore) {
    if (!a || !b) return;
    const uint64_t k = pair_key(a->instance_id, b->instance_id);
    const bool changed = ignore ? g_ignored.insert(k).second : (g_ignored.erase(k) != 0);
    if (changed) {
        a->trigger_cache.valid = false;
        b->trigger_cache.valid = false;
    }
    for (b2Fixture* f : a->fixtures) f->Refilter();
}

bool ignore_collision(const Collider2D* a, const Collider2D* b) {
    return a && b && g_ignored.count(pair_key(a->instance_id, b->instance_id)) != 0;
}

Pose body_pose(Rigidbody2D* rb) {
    if (rb && rb->body) {
        const b2Vec2 p = rb->body->GetPosition();
        return {p.x, p.y, rb->body->GetAngle()};
    }
    Transform* t = transform_of(rb);
    return t ? transform_pose(t) : Pose{};
}

void set_body_position(Rigidbody2D* rb, Vector2 p) {
    if (!rb || !std::isfinite(p.x) || !std::isfinite(p.y)) return;
    prepare_query();
    if (!rb->body) {
        if (Transform* t = transform_of(rb)) t->set_position({p.x, p.y, t->position().z});
        return;
    }
    rb->body->SetTransform({p.x, p.y}, rb->body->GetAngle());
    if (rb->body->GetType() != b2_staticBody) rb->body->SetAwake(true);
}

void set_body_angle(Rigidbody2D* rb, float radians) {
    if (!rb || !std::isfinite(radians)) return;
    prepare_query();
    if (!rb->body) {
        if (Transform* t = transform_of(rb)) {
            const float d = wrap_angle(radians - transform_pose(t).angle);
            const detmath::SinCos h = detmath::sincos(d * 0.5f);
            t->set_rotation(Quaternion{0, 0, h.s, h.c} * t->rotation());
        }
        return;
    }
    rb->body->SetTransform(rb->body->GetPosition(), radians);
    if (rb->body->GetType() != b2_staticBody) rb->body->SetAwake(true);
}

Vector2 body_velocity(Rigidbody2D* rb) {
    if (!rb) return {0, 0};
    if (!rb->body) return rb->velocity;
    const b2Vec2 v = rb->body->GetLinearVelocity();
    return {v.x, v.y};
}

void set_body_velocity(Rigidbody2D* rb, Vector2 v) {
    if (!rb || !std::isfinite(v.x) || !std::isfinite(v.y)) return;
    rb->velocity = v;
    if (rb->body && rb->body->GetType() != b2_staticBody) rb->body->SetLinearVelocity({v.x, v.y});
}

float body_angular_velocity(Rigidbody2D* rb) {
    if (!rb) return 0;
    return rb->body ? rb->body->GetAngularVelocity() / kDeg : rb->angular_velocity;
}

void set_body_angular_velocity(Rigidbody2D* rb, float deg) {
    if (!rb || !std::isfinite(deg)) return;
    rb->angular_velocity = deg;
    if (rb->body && rb->body->GetType() != b2_staticBody) rb->body->SetAngularVelocity(deg * kDeg);
}

void note_move(Rigidbody2D* rb, bool position, bool rotation) {
    if (!rb) return;
    if (position) rb->move_position_prep = g_prep_serial;
    if (rotation) rb->move_rotation_prep = g_prep_serial;
}

void body_changed(Rigidbody2D* rb, bool material) {
    if (!rb) return;
    if (rb->body) {
        const b2BodyType before = rb->body->GetType();
        apply_body_settings(rb);
        if (before != rb->body->GetType()) {  // how its colliders meet others changed
            refresh_live();
            for (Collider2D* c : g_live_colliders)
                if (c->host == rb->body)
                    for (b2Fixture* f : c->fixtures) f->Refilter();
        }
    }
    if (material)  // the body's material reaches its colliders through a rebuild
        for (Collider2D* c : g_colliders)
            if (c->attached_id == rb->instance_id) c->changed();
}

void collider_changed(Collider2D* c, bool now) {
    if (!c) return;
    c->changed();
    if (now && c->host && g_world) rebuild_shape(c);
    else if (!now) g_shape_pending.push_back(c->instance_id);
}

void apply_pending_shapes() {
    if (g_shape_pending.empty() || !g_world) return;
    std::vector<int32_t> ids;
    ids.swap(g_shape_pending);
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    for (int32_t id : ids)
        if (Collider2D* c = live_collider(id); c && c->host && c->built_version != c->shape_version) rebuild_shape(c);
}

const std::vector<Event>& last_events() { return g_events; }
void set_event_sink(EventSink sink) { g_sink = sink; }
void set_joint_break_sink(JointBreakSink sink) { g_break_sink = sink; }
void set_default_joint_break_sink(JointBreakSink sink) { g_default_break_sink = sink; }

// Unity's auto configuration (tests/conformance's joint-autoconfig probe): the connected anchor at the anchor's world
// point (in the connected body's Transform's space, or the world's), then the distance between the two anchors' world
// points, at least 0.005; now, from the Transforms as they are.
void configure_joint(Joint2D* j, bool anchor, bool distance) {
    if (!j) return;
    Transform* ta = transform_of(j);
    if (!ta) return;
    Rigidbody2D* other = connected_body(j);
    Transform* tb = other ? transform_of(other) : nullptr;
    const Vector2 world_a = world_affine(ta).apply(j->anchor);
    if (anchor && j->auto_configure_connected_anchor)
        j->connected_anchor = tb ? inverse_apply(world_affine(tb), world_a) : world_a;
    if (distance && j->auto_configure_distance) {
        const Vector2 world_b = tb ? world_affine(tb).apply(j->connected_anchor) : j->connected_anchor;
        const Vector2 d = sub(world_a, world_b);
        j->distance = std::max(std::sqrt(d.x * d.x + d.y * d.y), b2_linearSlop);  // Unity's least, 0.005
    }
}
void set_default_event_sink(EventSink sink) { g_default_sink = sink; }

bool touching(const Collider2D* a, const Collider2D* b) {
    if (!detail::in_world(a) || !detail::in_world(b)) return false;
    const uint64_t k = pair_key(a->instance_id, b->instance_id);
    auto it = std::lower_bound(g_pairs.begin(), g_pairs.end(), k,
                               [](const Pair& p, uint64_t key) { return p.key < key; });
    return it != g_pairs.end() && it->key == k;
}

void touching_colliders(const Collider2D* c, std::vector<int32_t>& out) {
    if (!detail::in_world(c)) return;
    for (const Pair& p : g_pairs) {
        if (p.a == c->instance_id) out.push_back(p.b);
        else if (p.b == c->instance_id) out.push_back(p.a);
    }
}

bool event_hash_enabled() { return event_hash_mode() != 0; }

void note_delivered_callback(EventKind kind, int32_t self_col_id, int32_t other_col_id, int32_t target_go_id) {
    g_step_delivered_hash = fnv1a_u32(g_step_delivered_hash, uint32_t(kind));
    g_step_delivered_hash = fnv1a_u32(g_step_delivered_hash, uint32_t(self_col_id));
    g_step_delivered_hash = fnv1a_u32(g_step_delivered_hash, uint32_t(other_col_id));
    g_step_delivered_hash = fnv1a_u32(g_step_delivered_hash, uint32_t(target_go_id));
    g_step_delivered_count++;
}

void log_event_hash_summary() {
    if (!event_hash_mode()) return;
    RLOG("physics2d-hash", "final: steps=%llu pairs=%016llx events=%016llx total_events=%llu",
         static_cast<unsigned long long>(g_hash_steps),
         static_cast<unsigned long long>(g_cum_pairs_hash),
         static_cast<unsigned long long>(g_cum_events_hash),
         static_cast<unsigned long long>(g_total_hashed_events));
    RLOG("physics2d-delivered", "final: steps=%llu hash=%016llx total=%llu",
         static_cast<unsigned long long>(g_hash_steps),
         static_cast<unsigned long long>(g_cum_delivered_hash),
         static_cast<unsigned long long>(g_total_delivered_callbacks));
}

void set_substep_cache_enabled_for_test(bool enabled) {
    g_substep_cache_override = enabled ? 1 : 0;
    g_tref_active = false;
    g_certs.clear();
    g_pose_sync_dirty = true;
    g_trigger_cache_dirty = true;
    for (Collider2D* c : g_colliders) c->trigger_cache.valid = false;
}

void set_motion_certificates_enabled_for_test(bool enabled) {
    g_motion_certs_override = enabled ? 1 : 0;
    g_tref_active = false;
}

uint64_t motion_certified_for_test() { return g_tref_total_cert; }

void reset_for_test() {
    g_motion_certs_override = -1;
    g_tref_active = false;
    g_tref_recording = false;
    g_tref_backoff = g_tref_backoff_left = 0;
    g_tref_total_cert = 0;
    g_tref_retired_n = 0;
    g_hash_steps = 0;
    g_cum_pairs_hash = 14695981039346656037ULL;
    g_cum_events_hash = 14695981039346656037ULL;
    g_total_hashed_events = 0;
    g_step_delivered_hash = 14695981039346656037ULL;
    g_step_delivered_count = 0;
    g_cum_delivered_hash = 14695981039346656037ULL;
    g_total_delivered_callbacks = 0;
    g_substep_cache_override = -1;
    g_certs.clear();
    g_certs_pruned_at = 0;
    g_last_pose_transform_gen = 0;
    g_last_pose_layer_gen = 0;
    g_last_pose_shape_gen = 0;
    g_pose_sync_dirty = true;
    g_trigger_cache_dirty = true;
    g_layer_matrix_cached = false;
    g_layer_matrix_symmetric = true;
    g_step_dirty_count = 0;
    g_step_clean_trigger_count = 0;
    g_step_clean_moving_trigger_count = 0;
    g_step_normal_layers = 0;
    g_step_normal_moving_layers = 0;
    g_step_clean_trig_layers = 0;
    g_step_clean_mov_trig_layers = 0;
    std::memset(g_layer_all_count, 0, sizeof(g_layer_all_count));
    std::memset(g_layer_ct_count, 0, sizeof(g_layer_ct_count));
    g_override_all_count = 0;
    g_override_ct_count = 0;
    g_override_ct_moving_count = 0;
    g_trigger_used_tree_query = false;
    g_collider_retire_gen++;
    g_pairs_retire_gen = 0;
    for (Collider2D* c : g_colliders) {
        c->fixtures.clear();
        c->multi_fixture = false;
        c->reach = -1.0f;
        c->all_polygons = false;
        c->host = nullptr;
        c->own_body = false;
        c->step_idx = -1;
        c->synced_transform_version = 0;
        c->synced_host_pose_seq = 0;
        c->build_seq = 0;
        c->trigger_cache = {};
    }
    for (Rigidbody2D* rb : g_bodies) {
        rb->body = nullptr;
        rb->has_synced = false;
        rb->synced_transform_version = 0;
        rb->synced_pose_seq = 0;
    }
    for (Joint2D* j : g_joints) {
        j->joint = nullptr;
        j->joint_a = j->joint_b = nullptr;
    }
    g_ground = nullptr;
    g_separating_joints = 0;
    g_broken_joints.clear();
    g_joint_transform_gen = 0;
    g_live_dirty = true;
    delete g_world;
    g_world = nullptr;
    g_pairs.clear();
    g_pairs_next.clear();
    g_before_continued.clear();
    g_now_continued.clear();
    g_step_cols.clear();
    g_step_dirty_indices.clear();
    g_layer_all_buf.clear();
    g_layer_ct_buf.clear();
    g_override_all_buf.clear();
    g_override_ct_buf.clear();
    g_dirty_trig_todo.clear();
    g_dirty_solid_todo.clear();
    g_coll_refs.clear();
    g_dispatch_events.clear();
    g_saved_bodies.clear();
    g_write_order.clear();
    g_write_order_valid = false;
    g_events.clear();
    g_one_way.clear();
    g_presolve.clear();
    g_ignored.clear();
    g_settings = Settings();
    g_settings_read = true;  // tests set what they need
    g_dirty_all = true;
    g_dirty_roots.clear();
    g_pending.clear();
}

namespace detail {

b2World* world() { return g_world; }
Collider2D* collider_of(const b2Fixture* f) {
    return f ? reinterpret_cast<Collider2D*>(f->GetUserData().pointer) : nullptr;
}
const std::vector<Collider2D*>& colliders() { return g_colliders; }

// The layer build_fixtures put in each fixture's filter groupIndex, brought up to date after GameObject.layer changes
// (written in place: b2Fixture::SetFilterData would also refilter contacts and touch proxies, changing the step).
uint64_t g_fixture_layer_gen = 0;
void sync_fixture_layers() {
    const uint64_t gen = layer_generation();
    if (gen == g_fixture_layer_gen) return;
    g_fixture_layer_gen = gen;
    for (Collider2D* c : g_colliders) {
        const int16 layer = int16(layer_of(c) & 31);
        for (b2Fixture* f : c->fixtures) const_cast<b2Filter&>(f->GetFilterData()).groupIndex = layer;
    }
}
const std::vector<Rigidbody2D*>& bodies() { return g_bodies; }
bool in_world(const Collider2D* c) { return c && c->host && !c->fixtures.empty() && c->host->IsEnabled(); }
int32_t layer_of(const Collider2D* c) { return c && c->game_object ? c->game_object->layer : 0; }
float depth_of(const Collider2D* c) {
    Transform* t = transform_of(c);
    return t ? t->position().z : 0.0f;
}

}  // namespace detail

}  // namespace radical::physics2d
