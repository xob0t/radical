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
#include "core/env_switch.h"
#include "core/log.h"
#include "core/profile.h"
#include "core/unity_math.h"
#include "physics2d/geometry.h"
#include "physics2d/physics2d.h"
#include "physics2d/world_internal.h"
#include "player/active.h"
#include "player/player.h"
#include "scripting/il2cpp_api.h"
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
uint64_t g_joint_transform_gen = 0;  // Joint transform generation at the last anchor check
bool g_joints_dirty = true;
std::vector<Joint2D*> g_live_joints;  // subset of g_joints currently in g_world (j->joint != nullptr)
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
uint32_t g_write_driver_serial = 0;  // bumped per step writeback pass for step_driver_serial matching
Settings g_settings;
bool g_settings_read = false;
EventSink g_sink = nullptr;
EventSink g_default_sink = nullptr;
std::vector<Event> g_events;
// dispatch() is delivering g_events (at g_dispatch_pos): Exits of contacts ended meanwhile (colliders_leaving) wait in
// g_deferred_exits until the messages of the current kind are out, as Unity queues them.
bool g_dispatching = false;
size_t g_dispatch_pos = 0;
// A handler of the current dispatch ended contacts (end_contacts): an Enter or Stay still to come must find its pair.
bool g_dispatch_pairs_ended = false;
std::vector<Event> g_deferred_exits;
// Continuing pairs whose Stay event was skipped in make_events because neither side listened yet, kept only when an
// earlier callback can run in the same step (so if a callback dynamically AddComponents a Stay listener mid-dispatch,
// dispatch still delivers it in exact key order without paying fill_collision in the 99.99% common case).
struct SkippedStay {
    uint64_t key = 0;
    int32_t a = 0, b = 0;
    int32_t body_a = 0, body_b = 0;
    Vector2 velocity_a{}, velocity_b{};
    float friction = 0, bounciness = 0;
    uint32_t contact_begin = 0, contact_count = 0;
    bool trigger = false;
    bool enabled = true;
};
std::vector<SkippedStay> g_skipped_stays;
std::vector<ContactPoint> g_skipped_contacts;
size_t g_skipped_trigger_count = 0;
int g_event_hash_override = -1;  // -1: env, 0/1/2: test override
std::unordered_set<uint64_t> g_ignored;  // IgnoreCollision pairs, by instance ids

// Pairs touching at the last step, sorted by key = (lower id, higher id).
struct Pair {
    uint64_t key = 0;
    int32_t a = 0, b = 0;  // collider ids, a < b
    int32_t step_idx_a = -1, step_idx_b = -1;  // transient indices into g_step_cols for current step
    Collider2D* col_a = nullptr;  // valid while g_pairs_retire_gen == g_collider_retire_gen
    Collider2D* col_b = nullptr;
    uint32_t epoch_a = 0, epoch_b = 0;  // the colliders' epochs when seen
    // A pair new at the last step: its Enter's index in g_events (-1: a contact that continued). While its dispatch
    // hasn't reached the Enter, the scripts haven't seen the contact begin, so ending it sends no Exit.
    int32_t enter_event = -1;
    bool trigger = false;
    size_t first_contact = 0;  // collisions only: index in this step's g_coll_refs until make_events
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
    uint32_t msg_epoch = 0;
    uint8_t msg_mask = 0;
    bool own_body = false;
    bool moving = false;
    bool is_trigger = false;
    bool has_override = false;
    bool asleep = true;
    bool multi_fixture = false;
    bool is_aa_box = false;
    bool aabb_ready = false;
    bool trigger_dirty = true;
    bool static_dirty_queued = false;
};
std::vector<StepCol> g_step_cols;

struct FlatAabb {
    float min_x, min_y, max_x, max_y;
    int32_t step_idx;
};

// Cross-frame / sub-step dirty-tracking caches (toggleable via RADICAL_PHYSICS2D_SUBSTEP_CACHE=0 for A/B).
int g_substep_cache_override = -1;  // -1: read env, 0: off, 1: on
bool substep_cache_enabled() {
    if (g_substep_cache_override >= 0) return g_substep_cache_override != 0;
    static const bool on = env_switch("RADICAL_PHYSICS2D_SUBSTEP_CACHE", true);
    return on;
}
uint64_t g_shape_change_gen = 1;
uint64_t g_last_pose_transform_gen = 0;
uint64_t g_last_pose_reparent_gen = 0;
uint64_t g_last_pose_layer_gen = 0;
uint64_t g_last_pose_shape_gen = 0;
uint64_t g_last_component_move_gen = 0;
uint64_t g_world_version_epoch = 0;
bool g_pose_full_dirty = true;
bool g_joint_anchors_dirty = false;
// True when a live collider's Transform is outside its host Rigidbody2D's Transform subtree (e.g. reparented without
// a structural re-host yet): walking the host body's dirty subtree wouldn't reach it, so pose_sync falls back to a
// full scan until a full scan observes every attached collider back under its host body.
bool g_has_detached_host_collider = false;
uint64_t g_pose_sync_walks_for_test = 0;
uint64_t g_pose_sync_full_walks_for_test = 0;
uint64_t g_pose_sync_dirty_visits_for_test = 0;
uint64_t g_joint_sync_calls_for_test = 0;
uint64_t g_joint_basis_recomputes_for_test = 0;
uint64_t g_start_in_aabb_walks_for_test = 0;
uint64_t g_write_pose_calls_for_test = 0;
uint64_t g_step_saved_bodies_for_test = 0;
uint64_t g_trigger_bucket_builds_for_test = 0;
uint64_t g_b2_step_calls_for_test = 0;
uint64_t g_step_cols_full_rebuilds_for_test = 0;
std::vector<Transform*> g_pose_dirty_buf;
std::vector<Transform*> g_pose_root_buf;
std::vector<Transform*> g_pose_walk_stack;
std::vector<Rigidbody2D*> g_pose_dirty_bodies;
std::vector<Collider2D*> g_pose_dirty_colliders;
constexpr size_t kMaxShapeDirtyColliders = 2048;
std::vector<Collider2D*> g_shape_dirty_colliders;
std::vector<Collider2D*> g_shape_dirty_scratch;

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
// Persistent g_step_cols state: static baseline aggregates + cached per-layer static AABB buckets so steady-state
// steps touch only dynamic colliders and any explicitly dirtied static colliders.
bool g_step_cols_valid = false;
uint64_t g_step_cols_live_gen = 0;
uint64_t g_step_cols_layer_gen = 0;
uint32_t g_step_msg_epoch = 1;
std::vector<int32_t> g_dynamic_step_indices;
std::vector<int32_t> g_step_dirty_static_indices;
std::vector<int32_t> g_step_dirty_static_scratch;
size_t g_static_clean_trigger_count = 0;
uint32_t g_static_normal_layers = 0;
uint32_t g_static_clean_trig_layers = 0;
uint32_t g_static_layer_all_count[32] = {};
uint32_t g_static_layer_ct_count[32] = {};
uint32_t g_static_layer_all_start[32] = {};
uint32_t g_static_layer_ct_start[32] = {};
uint32_t g_static_override_all_count = 0;
uint32_t g_static_override_ct_count = 0;
std::vector<int32_t> g_static_layer_all_idx;
std::vector<int32_t> g_static_layer_ct_idx;
std::vector<int32_t> g_static_override_all_idx;
std::vector<int32_t> g_static_override_ct_idx;
std::vector<FlatAabb> g_static_layer_all_aabbs;
std::vector<FlatAabb> g_static_layer_ct_aabbs;
std::vector<FlatAabb> g_static_override_all_aabbs;
std::vector<FlatAabb> g_static_override_ct_aabbs;
uint32_t g_static_all_aabb_valid_mask = 0;
uint32_t g_static_ct_aabb_valid_mask = 0;
bool g_static_ovr_all_aabb_valid = false;
bool g_static_ovr_ct_aabb_valid = false;
uint32_t g_step_dirty_static_trig_layers = 0;
bool g_step_dirty_static_ovr_trig = false;

void invalidate_step_cols() {
    g_step_cols_valid = false;
    g_step_dirty_static_indices.clear();
    g_static_all_aabb_valid_mask = 0;
    g_static_ct_aabb_valid_mask = 0;
    g_static_ovr_all_aabb_valid = false;
    g_static_ovr_ct_aabb_valid = false;
}

void mark_step_col_dirty(Collider2D* c) {
    if (!g_step_cols_valid || !c || c->step_idx < 0 || size_t(c->step_idx) >= g_step_cols.size()) return;
    StepCol& sc = g_step_cols[size_t(c->step_idx)];
    if (sc.col != c || sc.moving || sc.static_dirty_queued) return;
    sc.static_dirty_queued = true;
    g_step_dirty_static_indices.push_back(c->step_idx);
}

void mark_body_step_cols_dirty(b2Body* b) {
    if (!g_step_cols_valid || !b || b->GetType() != b2_staticBody) return;
    for (b2Fixture* f = b->GetFixtureList(); f; f = f->GetNext()) {
        mark_step_col_dirty(detail::collider_of(f));
    }
}

struct DirtyTriggerTodo {
    int32_t idx;
    uint32_t compat;
    bool use_linear;
};
std::vector<int32_t> g_step_dirty_indices;
std::vector<DirtyTriggerTodo> g_dirty_trig_todo;
std::vector<DirtyTriggerTodo> g_dirty_solid_todo;
bool g_trigger_used_tree_query = false;
bool g_multi_fixture_layers_dirty = true;
uint64_t g_multi_fixture_cache_live_gen = 0;
uint64_t g_multi_fixture_cache_layer_gen = 0;
uint32_t g_multi_fixture_solid_layers = 0;
uint32_t g_multi_fixture_sensor_layers = 0;
struct WrittenParent {
    Transform* t = nullptr;
    uint64_t ver_before = 0;
    uint64_t ver_after = 0;
    bool own_rigid = false;
};
std::vector<WrittenParent> g_written_parent_transforms;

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

struct WriteOrderEntry {
    int depth = 0;
    Rigidbody2D* rb = nullptr;
    bool has_rb_ancestor = false;
    bool has_rb_descendant = false;
};
std::vector<WriteOrderEntry> g_write_order;
// g_write_order holds every live body, sorted by depth, for this live list and these parents: it is made again only
// when either changes (refresh_live, a Physics2D reparent), not on every step. Filtering it keeps the stable sort's
// order, so the bodies written each step and their order are those of sorting the filtered list.
bool g_write_order_valid = false;
bool g_write_order_has_nested = false;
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

inline float wrap_angle(float a) {
    if (a >= -kPi && a < kPi) return a + 0.0f;  // Preserve the fallback's +0 for -0.
    if (a >= kPi && a < 3.0f * kPi) return a - 2.0f * kPi;
    if (a < -kPi && a >= -3.0f * kPi) return a + 2.0f * kPi;
    a = std::fmod(a + kPi, 2.0f * kPi);
    if (a < 0.0f) a += 2.0f * kPi;
    return a - kPi;
}

inline bool pose_is_finite(const Pose& p) {
    return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.angle);
}

inline bool affine_is_finite(const Affine& m) {
    return std::isfinite(m.a) && std::isfinite(m.b) && std::isfinite(m.c) && std::isfinite(m.d) &&
           std::isfinite(m.tx) && std::isfinite(m.ty);
}

// Exact position comparison (and tight 1e-6 rad wrapped angle comparison) against the last observed
// transform_pose(t): detects any genuine external Transform move at any world coordinate while staying
// bit-for-bit stable when Transform was untouched (including parented round-trip poses).
inline bool transform_pose_changed(const Pose& p, const Pose& expected) {
    if (!pose_is_finite(p) || !pose_is_finite(expected)) return true;
    return p.x != expected.x || p.y != expected.y || !(std::fabs(wrap_angle(p.angle - expected.angle)) <= 1e-6f);
}

bool affine_differs(const Affine& p, const Affine& q) {
    auto d = [](float u, float v) {
        if (!std::isfinite(u) || !std::isfinite(v)) return true;
        return std::fabs(u - v) > 1e-5f * (1 + std::fabs(u));
    };
    return d(p.a, q.a) || d(p.b, q.b) || d(p.c, q.c) || d(p.d, q.d) || d(p.tx, q.tx) || d(p.ty, q.ty);
}

inline bool pose_scalar_close(float u, float v) {
    return std::isfinite(u) && std::isfinite(v) && std::fabs(u - v) <= 1e-5f * (1.0f + std::fabs(v));
}

inline bool pose_vec2_close(Vector2 u, Vector2 v) {
    return pose_scalar_close(u.x, v.x) && pose_scalar_close(u.y, v.y);
}

inline bool pose_positive_rel_close(float u, float v) {
    return (u > 0.0f) && (v > 0.0f) && std::isfinite(u) && std::isfinite(v) && std::fabs(u - v) <= 1e-5f * v;
}

inline bool pose_vec2_within_up_to_sign(Vector2 u, Vector2 v, float tol) {
    if (!std::isfinite(u.x) || !std::isfinite(u.y) || !std::isfinite(v.x) || !std::isfinite(v.y) || !(tol >= 0.0f))
        return false;
    return (std::fabs(u.x - v.x) <= tol && std::fabs(u.y - v.y) <= tol) ||
           (std::fabs(u.x + v.x) <= tol && std::fabs(u.y + v.y) <= tol);
}

// R(-angle) * [linear(w), col_z]: the unrotated 2D linear basis of a body's Transform (columns X, Y, Z projected to XY).
inline void unrotated_linear_basis(const Affine& w, Vector2 col_z, float angle, float out[6]) {
    if (angle != 0.0f) {
        const detmath::SinCos sc = detmath::sincos(-angle);
        out[0] = sc.c * w.a - sc.s * w.b;
        out[1] = sc.s * w.a + sc.c * w.b;
        out[2] = sc.c * w.c - sc.s * w.d;
        out[3] = sc.s * w.c + sc.c * w.d;
        out[4] = sc.c * col_z.x - sc.s * col_z.y;
        out[5] = sc.s * col_z.x + sc.c * col_z.y;
    } else {
        out[0] = w.a;
        out[1] = w.b;
        out[2] = w.c;
        out[3] = w.d;
        out[4] = col_z.x;
        out[5] = col_z.y;
    }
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
void clear_shape_dirty_colliders() {
    for (Collider2D* c : g_shape_dirty_colliders)
        if (c) c->shape_dirty = false;
    g_shape_dirty_colliders.clear();
}
void remove_shape_dirty_collider(Collider2D* c) {
    if (!c || !c->shape_dirty) return;
    c->shape_dirty = false;
    for (size_t i = g_shape_dirty_colliders.size(); i-- > 0;) {
        if (g_shape_dirty_colliders[i] == c) {
            g_shape_dirty_colliders[i] = g_shape_dirty_colliders.back();
            g_shape_dirty_colliders.pop_back();
            break;
        }
    }
}
void mark_collider_pose_dirty(Collider2D* c) {
    if (!c || !c->host || c->shape_dirty || !alive(c) || c->registry_index == SIZE_MAX) return;
    if (g_pose_full_dirty) return;
    if (g_shape_dirty_colliders.size() >= kMaxShapeDirtyColliders) {
        clear_shape_dirty_colliders();
        g_pose_full_dirty = true;
        return;
    }
    c->shape_dirty = true;
    g_shape_dirty_colliders.push_back(c);
}
void on_physics2d_layer_changed(GameObject* go) {
    if (!go || !alive(go) || !g_world) return;
    if (profile::main_thread_set() && !profile::on_main()) {
        bump_physics2d_layer_generation();
        return;
    }
    for (Component* comp : go->components) {
        if (!comp || !alive(comp) || !is_collider(comp->class_id)) continue;
        auto* c = static_cast<Collider2D*>(comp);
        if (!c->host) continue;
        mark_collider_pose_dirty(c);
        const int16 layer = int16(detail::layer_of(c) & 31);
        for (b2Fixture* f : c->fixtures) {
            if (f->GetFilterData().groupIndex == layer) continue;
            const_cast<b2Filter&>(f->GetFilterData()).groupIndex = layer;
            f->RefreshQueryLayers();
        }
        if (c->multi_fixture) g_multi_fixture_layers_dirty = true;
        invalidate_step_cols();
    }
}
const bool g_physics2d_hooks_registered = [] {
    set_physics2d_layer_hook(on_physics2d_layer_changed);
    return true;
}();
void erase_ignored(Collider2D* c) {
    if (!c->has_ignored) return;
    c->has_ignored = false;
    if (g_ignored.empty()) return;
    const uint32_t id = uint32_t(c->instance_id);
    for (auto it = g_ignored.begin(); it != g_ignored.end();) {
        if (uint32_t(*it >> 32) == id || uint32_t(*it) == id) it = g_ignored.erase(it);
        else ++it;
    }
}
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
Collider2D::~Collider2D() {
    begin_destroy();
    g_collider_retire_gen++;
    remove_shape_dirty_collider(this);
    destroy_fixtures(this);
    erase_ignored(this);
    registry_remove(g_colliders, this);
    g_pending.erase(this);
}
void Collider2D::on_retire() {
    g_collider_retire_gen++;
    remove_shape_dirty_collider(this);
    destroy_fixtures(this);
    erase_ignored(this);
    step_idx = -1;
    epoch++;
    trigger_cache.valid = false;
    registry_remove(g_colliders, this);
    g_pending.erase(this);
    Behaviour::on_retire();
}

void Collider2D::changed() {
    shape_version++;
    g_shape_change_gen++;
    mark_collider_pose_dirty(this);
}

PlatformEffector2D::PlatformEffector2D() : Behaviour(ClassID::PlatformEffector2D, DeferRegister{}) { register_object(); }
PlatformEffector2D::~PlatformEffector2D() { begin_destroy(); }
void PlatformEffector2D::on_retire() { Behaviour::on_retire(); }

Joint2D::Joint2D(ClassID kind) : Behaviour(kind, DeferRegister{}) {
    if (kind == ClassID::TargetJoint2D) {
        damping_ratio = 1.0f;
        frequency = 1.0f;
    }
    registry_add(g_joints, this);
    g_joints_dirty = true;
    register_object();
}
Joint2D::~Joint2D() {
    begin_destroy();
    destroy_joint(this);
    registry_remove(g_joints, this);
    g_joints_dirty = true;
}
void Joint2D::on_retire() {
    destroy_joint(this);
    registry_remove(g_joints, this);
    g_joints_dirty = true;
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

// world_affine(t) together with the XY projection of t's local Z axis, using the exact same scale/rotate
// chain as affine_walk_start/up so 3D-tilted bodies track child local-Z projections consistently.
void world_affine_and_z(const Transform* t, Affine& out_w, Vector2& out_z) {
    if (!t) {
        out_w = {};
        out_z = {0.0f, 0.0f};
        return;
    }
    AffineWalk w = affine_walk_start(t);
    Vector3 ez =
        rotate(t->local_rotation, {0.0f * t->local_scale.x, 0.0f * t->local_scale.y, 1.0f * t->local_scale.z});
    for (const Transform* cur = t->parent; cur; cur = cur->parent) {
        affine_walk_up(w, cur);
        const Vector3& s = cur->local_scale;
        ez = rotate(cur->local_rotation, {ez.x * s.x, ez.y * s.y, ez.z * s.z});
    }
    out_w = {w.ex.x, w.ex.y, w.ey.x, w.ey.y, w.p.x, w.p.y};
    out_z = {ez.x, ez.y};
}

inline Pose pose_from_world(const Vector3& p, const Quaternion& r) {
    if (r.x == 0.0f && r.y == 0.0f && r.z == 0.0f && std::isfinite(r.w) && r.w != 0.0f) {
        return {p.x, p.y, 0.0f};
    }
    const Vector3 x = rotate(r, {1, 0, 0});
    return {p.x, p.y, (x.y == 0.0f && x.x >= 0.0f) ? 0.0f : detmath::atan2(x.y, x.x)};
}

}  // namespace

Affine world_affine(const Transform* t) {
    if (!t) return {};
    // Match Transform::position() and Transform::transform_vector({1,0,0}/{0,1,0}) bit-for-bit in one parent walk.
    return affine_walk_finish(affine_walk_start(t), t->parent);
}

Pose transform_pose(const Transform* t) {
    Vector3 p;
    Quaternion r;
    t->world_pose(p, r);
    return pose_from_world(p, r);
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
    const uint64_t rgen = physics2d_reparent_generation();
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

inline bool is_pos_zero(float v) noexcept {
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits == 0u;
}

// Evaluates (and when cache_on, caches on `rb`) ancestor-chain properties above `t` for write_pose() and
// write_visual_pose(): max transform_version, 2D rigidity flags, and whether ancestors form a pure-translation
// plain-Transform chain with <= 4 non-zero translations (allowing bit-exact O(1) world_pose / inverse / after_pose
// without walking ancestors or dirtying/rebuilding Transform's world cache).
const Rigidbody2D::ParentChainCache& resolve_parent_chain(Rigidbody2D* rb, const Transform* t, bool cache_on) {
    Rigidbody2D::ParentChainCache& pc = rb->parent_chain;
    const Transform* parent = t->parent;
    if (!parent) {
        pc.valid = false;
        pc.depth = 0;
        pc.max_version = 0;
        pc.rigid_2d = true;
        pc.uniform_pos_3d = true;
        pc.any_3d_rot = false;
        pc.pure_trans = false;
        return pc;
    }
    const uint64_t rgen = cache_on ? physics2d_reparent_generation() : 0;
    if (cache_on && pc.valid && pc.parent == parent && pc.reparent_gen == rgen) {
        if (pc.depth == 1) {
            if (pc.parent_ver == parent->transform_version) return pc;
        } else if (pc.depth == 2) {
            if (pc.parent_ver == parent->transform_version &&
                pc.grandparent_ver == pc.grandparent->transform_version)
                return pc;
        } else if (pc.depth == 3) {
            if (pc.parent_ver == parent->transform_version &&
                pc.grandparent_ver == pc.grandparent->transform_version &&
                pc.great_grandparent_ver == pc.great_grandparent->transform_version)
                return pc;
        } else if (pc.phys_gen == physics_transform_change_generation()) {
            return pc;
        }
    }
    const uint64_t pgen = cache_on ? physics_transform_change_generation() : 0;
    uint64_t max_v = 0;
    bool rigid_2d = true;
    bool uniform_pos_3d = true;
    bool any_3d_rot = false;
    bool all_plain = true;
    bool pure_trans = (t->class_id == ClassID::Transform);
    uint8_t nonzero_pos = 0;
    Vector3 trans_pos[4] = {};
    bool has_zero_below = false;
    bool has_zero_above = false;
    uint8_t depth = 0;
    for (const Transform* cur = parent; cur; cur = cur->parent) {
        if (depth < 4) depth++;
        if (cur->transform_version > max_v) max_v = cur->transform_version;
        if (cur->class_id != ClassID::Transform) {
            all_plain = false;
            pure_trans = false;
        }
        const Vector3& s = cur->local_scale;
        if (s.x != s.y) rigid_2d = false;
        if (s.x != s.y || s.x != s.z || !(s.x > 0.0f)) uniform_pos_3d = false;
        const Quaternion& q = cur->local_rotation;
        if (q.x != 0.0f || q.y != 0.0f) any_3d_rot = true;
        if (pure_trans) {
            if (s.x != 1.0f || s.y != 1.0f || s.z != 1.0f || !is_pos_zero(q.x) || !is_pos_zero(q.y) ||
                !is_pos_zero(q.z) || q.w != 1.0f) {
                pure_trans = false;
            } else {
                const Vector3& lp = cur->local_position;
                if (is_pos_zero(lp.x) && is_pos_zero(lp.y) && is_pos_zero(lp.z)) {
                    if (nonzero_pos == 0) has_zero_below = true;
                    else has_zero_above = true;
                } else if (nonzero_pos < 4) {
                    trans_pos[nonzero_pos++] = lp;
                } else {
                    pure_trans = false;
                }
            }
        }
    }
    pc.parent = parent;
    pc.grandparent = parent->parent;
    pc.great_grandparent = pc.grandparent ? pc.grandparent->parent : nullptr;
    pc.reparent_gen = rgen;
    pc.phys_gen = pgen;
    pc.parent_ver = parent->transform_version;
    pc.grandparent_ver = pc.grandparent ? pc.grandparent->transform_version : 0;
    pc.great_grandparent_ver = pc.great_grandparent ? pc.great_grandparent->transform_version : 0;
    pc.max_version = max_v;
    for (uint8_t i = 0; i < nonzero_pos; i++) pc.trans_pos[i] = trans_pos[i];
    pc.depth = depth;
    pc.rigid_2d = rigid_2d;
    pc.uniform_pos_3d = uniform_pos_3d;
    pc.any_3d_rot = any_3d_rot;
    pc.pure_trans = pure_trans;
    pc.has_zero_below = has_zero_below;
    pc.has_zero_above = has_zero_above;
    pc.nonzero_pos_count = nonzero_pos;
    pc.valid = cache_on && all_plain && parent->physics_subtree_count > 0;
    return pc;
}

inline Vector3 pure_trans_world_pos(const Vector3& lp, const Rigidbody2D::ParentChainCache& pc) noexcept {
    Vector3 p = lp;
    if (pc.nonzero_pos_count == 0) {
        p.x += 0.0f;
        p.y += 0.0f;
        p.z += 0.0f;
    } else {
        if (pc.has_zero_below) {
            p.x += 0.0f;
            p.y += 0.0f;
            p.z += 0.0f;
        }
        for (uint8_t i = 0; i < pc.nonzero_pos_count; i++) {
            p.x += pc.trans_pos[i].x;
            p.y += pc.trans_pos[i].y;
            p.z += pc.trans_pos[i].z;
        }
        if (pc.has_zero_above) {
            p.x += 0.0f;
            p.y += 0.0f;
            p.z += 0.0f;
        }
    }
    return p;
}

inline Vector3 pure_trans_local_pos(const Vector3& world_target, const Rigidbody2D::ParentChainCache& pc) noexcept {
    Vector3 p = world_target;
    for (uint8_t i = pc.nonzero_pos_count; i-- > 0;) {
        p.x -= pc.trans_pos[i].x;
        p.y -= pc.trans_pos[i].y;
        p.z -= pc.trans_pos[i].z;
    }
    return p;
}

// True when rotating `t` around world Z (and translating in world XY) keeps every attached collider's
// relative_to(body_pose, world_affine(c)) invariant without shear or 3D tilt:
// - Ancestors with no 3D rotation need uniform XY scale (s.x == s.y).
// - If `t` or any ancestor has a 3D X/Y local rotation, ancestors must have uniform positive 3D scale (so their
//   composed linear transform is s * R_parent and commutes with world-Z rotations without mixing Z scale or
//   reflection into XY), and `t`'s composed world rotation must be a pure upright Z rotation (allowing cancelling
//   3D rotations like parent -90 deg X + child +90 deg X while rejecting genuine 3D tilts and 180 deg X/Y flips).
inline bool body_chain_rigid_2d(const Transform* t, const Quaternion& world_rot,
                                const Rigidbody2D::ParentChainCache& pc) {
    const bool any_3d_rot = pc.any_3d_rot || (t->local_rotation.x != 0.0f || t->local_rotation.y != 0.0f);
    if (!any_3d_rot) return pc.rigid_2d;
    if (!pc.uniform_pos_3d) return false;
    return std::isfinite(world_rot.x) && std::isfinite(world_rot.y) && std::isfinite(world_rot.z) &&
           std::isfinite(world_rot.w) && std::fabs(world_rot.x) <= 1e-5f && std::fabs(world_rot.y) <= 1e-5f &&
           (world_rot.z * world_rot.z + world_rot.w * world_rot.w) > 0.5f;
}

// True when every physics component on `t` and in `t`'s strict descendants is owned by `rb` itself (no sibling or
// child Rigidbody2D, no child Joint2D, no RectTransform, and no live Collider2D hosted on a different b2Body), so
// an `own` write_pose() / write_visual_pose() update on `t` needs no subsequent pose_sync() visit.
bool subtree_is_self_owned(Rigidbody2D* rb, const Transform* t) {
    if (!rb || !rb->body || !t || t->class_id != ClassID::Transform) return false;
    const uint64_t rgen = physics2d_reparent_generation();
    const uint64_t mgen = physics_component_move_generation();
    if (!g_live_dirty && g_live_gen != 0 && rb->subtree_check_live_gen == g_live_gen &&
        rb->subtree_check_reparent_gen == rgen && rb->subtree_check_move_gen == mgen &&
        rb->subtree_check_phys_count == t->physics_subtree_count) {
        return rb->subtree_self_owned;
    }
    bool ok = true;
    if (const GameObject* go = t->game_object; go && alive(go)) {
        for (const Component* comp : go->components) {
            if (!comp || !alive(comp)) continue;
            if (comp->class_id == ClassID::Rigidbody2D) {
                if (comp != rb) {
                    ok = false;
                    break;
                }
            } else if (is_collider(comp->class_id)) {
                const auto* c = static_cast<const Collider2D*>(comp);
                if (c->host && (c->own_body || c->host != rb->body)) {
                    ok = false;
                    break;
                }
            }
        }
    } else {
        ok = false;
    }
    if (ok && !t->children.empty()) {
        g_pose_walk_stack.clear();
        for (Transform* ch : t->children) {
            if (ch && ch->physics_subtree_count > 0) g_pose_walk_stack.push_back(ch);
        }
        while (ok && !g_pose_walk_stack.empty()) {
            Transform* node = g_pose_walk_stack.back();
            g_pose_walk_stack.pop_back();
            if (!alive(node)) continue;
            if (node->class_id != ClassID::Transform) {
                ok = false;
                break;
            }
            if (const GameObject* go = node->game_object; go && alive(go)) {
                for (const Component* comp : go->components) {
                    if (!comp || !alive(comp)) continue;
                    if (comp->class_id == ClassID::Rigidbody2D || class_is_joint2d_base(comp->class_id)) {
                        ok = false;
                        break;
                    }
                    if (is_collider(comp->class_id)) {
                        const auto* c = static_cast<const Collider2D*>(comp);
                        if (c->host && (c->own_body || c->host != rb->body)) {
                            ok = false;
                            break;
                        }
                    }
                }
            }
            if (!ok) break;
            for (Transform* ch : node->children) {
                if (ch && ch->physics_subtree_count > 0) g_pose_walk_stack.push_back(ch);
            }
        }
        g_pose_walk_stack.clear();
    }
    if (!g_live_dirty && g_live_gen != 0) {
        rb->subtree_self_owned = ok;
        rb->subtree_check_live_gen = g_live_gen;
        rb->subtree_check_reparent_gen = rgen;
        rb->subtree_check_move_gen = mgen;
        rb->subtree_check_phys_count = t->physics_subtree_count;
    }
    return ok;
}

// A body's pose to its Transform, compared with where the Transform actually is (a parent body written before may
// have moved it). The written pose becomes the synced one. Returns `t` when Transform position or rotation was
// actually modified (so child bodies know an ancestor moved).
Transform* write_pose(Rigidbody2D* rb, const b2Vec2& p, float angle, const Pose* pre_expected = nullptr,
                      bool check_written_parents = false, bool* out_own_rigid = nullptr) {
    Transform* t = transform_of(rb);
    if (!t) {
        if (out_own_rigid) *out_own_rigid = false;
        return nullptr;
    }
    g_write_pose_calls_for_test++;
    const bool cache_on = substep_cache_enabled();
    const bool was_physics_dirty = t->physics_dirty();
    const Rigidbody2D::ParentChainCache& pc = resolve_parent_chain(rb, t, cache_on);
    const bool plain_tf = t->class_id == ClassID::Transform;
    const bool unparented_plain = !t->parent && plain_tf;
    const bool pure_trans_fast = cache_on && t->parent && plain_tf && pc.pure_trans;
    const uint64_t before = std::max(t->transform_version, pc.max_version);
    const bool now_cached =
        cache_on && plain_tf && (!t->parent || pc.valid) && rb->has_synced_transform_pose && before != 0 &&
        (before == rb->written_version || (rb->interp_displayed && before == rb->interp_written_version));
    // Read world position and rotation lazily (once before mutating `t`) so unchanged poses and pure-2D
    // consecutive steps avoid redundant ancestor walks and detmath::atan2 calls.
    Vector3 world_pos{};
    Quaternion world_rot{};
    bool have_world_pose = false;
    auto ensure_world_pose_local = [&]() {
        if (have_world_pose) return;
        if (unparented_plain) {
            world_pos = t->local_position;
            world_rot = t->local_rotation;
        } else if (pure_trans_fast) {
            world_pos = pure_trans_world_pos(t->local_position, pc);
            world_rot = {t->local_rotation.x + 0.0f, t->local_rotation.y + 0.0f,
                         t->local_rotation.z + 0.0f, t->local_rotation.w + 0.0f};
        } else {
            t->world_pose(world_pos, world_rot);
        }
        have_world_pose = true;
    };
    Pose now;
    if (now_cached) {
        now = rb->synced_transform_pose;
    } else {
        ensure_world_pose_local();
        now = pose_from_world(world_pos, world_rot);
    }
    // Whether this write may count as the body's own (pose_sync): nothing else changed its Transform chain since
    // pose_sync accounted for it (or since the body's last own write), and a turn of the body keeps where its colliders
    // sit on it (no non-uniform or mirrored scale above it, and composed upright 2D rotation).
    const bool any_3d_rot = pc.any_3d_rot || (t->local_rotation.x != 0.0f || t->local_rotation.y != 0.0f);
    bool rigid;
    if (!any_3d_rot) {
        rigid = pc.rigid_2d;
    } else {
        ensure_world_pose_local();
        rigid = body_chain_rigid_2d(t, world_rot, pc);
    }
    const float next_angle = wrap_angle(angle);
    const bool write_pos = !(std::fabs(p.x - now.x) <= 1e-6f) || !(std::fabs(p.y - now.y) <= 1e-6f);
    const float delta = wrap_angle(angle - now.angle);
    const bool write_rot = !(std::fabs(delta) <= 1e-6f);
    bool accounted_match = rb->accounted_version != 0 && before == rb->accounted_version;
    bool ancestor_own_moved = false;
    if (!accounted_match && check_written_parents && rb->accounted_version != 0 && t->parent &&
        !g_written_parent_transforms.empty() && t->transform_version <= rb->accounted_version) {
        uint64_t eff_before = t->transform_version;
        bool saw_written_anc = false;
        for (const Transform* cur = t->parent; cur; cur = cur->parent) {
            uint64_t cur_ver = cur->transform_version;
            for (const WrittenParent& wp : g_written_parent_transforms) {
                if (wp.t == cur) {
                    if (wp.own_rigid && cur_ver == wp.ver_after) {
                        cur_ver = wp.ver_before;
                        saw_written_anc = true;
                    }
                    break;
                }
            }
            if (cur_ver > eff_before) eff_before = cur_ver;
        }
        if (saw_written_anc && eff_before == rb->accounted_version) {
            accounted_match = true;
            ancestor_own_moved = true;
        }
    }
    const Pose& expected = pre_expected ? *pre_expected : rb->synced;
    const bool pre_aligned =
        ancestor_own_moved
            ? (rb->has_synced && pose_is_finite(now) && pose_is_finite(expected))
            : (!rb->has_synced || (!write_pos && !write_rot) ||
               (pose_is_finite(now) && pose_is_finite(expected) && now.x == expected.x && now.y == expected.y &&
                (now.angle == expected.angle || std::fabs(wrap_angle(now.angle - expected.angle)) <= 1e-6f)));
    const bool can_suppress_pre = cache_on && !g_has_detached_host_collider && !was_physics_dirty && rigid &&
                                  accounted_match && !ancestor_own_moved && pre_aligned &&
                                  subtree_is_self_owned(rb, t);
    Vector3 new_lp{};
    if (write_pos) {
        ensure_world_pose_local();
        const float z = std::isfinite(world_pos.z) ? world_pos.z : 0.0f;
        const Vector3 world_target{p.x, p.y, z};
        if (unparented_plain) {
            new_lp = world_target;
        } else if (pure_trans_fast) {
            new_lp = pure_trans_local_pos(world_target, pc);
        } else {
            new_lp = t->parent ? t->parent->inverse_transform_point(world_target) : world_target;
        }
    }
    Quaternion raw_lr{};
    bool direct_z_rot = false;
    if (write_rot) {
        ensure_world_pose_local();
        Quaternion target_world_rot;
        if (world_rot.x == 0.0f && world_rot.y == 0.0f && std::isfinite(next_angle)) {
            const detmath::SinCos h = detmath::sincos(next_angle * 0.5f);
            target_world_rot = {0.0f, 0.0f, h.s, h.c};
            direct_z_rot = true;
        } else if (std::isfinite(now.angle)) {
            const detmath::SinCos h = detmath::sincos(delta * 0.5f);
            const Quaternion q{0, 0, h.s, h.c};
            target_world_rot = q * world_rot;
        } else {
            const detmath::SinCos h = detmath::sincos(next_angle * 0.5f);
            target_world_rot = {0.0f, 0.0f, h.s, h.c};
            direct_z_rot = std::isfinite(next_angle);
        }
        if (unparented_plain || pure_trans_fast) {
            raw_lr = target_world_rot;
        } else {
            if (t->parent && t->parent->parent && !(t->parent->world_cache_flags_ & Transform::kWorldPoseValid))
                t->parent->ensure_world_pose();
            raw_lr = t->local_rotation_from_world(target_world_rot);
        }
    }
    const bool changed = (write_pos || write_rot)
                             ? t->set_local_pose(write_pos, new_lp, write_rot, raw_lr, can_suppress_pre)
                             : false;
    const Pose next_synced{p.x, p.y, next_angle};
    Pose after_pose;
    if (!changed) {
        after_pose = now;
    } else if (unparented_plain) {
        if (!write_rot) {
            after_pose = {t->local_position.x, t->local_position.y, now.angle};
        } else if (direct_z_rot) {
            after_pose = {t->local_position.x, t->local_position.y, next_angle};
        } else {
            after_pose = pose_from_world(t->local_position, t->local_rotation);
        }
    } else if (pure_trans_fast) {
        const Vector3 ap = pure_trans_world_pos(t->local_position, pc);
        if (!write_rot) {
            after_pose = {ap.x, ap.y, now.angle};
        } else if (direct_z_rot) {
            after_pose = {ap.x, ap.y, next_angle};
        } else {
            const Quaternion ar{t->local_rotation.x + 0.0f, t->local_rotation.y + 0.0f,
                                t->local_rotation.z + 0.0f, t->local_rotation.w + 0.0f};
            after_pose = pose_from_world(ap, ar);
        }
    } else if (!write_rot) {
        const Vector3 ap = t->position();
        after_pose = {ap.x, ap.y, now.angle};
    } else {
        after_pose = transform_pose(t);
    }
    // An own write requires that before the write Transform matched expected (so snapping an already-diverged
    // Transform back to b2Body cannot mask stale collider offsets), and after the write Transform's XY stays within
    // affine_differs's 1e-5 threshold of next_synced (keeping cached and uncached collider checks identical).
    const bool post_aligned = pose_is_finite(after_pose) && pose_is_finite(next_synced) &&
                              std::fabs(after_pose.x - next_synced.x) <= 1e-5f &&
                              std::fabs(after_pose.y - next_synced.y) <= 1e-5f;
    const bool own = rigid && accounted_match && pre_aligned && post_aligned;
    if (out_own_rigid) *out_own_rigid = own;
    // Clear the rigid-body basis cache whenever Transform's pose or unrotated linear basis may no longer
    // match next_synced / synced_body_basis (e.g. a sub-tolerance skip leaving rb->synced != transform_pose(t),
    // a non-rigid/external-edit write, or parent/RectTransform position rounding). Rigid own 2D rotation writes
    // preserve the unrotated linear basis (R(-angle) * linear(w) is invariant to pure Z rotation).
    if (rb->has_synced_body_basis) {
        const bool angle_ok = write_rot ? (pose_is_finite(after_pose) && pose_is_finite(next_synced) &&
                                           std::fabs(wrap_angle(after_pose.angle - next_synced.angle)) <= 1e-6f)
                                        : (after_pose.angle == next_synced.angle);
        if (!own || after_pose.x != next_synced.x || after_pose.y != next_synced.y || !angle_ok) {
            rb->has_synced_body_basis = false;
        }
    }
    const bool synced_changed = !rb->has_synced || next_synced.x != rb->synced.x || next_synced.y != rb->synced.y ||
                                next_synced.angle != rb->synced.angle;
    rb->synced = next_synced;
    rb->has_synced = true;
    rb->synced_transform_pose = after_pose;
    rb->has_synced_transform_pose = pose_is_finite(after_pose);
    if (synced_changed) {
        rb->synced_pose_seq++;
    }
    // The Transform now shows the synced pose (to within write tolerance). If nothing but this write changed its
    // chain since pose_sync looked, the chain's version after it is the body's own: while it stays, the next
    // pose_sync has nothing to compare. Otherwise an edit pose_sync hasn't seen (a scale set between a step and the
    // interpolation's write, say) would pass as the body's own, so the next pose_sync checks it all.
    const uint64_t after = std::max(before, t->transform_version);
    rb->written_version = own ? after : 0;
    rb->accounted_version = own ? after : 0;
    rb->pose_written_version = after;
    if (own) {
        rb->synced_transform_version = after;
    } else if (synced_changed) {
        rb->synced_transform_version = 0;
    }
    // Suppress marking `t` physics-dirty when `own` succeeded on a clean, self-owned subtree so subsequent queries
    // and FixedUpdates skip redundant no-op pose_sync() walks; otherwise mark dirty for sub-tolerance skips,
    // non-rigid/external-edit writes, or subtrees with child bodies/foreign colliders.
    const bool suppressed_in_write = can_suppress_pre && changed;
    const bool suppress_dirty = can_suppress_pre && own;
    if (!suppress_dirty && (suppressed_in_write || synced_changed || !own)) t->mark_physics_dirty();
    return (write_pos || write_rot) ? t : nullptr;
}

bool ancestor_written(const Transform* t) {
    if (!t || g_written_parent_transforms.empty()) return false;
    for (const Transform* p = t->parent; p; p = p->parent) {
        for (const WrittenParent& w : g_written_parent_transforms)
            if (w.t == p) return true;
    }
    return false;
}

// True when `t`'s nearest simulated ancestor Rigidbody2D (skipping empty or non-simulated intermediate Transforms)
// is an awake non-static body written during the current step (g_write_driver_serial). Matches Unity Physics2D's rule:
// simulated Kinematic children follow their nearest simulated ancestor when that ancestor is an awake Dynamic or
// Kinematic body, while Static or sleeping ancestors block propagation.
bool nearest_ancestor_drove(const Transform* t) {
    if (!t) return false;
    for (const Transform* p = t->parent; p; p = p->parent) {
        const GameObject* go = p->game_object;
        if (!go || !alive(go)) continue;
        for (Component* comp : go->components) {
            if (!comp || comp->class_id != ClassID::Rigidbody2D || !alive(comp)) continue;
            auto* anc = static_cast<Rigidbody2D*>(comp);
            if (!anc->body || !anc->body->IsEnabled()) continue;
            return anc->step_driver_serial == g_write_driver_serial;
        }
    }
    return false;
}

bool g_any_interp_displayed = false;

// Writes an interpolated/extrapolated visual pose onto `rb`'s Transform without touching `rb->synced` (which stays
// at the simulation pose `interp_to`). Tracks `interp_displayed_pose` and `interp_written_version` so
// `reset_interpolation()` and `sync_body_pose()` can distinguish our visual write from an external script edit.
// Returns `t` when Transform position or rotation was actually modified.
Transform* write_visual_pose(Rigidbody2D* rb, const b2Vec2& p, float angle) {
    Transform* t = transform_of(rb);
    if (!t) return nullptr;
    const bool cache_on = substep_cache_enabled();
    const bool was_physics_dirty = t->physics_dirty();
    const Rigidbody2D::ParentChainCache& pc = resolve_parent_chain(rb, t, cache_on);
    const bool plain_tf = t->class_id == ClassID::Transform;
    const bool unparented_plain = !t->parent && plain_tf;
    const bool pure_trans_fast = cache_on && t->parent && plain_tf && pc.pure_trans;
    const uint64_t before = std::max(t->transform_version, pc.max_version);
    const bool now_cached =
        cache_on && plain_tf && (!t->parent || pc.valid) && rb->has_synced_transform_pose && before != 0 &&
        (before == rb->written_version || (rb->interp_displayed && before == rb->interp_written_version));
    Vector3 world_pos{};
    Quaternion world_rot{};
    bool have_world_pose = false;
    auto ensure_world_pose_local = [&]() {
        if (have_world_pose) return;
        if (unparented_plain) {
            world_pos = t->local_position;
            world_rot = t->local_rotation;
        } else if (pure_trans_fast) {
            world_pos = pure_trans_world_pos(t->local_position, pc);
            world_rot = {t->local_rotation.x + 0.0f, t->local_rotation.y + 0.0f,
                         t->local_rotation.z + 0.0f, t->local_rotation.w + 0.0f};
        } else {
            t->world_pose(world_pos, world_rot);
        }
        have_world_pose = true;
    };
    Pose now;
    if (now_cached) {
        now = rb->synced_transform_pose;
    } else {
        ensure_world_pose_local();
        now = pose_from_world(world_pos, world_rot);
    }
    const bool any_3d_rot = pc.any_3d_rot || (t->local_rotation.x != 0.0f || t->local_rotation.y != 0.0f);
    bool rigid;
    if (!any_3d_rot) {
        rigid = pc.rigid_2d;
    } else {
        ensure_world_pose_local();
        rigid = body_chain_rigid_2d(t, world_rot, pc);
    }
    const float next_angle = wrap_angle(angle);
    const bool write_pos = !(std::fabs(p.x - now.x) <= 1e-6f) || !(std::fabs(p.y - now.y) <= 1e-6f);
    const float delta = wrap_angle(angle - now.angle);
    const bool write_rot = !(std::fabs(delta) <= 1e-6f);
    const bool can_suppress_pre = cache_on && !g_has_detached_host_collider && !was_physics_dirty && rigid &&
                                  rb->accounted_version != 0 && before == rb->accounted_version &&
                                  subtree_is_self_owned(rb, t);
    Vector3 new_lp{};
    if (write_pos) {
        ensure_world_pose_local();
        const float z = std::isfinite(world_pos.z) ? world_pos.z : 0.0f;
        const Vector3 world_target{p.x, p.y, z};
        if (unparented_plain) {
            new_lp = world_target;
        } else if (pure_trans_fast) {
            new_lp = pure_trans_local_pos(world_target, pc);
        } else {
            new_lp = t->parent ? t->parent->inverse_transform_point(world_target) : world_target;
        }
    }
    Quaternion raw_lr{};
    bool direct_z_rot = false;
    if (write_rot) {
        ensure_world_pose_local();
        Quaternion target_world_rot;
        if (world_rot.x == 0.0f && world_rot.y == 0.0f && std::isfinite(next_angle)) {
            const detmath::SinCos h = detmath::sincos(next_angle * 0.5f);
            target_world_rot = {0.0f, 0.0f, h.s, h.c};
            direct_z_rot = true;
        } else if (std::isfinite(now.angle)) {
            const detmath::SinCos h = detmath::sincos(delta * 0.5f);
            const Quaternion q{0, 0, h.s, h.c};
            target_world_rot = q * world_rot;
        } else {
            const detmath::SinCos h = detmath::sincos(next_angle * 0.5f);
            target_world_rot = {0.0f, 0.0f, h.s, h.c};
            direct_z_rot = std::isfinite(next_angle);
        }
        if (unparented_plain || pure_trans_fast) {
            raw_lr = target_world_rot;
        } else {
            if (t->parent && t->parent->parent && !(t->parent->world_cache_flags_ & Transform::kWorldPoseValid))
                t->parent->ensure_world_pose();
            raw_lr = t->local_rotation_from_world(target_world_rot);
        }
    }
    const bool changed = (write_pos || write_rot)
                             ? t->set_local_pose(write_pos, new_lp, write_rot, raw_lr, can_suppress_pre)
                             : false;
    const uint64_t after = std::max(before, t->transform_version);
    const Pose next_visual{p.x, p.y, next_angle};
    Pose after_pose;
    if (!changed) {
        after_pose = now;
    } else if (unparented_plain) {
        if (!write_rot) {
            after_pose = {t->local_position.x, t->local_position.y, now.angle};
        } else if (direct_z_rot) {
            after_pose = {t->local_position.x, t->local_position.y, next_angle};
        } else {
            after_pose = pose_from_world(t->local_position, t->local_rotation);
        }
    } else if (pure_trans_fast) {
        const Vector3 ap = pure_trans_world_pos(t->local_position, pc);
        if (!write_rot) {
            after_pose = {ap.x, ap.y, now.angle};
        } else if (direct_z_rot) {
            after_pose = {ap.x, ap.y, next_angle};
        } else {
            const Quaternion ar{t->local_rotation.x + 0.0f, t->local_rotation.y + 0.0f,
                                t->local_rotation.z + 0.0f, t->local_rotation.w + 0.0f};
            after_pose = pose_from_world(ap, ar);
        }
    } else if (!write_rot) {
        const Vector3 ap = t->position();
        after_pose = {ap.x, ap.y, now.angle};
    } else {
        after_pose = transform_pose(t);
    }
    const bool post_aligned = pose_is_finite(after_pose) && pose_is_finite(next_visual) &&
                              std::fabs(after_pose.x - next_visual.x) <= 1e-5f &&
                              std::fabs(after_pose.y - next_visual.y) <= 1e-5f;
    const bool own = rigid && rb->accounted_version != 0 && before == rb->accounted_version && post_aligned;
    rb->interp_displayed = true;
    rb->interp_displayed_pose = next_visual;
    rb->synced_transform_pose = after_pose;
    rb->has_synced_transform_pose = pose_is_finite(after_pose);
    rb->interp_written_version = own ? after : 0;
    g_any_interp_displayed = true;
    if (own) {
        rb->accounted_version = after;
        rb->synced_transform_version = after;
    } else {
        rb->written_version = 0;
        rb->accounted_version = 0;
        rb->has_synced_body_basis = false;
    }
    const bool suppressed_in_write = can_suppress_pre && changed;
    const bool suppress_dirty = can_suppress_pre && own;
    if (!suppress_dirty && (suppressed_in_write || !own)) t->mark_physics_dirty();
    return (write_pos || write_rot) ? t : nullptr;
}

// Clears displayed interpolation state without writing the physical pose back to Transform.
// Invalidates synced_transform_pose and version caches and dirties Transform so the next pose_sync()
// reconciles Transform and b2Body (moving b2Body to Transform's pose instead of baking a stale collider offset).
void clear_interp_display(Rigidbody2D* rb) {
    const bool was_displayed = rb->interp_displayed;
    rb->interp_valid = false;
    rb->interp_displayed = false;
    rb->interp_written_version = 0;
    if (was_displayed) {
        rb->has_synced_transform_pose = false;
        rb->synced_transform_version = 0;
        rb->written_version = 0;
        rb->accounted_version = 0;
        rb->has_synced_body_basis = false;
        if (Transform* t = transform_of(rb)) t->mark_physics_dirty();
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
        const size_t n = hull.size();
        if (n < 3 || n > size_t(b2_maxPolygonVertices) || geom::signed_area(hull) < min_area) return false;
        b2Hull bh{};
        bh.count = int32(n);
        for (size_t i = 0; i < n; i++) {
            if (!std::isfinite(hull[i].x) || !std::isfinite(hull[i].y)) return false;
            bh.points[i] = {hull[i].x, hull[i].y};
        }
        // Construct b2Hull directly and call b2PolygonShape::Set(const b2Hull&) instead of Set(v, n) so Box2D 2.4.2's
        // 4*b2_linearSlop (0.02) b2ComputeHull weld doesn't drop thin valid walls, boxes, or capsule center rectangles
        // that Box2D 2.3 / Unity accept (welding at 0.5*b2_linearSlop = 0.0025). Validate every precondition Box2D's
        // Set(const b2Hull&), ComputeCentroid, and ComputeMass assert in float32 (shifted by v[0] to match Box2D).
        float f32_area = 0.0f;
        const b2Vec2 origin = bh.points[0];
        for (size_t i = 0; i < n; i++) {
            const b2Vec2 a = bh.points[i];
            const b2Vec2 b = bh.points[(i + 1) % n];
            const b2Vec2 c = bh.points[(i + 2) % n];
            const b2Vec2 edge = b - a;
            if (!(edge.LengthSquared() > b2_epsilon * b2_epsilon)) return false;
            if (!(b2Cross(edge, c - b) > 0.0f)) return false;
            if (i > 0 && i + 1 < n) f32_area += 0.5f * b2Cross(a - origin, b - origin);
        }
        if (!(f32_area > b2_epsilon) || !std::isfinite(f32_area)) return false;
        auto s = std::make_unique<b2PolygonShape>();
        s->Set(bh);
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
            std::vector<geom::Path> pieces;
            {
                static profile::Counter* p_decompose = nullptr;
                profile::Scope timed(physics_counter(p_decompose, "physics2d: polygon decompose"));
                pieces = geom::decompose(paths, b2_maxPolygonVertices, weld, min_area, &st);
            }
            for (const geom::Path& piece : pieces)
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
    if (c->step_idx >= 0) invalidate_step_cols();
    remove_shape_dirty_collider(c);
    c->step_idx = -1;
    c->error_state = ColliderErrorState::None;
    c->built_pose_valid = false;
    c->synced_transform_version = 0;
    c->synced_host_pose_seq = 0;
    c->synced_go_id = 0;
    c->trigger_cache.valid = false;
    c->trigger_cache.aabb_valid = false;  // as build_step_cols leaves a collider out of the world
    if (c->multi_fixture) g_multi_fixture_layers_dirty = true;
    c->multi_fixture = false;
    c->reach = -1.0f;
    c->all_polygons = false;
    if (!c->host) {
        c->fixtures.clear();
        return;
    }
    g_live_dirty = true;
    invalidate_step_cols();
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

void validate_host_body_basis(Rigidbody2D* rb, const Pose& host_pose) {
    // Fixtures bake relative_to(host_pose, w). If host_pose does not exactly match body_t's current
    // pose or body_t's unrotated linear basis differs from synced_body_basis, invalidate the basis cache
    // so the next sync_body_pose() bumps collider_pose_seq and rebuilds this collider once synced catches up.
    if (!rb->has_synced_body_basis) return;
    const Transform* body_t = transform_of(rb);
    if (!rb->has_synced || !body_t) {
        rb->has_synced_body_basis = false;
        return;
    }
    const Pose bp = transform_pose(body_t);
    if (bp.x != host_pose.x || bp.y != host_pose.y || bp.angle != host_pose.angle) {
        rb->has_synced_body_basis = false;
        return;
    }
    Affine bw;
    Vector2 col_z;
    world_affine_and_z(body_t, bw, col_z);
    float basis[6];
    unrotated_linear_basis(bw, col_z, bp.angle, basis);
    if (basis[0] != rb->synced_body_basis[0] || basis[1] != rb->synced_body_basis[1] ||
        basis[2] != rb->synced_body_basis[2] || basis[3] != rb->synced_body_basis[3] ||
        basis[4] != rb->synced_body_basis[4] || basis[5] != rb->synced_body_basis[5]) {
        rb->has_synced_body_basis = false;
    }
}

void populate_fixtures(Collider2D* c, Rigidbody2D* rb, const Affine& w, const Pose& host_pose) {
    const bool pose_valid = pose_is_finite(host_pose) && affine_is_finite(w);
    const Affine rel = pose_valid ? relative_to(host_pose, w) : Affine{};
    const bool rel_valid = pose_valid && affine_is_finite(rel);
    c->built_relative = rel;
    c->built_version = c->shape_version;
    c->built_layer = c->game_object->layer;
    c->attached_id = rb ? rb->instance_id : 0;
    c->synced_go_id = c->game_object ? c->game_object->instance_id : 0;
    c->build_seq++;
    c->synced_transform_version = 0;
    c->synced_host_pose_seq = 0;
    c->trigger_cache.valid = false;
    c->trigger_cache.aabb_valid = false;
    resolve_material(c, rb);
    bool any_dropped = false;
    bool any_aabb_invalid = false;
    std::vector<Shape> shapes;
    if (rel_valid) make_shapes(c, c->built_relative, shapes, &any_dropped);
    const bool dynamic = c->host->GetType() == b2_dynamicBody;
    const b2Transform& host_xf = c->host->GetTransform();
    for (const Shape& s : shapes) {
        bool aabbs_valid = true;
        for (int32 ci = 0; ci < s.shape->GetChildCount(); ci++) {
            b2AABB aabb;
            s.shape->ComputeAABB(&aabb, host_xf, ci);
            if (!aabb.IsValid()) {
                aabbs_valid = false;
                break;
            }
        }
        if (!aabbs_valid) {
            any_dropped = true;
            any_aabb_invalid = true;
            continue;
        }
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
    c->built_pose_valid = rel_valid && !any_aabb_invalid;
    if (c->class_id == ClassID::CompositeCollider2D) {
        c->error_state = ColliderErrorState::None;
    } else if (c->fixtures.empty()) {
        c->error_state = ColliderErrorState::NoShapes;
    } else if (any_dropped) {
        c->error_state = ColliderErrorState::RemovedShapes;
    } else {
        c->error_state = ColliderErrorState::None;
    }
    c->multi_fixture =
        c->fixtures.size() > 1 || (c->fixtures.size() == 1 && c->fixtures[0]->GetShape()->GetChildCount() > 1);
    if (c->multi_fixture) g_multi_fixture_layers_dirty = true;
    c->reach = collider_reach(c);
    c->all_polygons = !c->fixtures.empty();
    for (const b2Fixture* f : c->fixtures)
        if (f->GetShape()->GetType() != b2Shape::e_polygon) c->all_polygons = false;
    if (dynamic && rb) apply_mass(rb);
}

void build_fixtures(Collider2D* c, Rigidbody2D* rb, const KnownPose* known = nullptr) {
    Transform* t = transform_of(c);
    if (!t) return;
    g_live_dirty = true;
    invalidate_step_cols();
    const Affine w = known ? known->world : world_affine(t);
    Pose host_pose;
    if (rb && rb->body) {
        c->host = rb->body;
        c->own_body = false;
        host_pose = rb->interp_displayed ? rb->interp_displayed_pose : rb->synced;
        validate_host_body_basis(rb, host_pose);
    } else {
        host_pose = known && known->has_own_pose ? known->own_pose : transform_pose(t);
        const bool valid_pose = pose_is_finite(host_pose);
        b2BodyDef bd;
        bd.type = b2_staticBody;
        bd.position = valid_pose ? b2Vec2{host_pose.x, host_pose.y} : b2Vec2{0.0f, 0.0f};
        bd.angle = valid_pose ? host_pose.angle : 0.0f;
        c->host = g_world->CreateBody(&bd);
        c->own_body = true;
    }
    populate_fixtures(c, rb, w, host_pose);
    mark_collider_pose_dirty(c);
}

// Rebuilds fixtures for a live collider staying on the same host b2Body without marking the world
// structurally dirty (keeps g_live_dirty / g_pose_full_dirty untouched and reuses own_body).
void rebuild_fixtures_in_place(Collider2D* c, Rigidbody2D* rb, const KnownPose* known = nullptr) {
    Transform* t = transform_of(c);
    const bool same_host =
        t && c->host && ((c->own_body && !(rb && rb->body)) || (!c->own_body && rb && rb->body == c->host));
    if (!same_host) {
        destroy_fixtures(c);
        build_fixtures(c, rb, known);
        return;
    }
    const Affine w = known ? known->world : world_affine(t);
    Pose host_pose;
    if (rb && rb->body) {
        host_pose = rb->interp_displayed ? rb->interp_displayed_pose : rb->synced;
        validate_host_body_basis(rb, host_pose);
    } else {
        host_pose = known && known->has_own_pose ? known->own_pose : transform_pose(t);
    }
    const int32_t old_step_idx = c->step_idx;
    if (c->multi_fixture) g_multi_fixture_layers_dirty = true;
    c->step_idx = -1;
    c->error_state = ColliderErrorState::None;
    c->multi_fixture = false;
    c->reach = -1.0f;
    c->all_polygons = false;
    for (b2Fixture* f : c->fixtures) c->host->DestroyFixture(f);
    c->fixtures.clear();
    if (c->own_body && pose_is_finite(host_pose)) c->host->SetTransform({host_pose.x, host_pose.y}, host_pose.angle);
    populate_fixtures(c, rb, w, host_pose);
    if (g_step_cols_valid) {
        if (old_step_idx >= 0 && size_t(old_step_idx) < g_step_cols.size() && !c->fixtures.empty() &&
            c->host->IsEnabled()) {
            StepCol& sc = g_step_cols[size_t(old_step_idx)];
            GameObject* go = c->game_object;
            const uint8_t layer = uint8_t((go ? go->layer : 0) & 31);
            const uint32_t inc = c->include_layers | (rb ? rb->include_layers : 0u);
            const uint32_t exc = c->exclude_layers | (rb ? rb->exclude_layers : 0u);
            if (sc.col == c && sc.host == c->host && sc.own_body == c->own_body && sc.layer == layer &&
                sc.is_trigger == c->is_trigger && sc.priority == c->layer_override_priority &&
                sc.include_layers == inc && sc.exclude_layers == exc) {
                c->step_idx = old_step_idx;
                sc.multi_fixture = c->multi_fixture;
                sc.aabb_ready = false;
                if (!sc.moving) mark_step_col_dirty(c);
            } else {
                invalidate_step_cols();
            }
        } else {
            invalidate_step_cols();
        }
    }
}

// --- Bodies -----------------------------------------------------------------------------------------------------

void apply_body_settings(Rigidbody2D* rb) {
    b2Body* b = rb->body;
    if (!b) return;
    if (b->GetType() != box2d_type(rb)) {
        b->SetType(box2d_type(rb));
        invalidate_step_cols();
    }
    b->SetLinearDamping(rb->linear_damping);
    b->SetAngularDamping(rb->angular_damping);
    b->SetGravityScale(rb->gravity_scale);
    b->SetFixedRotation((rb->constraints & 4) != 0);
    b->SetBullet(rb->collision_detection == 1);
    b->SetSleepingAllowed(rb->sleep_mode != 0);
    if (b->IsEnabled() != rb->simulated) {
        b->SetEnabled(rb->simulated);
        g_multi_fixture_layers_dirty = true;
        invalidate_step_cols();
    }
    apply_mass(rb);
}

void create_body(Rigidbody2D* rb) {
    Transform* t = transform_of(rb);
    if (!t) return;
    const Pose p = transform_pose(t);
    const bool valid_p = pose_is_finite(p);
    b2BodyDef bd;
    bd.type = box2d_type(rb);
    bd.position = valid_p ? b2Vec2{p.x, p.y} : b2Vec2{0.0f, 0.0f};
    bd.angle = valid_p ? p.angle : 0.0f;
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
    invalidate_step_cols();
    g_joints_dirty = true;
    rb->synced = p;
    rb->synced_go_id = rb->game_object ? rb->game_object->instance_id : 0;
    rb->has_synced = true;
    rb->synced_transform_pose = p;
    rb->has_synced_transform_pose = valid_p;
    rb->synced_transform_version = 0;
    rb->synced_pose_seq++;
    rb->written_version = 0;
    rb->accounted_version = 0;
    rb->pose_written_version = 0;
    rb->has_synced_body_basis = false;
    rb->joint_anchor_version = 0;
    rb->subtree_check_live_gen = 0;
    rb->parent_chain.valid = false;
    rb->collider_pose_seq++;
    if (t->physics_subtree_count > 0) t->mark_physics_dirty();
    else g_pose_full_dirty = true;
    rb->interp_valid = false;
    rb->interp_displayed = false;
    rb->interp_written_version = 0;
    rb->body_pose_dirty = false;
    rb->step_driver_serial = 0;
    rb->step_moved_pos = false;
    rb->step_moved_rot = false;
    rb->step_held = false;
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
    rb->has_live_joint = false;
    rb->has_synced_joint_basis = false;
    rb->joint_anchor_version = 0;
    rb->has_synced_body_basis = false;
    rb->subtree_check_live_gen = 0;
    rb->parent_chain.valid = false;
    rb->synced_go_id = 0;
    g_live_dirty = true;
    invalidate_step_cols();
    g_joints_dirty = true;
    rb->interp_valid = false;  // as write_pose leaves a body out of the world
    rb->interp_displayed = false;
    rb->interp_written_version = 0;
    rb->body_pose_dirty = false;
    rb->step_driver_serial = 0;
    rb->step_moved_pos = false;
    rb->step_moved_rot = false;
    rb->step_held = false;
    rb->has_synced = false;
    rb->has_synced_transform_pose = false;
    rb->synced_transform_version = 0;
    rb->synced_pose_seq++;
    rb->written_version = 0;
    rb->accounted_version = 0;
    rb->pose_written_version = 0;
    rb->collider_pose_seq++;
}

bool body_wanted(const Rigidbody2D* rb) {
    return scene_object(rb) && !rb->destroying && player::active_in_hierarchy(rb->game_object);
}

bool collider_wanted(const Collider2D* c) {
    return scene_object(c) && !c->destroying && !c->doomed && c->enabled &&
           player::active_in_hierarchy(c->game_object);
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

// The bodies and colliders on `go` and below it (and whether any Joint2D is present).
void collect(GameObject* go, std::vector<Rigidbody2D*>& bodies, std::vector<Collider2D*>& colliders,
             bool& found_joint) {
    if (!go || !alive(go)) return;
    Transform* t = go->transform();
    if (t && t->physics_subtree_count == 0) return;
    for (Component* comp : go->components) {
        if (!comp || !alive(comp)) continue;
        if (comp->class_id == ClassID::Rigidbody2D) bodies.push_back(static_cast<Rigidbody2D*>(comp));
        else if (is_collider(comp->class_id)) colliders.push_back(static_cast<Collider2D*>(comp));
        else if (class_is_joint2d_base(comp->class_id)) found_joint = true;
    }
    if (t)
        for (Transform* ch : t->children)
            if (ch && ch->physics_subtree_count > 0) collect(ch->game_object, bodies, colliders, found_joint);
}

// Bodies and colliders join or leave the world as they became active or inactive: all of them after a full mark,
// else only those under the GameObjects marked and the components new or re-hosted since the last sync.
void structural() {
    if (g_dirty_all) {
        g_dirty_all = false;
        g_joints_dirty = true;
        g_pose_full_dirty = true;
        g_dirty_roots.clear();
        g_pending.clear();
        for (Rigidbody2D* rb : std::vector<Rigidbody2D*>(g_bodies)) update_body(rb);
        for (Collider2D* c : std::vector<Collider2D*>(g_colliders)) update_collider(c);
        g_pending.clear();  // what destroy_body queued is covered by the pass over every collider
        return;
    }
    if (g_dirty_roots.empty() && g_pending.empty()) return;
    bool found_joint = false;
    std::vector<Rigidbody2D*> bodies;
    std::vector<Collider2D*> colliders;
    for (int32_t id : g_dirty_roots) {
        Object* o = find_object(id);
        if (o && o->class_id == ClassID::GameObject)
            collect(static_cast<GameObject*>(o), bodies, colliders, found_joint);
    }
    g_dirty_roots.clear();
    for (Object* o : g_pending) {
        if (!alive(o)) continue;
        if (o->class_id == ClassID::Rigidbody2D) {
            // A body that comes or goes changes which body the colliders under it attach to.
            bodies.push_back(static_cast<Rigidbody2D*>(o));
            collect(static_cast<Rigidbody2D*>(o)->game_object, bodies, colliders, found_joint);
        } else if (is_collider(o->class_id)) {
            colliders.push_back(static_cast<Collider2D*>(o));
        }
    }
    g_pending.clear();
    if (found_joint) g_joints_dirty = true;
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
    j->synced_ver_a = j->synced_ver_b = 0;
    g_joints_dirty = true;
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

inline void compute_unrotated_joint_basis(const Affine& w, float angle, float out[4]) {
    if (angle != 0.0f) {
        const detmath::SinCos sc = detmath::sincos(-angle);
        out[0] = sc.c * w.a - sc.s * w.b;
        out[1] = sc.s * w.a + sc.c * w.b;
        out[2] = sc.c * w.c - sc.s * w.d;
        out[3] = sc.s * w.c + sc.c * w.d;
    } else {
        out[0] = w.a;
        out[1] = w.b;
        out[2] = w.c;
        out[3] = w.d;
    }
}

inline bool joint_basis_differs(const float a[4], const float b[4]) {
    for (int i = 0; i < 4; i++) {
        if (!std::isfinite(a[i]) || !std::isfinite(b[i])) return true;
        if (std::fabs(a[i] - b[i]) > 1e-6f * (1.0f + std::fabs(b[i]))) return true;
    }
    return false;
}

inline uint64_t joint_effective_version(const Rigidbody2D* rb, uint64_t wv) {
    if (!rb || wv == 0 || rb->joint_anchor_version == 0) return wv;
    const uint64_t own_ver = rb->interp_displayed ? rb->interp_written_version : rb->written_version;
    if ((own_ver != 0 && own_ver == wv) || rb->synced_transform_version == wv) return rb->joint_anchor_version;
    return wv;
}

void record_joint_basis(Rigidbody2D* rb, uint64_t version) {
    if (!rb) return;
    const Transform* t = transform_of(rb);
    if (!t) {
        rb->has_synced_joint_basis = false;
        rb->joint_anchor_version = 0;
        return;
    }
    g_joint_basis_recomputes_for_test++;
    const Affine w = world_affine(t);
    const Pose p = transform_pose(t);
    compute_unrotated_joint_basis(w, p.angle, rb->synced_joint_basis);
    rb->has_synced_joint_basis = true;
    rb->joint_anchor_version = version;
}

float finite_or(float v, float fallback = 0.0f) {
    return std::isfinite(v) ? v : fallback;
}

float finite_nonneg(float v, float inf_cap = 1e30f) {
    if (std::isfinite(v)) return std::max(0.0f, v);
    return v > 0.0f ? inf_cap : 0.0f;
}

Vector2 finite_v2(Vector2 v) {
    return {finite_or(v.x), finite_or(v.y)};
}

b2Vec2 finite_vec2(Vector2 v) {
    return {finite_or(v.x), finite_or(v.y)};
}

float sanitize_target_frequency(float v) {
    return (std::isfinite(v) && v > 0.0f) ? std::min(v, 1000000.0f) : 0.0f;
}

// The joint's Box2D anchors from its anchors: in its body's frame, and the connected body's (or the world's).
void joint_anchors(const Joint2D* j, const Rigidbody2D* other, b2Vec2& la, b2Vec2& lb) {
    const Transform* ta = transform_of(j);
    const Transform* tb = other ? transform_of(other) : nullptr;
    const Vector2 raw_a = finite_v2(j->anchor);
    const Vector2 a = ta ? body_anchor(ta, raw_a) : raw_a;
    if (j->class_id == ClassID::TargetJoint2D) {
        la = finite_vec2(a);
        lb = {0.0f, 0.0f};
        return;
    }
    const Vector2 raw_b = finite_v2(j->connected_anchor);
    const Vector2 b = tb ? body_anchor(tb, raw_b) : raw_b;
    la = finite_vec2(a);
    lb = finite_vec2(b);
}

void update_joint_anchors(Joint2D* j, const b2Vec2& la, const b2Vec2& lb) {
    const b2Vec2 safe_a{finite_or(la.x), finite_or(la.y)};
    const b2Vec2 safe_b{finite_or(lb.x), finite_or(lb.y)};
    switch (j->class_id) {
        case ClassID::SpringJoint2D:
            static_cast<b2DistanceJoint*>(j->joint)->SetLocalAnchors(safe_a, safe_b);
            break;
        case ClassID::HingeJoint2D:
            static_cast<b2RevoluteJoint*>(j->joint)->SetLocalAnchors(safe_a, safe_b);
            break;
        case ClassID::TargetJoint2D:
            static_cast<b2MouseJoint*>(j->joint)->SetLocalAnchorB(safe_a);
            break;
        case ClassID::RelativeJoint2D:
            break;
        default:
            break;
    }
}

void apply_joint_params(Joint2D* j) {
    if (!j || !j->joint) return;
    switch (j->class_id) {
        case ClassID::SpringJoint2D: {
            // Unity 6's SpringJoint2D: the spring at frequency and damping ratio, from each step's effective mass
            // (physics2d.cmake's b2DistanceJoint::SetSpringFrequency), free between Box2D's smallest length and
            // b2_huge; rigid at frequency 0.
            auto* dj = static_cast<b2DistanceJoint*>(j->joint);
            const float length = std::max(j->distance, b2_linearSlop);
            if (dj->GetLength() != length) dj->SetLength(length);  // SetLength also clears accumulated impulse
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
            break;
        }
        case ClassID::HingeJoint2D: {
            auto* rj = static_cast<b2RevoluteJoint*>(j->joint);
            rj->SetUseConnectedAnchor(j->use_connected_anchor);
            rj->EnableLimit(j->use_limits);
            const float lmin = finite_or(j->limits_min);
            const float lmax = finite_or(j->limits_max);
            const float lo = std::min(lmin, lmax) * kDeg;
            const float hi = std::max(lmin, lmax) * kDeg;
            rj->SetLimits(lo, hi);
            rj->EnableMotor(j->use_motor);
            rj->SetMotorSpeed(finite_or(j->motor_speed) * kDeg);
            rj->SetMaxMotorTorque(finite_nonneg(j->motor_max_torque));
            break;
        }
        case ClassID::TargetJoint2D: {
            auto* mj = static_cast<b2MouseJoint*>(j->joint);
            mj->SetTarget(finite_vec2(j->target));
            mj->SetMaxForce(finite_nonneg(j->max_force));
            const float freq = sanitize_target_frequency(j->frequency);
            const float damp = finite_nonneg(j->damping_ratio, 0.0f);
            mj->SetSpringFrequency(freq, damp);
            break;
        }
        case ClassID::RelativeJoint2D: {
            auto* mj = static_cast<b2MotorJoint*>(j->joint);
            mj->SetLinearOffset(finite_vec2(j->linear_offset));
            mj->SetAngularOffset(finite_or(j->angular_offset) * kDeg);
            mj->SetMaxForce(finite_nonneg(j->max_force));
            mj->SetMaxTorque(finite_nonneg(j->max_torque));
            mj->SetCorrectionFactor(std::clamp(finite_nonneg(j->correction_scale, 1.0f), 0.0f, 1.0f));
            break;
        }
        default:
            break;
    }
    j->built_params = j->params_version;
}

// Each joint is in the world exactly when it is enabled and active and its required bodies are. A joint whose bodies
// changed (a body left and came back, connectedBody set) or whose enableCollision changed is made again, and auto
// configured again as Unity does when it makes a joint; anchors and per-joint parameters change in place.
void sync_joints(bool check_anchors) {
    // A basis change measured by pose_sync() takes precedence over the transform generation hint.
    const bool force_anchors = std::exchange(g_joint_anchors_dirty, false);
    if (g_joints.empty()) return;
    const bool cache_on = substep_cache_enabled();
    const uint64_t tgen = cache_on ? joint2d_transform_generation() : transform_change_generation();
    const bool transforms_moved = !cache_on || tgen != g_joint_transform_gen;
    if (!g_joints_dirty && !force_anchors && (!check_anchors || !transforms_moved)) return;
    g_joint_transform_gen = tgen;
    if (cache_on && !g_joints_dirty) {
        // Structural state is clean: no inactive joint can become wanted and no live joint's bodies or params changed.
        // Check only live joints whose own or connected body's Transform chain moved since their last anchor check.
        if (g_live_joints.empty()) return;
        const uint64_t epoch = ++g_world_version_epoch;
        for (Joint2D* j : g_live_joints) {
            if (!j->joint || j->class_id == ClassID::RelativeJoint2D) continue;
            const Transform* ta = transform_of(j);
            Rigidbody2D* rb_a =
                j->joint_a ? reinterpret_cast<Rigidbody2D*>(j->joint_a->GetUserData().pointer) : nullptr;
            Rigidbody2D* other = (j->class_id != ClassID::TargetJoint2D && j->connected_body_id &&
                                  j->joint_b && j->joint_b != g_ground)
                                     ? reinterpret_cast<Rigidbody2D*>(j->joint_b->GetUserData().pointer)
                                     : nullptr;
            const Transform* tb = other ? transform_of(other) : nullptr;
            const uint64_t wva = ta ? effective_world_version(ta, epoch) : 0;
            const uint64_t wvb = tb ? effective_world_version(tb, epoch) : 0;
            const uint64_t eff_a = joint_effective_version(rb_a, wva);
            const uint64_t eff_b = joint_effective_version(other, wvb);
            if (eff_a == j->synced_ver_a && eff_b == j->synced_ver_b) continue;
            g_joint_sync_calls_for_test++;
            if (eff_a != j->synced_ver_a && rb_a && eff_a == wva &&
                (!rb_a->has_synced_joint_basis || rb_a->joint_anchor_version != wva))
                record_joint_basis(rb_a, wva);
            if (eff_b != j->synced_ver_b && other && eff_b == wvb &&
                (!other->has_synced_joint_basis || other->joint_anchor_version != wvb))
                record_joint_basis(other, wvb);
            j->synced_ver_a = eff_a;
            j->synced_ver_b = eff_b;
            b2Vec2 la, lb;
            joint_anchors(j, other, la, lb);
            // Beyond rounding: a turning body's anchors come back a few ulps apart.
            const auto differs = [](float u, float v) { return std::fabs(u - v) > 1e-5f * (1 + std::fabs(u)); };
            if (differs(la.x, j->built_anchor_a.x) || differs(la.y, j->built_anchor_a.y) ||
                differs(lb.x, j->built_anchor_b.x) || differs(lb.y, j->built_anchor_b.y)) {
                update_joint_anchors(j, la, lb);
                j->built_anchor_a = {la.x, la.y};
                j->built_anchor_b = {lb.x, lb.y};
                j->joint_a->SetAwake(true);
                j->joint_b->SetAwake(true);
            }
        }
        return;
    }
    g_joint_sync_calls_for_test++;
    g_joints_dirty = false;
    refresh_live();
    for (Rigidbody2D* rb_clear : g_live_bodies) rb_clear->has_live_joint = false;
    g_live_joints.clear();
    const uint64_t epoch = cache_on ? ++g_world_version_epoch : 0;
    for (Joint2D* j : g_joints) {
        Rigidbody2D* rb = nullptr;
        Rigidbody2D* other = nullptr;
        bool want = !j->broken && scene_object(j) && !j->destroying && j->enabled &&
                    player::active_in_hierarchy(j->game_object);
        if (want) {
            rb = body_on(j->game_object);
            want = rb && rb->body;
        }
        if (want && j->class_id != ClassID::TargetJoint2D && j->connected_body_id) {
            other = connected_body(j);
            want = other && other->body && other != rb;
        }
        b2Body* a = want ? rb->body : nullptr;
        b2Body* b = want ? (other ? other->body : ground_body()) : nullptr;
        if (j->joint && (!want || j->joint_a != a || j->joint_b != b || j->built_version != j->config_version))
            destroy_joint(j);
        if (!want) continue;
        const Transform* ta = transform_of(j);
        const Transform* tb = other ? transform_of(other) : nullptr;
        if (ta) ta->watch_joint2d();
        if (tb) tb->watch_joint2d();
        const uint64_t wva = cache_on && ta ? effective_world_version(ta, epoch) : 0;
        const uint64_t wvb = cache_on && tb ? effective_world_version(tb, epoch) : 0;
        const uint64_t eff_a = cache_on ? joint_effective_version(rb, wva) : 0;
        const uint64_t eff_b = cache_on ? joint_effective_version(other, wvb) : 0;
        if (j->joint) {
            g_live_joints.push_back(j);
            rb->has_live_joint = true;
            if (!rb->has_synced_joint_basis || (cache_on && rb->joint_anchor_version != eff_a))
                record_joint_basis(rb, eff_a);
            if (other) {
                other->has_live_joint = true;
                if (!other->has_synced_joint_basis || (cache_on && other->joint_anchor_version != eff_b))
                    record_joint_basis(other, eff_b);
            }
            // In place: what a script set (params_changed), or anchors a Transform's scale/owner changed.
            const bool has_anchors = j->class_id != ClassID::RelativeJoint2D;
            const bool need_anchor_check =
                has_anchors && (!cache_on || eff_a != j->synced_ver_a || eff_b != j->synced_ver_b);
            if (!j->reconfigure && j->built_params == j->params_version && !need_anchor_check) continue;
            const bool by_script = j->built_params != j->params_version;
            if (j->reconfigure) {
                configure_joint(j, true, true);
                j->reconfigure = false;
            }
            bool anchors_moved = false;
            if (has_anchors) {
                b2Vec2 la, lb;
                joint_anchors(j, other, la, lb);
                // Beyond rounding: a turning body's anchors come back a few ulps apart.
                const auto differs = [](float u, float v) { return std::fabs(u - v) > 1e-5f * (1 + std::fabs(u)); };
                anchors_moved = differs(la.x, j->built_anchor_a.x) || differs(la.y, j->built_anchor_a.y) ||
                                differs(lb.x, j->built_anchor_b.x) || differs(lb.y, j->built_anchor_b.y);
                if (anchors_moved) {
                    update_joint_anchors(j, la, lb);
                    j->built_anchor_a = {la.x, la.y};
                    j->built_anchor_b = {lb.x, lb.y};
                }
            }
            if (by_script) apply_joint_params(j);
            if (by_script || anchors_moved) {
                a->SetAwake(true);
                b->SetAwake(true);
            }
            if (cache_on) {
                j->synced_ver_a = eff_a;
                j->synced_ver_b = eff_b;
            }
            continue;
        }
        configure_joint(j, true, true);  // Unity configures a joint when it makes it
        j->reconfigure = false;
        b2Vec2 la{0, 0}, lb{0, 0};
        if (j->class_id != ClassID::RelativeJoint2D) joint_anchors(j, other, la, lb);
        switch (j->class_id) {
            case ClassID::SpringJoint2D: {
                b2DistanceJointDef def;
                def.bodyA = a;
                def.bodyB = b;
                def.localAnchorA = la;
                def.localAnchorB = lb;
                def.collideConnected = j->enable_collision;
                def.length = std::max(j->distance, b2_linearSlop);
                def.minLength = def.maxLength = def.length;
                def.userData.pointer = reinterpret_cast<uintptr_t>(j);
                j->joint = g_world->CreateJoint(&def);
                break;
            }
            case ClassID::HingeJoint2D: {
                b2RevoluteJointDef def;
                def.bodyA = a;
                def.bodyB = b;
                def.localAnchorA = la;
                def.localAnchorB = lb;
                def.referenceAngle = finite_or(b->GetAngle() - a->GetAngle());
                def.collideConnected = j->enable_collision;
                def.enableLimit = j->use_limits;
                const float lmin = finite_or(j->limits_min);
                const float lmax = finite_or(j->limits_max);
                def.lowerAngle = std::min(lmin, lmax) * kDeg;
                def.upperAngle = std::max(lmin, lmax) * kDeg;
                def.enableMotor = j->use_motor;
                def.motorSpeed = finite_or(j->motor_speed) * kDeg;
                def.maxMotorTorque = finite_nonneg(j->motor_max_torque);
                def.userData.pointer = reinterpret_cast<uintptr_t>(j);
                j->joint = g_world->CreateJoint(&def);
                break;
            }
            case ClassID::TargetJoint2D: {
                b2MouseJointDef def;
                def.bodyA = b;  // ground body
                def.bodyB = a;  // attached body
                def.collideConnected = true;
                def.target = finite_vec2(j->target);
                def.maxForce = finite_nonneg(j->max_force);
                def.userData.pointer = reinterpret_cast<uintptr_t>(j);
                j->joint = g_world->CreateJoint(&def);
                if (j->joint) static_cast<b2MouseJoint*>(j->joint)->SetLocalAnchorB(la);
                break;
            }
            case ClassID::RelativeJoint2D: {
                b2MotorJointDef def;
                def.bodyA = b;  // connected body (or ground)
                def.bodyB = a;  // attached body
                def.collideConnected = j->enable_collision;
                def.linearOffset = finite_vec2(j->linear_offset);
                def.angularOffset = finite_or(j->angular_offset) * kDeg;
                def.maxForce = finite_nonneg(j->max_force);
                def.maxTorque = finite_nonneg(j->max_torque);
                def.correctionFactor = std::clamp(finite_nonneg(j->correction_scale, 1.0f), 0.0f, 1.0f);
                def.userData.pointer = reinterpret_cast<uintptr_t>(j);
                j->joint = g_world->CreateJoint(&def);
                break;
            }
            default:
                continue;
        }
        j->joint_a = a;
        j->joint_b = b;
        j->built_anchor_a = {la.x, la.y};
        j->built_anchor_b = {lb.x, lb.y};
        j->built_version = j->config_version;
        if (cache_on) {
            j->synced_ver_a = eff_a;
            j->synced_ver_b = eff_b;
        }
        g_live_joints.push_back(j);
        rb->has_live_joint = true;
        if (!rb->has_synced_joint_basis || (cache_on && rb->joint_anchor_version != eff_a))
            record_joint_basis(rb, eff_a);
        if (other) {
            other->has_live_joint = true;
            if (!other->has_synced_joint_basis || (cache_on && other->joint_anchor_version != eff_b))
                record_joint_basis(other, eff_b);
        }
        apply_joint_params(j);
        if (j->joint && !j->joint->GetCollideConnected()) {
            // Box2D drops the two bodies' contacts itself; the ground's are colliders without a body (joint_separates).
            g_separating_joints++;
            if (b == g_ground) refilter(a);
            g_trigger_cache_dirty = true;
        }
        a->SetAwake(true);
        b->SetAwake(true);
    }
    for (Rigidbody2D* rb_clear : g_live_bodies) {
        if (!rb_clear->has_live_joint && rb_clear->has_synced_joint_basis) {
            rb_clear->has_synced_joint_basis = false;
            rb_clear->joint_anchor_version = 0;
        }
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
        if (!o || !class_is_joint2d_base(o->class_id) || !alive(o)) continue;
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
//
// "Overlap" is the broad phase's: another fixture's fat box against one of this collider's fixture boxes. One tree
// walk over the box around them all finds every candidate, and each is tested against the fixtures' own boxes, so
// the same bodies wake as with a walk per fixture. A polygon collider's pieces are many fixtures (a ring set every
// frame: 29 of them, a walk each, twice a rebuild), and on the Vita the walks cost more than the rest of the rebuild.
void wake_overlapping(Collider2D* c) {
    if (!c->host || !g_world) return;
    static profile::Counter* p_wake = nullptr;
    profile::Scope timed(physics_counter(p_wake, "physics2d: wake overlapping"));
    if (c->host->GetType() != b2_staticBody) c->host->SetAwake(true);
    static std::vector<b2AABB> boxes;
    boxes.clear();
    b2AABB around;
    for (b2Fixture* f : c->fixtures)
        for (int32 i = 0; i < f->GetShape()->GetChildCount(); i++) {
            const b2AABB& box = f->GetAABB(i);
            if (boxes.empty()) around = box;
            else around.Combine(box);
            boxes.push_back(box);
        }
    if (boxes.empty()) return;
    struct Cb {
        const b2BroadPhase* bp;
        const b2Body* self;
        bool QueryCallback(int32 proxy_id) {
            b2Body* b = static_cast<const b2FixtureProxy*>(bp->GetUserData(proxy_id))->fixture->GetBody();
            if (b == self || b->GetType() == b2_staticBody) return true;
            const b2AABB& fat = bp->GetFatAABB(proxy_id);
            for (const b2AABB& box : boxes)
                if (b2TestOverlap(fat, box)) {
                    b->SetAwake(true);
                    break;
                }
            return true;
        }
    } cb{&g_world->GetContactManager().m_broadPhase, c->host};
    cb.bp->Query(&cb, around);
}

// Wakes every non-static body overlapping any fixture on `b` (used when a static Rigidbody2D moves).
void wake_body_overlapping(b2Body* b) {
    if (!b || !g_world) return;
    if (b->GetType() != b2_staticBody) b->SetAwake(true);
    static std::vector<b2AABB> boxes;
    boxes.clear();
    b2AABB around;
    for (b2Fixture* f = b->GetFixtureList(); f; f = f->GetNext())
        for (int32 i = 0; i < f->GetShape()->GetChildCount(); i++) {
            const b2AABB& box = f->GetAABB(i);
            if (boxes.empty()) around = box;
            else around.Combine(box);
            boxes.push_back(box);
        }
    if (boxes.empty()) return;
    struct Cb {
        const b2BroadPhase* bp;
        const b2Body* self;
        bool QueryCallback(int32 proxy_id) {
            b2Body* other = static_cast<const b2FixtureProxy*>(bp->GetUserData(proxy_id))->fixture->GetBody();
            if (other == self || other->GetType() == b2_staticBody) return true;
            const b2AABB& fat = bp->GetFatAABB(proxy_id);
            for (const b2AABB& box : boxes)
                if (b2TestOverlap(fat, box)) {
                    other->SetAwake(true);
                    break;
                }
            return true;
        }
    } cb{&g_world->GetContactManager().m_broadPhase, b};
    cb.bp->Query(&cb, around);
}

// A collider's fixtures made again for its new shape, waking what its old and new shapes touch.
void rebuild_shape(Collider2D* c) {
    if (!c->host || !g_world) return;
    static profile::Counter* p_rebuild_shape = nullptr;
    profile::Scope timed(physics_counter(p_rebuild_shape, "physics2d: shape rebuild"));
    wake_overlapping(c);
    Rigidbody2D* rb = rigidbody_of(c);
    rebuild_fixtures_in_place(c, rb);
    wake_overlapping(c);
}

// Colliders whose shape changed without a rebuild yet (an animated hitbox), by instance id.
std::vector<int32_t> g_shape_pending;

void sync_body_pose(Rigidbody2D* rb, uint64_t epoch, bool cache_on) {
    if (!rb || !rb->body) return;
    Transform* t = transform_of(rb);
    if (!t) return;
    const uint64_t wv = cache_on ? effective_world_version(t, epoch) : 0;
    if (cache_on) rb->collider_version_epoch = epoch;
    if (cache_on && rb->has_synced && rb->synced_transform_version == wv) {
        rb->accounted_version = wv;
        return;
    }
    // Moved only by the body's own writes since (write_pose): the Transform shows the synced pose, so there is
    // nothing to set. Its colliders keep comparing the version from before the writes (collider_version) and
    // collider_pose_seq: the body and its Transforms moved together, so where they sit on the body is the same.
    if (cache_on && !rb->interp_displayed && rb->has_synced && rb->written_version != 0 && rb->written_version == wv) {
        rb->synced_transform_version = wv;
        return;
    }
    if (cache_on && rb->interp_displayed && rb->interp_written_version != 0 && rb->interp_written_version == wv) {
        rb->synced_transform_version = wv;
        rb->accounted_version = wv;
        return;
    }
    Pose p;
    Affine w;
    Vector2 col_z{0.0f, 0.0f};
    bool have_w = false;
    if (!t->parent && t->class_id == ClassID::Transform) {
        const Quaternion& r = t->local_rotation;
        if (r.x == 0.0f && r.y == 0.0f && r.z == 0.0f && !std::isnan(r.w) && r.w != 0.0f) {
            p = {t->local_position.x, t->local_position.y, 0.0f};
            w = {t->local_scale.x, 0.0f, 0.0f, t->local_scale.y, t->local_position.x, t->local_position.y};
            have_w = true;
        } else {
            p = transform_pose(t);
        }
    } else {
        p = transform_pose(t);
    }
    if (cache_on && !have_w) {
        world_affine_and_z(t, w, col_z);
        have_w = true;
    }
    float basis[6];
    bool have_basis = false;
    if (cache_on && rb->has_live_joint) {
        unrotated_linear_basis(w, col_z, p.angle, basis);
        have_basis = true;
        if (!rb->has_synced_joint_basis || rb->joint_anchor_version == 0 ||
            joint_basis_differs(basis, rb->synced_joint_basis)) {
            g_joint_anchors_dirty = true;
            rb->synced_joint_basis[0] = basis[0];
            rb->synced_joint_basis[1] = basis[1];
            rb->synced_joint_basis[2] = basis[2];
            rb->synced_joint_basis[3] = basis[3];
            rb->has_synced_joint_basis = true;
            rb->joint_anchor_version = wv;
        }
    }
    const bool was_synced = rb->has_synced;
    if (!pose_is_finite(p)) {
        if (!was_synced || pose_is_finite(rb->synced)) {
            rb->synced = p;
            rb->has_synced = true;
            rb->has_synced_transform_pose = false;
            rb->has_synced_body_basis = false;
            rb->synced_pose_seq++;
            rb->collider_pose_seq++;
            rb->collider_version = wv;
            rb->interp_valid = false;
            rb->interp_displayed = false;
            rb->interp_written_version = 0;
            rb->pose_written_version = 0;
            rb->body_pose_dirty = false;
        }
        if (cache_on) {
            rb->synced_transform_version = wv;
            rb->accounted_version = wv;
        }
        rb->synced_go_id = rb->game_object ? rb->game_object->instance_id : 0;
        return;
    }
    // Compare against the last observed transform_pose(t) (synced_transform_pose) so genuine external Transform
    // edits of any size — even tiny moves at x=32768 — move the body via SetTransform instead of being swallowed
    // by a loose coordinate tolerance, while unchanged parented/visual/skipped-write Transforms stay bit-exact.
    // When synced_transform_pose was invalidated (e.g. displayed interpolation cleared without restoring the
    // physical pose), fall back to comparing against rb->synced so b2Body reconciles to Transform cleanly.
    const bool moved_body =
        !was_synced || !pose_is_finite(rb->synced) ||
        transform_pose_changed(p, rb->has_synced_transform_pose ? rb->synced_transform_pose : rb->synced);
    if (moved_body) {
        const bool is_static = rb->body->GetType() == b2_staticBody;
        if (is_static) wake_body_overlapping(rb->body);
        rb->body->SetTransform({p.x, p.y}, p.angle);
        if (is_static) {
            wake_body_overlapping(rb->body);
            mark_body_step_cols_dirty(rb->body);
        } else {
            rb->body->SetAwake(true);
        }
        rb->synced = p;
        rb->has_synced = true;
        rb->synced_transform_pose = p;
        rb->has_synced_transform_pose = true;
        rb->synced_pose_seq++;
        rb->interp_valid = false;
        rb->interp_displayed = false;
        rb->interp_written_version = 0;
        rb->pose_written_version = 0;
        rb->body_pose_dirty = false;
    } else if (!rb->has_synced_transform_pose) {
        rb->synced_transform_pose = p;
        rb->has_synced_transform_pose = true;
    }
    if (cache_on) {
        // Only skip collider pose rechecks when the body pose exactly matches Transform's world pose
        // (either SetTransform just updated rb->synced to p, or p was already identical to the active host pose).
        const Pose& active_host = rb->interp_displayed ? rb->interp_displayed_pose : rb->synced;
        const bool pose_exact =
            moved_body || (p.x == active_host.x && p.y == active_host.y && p.angle == active_host.angle);
        if (!pose_exact) {
            rb->has_synced_body_basis = false;
            rb->collider_pose_seq++;
            rb->collider_version = wv;
        } else {
            if (!have_basis) unrotated_linear_basis(w, col_z, p.angle, basis);
            const bool basis_changed = !was_synced || !rb->has_synced_body_basis ||
                                       basis[0] != rb->synced_body_basis[0] || basis[1] != rb->synced_body_basis[1] ||
                                       basis[2] != rb->synced_body_basis[2] || basis[3] != rb->synced_body_basis[3] ||
                                       basis[4] != rb->synced_body_basis[4] || basis[5] != rb->synced_body_basis[5];
            if (basis_changed) {
                rb->synced_body_basis[0] = basis[0];
                rb->synced_body_basis[1] = basis[1];
                rb->synced_body_basis[2] = basis[2];
                rb->synced_body_basis[3] = basis[3];
                rb->synced_body_basis[4] = basis[4];
                rb->synced_body_basis[5] = basis[5];
                rb->has_synced_body_basis = true;
                rb->collider_pose_seq++;
                rb->collider_version = wv;
            }
        }
        rb->synced_transform_version = wv;
        rb->accounted_version = wv;
    } else {
        rb->has_synced_body_basis = false;
        rb->collider_pose_seq++;
    }
    rb->synced_go_id = rb->game_object ? rb->game_object->instance_id : 0;
}

// True when `rel` produces the exact same Box2D fixture geometry in host-body local space as `built`
// (within `affine_differs`'s relative tolerance), e.g. X/Y scale flips on a centered box/capsule or
// spinning a centered circle. Forces a rebuild whenever any dimension on `rel` or `built` is within
// 5*b2_linearSlop (0.025) of Box2D's hull-welding / zero-radius / capsule-degeneracy thresholds, and
// bounds box half-edge matching by the minimum altitude so sheared high-aspect boxes never drift across
// collinearity. Comparing against `c->built_relative` (never overwriting it when skipped) prevents drift.
bool shape_pose_equivalent(const Collider2D* c, const Affine& rel, const Affine& built) {
    if (c->fixtures.empty() || c->error_state != ColliderErrorState::None || c->used_by_effector) return false;
    // A solid fixture on a dynamic body contributes to Box2D's m_sweep.localCenter; require exact center
    // equality there so flipping a tiny non-zero serialized offset (e.g. 1e-8) cannot shift localCenter
    // and perturb integrated body positions by an ULP. Triggers and static/kinematic bodies have zero
    // mass contribution and use affine_differs's standard 1e-5 tolerance.
    const bool dynamic_solid = !c->is_trigger && c->host && c->host->GetType() == b2_dynamicBody;
    auto center_matches = [&](Vector2 u, Vector2 v) {
        if (dynamic_solid) return std::isfinite(u.x) && std::isfinite(u.y) && u.x == v.x && u.y == v.y;
        return pose_vec2_close(u, v);
    };
    // geom::convex_hull welds at 0.5*b2_linearSlop (0.0025), requires signed area >= b2_linearSlop^2 (2.5e-5), and
    // capsules degenerate to a circle at half <= b2_linearSlop (0.005); never skip rebuilds within 2*b2_linearSlop
    // (0.01) of those thresholds.
    constexpr float kHullBoundaryMargin = 2.0f * b2_linearSlop;
    constexpr float kAreaBoundaryMargin = 4.0f * b2_linearSlop * b2_linearSlop;
    switch (c->class_id) {
        case ClassID::CircleCollider2D: {
            if (!center_matches(rel.apply(c->offset), built.apply(c->offset))) return false;
            const float r_new = c->radius * std::max(scale_of(rel, true), scale_of(rel, false));
            const float r_old = c->radius * std::max(scale_of(built, true), scale_of(built, false));
            if (!(r_new > kHullBoundaryMargin) || !(r_old > kHullBoundaryMargin)) return false;
            return pose_positive_rel_close(r_new, r_old);
        }
        case ClassID::BoxCollider2D: {
            if (!center_matches(rel.apply(c->offset), built.apply(c->offset))) return false;
            const float hx = c->size.x * 0.5f, hy = c->size.y * 0.5f;
            const Vector2 u_new{rel.a * hx, rel.b * hx}, v_new{rel.c * hy, rel.d * hy};
            const Vector2 u_old{built.a * hx, built.b * hx}, v_old{built.c * hy, built.d * hy};
            const float lu_new = detmath::hypot(u_new.x, u_new.y);
            const float lv_new = detmath::hypot(v_new.x, v_new.y);
            const float lu_old = detmath::hypot(u_old.x, u_old.y);
            const float lv_old = detmath::hypot(v_old.x, v_old.y);
            const float area_new = 4.0f * std::fabs(u_new.x * v_new.y - u_new.y * v_new.x);
            const float area_old = 4.0f * std::fabs(u_old.x * v_old.y - u_old.y * v_old.x);
            if (!(lu_new > 0.0f) || !(lv_new > 0.0f) || !(area_new > kAreaBoundaryMargin) || !std::isfinite(area_new) ||
                !(lu_old > 0.0f) || !(lv_old > 0.0f) || !(area_old > kAreaBoundaryMargin) || !std::isfinite(area_old))
                return false;
            const float alt_u_new = area_new / (2.0f * lv_new);
            const float alt_v_new = area_new / (2.0f * lu_new);
            const float alt_u_old = area_old / (2.0f * lv_old);
            const float alt_v_old = area_old / (2.0f * lu_old);
            const float min_width_new = std::min({2.0f * lu_new, 2.0f * lv_new, alt_u_new, alt_v_new});
            const float min_width_old = std::min({2.0f * lu_old, 2.0f * lv_old, alt_u_old, alt_v_old});
            if (!(min_width_new > kHullBoundaryMargin) || !(min_width_old > kHullBoundaryMargin)) return false;
            // Bound half-edge tolerance by the minimum altitude/half-edge, never by a long sheared edge.
            const float tol = 1e-5f * std::min({lu_old, lv_old, alt_u_old, alt_v_old});
            const bool direct = pose_vec2_within_up_to_sign(u_new, u_old, tol) &&
                                pose_vec2_within_up_to_sign(v_new, v_old, tol);
            const bool swapped = pose_vec2_within_up_to_sign(u_new, v_old, tol) &&
                                 pose_vec2_within_up_to_sign(v_new, u_old, tol);
            if (!direct && !swapped) return false;
            if (c->edge_radius > 0.0f) {
                const float er_new = c->edge_radius * std::max(scale_of(rel, true), scale_of(rel, false));
                const float er_old = c->edge_radius * std::max(scale_of(built, true), scale_of(built, false));
                if (!pose_positive_rel_close(er_new, er_old)) return false;
            }
            return true;
        }
        case ClassID::CapsuleCollider2D: {
            if (!center_matches(rel.apply(c->offset), built.apply(c->offset))) return false;
            const float sx_new = scale_of(rel, true), sy_new = scale_of(rel, false);
            const float sx_old = scale_of(built, true), sy_old = scale_of(built, false);
            const bool vertical = c->direction == 0;
            const float w_new = std::fabs(c->size.x) * sx_new, h_new = std::fabs(c->size.y) * sy_new;
            const float w_old = std::fabs(c->size.x) * sx_old, h_old = std::fabs(c->size.y) * sy_old;
            const float r_new = (vertical ? w_new : h_new) * 0.5f;
            const float r_old = (vertical ? w_old : h_old) * 0.5f;
            if (!(2.0f * r_new > kHullBoundaryMargin) || !(2.0f * r_old > kHullBoundaryMargin)) return false;
            const float half_new = std::max(0.0f, (vertical ? h_new : w_new) * 0.5f - r_new);
            const float half_old = std::max(0.0f, (vertical ? h_old : w_old) * 0.5f - r_old);
            const bool deg_new = half_new <= b2_linearSlop;
            const bool deg_old = half_old <= b2_linearSlop;
            if (deg_new != deg_old) return false;
            if (deg_new) {
                if (half_new > 0.5f * b2_linearSlop || half_old > 0.5f * b2_linearSlop) return false;
                return pose_positive_rel_close(r_new, r_old);
            }
            if (!(half_new > kHullBoundaryMargin) || !(half_old > kHullBoundaryMargin)) return false;
            if (!pose_positive_rel_close(r_new, r_old)) return false;
            if (!pose_positive_rel_close(half_new, half_old)) return false;
            Vector2 axis_new = vertical ? Vector2{rel.c, rel.d} : Vector2{rel.a, rel.b};
            Vector2 axis_old = vertical ? Vector2{built.c, built.d} : Vector2{built.a, built.b};
            const float len_new = detmath::hypot(axis_new.x, axis_new.y);
            const float len_old = detmath::hypot(axis_old.x, axis_old.y);
            if (!(len_new > 0.0f) || !(len_old > 0.0f)) return false;
            axis_new = {axis_new.x / len_new, axis_new.y / len_new};
            axis_old = {axis_old.x / len_old, axis_old.y / len_old};
            return pose_vec2_within_up_to_sign(axis_new, axis_old, 1e-5f);
        }
        default:
            return false;
    }
}

void sync_collider_pose(Collider2D* c, uint64_t epoch, bool cache_on, bool incremental) {
    if (!c || !c->host) return;
    Transform* t = transform_of(c);
    if (!t) return;
    Rigidbody2D* rb = nullptr;
    if (!c->own_body) {
        rb = rigidbody_of(c);
        if (!rb) return;
        // In an incremental pass, a child collider can be dirtied without its ancestor Rigidbody2D moving;
        // refresh the host body's collider_version_epoch so `body_seen` matches a full scan.
        if (incremental && cache_on && rb->collider_version_epoch != epoch) sync_body_pose(rb, epoch, cache_on);
    }
    // Under a body, the world version is the greater of the Transforms' below the body (walked once here, for the
    // kept walk too) and the body's Transform's (already worked out this pass, by the loop over the bodies).
    const Transform* body_t = rb ? transform_of(rb) : nullptr;
    uint64_t below_version = 0;
    const bool below = cache_on && below_body_version(t, body_t, below_version);
    // The body's version as its colliders see it: its own writes left out, when the loop above saw it this pass.
    const bool body_seen = cache_on && rb && rb->collider_version_epoch == epoch;
    const uint64_t wv = !cache_on                   ? 0
                        : below && body_seen        ? std::max(below_version, rb->collider_version)
                        : below                     ? std::max(below_version, effective_world_version(body_t, epoch))
                        : body_seen && t == body_t ? rb->collider_version
                                                    : effective_world_version(t, epoch);
    // Only a collider on the body (its Transform or one below it) moves with the body's own writes: one whose body
    // is no longer above it (until the structural pass moves it) is checked whenever the body moves.
    const bool rides_body = body_seen && (below || t == body_t);
    if (!incremental && rb && body_t && !below && t != body_t && !t->is_child_of(body_t))
        g_has_detached_host_collider = true;
    const uint32_t host_seq = !rb ? 0 : rides_body ? rb->collider_pose_seq : rb->synced_pose_seq;
    if (cache_on && c->built_version == c->shape_version && c->game_object->layer == c->built_layer &&
        c->synced_transform_version == wv && (c->own_body || c->synced_host_pose_seq == host_seq)) {
        return;
    }
    const Affine w = below ? collider_world_affine(c, t, body_t, below_version) : world_affine(t);
    Pose host_pose;
    if (c->own_body) {
        host_pose = transform_pose(t);
    } else {
        host_pose = rb->interp_displayed ? rb->interp_displayed_pose : rb->synced;
    }
    const bool reshaped = c->built_version != c->shape_version;
    const bool pose_valid = pose_is_finite(host_pose) && affine_is_finite(w);
    if (!pose_valid) {
        if (c->built_pose_valid || !c->fixtures.empty()) {
            wake_overlapping(c);
            const KnownPose known{w, host_pose, c->own_body};
            rebuild_fixtures_in_place(c, rb, &known);
        } else {
            c->built_version = c->shape_version;
            c->built_layer = c->game_object->layer;
        }
    } else {
        if (c->own_body && c->built_pose_valid) {
            const b2Vec2 bp = c->host->GetPosition();
            if (host_pose.x != bp.x || host_pose.y != bp.y ||
                !(std::fabs(wrap_angle(host_pose.angle - c->host->GetAngle())) <= 1e-6f)) {
                wake_overlapping(c);
                c->host->SetTransform({host_pose.x, host_pose.y}, host_pose.angle);
                wake_overlapping(c);
                mark_step_col_dirty(c);
            }
        }
        const Affine rel = relative_to(host_pose, w);
        const bool rel_valid = affine_is_finite(rel);
        if (!c->built_pose_valid || !rel_valid || reshaped ||
            (affine_differs(rel, c->built_relative) && !shape_pose_equivalent(c, rel, c->built_relative))) {
            // Its own counter: these rebuilds are what an animated hitbox costs (Box2D's fixtures and proxies made again).
            static profile::Counter* p_rebuild = nullptr;
            profile::Scope rebuilding(physics_counter(p_rebuild, "physics2d: sync (pose) rebuilds"));
            if (reshaped) {
                rebuild_shape(c);
            } else {
                // Nothing between here and the build moves a Transform: what was just computed is what it would compute.
                wake_overlapping(c);
                const KnownPose known{w, host_pose, c->own_body};
                rebuild_fixtures_in_place(c, rb, &known);
                wake_overlapping(c);
            }
        } else if (c->game_object->layer != c->built_layer) {
            c->built_layer = c->game_object->layer;
            for (b2Fixture* f : c->fixtures) f->Refilter();
            wake_overlapping(c);
            invalidate_step_cols();
        }
    }
    if (cache_on && c->host) {
        c->synced_transform_version = wv;
        c->synced_host_pose_seq = host_seq;
        c->synced_go_id = c->game_object ? c->game_object->instance_id : 0;
    }
}

void pose_sync() {
    const bool cache_on = substep_cache_enabled();
    const uint64_t tgen = cache_on ? physics_transform_change_generation() : 0;
    const uint64_t rgen = cache_on ? physics2d_reparent_generation() : 0;
    const uint64_t lgen = cache_on ? physics2d_layer_generation() : 0;
    const uint64_t sgen = cache_on ? g_shape_change_gen : 0;
    if (cache_on && !g_pose_full_dirty && tgen == g_last_pose_transform_gen && rgen == g_last_pose_reparent_gen &&
        lgen == g_last_pose_layer_gen && g_shape_dirty_colliders.empty() && !has_physics_dirty_transforms()) {
        return;
    }
    static profile::Counter* p_pose = nullptr;
    profile::Scope timed(physics_counter(p_pose, "physics2d: sync (pose)"));
    g_pose_sync_walks_for_test++;
    const uint64_t epoch = cache_on ? ++g_world_version_epoch : 0;
    bool full_scan = !cache_on || g_pose_full_dirty || g_has_detached_host_collider ||
                     rgen != g_last_pose_reparent_gen || lgen != g_last_pose_layer_gen;
    if (!full_scan) {
        const bool overflow = take_physics_dirty_transforms(g_pose_dirty_buf);
        if (overflow) {
            clear_physics_dirty_flags(g_pose_dirty_buf);
            full_scan = true;
        }
    }
    if (full_scan) {
        clear_physics_dirty_transforms();
        clear_shape_dirty_colliders();
        g_has_detached_host_collider = false;
        g_pose_sync_full_walks_for_test++;
        refresh_live();
        for (Rigidbody2D* rb : g_live_bodies) sync_body_pose(rb, epoch, cache_on);
        for (Collider2D* c : g_live_colliders) sync_collider_pose(c, epoch, cache_on, false);
    } else if (!g_pose_dirty_buf.empty() || !g_shape_dirty_colliders.empty()) {
        g_pose_dirty_bodies.clear();
        g_pose_dirty_colliders.clear();
        if (!g_pose_dirty_buf.empty()) {
            // Deduplicate overlapping ancestor/descendant dirty subtrees: keep only dirty Transforms with no dirty
            // ancestor (all entries in g_pose_dirty_buf still have physics_dirty() == true here).
            g_pose_root_buf.clear();
            for (Transform* t : g_pose_dirty_buf) {
                if (!t || !alive(t) || t->physics_subtree_count == 0) continue;
                bool covered = false;
                for (Transform* p = t->parent; p; p = p->parent) {
                    if (p->physics_dirty() && alive(p)) {
                        covered = true;
                        break;
                    }
                }
                if (!covered) g_pose_root_buf.push_back(t);
            }
            clear_physics_dirty_flags(g_pose_dirty_buf);

            g_pose_walk_stack.clear();
            for (Transform* root : g_pose_root_buf) g_pose_walk_stack.push_back(root);
            while (!g_pose_walk_stack.empty()) {
                Transform* node = g_pose_walk_stack.back();
                g_pose_walk_stack.pop_back();
                if (!node || !alive(node) || node->physics_subtree_count == 0) continue;
                if (GameObject* go = node->game_object; go && alive(go)) {
                    for (Component* comp : go->components) {
                        if (!comp || !alive(comp)) continue;
                        if (comp->class_id == ClassID::Rigidbody2D) {
                            auto* rb = static_cast<Rigidbody2D*>(comp);
                            if (rb->body) g_pose_dirty_bodies.push_back(rb);
                        } else if (is_collider(comp->class_id)) {
                            auto* c = static_cast<Collider2D*>(comp);
                            if (c->host) g_pose_dirty_colliders.push_back(c);
                        }
                    }
                }
                for (Transform* ch : node->children)
                    if (ch && ch->physics_subtree_count > 0) g_pose_walk_stack.push_back(ch);
            }
        }
        if (!g_shape_dirty_colliders.empty()) {
            g_shape_dirty_scratch.clear();
            g_shape_dirty_scratch.swap(g_shape_dirty_colliders);
            for (Collider2D* c : g_shape_dirty_scratch) {
                if (!c) continue;
                c->shape_dirty = false;
                if (alive(c) && c->host) g_pose_dirty_colliders.push_back(c);
            }
            g_shape_dirty_scratch.clear();
        }
        // Match full-scan registry order so Box2D SetTransform / fixture rebuild order is identical,
        // and deduplicate colliders that were both transform-dirty and shape/layer-dirty.
        if (g_pose_dirty_bodies.size() > 1) {
            std::sort(g_pose_dirty_bodies.begin(), g_pose_dirty_bodies.end(),
                      [](const Rigidbody2D* a, const Rigidbody2D* b) { return a->registry_index < b->registry_index; });
        }
        if (g_pose_dirty_colliders.size() > 1) {
            std::sort(g_pose_dirty_colliders.begin(), g_pose_dirty_colliders.end(),
                      [](const Collider2D* a, const Collider2D* b) { return a->registry_index < b->registry_index; });
            g_pose_dirty_colliders.erase(std::unique(g_pose_dirty_colliders.begin(), g_pose_dirty_colliders.end()),
                                         g_pose_dirty_colliders.end());
        }
        g_pose_sync_dirty_visits_for_test += g_pose_dirty_bodies.size() + g_pose_dirty_colliders.size();
        for (Rigidbody2D* rb : g_pose_dirty_bodies) sync_body_pose(rb, epoch, cache_on);
        for (Collider2D* c : g_pose_dirty_colliders) sync_collider_pose(c, epoch, cache_on, true);
    }
    if (cache_on) {
        g_last_pose_transform_gen = tgen;
        g_last_pose_reparent_gen = rgen;
        g_last_pose_layer_gen = lgen;
        g_last_pose_shape_gen = sgen;
        g_pose_full_dirty = false;
    }
}

void sync(bool poses, bool for_step) {
    if (!g_world) {
        if (g_bodies.empty() && g_colliders.empty()) return;
        ensure_world();
    }
    const uint64_t cmgen = physics_component_move_generation();
    if (cmgen != g_last_component_move_gen) {
        g_last_component_move_gen = cmgen;
        g_write_order_valid = false;
        invalidate_step_cols();
        for (Collider2D* c : g_colliders) {
            const int32_t go_id = c->game_object ? c->game_object->instance_id : 0;
            if ((c->host || collider_wanted(c)) && c->synced_go_id != go_id) {
                c->synced_transform_version = 0;
                c->synced_host_pose_seq = 0;
                g_pending.insert(c);
                g_pose_full_dirty = true;
            }
        }
        for (Rigidbody2D* rb : g_bodies) {
            const int32_t go_id = rb->game_object ? rb->game_object->instance_id : 0;
            if ((rb->body || body_wanted(rb)) && rb->synced_go_id != go_id) {
                rb->synced_transform_version = 0;
                rb->written_version = 0;
                rb->pose_written_version = 0;
                rb->has_synced = false;
                rb->has_synced_transform_pose = false;
                rb->has_synced_joint_basis = false;
                rb->joint_anchor_version = 0;
                rb->has_synced_body_basis = false;
                rb->subtree_check_live_gen = 0;
                rb->parent_chain.valid = false;
                rb->interp_valid = false;
                rb->interp_displayed = false;
                rb->interp_written_version = 0;
                g_dirty_all = true;  // colliders on old/new GameObject may change host
                g_pose_full_dirty = true;
            }
        }
        if (!g_joints.empty()) {
            g_joints_dirty = true;
            g_joint_transform_gen = 0;
            for (Joint2D* j : g_joints) {
                j->synced_ver_a = 0;
                j->synced_ver_b = 0;
            }
        }
    }
    const bool cache_on = substep_cache_enabled();
    const bool need_structural = g_dirty_all || !g_dirty_roots.empty() || !g_pending.empty();
    const bool need_shapes = !g_shape_pending.empty();
    const bool need_joints =
        !g_joints.empty() &&
        (g_joints_dirty || g_joint_anchors_dirty || !cache_on ||
         (!poses && !g_live_joints.empty() &&
          joint2d_transform_generation() != g_joint_transform_gen));
    const bool need_poses =
        poses && (!cache_on || g_pose_full_dirty ||
                  physics_transform_change_generation() != g_last_pose_transform_gen ||
                  physics2d_reparent_generation() != g_last_pose_reparent_gen ||
                  physics2d_layer_generation() != g_last_pose_layer_gen || !g_shape_dirty_colliders.empty() ||
                  has_physics_dirty_transforms());
    if (!need_structural && !need_shapes && !need_joints && !need_poses) return;
    if (need_structural || need_shapes || need_joints) {
        static profile::Counter* p_struct = nullptr;
        profile::Scope timed(physics_counter(p_struct, "physics2d: sync (structural)"));
        if (need_structural) structural();
        if (need_shapes) apply_pending_shapes();
        if (need_joints || g_joints_dirty) {
            const bool check_anchors = for_step || !poses || !cache_on;
            sync_joints(check_anchors);
        }
    }
    if (poses && (need_poses || need_structural || need_shapes)) {
        pose_sync();
        if (g_joint_anchors_dirty && !g_joints.empty()) {
            static profile::Counter* p_struct = nullptr;
            profile::Scope timed(physics_counter(p_struct, "physics2d: sync (structural)"));
            sync_joints(true);
        } else if (cache_on && !g_joints_dirty) {
            // pose_sync() verified every dirty Transform up to g_last_pose_transform_gen and found no joint
            // linear-basis change, so subsequent autoSyncTransforms=false queries need not rescan g_live_joints.
            g_joint_transform_gen = joint2d_transform_generation();
        }
    }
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

void build_step_cols() {
    static profile::Counter* p_cols = nullptr;
    profile::Scope timed(physics_counter(p_cols, "physics2d: step colliders"));
    refresh_layer_matrix_cache();
    const bool cache_on = substep_cache_enabled();
    refresh_live();
    const uint64_t layer_gen = physics2d_layer_generation();
    if (++g_step_msg_epoch == 0) {
        g_step_msg_epoch = 1;
        for (StepCol& sc : g_step_cols) sc.msg_epoch = 0;
    }

    auto refresh_trigger_cache = [](StepCol& sc, Collider2D* c, bool allow_clean) -> bool {
        const b2Transform& xf = sc.host->GetTransform();
        Collider2D::TriggerCache& tc = c->trigger_cache;
        const bool unchanged =
            allow_clean && tc.valid && tc.host == sc.host && tc.px == xf.p.x && tc.py == xf.p.y &&
            tc.s == xf.q.s && tc.c == xf.q.c && tc.build_seq == c->build_seq && tc.epoch == sc.epoch &&
            tc.include_layers == sc.include_layers && tc.exclude_layers == sc.exclude_layers &&
            tc.priority == sc.priority && tc.layer == sc.layer && tc.own_body == sc.own_body &&
            tc.moving == sc.moving && tc.is_trigger == sc.is_trigger;
        sc.trigger_dirty = !unchanged;
        if (unchanged) {
            if (tc.aabb_valid && !sc.aabb_ready) {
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
            sc.aabb_ready = false;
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
        return unchanged;
    };

    if (cache_on && !g_trigger_cache_dirty && g_step_cols_valid &&
        g_step_cols_live_gen == g_live_gen && g_step_cols_layer_gen == layer_gen) {
        // Steady-state incremental path: start from static baseline aggregates and touch only dirtied static
        // colliders plus moving (dynamic/kinematic) colliders.
        g_step_dirty_indices.clear();
        g_step_dirty_count = 0;
        g_step_clean_trigger_count = g_static_clean_trigger_count;
        g_step_clean_moving_trigger_count = 0;
        g_step_normal_layers = g_static_normal_layers;
        g_step_normal_moving_layers = 0;
        g_step_clean_trig_layers = g_static_clean_trig_layers;
        g_step_clean_mov_trig_layers = 0;
        std::memcpy(g_layer_all_count, g_static_layer_all_count, sizeof(g_layer_all_count));
        std::memcpy(g_layer_ct_count, g_static_layer_ct_count, sizeof(g_layer_ct_count));
        g_override_all_count = g_static_override_all_count;
        g_override_ct_count = g_static_override_ct_count;
        g_override_ct_moving_count = 0;
        g_step_dirty_static_trig_layers = 0;
        g_step_dirty_static_ovr_trig = false;

        if (!g_step_dirty_static_indices.empty()) {
            g_step_dirty_static_scratch.swap(g_step_dirty_static_indices);
            for (int32_t idx : g_step_dirty_static_scratch) {
                StepCol& sc = g_step_cols[size_t(idx)];
                sc.static_dirty_queued = false;
                Collider2D* c = sc.col;
                sc.epoch = c->epoch;
                sc.multi_fixture = c->multi_fixture;
                if (!refresh_trigger_cache(sc, c, true)) {
                    g_step_dirty_count++;
                    g_step_dirty_indices.push_back(idx);
                    sc.static_dirty_queued = true;
                    g_step_dirty_static_indices.push_back(idx);
                    if (sc.has_override) {
                        g_static_ovr_all_aabb_valid = false;
                        if (sc.is_trigger) {
                            g_static_ovr_ct_aabb_valid = false;
                            g_step_clean_trigger_count--;
                            g_override_ct_count--;
                            g_step_dirty_static_ovr_trig = true;
                        }
                    } else {
                        const uint32_t lbit = 1u << sc.layer;
                        g_static_all_aabb_valid_mask &= ~lbit;
                        if (sc.is_trigger) {
                            g_static_ct_aabb_valid_mask &= ~lbit;
                            g_step_clean_trigger_count--;
                            g_layer_ct_count[sc.layer]--;
                            if (g_layer_ct_count[sc.layer] == 0) g_step_clean_trig_layers &= ~lbit;
                            g_step_dirty_static_trig_layers |= lbit;
                        }
                    }
                }
            }
            g_step_dirty_static_scratch.clear();
        }

        for (int32_t idx : g_dynamic_step_indices) {
            StepCol& sc = g_step_cols[size_t(idx)];
            Collider2D* c = sc.col;
            Rigidbody2D* rb = sc.rb;
            GameObject* go = c->game_object;
            const uint32_t inc = c->include_layers | (rb ? rb->include_layers : 0u);
            const uint32_t exc = c->exclude_layers | (rb ? rb->exclude_layers : 0u);
            sc.epoch = c->epoch;
            sc.include_layers = inc;
            sc.exclude_layers = exc;
            sc.priority = c->layer_override_priority;
            sc.layer = uint8_t((go ? go->layer : 0) & 31);
            sc.is_trigger = c->is_trigger;
            sc.has_override = (inc | exc) != 0;
            sc.asleep = !sc.host->IsAwake();
            sc.multi_fixture = c->multi_fixture;
            refresh_trigger_cache(sc, c, true);

            const uint32_t lbit = 1u << sc.layer;
            if (sc.has_override) {
                g_override_all_count++;
            } else {
                g_step_normal_layers |= lbit;
                g_step_normal_moving_layers |= lbit;
                g_layer_all_count[sc.layer]++;
            }
            if (sc.trigger_dirty) {
                g_step_dirty_count++;
                g_step_dirty_indices.push_back(idx);
            } else if (sc.is_trigger) {
                g_step_clean_trigger_count++;
                g_step_clean_moving_trigger_count++;
                if (sc.has_override) {
                    g_override_ct_count++;
                    g_override_ct_moving_count++;
                } else {
                    g_step_clean_trig_layers |= lbit;
                    g_step_clean_mov_trig_layers |= lbit;
                    g_layer_ct_count[sc.layer]++;
                }
            }
        }
        return;
    }

    // Full rebuild path: runs on first step, structural/layer/matrix changes, or when substep cache is disabled.
    g_step_cols_full_rebuilds_for_test++;
    g_step_cols.clear();
    g_step_dirty_indices.clear();
    g_dynamic_step_indices.clear();
    g_step_dirty_static_indices.clear();
    g_static_override_all_idx.clear();
    g_static_override_ct_idx.clear();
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
    g_static_clean_trigger_count = 0;
    g_static_normal_layers = 0;
    g_static_clean_trig_layers = 0;
    std::memset(g_static_layer_all_count, 0, sizeof(g_static_layer_all_count));
    std::memset(g_static_layer_ct_count, 0, sizeof(g_static_layer_ct_count));
    g_static_override_all_count = 0;
    g_static_override_ct_count = 0;
    g_static_all_aabb_valid_mask = 0;
    g_static_ct_aabb_valid_mask = 0;
    g_static_ovr_all_aabb_valid = false;
    g_static_ovr_ct_aabb_valid = false;
    g_step_dirty_static_trig_layers = 0;
    g_step_dirty_static_ovr_trig = false;
    const bool allow_clean = cache_on && !g_trigger_cache_dirty;
    // A collider out of the world was left with step_idx -1 and its trigger cache invalid when its fixtures went
    // (destroy_fixtures): only the ones in it are walked.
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
        sc.own_body = c->own_body;
        sc.moving = !c->own_body && bt != b2_staticBody;
        sc.is_trigger = c->is_trigger;
        sc.has_override = (inc | exc) != 0;
        sc.asleep = !c->host->IsAwake() || bt == b2_staticBody;
        sc.multi_fixture = c->multi_fixture;
        refresh_trigger_cache(sc, c, allow_clean);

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
        if (cache_on) {
            if (sc.moving) {
                g_dynamic_step_indices.push_back(idx);
            } else {
                if (sc.has_override) {
                    g_static_override_all_count++;
                    g_static_override_all_idx.push_back(idx);
                    if (sc.is_trigger) {
                        g_static_clean_trigger_count++;
                        g_static_override_ct_count++;
                        g_static_override_ct_idx.push_back(idx);
                        if (sc.trigger_dirty) g_step_dirty_static_ovr_trig = true;
                    }
                } else {
                    g_static_normal_layers |= lbit;
                    g_static_layer_all_count[sc.layer]++;
                    if (sc.is_trigger) {
                        g_static_clean_trigger_count++;
                        g_static_clean_trig_layers |= lbit;
                        g_static_layer_ct_count[sc.layer]++;
                        if (sc.trigger_dirty) g_step_dirty_static_trig_layers |= lbit;
                    }
                }
                if (sc.trigger_dirty) {
                    sc.static_dirty_queued = true;
                    g_step_dirty_static_indices.push_back(idx);
                }
            }
        }
        g_step_cols.push_back(sc);
    }

    if (cache_on) {
        uint32_t all_off = 0, ct_off = 0;
        uint32_t all_cur[32] = {}, ct_cur[32] = {};
        for (int lay = 0; lay < 32; lay++) {
            g_static_layer_all_start[lay] = all_off;
            all_cur[lay] = all_off;
            all_off += g_static_layer_all_count[lay];
            g_static_layer_ct_start[lay] = ct_off;
            ct_cur[lay] = ct_off;
            ct_off += g_static_layer_ct_count[lay];
        }
        g_static_layer_all_idx.resize(all_off);
        g_static_layer_ct_idx.resize(ct_off);
        g_static_layer_all_aabbs.resize(all_off);
        g_static_layer_ct_aabbs.resize(ct_off);
        g_static_override_all_aabbs.resize(g_static_override_all_idx.size());
        g_static_override_ct_aabbs.resize(g_static_override_ct_idx.size());
        for (size_t si = 0; si < g_step_cols.size(); si++) {
            const StepCol& sc = g_step_cols[si];
            if (sc.moving || sc.has_override) continue;
            g_static_layer_all_idx[all_cur[sc.layer]++] = int32_t(si);
            if (sc.is_trigger) g_static_layer_ct_idx[ct_cur[sc.layer]++] = int32_t(si);
        }
        g_step_cols_valid = true;
        g_step_cols_live_gen = g_live_gen;
        g_step_cols_layer_gen = layer_gen;
    } else {
        invalidate_step_cols();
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

// colliders_overlap_fast's verdict, from the pair's certificate when it still holds.
bool certified_overlap(const StepCol& sa, const b2Transform& xfA, const StepCol& sb, const b2Transform& xfB, bool ab_ok,
                       bool ba_ok) {
    // Pairs with a circle and no other shapes have their own quick tests (shapes_overlap_fast).
    const bool worth = sa.col->reach >= 0.0f && sb.col->reach >= 0.0f &&
                       (sa.multi_fixture || sb.multi_fixture || (sa.col->all_polygons && sb.col->all_polygons));
    if (!worth || !substep_cache_enabled()) return colliders_overlap_fast(sa, xfA, sb, xfB, ab_ok, ba_ok);
    const bool a_lo = sa.id < sb.id;
    const StepCol& lo = a_lo ? sa : sb;
    const StepCol& hi = a_lo ? sb : sa;
    const b2Transform& xf_lo = a_lo ? xfA : xfB;
    const b2Transform& xf_hi = a_lo ? xfB : xfA;
    OverlapCert& cert = g_certs[pair_key(sa.id, sb.id)];
    cert.used = g_prep_serial;
    if (cert.value > 0.0f && cert.creation_lo == lo.col->creation && cert.creation_hi == hi.col->creation &&
        cert.seq_lo == lo.col->build_seq && cert.seq_hi == hi.col->build_seq) {
        const float moved = collider_motion(cert.xf_lo, xf_lo, cert.reach_lo) +
                            collider_motion(cert.xf_hi, xf_hi, cert.reach_hi);
        const float allowance = cert.margin + certificate_margin(xf_lo, cert.reach_lo, xf_hi, cert.reach_hi);
        if (cert.value - moved * (1.0f + 1e-4f) > allowance) return cert.verdict;
    }
    const bool verdict = colliders_overlap_fast(sa, xfA, sb, xfB, ab_ok, ba_ok);
    // A new certificate from this test: the deepest overlapping sub-shape pair, or the closest pair's clearance.
    cert.creation_lo = lo.col->creation;
    cert.creation_hi = hi.col->creation;
    cert.seq_lo = lo.col->build_seq;
    cert.seq_hi = hi.col->build_seq;
    cert.xf_lo = xf_lo;
    cert.xf_hi = xf_hi;
    cert.verdict = verdict;
    cert.value = 0.0f;
    cert.reach_lo = lo.col->reach;
    cert.reach_hi = hi.col->reach;
    cert.margin = certificate_margin(xf_lo, cert.reach_lo, xf_hi, cert.reach_hi);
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
    // Only a certificate that agrees with the test is kept (a pair within the margin has neither).
    if (verdict && depth > cert.margin) cert.value = depth;
    else if (!verdict && clear > cert.margin && clear < std::numeric_limits<float>::max()) cert.value = clear;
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
    if (certified_overlap(self_s, self_xf, os, os.host->GetTransform(), ab_ok, ba_ok)) {
        push_trigger_pair(out, self_s, self_idx, os, o_idx);
    }
}

inline void test_dirty_solid_candidate(const StepCol& self_s, int32_t self_idx, const b2Transform& self_xf,
                                       const StepCol& os, int32_t o_idx, std::vector<Pair>& out) {
    if (!self_s.own_body && self_s.host == os.host) return;
    if (!self_s.moving && !os.moving) return;
    if (!may_contact_step(os, self_s)) return;
    if (certified_overlap(os, os.host->GetTransform(), self_s, self_xf, true, false)) {
        push_trigger_pair(out, self_s, self_idx, os, o_idx);
    }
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
    // union of normal layers actually needed for linear AABB scans (tree-query fallbacks skip bucket packing).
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
            uint32_t cand_count = g_override_all_count;
            for (uint32_t m = compat; m; m &= m - 1) cand_count += g_layer_all_count[ctz32(m)];
            const bool use_linear = cand_count <= kLinearScanThreshold;
            g_dirty_trig_todo.push_back({si, compat, use_linear});
            if (use_linear) {
                needed_all_layers |= compat;
                if (g_override_all_count > 0) need_override_all = true;
            }
        } else {
            if (g_step_clean_trigger_count == 0) continue;
            if (!sc.moving && g_step_clean_moving_trigger_count == 0) continue;
            const uint32_t target_layers = sc.moving ? g_step_clean_trig_layers : g_step_clean_mov_trig_layers;
            const uint32_t target_ovr = sc.moving ? g_override_ct_count : g_override_ct_moving_count;
            const uint32_t base_mask =
                sc.has_override ? (g_layer_rev_mask[sc.layer] | sc.include_layers) : g_layer_rev_mask[sc.layer];
            const uint32_t compat = base_mask & target_layers;
            if (compat == 0 && target_ovr == 0) continue;
            uint32_t cand_count = g_override_ct_count;
            for (uint32_t m = compat; m; m &= m - 1) cand_count += g_layer_ct_count[ctz32(m)];
            const bool use_linear = cand_count <= kLinearScanThreshold;
            g_dirty_solid_todo.push_back({si, compat, use_linear});
            if (use_linear) {
                needed_ct_layers |= compat;
                if (target_ovr > 0) need_override_ct = true;
            }
        }
    }

    if (g_dirty_trig_todo.empty() && g_dirty_solid_todo.empty()) return;

    // Ensure tight AABBs are populated for active querying colliders before building buckets / scanning.
    for (const DirtyTriggerTodo& td : g_dirty_trig_todo) ensure_step_aabb(g_step_cols[size_t(td.idx)]);
    for (const DirtyTriggerTodo& td : g_dirty_solid_todo) ensure_step_aabb(g_step_cols[size_t(td.idx)]);

    // Build compact flat tight-AABB buckets ONLY for layers used by linear scans this step.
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
        g_trigger_bucket_builds_for_test++;
        if (g_step_cols_valid) {
            for (uint32_t m = needed_all_layers; m; m &= m - 1) {
                const uint32_t lay = ctz32(m);
                const uint32_t scnt = g_static_layer_all_count[lay];
                if (scnt == 0) continue;
                const uint32_t start = g_static_layer_all_start[lay];
                const uint32_t lbit = 1u << lay;
                if ((g_static_all_aabb_valid_mask & lbit) == 0) {
                    for (uint32_t k = 0; k < scnt; k++) {
                        const int32_t si = g_static_layer_all_idx[start + k];
                        StepCol& sc = g_step_cols[size_t(si)];
                        ensure_step_aabb(sc);
                        g_static_layer_all_aabbs[start + k] = {sc.min_x, sc.min_y, sc.max_x, sc.max_y, si};
                    }
                    g_static_all_aabb_valid_mask |= lbit;
                }
                std::memcpy(g_layer_all_buf.data() + all_cursor[lay], g_static_layer_all_aabbs.data() + start,
                            scnt * sizeof(FlatAabb));
                all_cursor[lay] += scnt;
            }
            for (uint32_t m = needed_ct_layers; m; m &= m - 1) {
                const uint32_t lay = ctz32(m);
                const uint32_t scnt = g_static_layer_ct_count[lay];
                if (scnt == 0) continue;
                const uint32_t start = g_static_layer_ct_start[lay];
                const uint32_t lbit = 1u << lay;
                if ((g_step_dirty_static_trig_layers & lbit) == 0) {
                    if ((g_static_ct_aabb_valid_mask & lbit) == 0) {
                        for (uint32_t k = 0; k < scnt; k++) {
                            const int32_t si = g_static_layer_ct_idx[start + k];
                            StepCol& sc = g_step_cols[size_t(si)];
                            ensure_step_aabb(sc);
                            g_static_layer_ct_aabbs[start + k] = {sc.min_x, sc.min_y, sc.max_x, sc.max_y, si};
                        }
                        g_static_ct_aabb_valid_mask |= lbit;
                    }
                    std::memcpy(g_layer_ct_buf.data() + ct_cursor[lay], g_static_layer_ct_aabbs.data() + start,
                                scnt * sizeof(FlatAabb));
                    ct_cursor[lay] += scnt;
                } else {
                    for (uint32_t k = 0; k < scnt; k++) {
                        const int32_t si = g_static_layer_ct_idx[start + k];
                        StepCol& sc = g_step_cols[size_t(si)];
                        if (sc.trigger_dirty) continue;
                        ensure_step_aabb(sc);
                        g_layer_ct_buf[ct_cursor[lay]++] = {sc.min_x, sc.min_y, sc.max_x, sc.max_y, si};
                    }
                }
            }
            if (need_override_all && g_static_override_all_count > 0) {
                if (!g_static_ovr_all_aabb_valid) {
                    for (size_t k = 0; k < g_static_override_all_idx.size(); k++) {
                        const int32_t si = g_static_override_all_idx[k];
                        StepCol& sc = g_step_cols[size_t(si)];
                        ensure_step_aabb(sc);
                        g_static_override_all_aabbs[k] = {sc.min_x, sc.min_y, sc.max_x, sc.max_y, si};
                    }
                    g_static_ovr_all_aabb_valid = true;
                }
                g_override_all_buf.assign(g_static_override_all_aabbs.begin(), g_static_override_all_aabbs.end());
            }
            if (need_override_ct && g_static_override_ct_count > 0) {
                if (!g_step_dirty_static_ovr_trig) {
                    if (!g_static_ovr_ct_aabb_valid) {
                        for (size_t k = 0; k < g_static_override_ct_idx.size(); k++) {
                            const int32_t si = g_static_override_ct_idx[k];
                            StepCol& sc = g_step_cols[size_t(si)];
                            ensure_step_aabb(sc);
                            g_static_override_ct_aabbs[k] = {sc.min_x, sc.min_y, sc.max_x, sc.max_y, si};
                        }
                        g_static_ovr_ct_aabb_valid = true;
                    }
                    g_override_ct_buf.assign(g_static_override_ct_aabbs.begin(), g_static_override_ct_aabbs.end());
                } else {
                    for (int32_t si : g_static_override_ct_idx) {
                        StepCol& sc = g_step_cols[size_t(si)];
                        if (sc.trigger_dirty) continue;
                        ensure_step_aabb(sc);
                        g_override_ct_buf.push_back({sc.min_x, sc.min_y, sc.max_x, sc.max_y, si});
                    }
                }
            }
            for (int32_t si : g_dynamic_step_indices) {
                StepCol& sc = g_step_cols[size_t(si)];
                if (sc.has_override) {
                    const bool put_all = need_override_all;
                    const bool put_ct = need_override_ct && !sc.trigger_dirty && sc.is_trigger;
                    if (!put_all && !put_ct) continue;
                    ensure_step_aabb(sc);
                    const FlatAabb fa{sc.min_x, sc.min_y, sc.max_x, sc.max_y, si};
                    if (put_all) g_override_all_buf.push_back(fa);
                    if (put_ct) g_override_ct_buf.push_back(fa);
                } else {
                    const uint32_t lbit = 1u << sc.layer;
                    if ((any_needed & lbit) == 0) continue;
                    const bool put_all = (needed_all_layers & lbit) != 0;
                    const bool put_ct = (needed_ct_layers & lbit) != 0 && !sc.trigger_dirty && sc.is_trigger;
                    if (!put_all && !put_ct) continue;
                    ensure_step_aabb(sc);
                    const FlatAabb fa{sc.min_x, sc.min_y, sc.max_x, sc.max_y, si};
                    if (put_all) g_layer_all_buf[all_cursor[sc.layer]++] = fa;
                    if (put_ct) g_layer_ct_buf[ct_cursor[sc.layer]++] = fa;
                }
            }
        } else {
            for (size_t si = 0; si < g_step_cols.size(); si++) {
                StepCol& sc = g_step_cols[si];
                if (sc.has_override) {
                    const bool put_all = need_override_all;
                    const bool put_ct = need_override_ct && !sc.trigger_dirty && sc.is_trigger;
                    if (!put_all && !put_ct) continue;
                    ensure_step_aabb(sc);
                    const FlatAabb fa{sc.min_x, sc.min_y, sc.max_x, sc.max_y, int32_t(si)};
                    if (put_all) g_override_all_buf.push_back(fa);
                    if (put_ct) g_override_ct_buf.push_back(fa);
                } else {
                    const uint32_t lbit = 1u << sc.layer;
                    if ((any_needed & lbit) == 0) continue;
                    const bool put_all = (needed_all_layers & lbit) != 0;
                    const bool put_ct = (needed_ct_layers & lbit) != 0 && !sc.trigger_dirty && sc.is_trigger;
                    if (!put_all && !put_ct) continue;
                    ensure_step_aabb(sc);
                    const FlatAabb fa{sc.min_x, sc.min_y, sc.max_x, sc.max_y, int32_t(si)};
                    if (put_all) g_layer_all_buf[all_cursor[sc.layer]++] = fa;
                    if (put_ct) g_layer_ct_buf[ct_cursor[sc.layer]++] = fa;
                }
            }
        }
    }

    // 1. Dirty triggers vs compatible colliders.
    for (const DirtyTriggerTodo& td : g_dirty_trig_todo) {
        const int32_t si = td.idx;
        const StepCol& sc = g_step_cols[size_t(si)];
        const b2Transform& xf = sc.host->GetTransform();
        if (td.use_linear) {
            const float ax0 = sc.min_x, ay0 = sc.min_y, ax1 = sc.max_x, ay1 = sc.max_y;
            for (uint32_t m = td.compat; m; m &= m - 1) {
                const uint32_t lay = ctz32(m);
                const FlatAabb* p = g_layer_all_buf.data() + g_layer_all_start[lay];
                const FlatAabb* end = p + g_layer_all_count[lay];
                for (; p != end; ++p) {
                    if (p->max_x < ax0 || p->min_x > ax1 || p->max_y < ay0 || p->min_y > ay1) continue;
                    test_dirty_trig_candidate(sc, si, xf, g_step_cols[size_t(p->step_idx)], p->step_idx, symmetric, out);
                }
            }
            if (need_override_all) {
                for (const FlatAabb& fa : g_override_all_buf) {
                    if (fa.max_x < ax0 || fa.min_x > ax1 || fa.max_y < ay0 || fa.min_y > ay1) continue;
                    test_dirty_trig_candidate(sc, si, xf, g_step_cols[size_t(fa.step_idx)], fa.step_idx, symmetric, out);
                }
            }
        } else {
            g_trigger_used_tree_query = true;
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
    for (const DirtyTriggerTodo& td : g_dirty_solid_todo) {
        const int32_t si = td.idx;
        const StepCol& sc = g_step_cols[size_t(si)];
        const b2Transform& xf = sc.host->GetTransform();
        if (td.use_linear) {
            const float ax0 = sc.min_x, ay0 = sc.min_y, ax1 = sc.max_x, ay1 = sc.max_y;
            for (uint32_t m = td.compat; m; m &= m - 1) {
                const uint32_t lay = ctz32(m);
                const FlatAabb* p = g_layer_ct_buf.data() + g_layer_ct_start[lay];
                const FlatAabb* end = p + g_layer_ct_count[lay];
                for (; p != end; ++p) {
                    if (p->max_x < ax0 || p->min_x > ax1 || p->max_y < ay0 || p->min_y > ay1) continue;
                    test_dirty_solid_candidate(sc, si, xf, g_step_cols[size_t(p->step_idx)], p->step_idx, out);
                }
            }
            if (need_override_ct) {
                for (const FlatAabb& fa : g_override_ct_buf) {
                    if (fa.max_x < ax0 || fa.min_x > ax1 || fa.max_y < ay0 || fa.min_y > ay1) continue;
                    test_dirty_solid_candidate(sc, si, xf, g_step_cols[size_t(fa.step_idx)], fa.step_idx, out);
                }
            }
        } else {
            g_trigger_used_tree_query = true;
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

// Touching contacts of Box2D, grouped per collider pair (including PreSolve-disabled contacts such as one-way
// PlatformEffector2D pass-throughs, which Unity still reports to OnCollision*2D with Collision2D.enabled == false).
void find_collision_pairs(std::vector<Pair>& out) {
    static profile::Counter* p_coll = nullptr;
    profile::Scope timed(physics_counter(p_coll, "physics2d: collision_pairs"));
    g_coll_refs.clear();
    uint32_t seq = 0;
    for (b2Contact* ct = g_world->GetContactList(); ct; ct = ct->GetNext()) {
        if (!ct->IsTouching()) continue;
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
    for (size_t i = 0; i < g_coll_refs.size(); i++) {
        const CollisionContactRef& ref = g_coll_refs[i];
        if (i && g_coll_refs[i - 1].key == ref.key) continue;
        const bool a_first = ref.ca->instance_id < ref.cb->instance_id;
        Pair& p = out.emplace_back();
        p.key = ref.key;
        p.col_a = a_first ? ref.ca : ref.cb;
        p.col_b = a_first ? ref.cb : ref.ca;
        p.a = p.col_a->instance_id;
        p.b = p.col_b->instance_id;
        p.step_idx_a = p.col_a->step_idx;
        p.step_idx_b = p.col_b->step_idx;
        p.epoch_a = p.col_a->epoch;
        p.epoch_b = p.col_b->epoch;
        p.first_contact = i;
    }
}

// Build contacts only for an Enter or awake Stay. The sorted Box2D contacts are unchanged between
// find_collision_pairs and make_events. No callback runs until all events are complete.
void fill_collision_into(std::vector<ContactPoint>& contacts, Vector2& velocity_a, Vector2& velocity_b,
                         bool& presolve_velocity, float& friction, float& bounciness, bool& enabled, const Pair& p) {
    bool saw_contact = false;
    bool any_enabled = false;
    for (size_t j = p.first_contact; j < g_coll_refs.size() && g_coll_refs[j].key == p.key; j++) {
        const CollisionContactRef& ref = g_coll_refs[j];
        b2Contact* ct = ref.ct;
        saw_contact = true;
        const bool contact_enabled = ct->IsEnabled();
        if (contact_enabled) any_enabled = true;
        const bool a_first = ref.ca->instance_id == p.a;
        if (!presolve_velocity) {
            auto pv = g_presolve.find(ct);
            if (pv != g_presolve.end()) {
                const b2Vec2 va = a_first ? pv->second.first : pv->second.second;
                const b2Vec2 vb = a_first ? pv->second.second : pv->second.first;
                velocity_a = {va.x, va.y};
                velocity_b = {vb.x, vb.y};
                presolve_velocity = true;
            }
        }
        friction = ct->GetFriction();
        bounciness = ct->GetRestitution();
        const b2Manifold* m = ct->GetManifold();
        if (m->pointCount <= 0) continue;
        if (contacts.empty()) contacts.reserve(m->pointCount);
        b2WorldManifold wm{};
        ct->GetWorldManifold(&wm);
        // Box2D's normal points from fixture A to fixture B; ours from collider b (higher id) to collider a.
        const b2Vec2 n = a_first ? -wm.normal : wm.normal;
        for (int32 i = 0; i < m->pointCount; i++) {
            ContactPoint cp;
            cp.point = {wm.points[i].x, wm.points[i].y};
            cp.normal = {n.x, n.y};
            cp.separation = wm.separations[i];
            cp.normal_impulse = m->points[i].normalImpulse;
            cp.tangent_impulse = m->points[i].tangentImpulse;
            cp.enabled = contact_enabled;
            contacts.push_back(cp);
        }
    }
    if (saw_contact) enabled = any_enabled;
}

void fill_collision(Event& e, const Pair& p) {
    fill_collision_into(e.contacts, e.velocity_a, e.velocity_b, e.presolve_velocity, e.friction, e.bounciness, e.enabled,
                        p);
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

// Enter and Stay share the same snapshot. Read the contact velocities before filling in any missing ones.
void append_contact_event(const Pair& p, const StepCol* sa, const StepCol* sb, EventKind kind) {
    Event& e = g_events.emplace_back();
    e.kind = kind;
    if (!p.trigger) fill_collision(e, p);
    if (sa && sb) fill_event_from_step(e, p, sa, sb);
    else fill_event_from_live(e, p, live_collider(p.a), live_collider(p.b));
}

// A snapshot entry's physics messages (StepCol::msg_mask), read on first use: what build_step_cols read for every
// collider, only for the colliders of the pairs make_events asks about.
uint8_t step_msg_mask(StepCol& sc) {
    if (sc.msg_epoch != g_step_msg_epoch) {
        if (!g_sink && g_default_sink != nullptr) {
            GameObject* go = sc.col->game_object;
            GameObject* rb_go = (sc.rb && sc.rb->game_object != go) ? sc.rb->game_object : nullptr;
            sc.msg_mask = uint8_t(player::physics_message_mask(go) |
                                  (rb_go ? player::physics_message_mask(rb_go) : 0u));
        } else {
            sc.msg_mask = 0xffu;
        }
        sc.msg_epoch = g_step_msg_epoch;
    }
    return sc.msg_mask;
}

bool asleep(const Collider2D* c) { return !c || !c->host || !c->host->IsAwake() || c->host->GetType() == b2_staticBody; }

// `now` by key. The pairs found this step come mostly in order already (the carried ones in last step's order, then
// the new trigger pairs, then the collision pairs by key). Sort just the keys with their indices and move each pair
// once. Pairs with one key are identical (one pair reached through two of a collider's fixtures), so their order
// among themselves doesn't matter.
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
int event_hash_mode();

void make_events(std::vector<Pair>& now) {
    static profile::Counter* p_ev = nullptr;
    profile::Scope timed(physics_counter(p_ev, "physics2d: make_events"));
    g_events.clear();
    g_skipped_stays.clear();
    g_skipped_contacts.clear();
    g_skipped_trigger_count = 0;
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
    const int hash_mode = event_hash_mode();
    const bool log_all = log_all_events();
    // Skip building Events / contact manifolds for unlistened contacts only when delivering through the managed
    // default sink (never when a test installs a custom sink, when no managed runtime is loaded, when event hashing
    // observes the full stream, or when RADICAL_PHYSICS2D_LOG=1 logs all events).
    const bool use_default_only = !g_sink && g_default_sink != nullptr && il2cpp::il2cpp_runtime_invoke != nullptr;
    const bool may_skip_enter_exit = use_default_only && !log_all && hash_mode == 0;
    // TriggerStay without a receiver is already ignored by record_event_hash, so it can skip even under event_hash.
    const bool may_skip_trigger_stay = use_default_only && !log_all;
    const bool may_skip_collision_stay = use_default_only && !log_all && hash_mode == 0;
    // True once any earlier Exit/Enter/Stay event in this step can execute managed code (which could dynamically
    // AddComponent a listener onto a later pair mid-dispatch).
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
                // Disabled, destroyed or re-enabled: no Exit (colliders_leaving ends most such contacts before the
                // step). An enabled collider whose shape is empty (a hitbox animated to zero size has no fixtures)
                // still ends its contacts with an Exit, and so does one whose body stopped being simulated (Unity:
                // Rigidbody2D.simulated is not covered by callbacksOnDisable).
                auto present = [](const Collider2D* c) { return c && c->host; };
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
                if (has_bit(a) || has_bit(b)) {
                    any_early_callback = true;
                } else if (may_skip_enter_exit) {
                    continue;
                }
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
            Pair& p = now[i];
            if (p.trigger != triggers) continue;
            p.enter_event = -1;
            if (g_now_continued[i]) continue;
            // Recorded before any skip: even if this unlistened Enter is omitted from g_events, its position relative
            // to every emitted event stays exact for end_contacts()'s `enter_event <= g_dispatch_pos` check.
            p.enter_event = int32_t(g_events.size());
            StepCol* sa = step_col(p.step_idx_a);
            StepCol* sb = step_col(p.step_idx_b);
            if (use_default_only && !any_early_callback) {
                const uint8_t mask = (!sa || !sb) ? 0xffu : uint8_t(step_msg_mask(*sa) | step_msg_mask(*sb));
                if (mask & enter_bit) {
                    any_early_callback = true;
                } else if (may_skip_enter_exit) {
                    continue;
                }
            }
            append_contact_event(p, sa, sb, triggers ? EventKind::TriggerEnter : EventKind::CollisionEnter);
        }
    }
    bool any_prior_callback = any_early_callback;
    for (int pass = 0; pass < 2; pass++) {  // Stay
        const bool triggers = pass == 0;
        const uint8_t stay_bit = triggers ? player::kPhysicsTriggerStay2D : player::kPhysicsCollisionStay2D;
        const bool may_skip = triggers ? may_skip_trigger_stay : may_skip_collision_stay;
        if (!triggers) g_skipped_trigger_count = g_skipped_stays.size();
        for (size_t i = 0; i < now.size(); i++) {
            const Pair& p = now[i];
            if (p.trigger != triggers || !g_now_continued[i]) continue;
            StepCol* sa = step_col(p.step_idx_a);
            StepCol* sb = step_col(p.step_idx_b);
            if (!triggers) {
                // As Unity: no collision Stay while both bodies sleep.
                const bool a_sleep = sa ? sa->asleep : asleep(live_collider(p.a));
                const bool b_sleep = sb ? sb->asleep : asleep(live_collider(p.b));
                if (a_sleep && b_sleep) continue;
            }
            if (may_skip) {
                const bool has_stay = !sa || !sb || (((step_msg_mask(*sa) | step_msg_mask(*sb)) & stay_bit) != 0);
                if (!has_stay) {
                    if (any_prior_callback) {
                        // Snapshot step-end contact state into flat reusable storage (zero per-pair heap allocation)
                        // so a dynamic AddComponent mid-dispatch observes exact pre-callback contacts and velocities
                        // even if an earlier callback moves a body.
                        SkippedStay s;
                        s.key = p.key;
                        s.a = p.a;
                        s.b = p.b;
                        s.trigger = triggers;
                        bool presolve = false;
                        if (!triggers) {
                            s.contact_begin = uint32_t(g_skipped_contacts.size());
                            fill_collision_into(g_skipped_contacts, s.velocity_a, s.velocity_b, presolve, s.friction,
                                                s.bounciness, s.enabled, p);
                            s.contact_count = uint32_t(g_skipped_contacts.size()) - s.contact_begin;
                        }
                        if (sa && sb) {
                            s.body_a = sa->attached_id;
                            s.body_b = sb->attached_id;
                            if (!presolve) {
                                s.velocity_a = (!sa->own_body && sa->host)
                                                   ? Vector2{sa->host->GetLinearVelocity().x, sa->host->GetLinearVelocity().y}
                                                   : Vector2{0, 0};
                                s.velocity_b = (!sb->own_body && sb->host)
                                                   ? Vector2{sb->host->GetLinearVelocity().x, sb->host->GetLinearVelocity().y}
                                                   : Vector2{0, 0};
                            }
                        } else {
                            Collider2D* ca = live_collider(p.a);
                            Collider2D* cb = live_collider(p.b);
                            s.body_a = ca ? ca->attached_id : 0;
                            s.body_b = cb ? cb->attached_id : 0;
                            if (!presolve) {
                                s.velocity_a = velocity_of(ca);
                                s.velocity_b = velocity_of(cb);
                            }
                        }
                        g_skipped_stays.push_back(s);
                    }
                    continue;
                }
                any_prior_callback = true;
            }
            append_contact_event(p, sa, sb, triggers ? EventKind::TriggerStay : EventKind::CollisionStay);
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
    if (g_events.empty()) return;
    const bool all = log_all_events();
    static LogOnceLimit logged;
    if (!all) {
        const uint64_t p = logged.packed.load(std::memory_order_relaxed);
        if (uint32_t(p >> 32) == log_once_epoch() && uint32_t(p) >= 64u) return;
    }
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
    if (g_event_hash_override >= 0) return g_event_hash_override;
    static const int mode = [] {
        const char* v = std::getenv("RADICAL_PHYSICS2D_EVENT_HASH");
        if (!env_switch_value(v, false)) return 0;
        return v[0] == '2' ? 2 : 1;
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

// Whether the last step's pairs (sorted by key) still hold `key`.
bool has_pair(uint64_t key) {
    auto it = std::lower_bound(g_pairs.begin(), g_pairs.end(), key,
                               [](const Pair& p, uint64_t k) { return p.key < k; });
    return it != g_pairs.end() && it->key == key;
}

// An Exit of a contact a collider ended between steps, to whatever handles events, while both colliders exist.
void deliver_exit(const Event& e) {
    EventSink sink = g_sink ? g_sink : g_default_sink;
    if (sink && live_collider(e.collider_a) && live_collider(e.collider_b)) sink(e);
}

// The Exits queued during a dispatch. A handler may end more contacts: they join the queue and go out in this loop.
void deliver_deferred_exits() {
    for (size_t i = 0; i < g_deferred_exits.size(); i++) {
        const Event e = std::move(g_deferred_exits[i]);  // a handler may grow the queue
        deliver_exit(e);
    }
    g_deferred_exits.clear();
}

inline uint64_t physics_listener_epoch() {
    return class_generation(ClassID::MonoBehaviour) + managed_class_epoch();
}

bool stay_side_has_physics_bit(Collider2D* c, int32_t body_id, uint8_t bit) {
    if (c && (player::physics_message_mask(c->game_object) & bit)) return true;
    if (body_id) {
        if (Object* o = find_object(body_id); o && o->class_id == ClassID::Rigidbody2D && alive(o)) {
            if (player::physics_message_mask(static_cast<Rigidbody2D*>(o)->game_object) & bit) return true;
        }
    }
    return false;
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
        // Only make_events replaces this snapshot. simulate refuses a nested step, queries leave it alone,
        // and contacts ended by callbacks queue their Exits separately in g_deferred_exits.
        g_dispatching = true;
        g_dispatch_pairs_ended = false;
        const uint64_t listener_epoch_start = g_skipped_stays.empty() ? 0 : physics_listener_epoch();
        size_t skip_trig_pos = 0;
        size_t skip_coll_pos = g_skipped_trigger_count;
        uint64_t passed_trig_key = 0;
        uint64_t passed_coll_key = 0;
        bool has_passed_trig = false;
        bool has_passed_coll = false;
        bool any_delivered = false;
        EventKind last_kind = EventKind::TriggerExit;

        auto flush_before_kind = [&](EventKind next_kind) {
            if (any_delivered && next_kind != last_kind && !g_deferred_exits.empty()) deliver_deferred_exits();
        };

        auto deliver_skipped = [&](bool triggers, uint64_t max_key, bool inclusive) {
            if (g_skipped_stays.empty()) return;
            size_t& pos = triggers ? skip_trig_pos : skip_coll_pos;
            const size_t end = triggers ? g_skipped_trigger_count : g_skipped_stays.size();
            if (pos >= end) return;
            const EventKind kind = triggers ? EventKind::TriggerStay : EventKind::CollisionStay;
            // Flush deferred Exits from any earlier EventKind BEFORE checking physics_listener_epoch() or pair
            // validity: a deferred Exit may install a Stay listener or disable a continuing pair.
            flush_before_kind(kind);
            if (physics_listener_epoch() == listener_epoch_start) return;
            const bool has_passed = triggers ? has_passed_trig : has_passed_coll;
            const uint64_t passed_key = triggers ? passed_trig_key : passed_coll_key;
            const uint8_t stay_bit = triggers ? player::kPhysicsTriggerStay2D : player::kPhysicsCollisionStay2D;
            while (pos < end) {
                const SkippedStay& s = g_skipped_stays[pos];
                if (inclusive ? (s.key > max_key) : (s.key >= max_key)) break;
                pos++;
                if (has_passed && s.key <= passed_key) continue;
                Collider2D* a = live_collider(s.a);
                Collider2D* b = live_collider(s.b);
                if (!a || !b || !detail::in_world(a) || !detail::in_world(b)) continue;
                if (g_dispatch_pairs_ended && !has_pair(s.key)) continue;
                if (!stay_side_has_physics_bit(a, s.body_a, stay_bit) &&
                    !stay_side_has_physics_bit(b, s.body_b, stay_bit))
                    continue;
                last_kind = kind;
                any_delivered = true;
                Event ev;
                ev.kind = kind;
                ev.collider_a = s.a;
                ev.collider_b = s.b;
                ev.body_a = s.body_a;
                ev.body_b = s.body_b;
                ev.velocity_a = s.velocity_a;
                ev.velocity_b = s.velocity_b;
                ev.friction = s.friction;
                ev.bounciness = s.bounciness;
                ev.enabled = s.enabled;
                if (s.contact_count > 0) {
                    const auto* base = g_skipped_contacts.data() + s.contact_begin;
                    ev.contacts.assign(base, base + s.contact_count);
                }
                sink(ev);
            }
        };

        for (size_t i = 0; i < g_events.size(); i++) {
            const Event& e = g_events[i];
            if (e.kind == EventKind::TriggerStay) {
                const uint64_t key = pair_key(e.collider_a, e.collider_b);
                deliver_skipped(true, key, false);
                passed_trig_key = key;
                has_passed_trig = true;
            } else if (e.kind == EventKind::CollisionStay) {
                deliver_skipped(true, UINT64_MAX, true);
                skip_trig_pos = g_skipped_trigger_count;
                const uint64_t key = pair_key(e.collider_a, e.collider_b);
                deliver_skipped(false, key, false);
                passed_coll_key = key;
                has_passed_coll = true;
            }
            // Contacts a handler ended get their Exits once the messages of that kind are out (Unity's order),
            // BEFORE advancing g_dispatch_pos so an Exit cannot treat the upcoming Enter at index `i` as already seen.
            flush_before_kind(e.kind);
            g_dispatch_pos = i;
            last_kind = e.kind;
            any_delivered = true;
            // An earlier handler may have destroyed or disabled a collider of this pair: never deliver a gone side.
            Collider2D* a = live_collider(e.collider_a);
            Collider2D* b = live_collider(e.collider_b);
            if (!a || !b) continue;
            const bool exit = e.kind == EventKind::TriggerExit || e.kind == EventKind::CollisionExit;
            if (!exit && (!detail::in_world(a) || !detail::in_world(b))) continue;
            // A collider that left and came back within this dispatch (a pooled object deactivated and re-spawned
            // by a handler, then put back by a query's sync) is in the world again, but its old contacts ended:
            // their Enter and Stay are no longer due. A pair the next step finds is a new contact.
            if (!exit && g_dispatch_pairs_ended && !has_pair(pair_key(e.collider_a, e.collider_b))) continue;
            sink(e);
        }
        g_dispatch_pos = g_events.size();
        deliver_skipped(true, UINT64_MAX, true);
        deliver_skipped(false, UINT64_MAX, true);
        if (!g_deferred_exits.empty()) deliver_deferred_exits();
        g_dispatching = false;
        g_dispatch_pairs_ended = false;
    }
    if (hash_mode) finish_delivered_hash(hash_mode);
    dispatch_joint_breaks();
}

struct SavedBody {
    Rigidbody2D* rb;
    b2Vec2 pos, vel, move_target;
    float angle, ang_vel, move_angle, gravity_scale, linear_damping, angular_damping;
    bool restore_vel, restore_ang, held;
};
std::vector<SavedBody> g_saved_bodies;

void step(float dt, uint32_t layers) {
    b2World* w = g_world;
    const bool cache_on = substep_cache_enabled();
    // Before the step: MovePosition/MoveRotation as velocities (without gravity and damping for that step), frozen
    // axes, bodies outside the simulated layers held still. Only bodies needing post-step restoration enter
    // g_saved_bodies (skipping sleeping and unconstrained bodies without pending MovePosition/MoveRotation).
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
            const bool held =
                layers != 0xffffffffu && !((layers >> (rb->game_object ? rb->game_object->layer & 31 : 0)) & 1u);
            const bool do_move_pos = !held && rb->move_position && dt > 0;
            const bool do_move_rot = !held && rb->move_rotation && dt > 0;
            const uint32_t frozen_xy = rb->constraints & 3;
            if (!held && !do_move_pos && !do_move_rot && frozen_xy == 0) {
                rb->move_position = rb->move_rotation = false;
                if (rb->interpolation != 0) {
                    const b2Vec2 pos = b->GetPosition();
                    rb->interp_from = {pos.x, pos.y, b->GetAngle()};
                }
                if ((rb->constraints & 4) && b->GetAngularVelocity() != 0.0f) b->SetAngularVelocity(0);
                continue;
            }
            SavedBody s{rb, b->GetPosition(), b->GetLinearVelocity(), {0, 0}, b->GetAngle(), b->GetAngularVelocity(),
                        0, b->GetGravityScale(), b->GetLinearDamping(), b->GetAngularDamping(), false, false, false};
            rb->interp_from = {s.pos.x, s.pos.y, s.angle};
            if (held) {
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
            if (do_move_pos) {
                b->SetLinearVelocity({(rb->move_target.x - s.pos.x) / dt, (rb->move_target.y - s.pos.y) / dt});
                b->SetGravityScale(0);
                b->SetLinearDamping(0);
                s.move_target = {rb->move_target.x, rb->move_target.y};
                s.restore_vel = true;
                if (std::isfinite(rb->move_target.x) && std::isfinite(rb->move_target.y)) rb->body_pose_dirty = true;
            }
            if (do_move_rot) {
                b->SetAngularVelocity(wrap_angle(rb->move_angle - s.angle) / dt);
                b->SetAngularDamping(0);
                s.move_angle = rb->move_angle;
                s.restore_ang = true;
                if (std::isfinite(rb->move_angle)) rb->body_pose_dirty = true;
            }
            if (s.restore_vel || s.restore_ang) b->SetUnclampedMove(s.restore_vel, s.restore_ang);
            rb->move_position = rb->move_rotation = false;
            if (frozen_xy) {
                b2Vec2 v = b->GetLinearVelocity();
                if (frozen_xy & 1) v.x = 0;
                if (frozen_xy & 2) v.y = 0;
                b->SetLinearVelocity(v);
            }
            if (rb->constraints & 4) b->SetAngularVelocity(0);
            g_saved_bodies.push_back(s);
        }
        g_step_saved_bodies_for_test += g_saved_bodies.size();
        g_prep_serial++;
    }
    {
        static profile::Counter* p_b2 = nullptr;
        profile::Scope timed(physics_counter(p_b2, "physics2d: b2World::Step"));
        g_b2_step_calls_for_test++;
        w->Step(dt, g_settings.velocity_iterations, g_settings.position_iterations);
    }
    find_joint_breaks(dt);
    if (!g_saved_bodies.empty()) {
        static profile::Counter* p_prep = nullptr;
        profile::Scope timed(physics_counter(p_prep, "physics2d: step prep/post"));
        for (const SavedBody& s : g_saved_bodies) {
            b2Body* b = s.rb->body;
            if (!b) continue;
            if (s.restore_vel || s.restore_ang) b->SetUnclampedMove(false, false);
            if (s.held) {
                s.rb->step_held = true;
                b->SetTransform(s.pos, s.angle);
                b->SetLinearVelocity(s.vel);
                b->SetAngularVelocity(s.ang_vel);
                continue;
            }
            s.rb->step_moved_pos = s.restore_vel;
            s.rb->step_moved_rot = s.restore_ang;
            if (b->GetType() == b2_kinematicBody && (s.restore_vel || s.restore_ang)) {
                b2Vec2 p = s.restore_vel ? s.move_target : b->GetPosition();
                float a = s.restore_ang ? s.move_angle : b->GetAngle();
                if (s.rb->constraints & 1) p.x = s.pos.x;
                if (s.rb->constraints & 2) p.y = s.pos.y;
                if (s.rb->constraints & 4) a = s.angle;
                b->SetTransform(p, a);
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
    // Moved bodies write their poses back to their Transforms, parents before children.
    // Unity Physics2D:
    // - A simulated Kinematic child whose nearest simulated ancestor Rigidbody2D is an awake non-static body rides
    //   with its ancestor's Transform (syncing b2Body from Transform and waking up), except on channel(s) explicitly
    //   targeted by MovePosition / MoveRotation this step.
    // - Dynamic and Static children (and Kinematic children under a Static, sleeping, or non-Rigidbody2D ancestor)
    //   keep their own b2Body world pose, rewriting Transform if an ancestor moved.
    // - Sleeping non-driven bodies whose pose and Transform already match rb->synced (with no moved ancestor, no
    //   pending body_pose_dirty, and no displayed interpolation) skip write_pose().
    {
        static profile::Counter* p_write = nullptr;
        profile::Scope timed(physics_counter(p_write, "physics2d: write_pose"));
        // A body out of the world had interp_valid cleared when its b2Body went (destroy_body).
        refresh_live();
        const uint64_t parent_gen = physics2d_reparent_generation();
        if (!g_write_order_valid || g_write_order_live_gen != g_live_gen || g_write_order_parent_gen != parent_gen) {
            g_write_order.clear();
            g_write_order.reserve(g_live_bodies.size());
            g_write_order_has_nested = false;
            for (Rigidbody2D* rb : g_live_bodies) {
                Transform* tr = transform_of(rb);
                int d = 0;
                bool has_anc = false;
                for (const Transform* p = tr ? tr->parent : nullptr; p; p = p->parent) {
                    d++;
                    if (!has_anc) {
                        const GameObject* pgo = p->game_object;
                        if (pgo && alive(pgo)) {
                            for (const Component* comp : pgo->components) {
                                if (comp && comp->class_id == ClassID::Rigidbody2D && alive(comp) &&
                                    static_cast<const Rigidbody2D*>(comp)->body) {
                                    has_anc = true;
                                    break;
                                }
                            }
                        }
                    }
                }
                if (has_anc) g_write_order_has_nested = true;
                g_write_order.push_back({d, rb, has_anc, false});
            }
            std::stable_sort(g_write_order.begin(), g_write_order.end(),
                             [](const WriteOrderEntry& x, const WriteOrderEntry& y) { return x.depth < y.depth; });
            if (g_write_order_has_nested) {
                for (const WriteOrderEntry& e : g_write_order) {
                    if (!e.has_rb_ancestor) continue;
                    const Transform* tr = transform_of(e.rb);
                    for (const Transform* p = tr ? tr->parent : nullptr; p; p = p->parent) {
                        const GameObject* pgo = p->game_object;
                        if (!pgo || !alive(pgo)) continue;
                        for (Component* comp : pgo->components) {
                            if (comp && comp->class_id == ClassID::Rigidbody2D && alive(comp)) {
                                auto* anc_rb = static_cast<Rigidbody2D*>(comp);
                                if (!anc_rb->body) continue;
                                for (WriteOrderEntry& ae : g_write_order) {
                                    if (ae.rb == anc_rb) {
                                        ae.has_rb_descendant = true;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                }
            }
            g_write_order_valid = true;
            g_write_order_live_gen = g_live_gen;
            g_write_order_parent_gen = parent_gen;
        }
        g_written_parent_transforms.clear();
        if (++g_write_driver_serial == 0) {
            g_write_driver_serial = 1;
            for (Rigidbody2D* rb : g_bodies) rb->step_driver_serial = 0;
        }
        bool any_driver_with_children = false;
        for (const WriteOrderEntry& entry : g_write_order) {
            Rigidbody2D* rb = entry.rb;
            const bool moved_pos = rb->step_moved_pos;
            const bool moved_rot = rb->step_moved_rot;
            const bool held = rb->step_held;
            rb->step_moved_pos = false;
            rb->step_moved_rot = false;
            rb->step_held = false;
            b2Body* b = rb->body;
            if (!b || !b->IsEnabled()) {
                clear_interp_display(rb);
                continue;
            }
            Transform* tr = transform_of(rb);
            const bool static_body = b->GetType() == b2_staticBody;
            if (!held && entry.has_rb_ancestor && rb->body_type == 1 && any_driver_with_children &&
                nearest_ancestor_drove(tr)) {
                const Pose cur = tr ? transform_pose(tr) : Pose{};
                const b2Vec2 cur_b2 = b->GetPosition();
                const float cur_ang = b->GetAngle();
                const b2Vec2 target_pos = moved_pos ? cur_b2 : b2Vec2{cur.x, cur.y};
                const float target_ang = moved_rot ? cur_ang : cur.angle;
                if (!tr || !std::isfinite(target_pos.x) || !std::isfinite(target_pos.y) ||
                    !std::isfinite(target_ang)) {
                    clear_interp_display(rb);
                    continue;
                }
                rb->interp_displayed = false;
                rb->interp_written_version = 0;
                rb->body_pose_dirty = false;
                if (target_pos.x != cur_b2.x || target_pos.y != cur_b2.y || target_ang != cur_ang) {
                    b->SetTransform(target_pos, target_ang);
                }
                if (!b->IsAwake()) b->SetAwake(true);
                const uint64_t tr_ver_before = tr->transform_version;
                bool own_rigid = false;
                Transform* written_t = write_pose(rb, target_pos, target_ang, nullptr, false, &own_rigid);
                if (written_t && entry.has_rb_descendant)
                    g_written_parent_transforms.push_back(
                        {written_t, tr_ver_before, written_t->transform_version, own_rigid});
                rb->step_driver_serial = g_write_driver_serial;
                if (entry.has_rb_descendant) any_driver_with_children = true;
                rb->interp_to = {target_pos.x, target_pos.y, target_ang};
                rb->interp_valid = rb->interpolation != 0;
                continue;
            }
            const bool has_written_ancestor =
                entry.has_rb_ancestor && !g_written_parent_transforms.empty() && ancestor_written(tr);
            if (static_body && !rb->body_pose_dirty && !has_written_ancestor) {
                clear_interp_display(rb);
                continue;
            }
            const b2Vec2 p = b->GetPosition();
            const float ang = b->GetAngle();
            if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(ang) ||
                (!rb->body_pose_dirty && (!rb->has_synced || !pose_is_finite(rb->synced)))) {
                clear_interp_display(rb);
                continue;
            }
            if (cache_on && !rb->body_pose_dirty && !rb->interp_displayed && rb->has_synced &&
                p.x == rb->synced.x && p.y == rb->synced.y &&
                (ang == rb->synced.angle || wrap_angle(ang) == rb->synced.angle) &&
                (rb->has_synced_body_basis ||
                 (rb->pose_written_version != 0 && rb->pose_written_version == rb->synced_transform_version)) &&
                !has_written_ancestor) {
                if (!held && !static_body && b->IsAwake()) {
                    rb->step_driver_serial = g_write_driver_serial;
                    if (entry.has_rb_descendant) any_driver_with_children = true;
                }
                if (!static_body &&
                    (rb->interpolation == 2 ||
                     (rb->interpolation == 1 &&
                      (rb->interp_from.x != p.x || rb->interp_from.y != p.y || rb->interp_from.angle != ang)))) {
                    rb->interp_to = {p.x, p.y, ang};
                    rb->interp_valid = true;
                } else {
                    rb->interp_valid = false;
                }
                continue;
            }
            rb->interp_displayed = false;
            rb->interp_written_version = 0;
            rb->body_pose_dirty = false;
            const uint64_t tr_ver_before = tr ? tr->transform_version : 0;
            bool own_rigid = false;
            Transform* written_t =
                write_pose(rb, p, ang, nullptr, entry.has_rb_ancestor && !g_written_parent_transforms.empty(),
                           &own_rigid);
            if (written_t && entry.has_rb_descendant)
                g_written_parent_transforms.push_back(
                    {written_t, tr_ver_before, written_t->transform_version, own_rigid});
            if (!held && !static_body && b->IsAwake()) {
                rb->step_driver_serial = g_write_driver_serial;
                if (entry.has_rb_descendant) any_driver_with_children = true;
            }
            rb->interp_to = {p.x, p.y, ang};
            rb->interp_valid = !static_body && rb->interpolation != 0;
        }
        g_any_interp_displayed = false;
    }
    build_step_cols();
    g_pairs_next.clear();
    find_trigger_pairs(g_pairs_next);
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
    sync(true, true);
    refresh_live();
    if (g_live_bodies.empty() && g_live_colliders.empty() && g_pairs.empty() && g_broken_joints.empty() &&
        !event_hash_mode()) {
        g_events.clear();
        g_step_cols.clear();
        invalidate_step_cols();
        g_any_interp_displayed = false;
        g_prep_serial++;
        g_stepping = false;
        return true;
    }
    step(dt, layers);
    dispatch();
    g_stepping = false;
    return true;
}

namespace {
double g_step_time = 0;  // Time.fixedTime of the last FixedUpdate step
float g_step_dt = 0;
std::vector<Rigidbody2D*> g_interp_todo;

// Interpolated / extrapolated bodies at `time` (Unity's Rigidbody2D.interpolation).
void interpolate(double time) {
    if (!(g_step_dt > 0)) return;
    static profile::Counter* p_interp = nullptr;
    profile::Scope timed(physics_counter(p_interp, "physics2d: interpolate"));
    const float t = float(std::clamp((time - g_step_time) / g_step_dt, 0.0, 1.0));
    const float dt_ex = float(std::clamp(time - g_step_time, 0.0, double(g_step_dt)));
    refresh_live();
    // Inspect all candidates before writing any Transform so an interpolated parent writing first does not look like
    // an external edit to an interpolated child, and skip bodies whose 2D pose was edited externally since the last
    // physics write (e.g., a teleport while Time.timeScale == 0 or between FixedUpdate steps).
    g_interp_todo.clear();
    uint64_t epoch = 0;
    bool any_nested = false;
    for (Rigidbody2D* rb : g_live_bodies) {
        if (!rb->interp_valid) continue;
        if (rb->interpolation == 0 || !rb->body || !rb->body->IsEnabled() ||
            rb->body->GetType() == b2_staticBody || !body_wanted(rb)) {
            clear_interp_display(rb);
            continue;
        }
        Transform* tr = transform_of(rb);
        if (!tr) {
            clear_interp_display(rb);
            continue;
        }
        if (epoch == 0) epoch = ++g_world_version_epoch;
        const uint64_t wv = effective_world_version(tr, epoch);
        const uint64_t expected_ver = rb->interp_displayed ? rb->interp_written_version : rb->written_version;
        if (expected_ver == 0 || expected_ver != wv) {
            if (!rb->has_synced_transform_pose || transform_pose_changed(transform_pose(tr), rb->synced_transform_pose)) {
                clear_interp_display(rb);
                continue;
            }
        }
        if (tr->parent) any_nested = true;
        g_interp_todo.push_back(rb);
    }
    if (g_interp_todo.empty()) return;
    if (any_nested && g_interp_todo.size() > 1) {
        std::stable_sort(g_interp_todo.begin(), g_interp_todo.end(),
                         [](const Rigidbody2D* a, const Rigidbody2D* b) {
                             return depth_of(transform_of(a)) < depth_of(transform_of(b));
                         });
    }
    g_written_parent_transforms.clear();
    for (Rigidbody2D* rb : g_interp_todo) {
        const Pose& a = rb->interp_from;
        const Pose& b = rb->interp_to;
        Transform* written_t = nullptr;
        if (rb->interpolation == 2) {
            const b2Vec2 v = rb->body->GetLinearVelocity();
            const float w = rb->body->GetAngularVelocity();
            if (!rb->interp_displayed && v.x == 0.0f && v.y == 0.0f && w == 0.0f &&
                (g_written_parent_transforms.empty() || !ancestor_written(transform_of(rb)))) {
                continue;
            }
            written_t = write_visual_pose(rb, {b.x + v.x * dt_ex, b.y + v.y * dt_ex}, b.angle + w * dt_ex);
        } else {
            written_t = write_visual_pose(rb, {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t},
                                          a.angle + wrap_angle(b.angle - a.angle) * t);
        }
        if (written_t && !written_t->children.empty())
            g_written_parent_transforms.push_back({written_t, 0, 0, false});
    }
}
}  // namespace

void reset_interpolation() {
    if (!g_any_interp_displayed) return;
    g_any_interp_displayed = false;
    if (!g_world) return;
    static profile::Counter* p_reset = nullptr;
    profile::Scope timed(physics_counter(p_reset, "physics2d: reset_interpolation"));
    refresh_live();
    g_interp_todo.clear();
    uint64_t epoch = 0;
    bool any_nested = false;
    for (Rigidbody2D* rb : g_live_bodies) {
        if (!rb->interp_displayed) continue;
        Transform* tr = transform_of(rb);
        if (!tr || !rb->body || !rb->body->IsEnabled() || rb->body->GetType() == b2_staticBody || !body_wanted(rb)) {
            clear_interp_display(rb);
            continue;
        }
        if (epoch == 0) epoch = ++g_world_version_epoch;
        const uint64_t wv = effective_world_version(tr, epoch);
        if (rb->interp_written_version == 0 || rb->interp_written_version != wv) {
            if (!rb->has_synced_transform_pose || transform_pose_changed(transform_pose(tr), rb->synced_transform_pose)) {
                // Script externally edited Transform between interpolate() and EarlyUpdate: keep the edit.
                clear_interp_display(rb);
                continue;
            }
            rb->interp_written_version = 0;
        }
        rb->interp_displayed = false;
        if (tr->parent) any_nested = true;
        g_interp_todo.push_back(rb);
    }
    if (g_interp_todo.empty()) return;
    if (any_nested && g_interp_todo.size() > 1) {
        std::stable_sort(g_interp_todo.begin(), g_interp_todo.end(),
                         [](const Rigidbody2D* a, const Rigidbody2D* b) {
                             return depth_of(transform_of(a)) < depth_of(transform_of(b));
                         });
    }
    for (Rigidbody2D* rb : g_interp_todo) {
        const bool own_visual = rb->interp_written_version != 0;
        rb->interp_written_version = 0;
        const Pose& dst = rb->interp_to;
        write_pose(rb, {dst.x, dst.y}, dst.angle, own_visual ? &rb->interp_displayed_pose : nullptr);
    }
}

namespace {
struct OverlapGenerations {
    uint64_t tf = ~uint64_t(0);
    uint64_t rb3d = ~uint64_t(0);
    uint64_t rb2d = ~uint64_t(0);
    uint64_t box2d = ~uint64_t(0);
    uint64_t circle2d = ~uint64_t(0);
    uint64_t polygon2d = ~uint64_t(0);
    uint64_t capsule2d = ~uint64_t(0);
    uint64_t edge2d = ~uint64_t(0);
    uint64_t composite2d = ~uint64_t(0);
    uint64_t move2d = ~uint64_t(0);

    bool operator==(const OverlapGenerations& o) const noexcept {
        return tf == o.tf && rb3d == o.rb3d && rb2d == o.rb2d && box2d == o.box2d && circle2d == o.circle2d &&
               polygon2d == o.polygon2d && capsule2d == o.capsule2d && edge2d == o.edge2d &&
               composite2d == o.composite2d && move2d == o.move2d;
    }
};

OverlapGenerations current_overlap_generations() noexcept {
    return {
        transform_reparent_generation(),
        class_generation(ClassID::Rigidbody),
        class_generation(ClassID::Rigidbody2D),
        class_generation(ClassID::BoxCollider2D),
        class_generation(ClassID::CircleCollider2D),
        class_generation(ClassID::PolygonCollider2D),
        class_generation(ClassID::CapsuleCollider2D),
        class_generation(ClassID::EdgeCollider2D),
        class_generation(ClassID::CompositeCollider2D),
        physics_component_move_generation(),
    };
}

bool g_overlap_pending_dispatch = false;
OverlapGenerations g_overlap_gens{};
bool g_overlap_shares_rb3d = false;

bool transform_has_rb3d_ancestor(Transform* t) {
    for (; t; t = t->parent) {
        GameObject* go = t->game_object;
        if (!go) continue;
        for (Component* c : go->components) {
            if (c && c->class_id == ClassID::Rigidbody && !c->destroyed && !c->destroying) return true;
        }
    }
    return false;
}
}  // namespace

bool has_fixed_step_work() {
    return settings().simulation_mode == 0 && (g_world != nullptr || !g_bodies.empty() || !g_colliders.empty());
}

bool shares_transform_with_3d_rigidbody() {
    if (g_bodies.empty() && g_colliders.empty()) return false;
    const OverlapGenerations gens = current_overlap_generations();
    if (gens == g_overlap_gens) {
        return g_overlap_shares_rb3d;
    }
    bool shared = false;
    for (Rigidbody2D* b : g_bodies) {
        if (!b || !alive(b) || !b->game_object) continue;
        if (transform_has_rb3d_ancestor(b->game_object->transform())) {
            shared = true;
            break;
        }
    }
    if (!shared) {
        for (Collider2D* c : g_colliders) {
            if (!c || !alive(c) || !c->game_object) continue;
            if (transform_has_rb3d_ancestor(c->game_object->transform())) {
                shared = true;
                break;
            }
        }
    }
    g_overlap_gens = gens;
    g_overlap_shares_rb3d = shared;
    return shared;
}

bool fixed_update_step_only(float dt, double fixed_time) {
    if (g_stepping || g_overlap_pending_dispatch) {
        RWARN("physics2d", "Physics2D.Simulate called while the world is stepping; ignored");
        return false;
    }
    if (settings().simulation_mode != 0) return false;
    if (!g_world && g_bodies.empty() && g_colliders.empty()) return false;
    if (!(dt > 0)) return false;
    static profile::Counter* p_fixed = nullptr;
    profile::Scope timed(physics_counter(p_fixed, "physics2d: fixed_update"));
    ensure_world();
    g_stepping = true;
    sync(true, true);
    refresh_live();
    if (g_live_bodies.empty() && g_live_colliders.empty() && g_pairs.empty() && g_broken_joints.empty() &&
        !event_hash_mode()) {
        g_events.clear();
        g_step_cols.clear();
        invalidate_step_cols();
        g_any_interp_displayed = false;
        g_prep_serial++;
        g_stepping = false;
        g_step_time = fixed_time;
        g_step_dt = dt;
        return false;
    }
    step(dt, g_settings.simulation_layers);
    g_step_time = fixed_time;
    g_step_dt = dt;
    g_overlap_pending_dispatch = true;
    return true;
}

void fixed_update_dispatch_only() {
    if (!g_overlap_pending_dispatch) return;
    g_overlap_pending_dispatch = false;
    static profile::Counter* p_fixed = nullptr;
    profile::Scope timed(physics_counter(p_fixed, "physics2d: fixed_update"));
    dispatch();
    g_stepping = false;
}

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

void sync_transforms() { sync(true, false); }

void prepare_query() {
    sync(settings().auto_sync_transforms, false);
    detail::sync_fixture_layers();
}

void mark_joints_dirty() { g_joints_dirty = true; }

void mark_dirty() {
    g_dirty_all = true;
    g_joints_dirty = true;
}

void mark_dirty(GameObject* root) {
    if (!root || root->persistent_asset) return;
    if (Transform* t = root->transform(); t && t->physics_subtree_count == 0) return;
    g_dirty_roots.insert(root->instance_id);
}

void behaviour_enabled_changed(Behaviour* b) {
    if (!b) return;
    if (class_is_joint2d_base(b->class_id)) {
        g_joints_dirty = true;
        return;
    }
    if (!is_collider(b->class_id)) return;
    auto* c = static_cast<Collider2D*>(b);
    c->epoch++;  // disabled and enabled again between two steps: still an Exit and a new Enter
    mark_step_col_dirty(c);
    g_pending.insert(c);
    if (!c->enabled) colliders_leaving(c, false);
}

namespace {

// The colliders on `go` and below it, active or not.
void collect_colliders(GameObject* go, std::vector<Collider2D*>& out, bool* found_body_or_joint = nullptr) {
    if (!go || !alive(go)) return;
    Transform* t = go->transform();
    if (t && t->physics_subtree_count == 0) return;
    for (Component* comp : go->components) {
        if (!comp || !alive(comp)) continue;
        if (is_collider(comp->class_id)) out.push_back(static_cast<Collider2D*>(comp));
        else if (found_body_or_joint &&
                 (comp->class_id == ClassID::Rigidbody2D || class_is_joint2d_base(comp->class_id)))
            *found_body_or_joint = true;
    }
    if (t)
        for (Transform* ch : t->children)
            if (ch && ch->physics_subtree_count > 0) collect_colliders(ch->game_object, out, found_body_or_joint);
}

bool subtree_has_body_or_joint(GameObject* go) {
    if (!go || !alive(go)) return false;
    Transform* t = go->transform();
    if (t && t->physics_subtree_count == 0) return false;
    for (Component* comp : go->components) {
        if (!comp || !alive(comp)) continue;
        if (comp->class_id == ClassID::Rigidbody2D || class_is_joint2d_base(comp->class_id)) return true;
    }
    if (t)
        for (Transform* ch : t->children)
            if (ch && ch->physics_subtree_count > 0 && subtree_has_body_or_joint(ch->game_object)) return true;
    return false;
}

// Ends every contact of the colliders `ids` (sorted) has: their pairs go, and with callbacksOnDisable the Exits of
// those the scripts saw begin are added to `exits`, trigger contacts first.
void end_contacts(const std::vector<int32_t>& ids, std::vector<Event>& exits) {
    const bool send = settings().callbacks_on_disable;
    auto has = [&ids](int32_t id) { return std::binary_search(ids.begin(), ids.end(), id); };
    size_t collisions_from = exits.size();
    size_t w = 0;
    for (size_t r = 0; r < g_pairs.size(); r++) {
        Pair& p = g_pairs[r];
        if (!has(p.a) && !has(p.b)) {
            if (w != r) g_pairs[w] = std::move(p);
            w++;
            continue;
        }
        const bool seen = !g_dispatching || p.enter_event < 0 || size_t(p.enter_event) <= g_dispatch_pos;
        if (!send || !seen) continue;
        Event e;
        e.kind = p.trigger ? EventKind::TriggerExit : EventKind::CollisionExit;
        fill_event_from_live(e, p, live_collider(p.a), live_collider(p.b));
        if (p.trigger) {
            exits.insert(exits.begin() + std::ptrdiff_t(collisions_from), std::move(e));
            collisions_from++;
        } else {
            exits.push_back(std::move(e));
        }
    }
    if (w != g_pairs.size() && g_dispatching) g_dispatch_pairs_ended = true;
    g_pairs.resize(w);
}

}  // namespace

void colliders_leaving(Object* o, bool destroyed, const ExitBatch& batch) {
    if (!o || !alive(o)) return;
    std::vector<Collider2D*> cols;
    if (o->class_id == ClassID::GameObject) {
        auto* go = static_cast<GameObject*>(o);
        if (go->persistent_asset) return;
        if (Transform* t = go->transform(); t && t->physics_subtree_count == 0) return;
        if (g_colliders.empty()) {
            if (!g_joints.empty() && subtree_has_body_or_joint(go)) g_joints_dirty = true;
            return;
        }
        bool found_body_or_joint = false;
        collect_colliders(go, cols, g_joints.empty() ? nullptr : &found_body_or_joint);
        if (found_body_or_joint) g_joints_dirty = true;
    } else if (is_collider(o->class_id)) {
        if (g_colliders.empty()) return;
        cols.push_back(static_cast<Collider2D*>(o));
    } else {
        if (!g_joints.empty() && (o->class_id == ClassID::Rigidbody2D || class_is_joint2d_base(o->class_id)))
            g_joints_dirty = true;
        return;
    }
    if (cols.empty()) return;
    std::vector<int32_t> ids;
    for (Collider2D* c : cols) {
        if (destroyed) c->doomed = true;
        ids.push_back(c->instance_id);
    }
    std::sort(ids.begin(), ids.end());
    std::vector<Event> exits;
    if (!g_pairs.empty()) end_contacts(ids, exits);
    // Out of the world now: queries and the next step don't see them (each was in it, or isn't wanted any more).
    if (g_world)
        for (Collider2D* c : cols)
            if (c->host && !collider_wanted(c)) {
                destroy_fixtures(c);
                c->epoch++;
                c->attached_id = 0;
            }
    if (exits.empty()) return;
    if (g_dispatching) {
        for (Event& e : exits) g_deferred_exits.push_back(std::move(e));
        return;
    }
    if (batch) return batch(exits, deliver_exit);
    for (const Event& e : exits) deliver_exit(e);
}

bool has_world() { return g_world != nullptr; }

void settings_changed() {
    if (g_world) g_world->SetGravity({g_settings.gravity.x, g_settings.gravity.y});
}

void layer_matrix_changed() {
    g_layer_matrix_cached = false;
    g_trigger_cache_dirty = true;
    invalidate_step_cols();
    for (Collider2D* c : g_colliders)
        for (b2Fixture* f : c->fixtures) f->Refilter();
    for (Rigidbody2D* rb : g_bodies)
        if (rb->body && rb->body->GetType() != b2_staticBody) rb->body->SetAwake(true);
}

void set_ignore_collision(Collider2D* a, Collider2D* b, bool ignore) {
    if (!a || !b || a == b) return;
    const uint64_t k = pair_key(a->instance_id, b->instance_id);
    const bool changed = ignore ? g_ignored.insert(k).second : (g_ignored.erase(k) != 0);
    if (!changed) return;
    if (ignore) {
        a->has_ignored = true;
        b->has_ignored = true;
    }
    a->trigger_cache.valid = false;
    b->trigger_cache.valid = false;
    mark_step_col_dirty(a);
    mark_step_col_dirty(b);
    for (b2Fixture* f : a->fixtures) f->Refilter();
    for (b2Fixture* f : b->fixtures) f->Refilter();
    if (a->host && a->host->GetType() != b2_staticBody) a->host->SetAwake(true);
    if (b->host && b->host != a->host && b->host->GetType() != b2_staticBody) b->host->SetAwake(true);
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
    clear_interp_display(rb);
    if (!rb->body) {
        if (Transform* t = transform_of(rb)) {
            const float raw_z = t->position().z;
            t->set_position({p.x, p.y, std::isfinite(raw_z) ? raw_z : 0.0f});
        }
        return;
    }
    const bool is_static = rb->body->GetType() == b2_staticBody;
    if (is_static) wake_body_overlapping(rb->body);
    rb->body->SetTransform({p.x, p.y}, rb->body->GetAngle());
    if (is_static) {
        wake_body_overlapping(rb->body);
        mark_body_step_cols_dirty(rb->body);
    } else {
        rb->body->SetAwake(true);
    }
    // Snapshot Transform's current 2D pose into rb->synced so subsequent non-pose Transform edits (scale, Z) do not
    // cause sync_body_pose to overwrite rb->body back to the stale Transform, while an explicit later Transform move
    // still wins. body_pose_dirty ensures Static bodies also write back to Transform at the end of the next step.
    if (Transform* t = transform_of(rb)) {
        rb->synced = transform_pose(t);
        rb->has_synced = true;
        rb->synced_transform_pose = rb->synced;
        rb->has_synced_transform_pose = pose_is_finite(rb->synced);
        rb->synced_transform_version = 0;
        rb->written_version = 0;
        rb->accounted_version = 0;
        rb->pose_written_version = 0;
        rb->has_synced_body_basis = false;
    }
    rb->body_pose_dirty = true;
}

void set_body_angle(Rigidbody2D* rb, float radians) {
    if (!rb || !std::isfinite(radians)) return;
    prepare_query();
    clear_interp_display(rb);
    if (!rb->body) {
        if (Transform* t = transform_of(rb)) {
            const float cur_angle = transform_pose(t).angle;
            if (std::isfinite(cur_angle)) {
                const float d = wrap_angle(radians - cur_angle);
                const detmath::SinCos h = detmath::sincos(d * 0.5f);
                t->set_rotation(Quaternion{0, 0, h.s, h.c} * t->rotation());
            } else {
                const detmath::SinCos h = detmath::sincos(wrap_angle(radians) * 0.5f);
                t->set_rotation({0, 0, h.s, h.c});
            }
        }
        return;
    }
    const bool is_static = rb->body->GetType() == b2_staticBody;
    if (is_static) wake_body_overlapping(rb->body);
    rb->body->SetTransform(rb->body->GetPosition(), radians);
    if (is_static) {
        wake_body_overlapping(rb->body);
        mark_body_step_cols_dirty(rb->body);
    } else {
        rb->body->SetAwake(true);
    }
    if (Transform* t = transform_of(rb)) {
        rb->synced = transform_pose(t);
        rb->has_synced = true;
        rb->synced_transform_pose = rb->synced;
        rb->has_synced_transform_pose = pose_is_finite(rb->synced);
        rb->synced_transform_version = 0;
        rb->written_version = 0;
        rb->accounted_version = 0;
        rb->pose_written_version = 0;
        rb->has_synced_body_basis = false;
    }
    rb->body_pose_dirty = true;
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
    if (rb->interpolation == 0 || !rb->simulated || box2d_type(rb) == b2_staticBody) {
        clear_interp_display(rb);
    }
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

void collider_changed(Collider2D* c, bool now, bool from_animator) {
    if (!c) return;
    c->changed();
    note_anim_target_write(c, AnimWriteDomain::Collider2D, from_animator);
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

// Unity's auto configuration:
// - SpringJoint2D / HingeJoint2D: connectedAnchor at anchor's world point (in connected body's Transform space, or
//   world space); for SpringJoint2D also distance between world anchors (at least b2_linearSlop).
// - TargetJoint2D: target at anchor's world point.
// - RelativeJoint2D: linearOffset and angularOffset from attached body relative to connected body (or world origin).
void configure_joint(Joint2D* j, bool anchor, bool distance) {
    if (!j) return;
    Transform* ta = transform_of(j);
    if (!ta) return;
    if (j->class_id == ClassID::TargetJoint2D) {
        if (anchor && j->auto_configure_target) j->target = world_affine(ta).apply(j->anchor);
        return;
    }
    Rigidbody2D* other = connected_body(j);
    Transform* tb = other ? transform_of(other) : nullptr;
    if (j->class_id == ClassID::RelativeJoint2D) {
        if (anchor && j->auto_configure_offset) {
            const Pose pa = transform_pose(ta);
            const Pose pb = tb ? transform_pose(tb) : Pose{0, 0, 0};
            const Vector2 d = {pa.x - pb.x, pa.y - pb.y};
            const detmath::SinCos sc = detmath::sincos(pb.angle);
            j->linear_offset = {sc.c * d.x + sc.s * d.y, -sc.s * d.x + sc.c * d.y};
            j->angular_offset = (pa.angle - pb.angle) * unity_math::kRad2Deg;
        }
        return;
    }
    const Vector2 world_a = world_affine(ta).apply(j->anchor);
    if (anchor && j->auto_configure_connected_anchor)
        j->connected_anchor = tb ? inverse_apply(world_affine(tb), world_a) : world_a;
    if (j->class_id == ClassID::SpringJoint2D && distance && j->auto_configure_distance) {
        const Vector2 world_b = tb ? world_affine(tb).apply(j->connected_anchor) : j->connected_anchor;
        const Vector2 d = sub(world_a, world_b);
        j->distance = std::max(std::sqrt(d.x * d.x + d.y * d.y), b2_linearSlop);  // Unity's least, 0.005
    }
}

int32_t hinge_limit_state(const Joint2D* j) {
    if (!j || j->class_id != ClassID::HingeJoint2D || !j->joint) return 0;
    const auto* rj = static_cast<const b2RevoluteJoint*>(j->joint);
    if (!rj->IsLimitEnabled()) return 0;
    const float lo = rj->GetLowerLimit();
    const float hi = rj->GetUpperLimit();
    if (std::fabs(hi - lo) < 2.0f * b2_angularSlop) return 3;  // EqualLimits
    const float angle = rj->GetJointAngle();
    if (angle <= lo) return 1;  // LowerLimit
    if (angle >= hi) return 2;  // UpperLimit
    return 0;                   // Inactive
}

float hinge_reference_angle(const Joint2D* j) {
    if (!j || j->class_id != ClassID::HingeJoint2D) return 0.0f;
    if (j->joint) return static_cast<const b2RevoluteJoint*>(j->joint)->GetReferenceAngle() * unity_math::kRad2Deg;
    const Transform* ta = transform_of(j);
    const Rigidbody2D* other = connected_body(j);
    const Transform* tb = other ? transform_of(other) : nullptr;
    const float ang_a = ta ? transform_pose(ta).angle : 0.0f;
    const float ang_b = tb ? transform_pose(tb).angle : 0.0f;
    return (ang_b - ang_a) * unity_math::kRad2Deg;
}

float hinge_joint_angle(const Joint2D* j) {
    if (!j || j->class_id != ClassID::HingeJoint2D || !j->joint) return 0.0f;
    return static_cast<const b2RevoluteJoint*>(j->joint)->GetJointAngle() * unity_math::kRad2Deg;
}

float hinge_joint_speed(const Joint2D* j) {
    if (!j || j->class_id != ClassID::HingeJoint2D || !j->joint) return 0.0f;
    return static_cast<const b2RevoluteJoint*>(j->joint)->GetJointSpeed() * unity_math::kRad2Deg;
}

float hinge_motor_torque(const Joint2D* j, float time_step) {
    if (!j || j->class_id != ClassID::HingeJoint2D || !j->joint || !(time_step > 0.0f)) return 0.0f;
    return static_cast<const b2RevoluteJoint*>(j->joint)->GetMotorTorque(1.0f / time_step);
}

Vector2 relative_target(const Joint2D* j) {
    if (!j || j->class_id != ClassID::RelativeJoint2D) return {0, 0};
    if (j->joint && j->joint_b) {
        const auto* mj = static_cast<const b2MotorJoint*>(j->joint);
        const b2Vec2 t = j->joint_b->GetWorldPoint(mj->GetLinearOffset());
        return {t.x, t.y};
    }
    const Rigidbody2D* other = connected_body(j);
    const Transform* tb = other ? transform_of(other) : nullptr;
    if (!tb) return j->linear_offset;
    const Pose pb = transform_pose(tb);
    const detmath::SinCos sc = detmath::sincos(pb.angle);
    return {pb.x + sc.c * j->linear_offset.x - sc.s * j->linear_offset.y,
            pb.y + sc.s * j->linear_offset.x + sc.c * j->linear_offset.y};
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

namespace detail {
void touching_trigger_colliders(const Collider2D* c, SmallBuf<Collider2D*, 32>& out) {
    if (!in_world(c)) return;
    const bool ptrs_safe = (g_pairs_retire_gen == g_collider_retire_gen);
    for (const Pair& p : g_pairs) {
        if (!p.trigger) continue;
        Collider2D* other = nullptr;
        if (p.a == c->instance_id) other = ptrs_safe ? p.col_b : live_collider(p.b);
        else if (p.b == c->instance_id) other = ptrs_safe ? p.col_a : live_collider(p.a);
        else continue;
        if (other && alive(other)) out.push_back(other);
    }
}
}  // namespace detail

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

void set_event_hash_mode_for_test(int mode) { g_event_hash_override = mode; }

void set_substep_cache_enabled_for_test(bool enabled) {
    g_substep_cache_override = enabled ? 1 : 0;
    g_certs.clear();
    g_joint_transform_gen = 0;
    if (enabled) g_joints_dirty = true;
    clear_shape_dirty_colliders();
    g_pose_full_dirty = true;
    g_last_pose_reparent_gen = 0;
    g_trigger_cache_dirty = true;
    invalidate_step_cols();
    for (Collider2D* c : g_colliders) c->trigger_cache.valid = false;
    for (Rigidbody2D* rb : g_bodies) {
        rb->has_synced_body_basis = false;
        rb->has_synced_joint_basis = false;
        rb->joint_anchor_version = 0;
        rb->subtree_check_live_gen = 0;
        rb->parent_chain.valid = false;
        rb->pose_written_version = 0;
    }
}

uint64_t pose_sync_walks_for_test() { return g_pose_sync_walks_for_test; }

uint64_t pose_sync_full_walks_for_test() { return g_pose_sync_full_walks_for_test; }

uint64_t pose_sync_dirty_visits_for_test() { return g_pose_sync_dirty_visits_for_test; }

uint64_t joint_sync_calls_for_test() { return g_joint_sync_calls_for_test; }

uint64_t joint_basis_recomputes_for_test() { return g_joint_basis_recomputes_for_test; }

uint64_t start_in_aabb_walks_for_test() { return g_start_in_aabb_walks_for_test; }

uint64_t write_pose_calls_for_test() { return g_write_pose_calls_for_test; }

uint64_t step_saved_bodies_for_test() { return g_step_saved_bodies_for_test; }

uint64_t trigger_bucket_builds_for_test() { return g_trigger_bucket_builds_for_test; }

uint64_t live_refresh_count_for_test() { return g_live_gen; }

uint64_t b2_step_calls_for_test() { return g_b2_step_calls_for_test; }

uint64_t step_cols_full_rebuilds_for_test() { return g_step_cols_full_rebuilds_for_test; }

size_t ignored_pair_count_for_test() { return g_ignored.size(); }

void reset_for_test() {
    g_pose_sync_walks_for_test = 0;
    g_pose_sync_full_walks_for_test = 0;
    g_pose_sync_dirty_visits_for_test = 0;
    g_joint_sync_calls_for_test = 0;
    g_joint_basis_recomputes_for_test = 0;
    g_start_in_aabb_walks_for_test = 0;
    g_write_pose_calls_for_test = 0;
    g_step_saved_bodies_for_test = 0;
    g_trigger_bucket_builds_for_test = 0;
    g_b2_step_calls_for_test = 0;
    g_step_cols_full_rebuilds_for_test = 0;
    g_hash_steps = 0;
    g_cum_pairs_hash = 14695981039346656037ULL;
    g_cum_events_hash = 14695981039346656037ULL;
    g_total_hashed_events = 0;
    g_step_delivered_hash = 14695981039346656037ULL;
    g_step_delivered_count = 0;
    g_cum_delivered_hash = 14695981039346656037ULL;
    g_total_delivered_callbacks = 0;
    g_substep_cache_override = -1;
    g_event_hash_override = -1;
    g_overlap_pending_dispatch = false;
    g_overlap_gens = {};
    g_overlap_shares_rb3d = false;
    g_skipped_stays.clear();
    g_skipped_contacts.clear();
    g_skipped_trigger_count = 0;
    g_certs.clear();
    g_certs_pruned_at = 0;
    clear_physics_dirty_transforms();
    clear_shape_dirty_colliders();
    g_shape_dirty_scratch.clear();
    g_pose_dirty_buf.clear();
    g_pose_root_buf.clear();
    g_pose_walk_stack.clear();
    g_pose_dirty_bodies.clear();
    g_pose_dirty_colliders.clear();
    g_last_pose_transform_gen = 0;
    g_last_pose_reparent_gen = 0;
    g_last_pose_layer_gen = 0;
    g_last_pose_shape_gen = 0;
    g_last_component_move_gen = 0;
    g_pose_full_dirty = true;
    g_joint_anchors_dirty = false;
    g_has_detached_host_collider = false;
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
    g_multi_fixture_layers_dirty = true;
    g_multi_fixture_cache_live_gen = 0;
    g_multi_fixture_cache_layer_gen = 0;
    g_multi_fixture_solid_layers = 0;
    g_multi_fixture_sensor_layers = 0;
    g_written_parent_transforms.clear();
    g_collider_retire_gen++;
    g_pairs_retire_gen = 0;
    g_deferred_exits.clear();
    g_dispatching = false;
    g_dispatch_pairs_ended = false;
    g_dispatch_pos = 0;
    for (Collider2D* c : g_colliders) {
        c->fixtures.clear();
        c->multi_fixture = false;
        c->reach = -1.0f;
        c->all_polygons = false;
        c->host = nullptr;
        c->own_body = false;
        c->has_ignored = false;
        c->shape_dirty = false;
        c->step_idx = -1;
        c->synced_transform_version = 0;
        c->synced_host_pose_seq = 0;
        c->synced_go_id = 0;
        c->build_seq = 0;
        c->trigger_cache = {};
    }
    for (Rigidbody2D* rb : g_bodies) {
        rb->body = nullptr;
        rb->has_live_joint = false;
        rb->has_synced_joint_basis = false;
        rb->joint_anchor_version = 0;
        rb->has_synced_body_basis = false;
        rb->subtree_self_owned = false;
        rb->subtree_check_phys_count = 0;
        rb->subtree_check_live_gen = 0;
        rb->subtree_check_reparent_gen = 0;
        rb->subtree_check_move_gen = 0;
        rb->parent_chain = {};
        rb->synced_go_id = 0;
        rb->has_synced = false;
        rb->synced_transform_version = 0;
        rb->synced_pose_seq = 0;
        rb->written_version = 0;
        rb->accounted_version = 0;
        rb->pose_written_version = 0;
        rb->collider_version = 0;
        rb->collider_version_epoch = 0;
        rb->collider_pose_seq = 0;
        rb->interp_valid = false;
        rb->interp_displayed = false;
        rb->interp_written_version = 0;
        rb->body_pose_dirty = false;
        rb->step_driver_serial = 0;
        rb->step_moved_pos = false;
        rb->step_moved_rot = false;
        rb->step_held = false;
    }
    for (Joint2D* j : g_joints) {
        j->joint = nullptr;
        j->joint_a = j->joint_b = nullptr;
        j->synced_ver_a = j->synced_ver_b = 0;
    }
    g_live_joints.clear();
    g_joints_dirty = true;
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
    invalidate_step_cols();
    g_step_cols_live_gen = 0;
    g_step_cols_layer_gen = 0;
    g_step_msg_epoch = 1;
    g_dynamic_step_indices.clear();
    g_step_dirty_static_indices.clear();
    g_step_dirty_static_scratch.clear();
    g_static_clean_trigger_count = 0;
    g_static_normal_layers = 0;
    g_static_clean_trig_layers = 0;
    std::memset(g_static_layer_all_count, 0, sizeof(g_static_layer_all_count));
    std::memset(g_static_layer_ct_count, 0, sizeof(g_static_layer_ct_count));
    std::memset(g_static_layer_all_start, 0, sizeof(g_static_layer_all_start));
    std::memset(g_static_layer_ct_start, 0, sizeof(g_static_layer_ct_start));
    g_static_override_all_count = 0;
    g_static_override_ct_count = 0;
    g_static_layer_all_idx.clear();
    g_static_layer_ct_idx.clear();
    g_static_override_all_idx.clear();
    g_static_override_ct_idx.clear();
    g_static_layer_all_aabbs.clear();
    g_static_layer_ct_aabbs.clear();
    g_static_override_all_aabbs.clear();
    g_static_override_ct_aabbs.clear();
    g_step_dirty_static_trig_layers = 0;
    g_step_dirty_static_ovr_trig = false;
    g_layer_all_buf.clear();
    g_layer_ct_buf.clear();
    g_override_all_buf.clear();
    g_override_ct_buf.clear();
    g_dirty_trig_todo.clear();
    g_dirty_solid_todo.clear();
    g_coll_refs.clear();
    g_saved_bodies.clear();
    g_write_order.clear();
    g_write_order_valid = false;
    g_write_order_has_nested = false;
    g_interp_todo.clear();
    g_any_interp_displayed = false;
    g_step_time = 0;
    g_step_dt = 0;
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
    const uint64_t gen = physics2d_layer_generation();
    if (gen == g_fixture_layer_gen) return;
    g_fixture_layer_gen = gen;
    for (Collider2D* c : g_colliders) {
        const int16 layer = int16(layer_of(c) & 31);
        for (b2Fixture* f : c->fixtures) {
            if (f->GetFilterData().groupIndex == layer) continue;
            const_cast<b2Filter&>(f->GetFilterData()).groupIndex = layer;
            f->RefreshQueryLayers();  // the tree's layer bits, for the queries' pruned walks (physics2d.cmake)
        }
    }
}
const std::vector<Rigidbody2D*>& bodies() { return g_bodies; }
bool in_world(const Collider2D* c) { return c && c->host && !c->fixtures.empty() && c->host->IsEnabled(); }
int32_t layer_of(const Collider2D* c) { return c && c->game_object ? c->game_object->layer : 0; }
float depth_of(const Collider2D* c) {
    Transform* t = transform_of(c);
    return t ? t->position().z : 0.0f;
}
void multi_fixture_layers(uint32_t& solid, uint32_t& sensor) {
    refresh_live();
    const uint64_t lgen = physics2d_layer_generation();
    if (g_multi_fixture_layers_dirty || g_multi_fixture_cache_live_gen != g_live_gen ||
        g_multi_fixture_cache_layer_gen != lgen) {
        uint32_t s = 0, trig = 0;
        for (const Collider2D* c : g_live_colliders) {
            if (!c->multi_fixture || !c->host || c->fixtures.empty() || !c->host->IsEnabled()) continue;
            const uint32_t bit = 1u << (layer_of(c) & 31);
            if (c->fixtures[0]->IsSensor()) trig |= bit;
            else s |= bit;
        }
        g_multi_fixture_solid_layers = s;
        g_multi_fixture_sensor_layers = trig;
        g_multi_fixture_layers_dirty = false;
        g_multi_fixture_cache_live_gen = g_live_gen;
        g_multi_fixture_cache_layer_gen = lgen;
    }
    solid = g_multi_fixture_solid_layers;
    sensor = g_multi_fixture_sensor_layers;
}
void note_start_in_aabb_walk_for_test() { g_start_in_aabb_walks_for_test++; }

}  // namespace detail

HeapBytes step_cache_memory() {
    HeapBytes h = unordered_heap_bytes(g_certs);
    h.add(vector_heap_bytes(g_sort_keys));
    h.add(vector_heap_bytes(g_pairs_sorted));
    h.add(vector_heap_bytes(g_deferred_exits));
    h.add(vector_heap_bytes(g_skipped_stays));
    h.add(vector_heap_bytes(g_skipped_contacts));
    h.add(vector_heap_bytes(g_written_parent_transforms));
    h.add(vector_heap_bytes(g_shape_dirty_colliders));
    h.add(vector_heap_bytes(g_shape_dirty_scratch));
    h.add(vector_heap_bytes(g_dynamic_step_indices));
    h.add(vector_heap_bytes(g_step_dirty_static_indices));
    h.add(vector_heap_bytes(g_step_dirty_static_scratch));
    h.add(vector_heap_bytes(g_static_layer_all_idx));
    h.add(vector_heap_bytes(g_static_layer_ct_idx));
    h.add(vector_heap_bytes(g_static_override_all_idx));
    h.add(vector_heap_bytes(g_static_override_ct_idx));
    h.add(vector_heap_bytes(g_static_layer_all_aabbs));
    h.add(vector_heap_bytes(g_static_layer_ct_aabbs));
    h.add(vector_heap_bytes(g_static_override_all_aabbs));
    h.add(vector_heap_bytes(g_static_override_ct_aabbs));
    return h;
}

WorldMemoryStats world_memory_stats() {
    WorldMemoryStats out;
    HeapBytes& h = out.heap;
    h.add(vector_heap_bytes(g_bodies));
    h.add(vector_heap_bytes(g_colliders));
    h.add(vector_heap_bytes(g_joints));
    h.add(vector_heap_bytes(g_live_bodies));
    h.add(vector_heap_bytes(g_live_colliders));
    h.add(vector_heap_bytes(g_live_joints));
    h.add(vector_heap_bytes(g_broken_joints));
    h.add(vector_heap_bytes(g_events));
    h.add(unordered_heap_bytes(g_dirty_roots));
    h.add(unordered_heap_bytes(g_pending));
    h.add(unordered_heap_bytes(g_ignored));
    h.add(vector_heap_bytes(g_pairs));
    h.add(vector_heap_bytes(g_pairs_next));
    h.add(vector_heap_bytes(g_before_continued));
    h.add(vector_heap_bytes(g_now_continued));
    h.add(vector_heap_bytes(g_step_cols));

    if (g_world) {
        h.add(sizeof(b2World));
        out.bodies = g_world->GetBodyCount();
        out.joints = g_world->GetJointCount();
        out.contacts = g_world->GetContactCount();
        out.proxies = g_world->GetProxyCount();

        size_t shape_bytes = 0;
        size_t chain_vertex_bytes = 0;
        int fixture_count = 0;
        for (const Collider2D* c : g_colliders) {
            if (!c || !c->host) continue;
            for (const b2Fixture* f : c->fixtures) {
                if (!f) continue;
                ++fixture_count;
                const b2Shape* s = f->GetShape();
                if (!s) continue;
                switch (s->GetType()) {
                    case b2Shape::e_circle:
                        shape_bytes += sizeof(b2CircleShape);
                        break;
                    case b2Shape::e_edge:
                        shape_bytes += sizeof(b2EdgeShape);
                        break;
                    case b2Shape::e_polygon:
                        shape_bytes += sizeof(b2PolygonShape);
                        break;
                    case b2Shape::e_chain: {
                        const auto* ch = static_cast<const b2ChainShape*>(s);
                        shape_bytes += sizeof(b2ChainShape);
                        if (ch->m_count > 0) chain_vertex_bytes += size_t(ch->m_count) * sizeof(b2Vec2);
                        break;
                    }
                    default:
                        break;
                }
            }
        }
        out.fixtures = fixture_count;

        // Box2D allocates bodies, fixtures, shapes, proxies, joints, and contacts from 16 KiB block-allocator chunks.
        const size_t block_payload =
            size_t(std::max(0, out.bodies)) * sizeof(b2Body) +
            size_t(std::max(0, fixture_count)) * sizeof(b2Fixture) + shape_bytes +
            size_t(std::max(0, out.proxies)) * sizeof(b2FixtureProxy) +
            size_t(std::max(0, out.joints)) * sizeof(b2RevoluteJoint) +
            size_t(std::max(0, out.contacts)) * sizeof(b2Contact);
        if (block_payload > 0) {
            constexpr size_t kB2ChunkSize = 16 * 1024;
            const size_t chunks = (block_payload + kB2ChunkSize - 1) / kB2ChunkSize;
            h.add_repeated(chunks, kB2ChunkSize);
        }
        if (chain_vertex_bytes > 0) h.add(chain_vertex_bytes);
        // Broadphase dynamic tree node array grows by doubling from 16 nodes (~64 B each).
        if (out.proxies > 0) {
            size_t tree_cap = 16;
            const size_t need = size_t(out.proxies) * 2;
            while (tree_cap < need) tree_cap *= 2;
            h.add(tree_cap * sizeof(b2TreeNode));
        }
    }
    return out;
}

}  // namespace radical::physics2d
