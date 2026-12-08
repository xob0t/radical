// The Physics2D world: registries, Box2D bodies and fixtures, syncing with Transforms, the step and its events.
#include <algorithm>
#include <cstddef>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "assets/assets.h"
#include "box2d/box2d.h"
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
Settings g_settings;
bool g_settings_read = false;
EventSink g_sink = nullptr;
EventSink g_default_sink = nullptr;
std::vector<Event> g_events;
std::unordered_set<uint64_t> g_ignored;  // IgnoreCollision pairs, by instance ids

// Pairs touching at the last step, by (lower id, higher id).
struct Pair {
    int32_t a = 0, b = 0;  // collider ids, a < b
    int32_t step_idx_a = -1, step_idx_b = -1;  // transient indices into g_step_cols for current step
    uint32_t epoch_a = 0, epoch_b = 0;  // the colliders' epochs when seen
    bool trigger = false;
    Event info;            // contacts etc. of this step (collisions)
};
std::unordered_map<uint64_t, Pair> g_pairs;
std::unordered_map<uint64_t, Pair> g_pairs_next;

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
    uint8_t layer = 0;
    uint8_t msg_mask = 0;
    bool own_body = false;
    bool moving = false;
    bool is_trigger = false;
    bool has_override = false;
    bool asleep = true;
    bool multi_fixture = false;
    bool trigger_dirty = true;
};
std::vector<StepCol> g_step_cols;

// Sub-step dirty-tracking caches (toggleable via RADICAL_PHYSICS2D_SUBSTEP_CACHE=0 for A/B).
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
size_t g_step_dirty_count = 0;
size_t g_step_clean_trigger_count = 0;
size_t g_step_clean_moving_trigger_count = 0;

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

struct SortedPair {
    uint64_t key = 0;
    const Pair* pair = nullptr;
    bool continued = false;
};
std::vector<SortedPair> g_sorted_now;
std::vector<SortedPair> g_sorted_before;
std::vector<Event> g_dispatch_events;
std::vector<std::pair<int, Rigidbody2D*>> g_write_order;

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
    o->registry_index = v.size();
    v.push_back(o);
}
template <class T>
void registry_remove(std::vector<T*>& v, T* o) {
    const size_t i = o->registry_index;
    if (i >= v.size() || v[i] != o) return;
    v[i] = v.back();
    v[i]->registry_index = i;
    v.pop_back();
    o->registry_index = SIZE_MAX;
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

// inverse(pose) * m: m expressed in the pose's frame.
Affine relative_to(const Pose& pose, const Affine& m) {
    const float c = std::cos(pose.angle), s = std::sin(pose.angle);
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
    destroy_fixtures(this);
    registry_remove(g_colliders, this);
    g_pending.erase(this);
}
void Collider2D::on_retire() {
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

Affine world_affine(const Transform* t) {
    if (!t) return {};
    // Match Transform::position() and Transform::transform_vector({1,0,0}/{0,1,0}) bit-for-bit in one parent walk.
    Vector3 p = (t->class_id == ClassID::Transform) ? t->local_position : t->effective_local_position();
    Vector3 ex = rotate(t->local_rotation, {1.0f * t->local_scale.x, 0.0f * t->local_scale.y, 0.0f * t->local_scale.z});
    Vector3 ey = rotate(t->local_rotation, {0.0f * t->local_scale.x, 1.0f * t->local_scale.y, 0.0f * t->local_scale.z});
    for (const Transform* cur = t->parent; cur; cur = cur->parent) {
        const Vector3& s = cur->local_scale;
        const Quaternion& r = cur->local_rotation;
        p.x *= s.x;
        p.y *= s.y;
        p.z *= s.z;
        if (r.x != 0.0f || r.y != 0.0f || r.z != 0.0f) p = rotate(r, p);
        const Vector3 lp = (cur->class_id == ClassID::Transform) ? cur->local_position : cur->effective_local_position();
        p.x += lp.x;
        p.y += lp.y;
        p.z += lp.z;
        ex = rotate(r, {ex.x * s.x, ex.y * s.y, ex.z * s.z});
        ey = rotate(r, {ey.x * s.x, ey.y * s.y, ey.z * s.z});
    }
    return {ex.x, ex.y, ey.x, ey.y, p.x, p.y};
}

Pose transform_pose(const Transform* t) {
    const Vector3 p = t->position();
    const Vector3 x = rotate(t->rotation(), {1, 0, 0});
    return {p.x, p.y, (x.x == 0 && x.y == 0) ? 0.0f : std::atan2(x.y, x.x)};
}

namespace {

Transform* transform_of(const Component* c) {
    GameObject* go = go_of(c);
    return go ? go->transform() : nullptr;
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
        const Quaternion q{0, 0, std::sin(delta * 0.5f), std::cos(delta * 0.5f)};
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

float scale_of(const Affine& m, bool x) { return x ? std::hypot(m.a, m.b) : std::hypot(m.c, m.d); }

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
            const float len = std::hypot(axis.x, axis.y);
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
    g_pose_sync_dirty = true;
    if (!c->host) {
        c->fixtures.clear();
        return;
    }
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

void build_fixtures(Collider2D* c, Rigidbody2D* rb) {
    Transform* t = transform_of(c);
    if (!t) return;
    const Affine w = world_affine(t);
    Pose host_pose;
    if (rb && rb->body) {
        c->host = rb->body;
        c->own_body = false;
        host_pose = rb->synced;
    } else {
        host_pose = transform_pose(t);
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
        fd.density =
            c->is_trigger ? 0.0f : s.density * (rb && rb->use_auto_mass ? std::max(0.0f, c->density) : 1.0f);
        fd.friction = c->friction;
        fd.restitution = c->bounciness;
        fd.restitutionThreshold = g_settings.bounce_threshold;
        fd.userData.pointer = reinterpret_cast<uintptr_t>(c);
        c->fixtures.push_back(c->host->CreateFixture(&fd));
    }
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
    // Its colliders become static colliders of their own at the next sync.
    for (Collider2D* c : g_colliders)
        if (c->host == b) {
            destroy_fixtures(c);
            g_pending.insert(c);
        }
    rb->velocity = {b->GetLinearVelocity().x, b->GetLinearVelocity().y};
    rb->angular_velocity = b->GetAngularVelocity() / kDeg;
    g_world->DestroyBody(b);
    rb->body = nullptr;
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
    for (Rigidbody2D* rb : g_bodies) {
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
    for (Collider2D* c : g_colliders) {
        if (!c->host) continue;
        Transform* t = transform_of(c);
        if (!t) continue;
        Rigidbody2D* rb = nullptr;
        if (!c->own_body) {
            rb = rigidbody_of(c);
            if (!rb) continue;
        }
        const uint64_t wv = cache_on ? effective_world_version(t, epoch) : 0;
        const uint32_t host_seq = rb ? rb->synced_pose_seq : 0;
        if (cache_on && c->built_version == c->shape_version && c->game_object->layer == c->built_layer &&
            c->synced_transform_version == wv && (c->own_body || c->synced_host_pose_seq == host_seq)) {
            continue;
        }
        const Affine w = world_affine(t);
        Pose host_pose;
        if (c->own_body) {
            host_pose = transform_pose(t);
            const b2Vec2 bp = c->host->GetPosition();
            if (pose_differs(host_pose, {bp.x, bp.y, c->host->GetAngle()}))
                c->host->SetTransform({host_pose.x, host_pose.y}, host_pose.angle);
        } else {
            host_pose = rb->synced;
        }
        if (c->built_version != c->shape_version) {
            rebuild_shape(c);
        } else if (affine_differs(relative_to(host_pose, w), c->built_relative)) {
            destroy_fixtures(c);
            build_fixtures(c, rb);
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
        if (fa->IsSensor() || fb->IsSensor()) return false;  // triggers: overlap tests of our own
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
            const b2Vec2 up{std::cos(up_angle), std::sin(up_angle)};
            const float ang = std::acos(std::clamp(b2Dot(out, up), -1.0f, 1.0f)) / kDeg;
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
            const float to_side = std::min(std::acos(std::clamp(b2Dot(out, right), -1.0f, 1.0f)),
                                           std::acos(std::clamp(-b2Dot(out, right), -1.0f, 1.0f))) / kDeg;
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
    for (int i = 0; i < 32 && symmetric; i++) {
        for (int j = i + 1; j < 32; j++) {
            if (((g_settings.layer_collision[i] >> j) & 1u) != ((g_settings.layer_collision[j] >> i) & 1u)) {
                symmetric = false;
                break;
            }
        }
    }
    g_layer_matrix_symmetric = symmetric;
    g_layer_matrix_cached = true;
    g_trigger_cache_dirty = true;
}

void build_step_cols() {
    refresh_layer_matrix_cache();
    g_step_cols.clear();
    g_step_dirty_count = 0;
    g_step_clean_trigger_count = 0;
    g_step_clean_moving_trigger_count = 0;
    const bool cache_on = substep_cache_enabled();
    const bool check_msgs = !g_sink && g_default_sink != nullptr;
    for (Collider2D* c : g_colliders) {
        if (!c || !c->host || c->fixtures.empty() || !c->host->IsEnabled()) {
            if (c) {
                c->step_idx = -1;
                c->trigger_cache.valid = false;
            }
            continue;
        }
        const int32_t idx = int32_t(g_step_cols.size());
        c->step_idx = idx;
        Rigidbody2D* rb = !c->own_body ? rigidbody_of(c) : nullptr;
        GameObject* go = c->game_object;
        GameObject* rb_go = (rb && rb->game_object != go) ? rb->game_object : nullptr;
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
        sc.msg_mask = check_msgs
                          ? uint8_t(player::physics_message_mask(go) | (rb_go ? player::physics_message_mask(rb_go) : 0u))
                          : 0xffu;
        sc.own_body = c->own_body;
        sc.moving = !c->own_body && bt != b2_staticBody;
        sc.is_trigger = c->is_trigger;
        sc.has_override = (inc | exc) != 0;
        sc.asleep = !c->host->IsAwake() || bt == b2_staticBody;
        sc.multi_fixture = c->fixtures.size() > 1 ||
                           (c->fixtures.size() == 1 && c->fixtures[0]->GetShape()->GetChildCount() > 1);
        const b2Transform& xf = sc.host->GetTransform();
        Collider2D::TriggerCache& tc = c->trigger_cache;
        const bool unchanged =
            cache_on && !g_trigger_cache_dirty && tc.valid && tc.host == sc.host && tc.px == xf.p.x &&
            tc.py == xf.p.y && tc.s == xf.q.s && tc.c == xf.q.c && tc.build_seq == c->build_seq &&
            tc.epoch == sc.epoch && tc.include_layers == sc.include_layers && tc.exclude_layers == sc.exclude_layers &&
            tc.priority == sc.priority && tc.layer == sc.layer && tc.own_body == sc.own_body &&
            tc.moving == sc.moving && tc.is_trigger == sc.is_trigger;
        sc.trigger_dirty = !unchanged;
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
        tc.valid = true;
        if (sc.trigger_dirty) {
            g_step_dirty_count++;
        } else if (sc.is_trigger) {
            g_step_clean_trigger_count++;
            if (sc.moving) g_step_clean_moving_trigger_count++;
        }
        g_step_cols.push_back(sc);
    }
}

Vector2 velocity_of(const Collider2D* c) {
    if (!c || !c->host || c->own_body) return {0, 0};
    const b2Vec2 v = c->host->GetLinearVelocity();
    return {v.x, v.y};
}

Collider2D* live_collider(int32_t id);

struct TriggerQuery final : b2QueryCallback {
    const StepCol* self_s = nullptr;
    int32_t self_idx = -1;
    b2Fixture* fixture = nullptr;
    int32 child = 0;
    b2Transform self_xf;
    bool layer_matrix_symmetric = true;
    bool incremental = false;
    std::unordered_map<uint64_t, Pair>* out = nullptr;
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
        const uint64_t key = pair_key(self_s->id, os.id);
        if ((self_s->multi_fixture || os.multi_fixture) && out->count(key)) return true;
        const b2Shape* self_shape = fixture->GetShape();
        const b2Shape* oshape = g->GetShape();
        const b2Transform& oxf = g->GetBody()->GetTransform();
        const int32 ochildren = oshape->GetChildCount();
        for (int32 gc = 0; gc < ochildren; gc++) {
            // Match querying from both directions: if (A,B) misses on a grazing pair or asymmetric matrix row,
            // test (B,A) when both colliders are triggers and B's direction allows contact.
            if ((ab_ok && b2TestOverlap(self_shape, child, oshape, gc, self_xf, oxf)) ||
                (ba_ok && b2TestOverlap(oshape, gc, self_shape, child, oxf, self_xf))) {
                Pair& p = (*out)[key];
                const bool self_first = self_s->id < os.id;
                p.a = self_first ? self_s->id : os.id;
                p.b = self_first ? os.id : self_s->id;
                p.step_idx_a = self_first ? self_idx : o->step_idx;
                p.step_idx_b = self_first ? o->step_idx : self_idx;
                p.epoch_a = self_first ? self_s->epoch : os.epoch;
                p.epoch_b = self_first ? os.epoch : self_s->epoch;
                p.trigger = true;
                break;
            }
        }
        return true;
    }
};

// Incremental reverse query: a dirty solid collider queries only clean triggers (dirty triggers already cover
// dirtyTrigger-vs-dirtySolid in TriggerQuery). Tests contact and b2TestOverlap in exact (trigger, solid) order.
struct DirtySolidTriggerQuery final : b2QueryCallback {
    const StepCol* self_s = nullptr;
    int32_t self_idx = -1;
    b2Fixture* fixture = nullptr;
    int32 child = 0;
    b2Transform self_xf;
    std::unordered_map<uint64_t, Pair>* out = nullptr;
    bool ReportFixture(b2Fixture* g) override {
        Collider2D* o = detail::collider_of(g);
        if (!o || o == self_s->col || o->step_idx < 0) return true;
        const StepCol& os = g_step_cols[o->step_idx];
        if (!os.is_trigger || os.trigger_dirty) return true;
        if (!self_s->own_body && self_s->host == os.host) return true;
        if (!self_s->moving && !os.moving) return true;
        if (!may_contact_step(os, *self_s)) return true;
        const uint64_t key = pair_key(self_s->id, os.id);
        if ((self_s->multi_fixture || os.multi_fixture) && out->count(key)) return true;
        const b2Shape* self_shape = fixture->GetShape();
        const b2Shape* oshape = g->GetShape();
        const b2Transform& oxf = g->GetBody()->GetTransform();
        const int32 ochildren = oshape->GetChildCount();
        for (int32 gc = 0; gc < ochildren; gc++) {
            if (b2TestOverlap(oshape, gc, self_shape, child, oxf, self_xf)) {
                Pair& p = (*out)[key];
                const bool self_first = self_s->id < os.id;
                p.a = self_first ? self_s->id : os.id;
                p.b = self_first ? os.id : self_s->id;
                p.step_idx_a = self_first ? self_idx : o->step_idx;
                p.step_idx_b = self_first ? o->step_idx : self_idx;
                p.epoch_a = self_first ? self_s->epoch : os.epoch;
                p.epoch_b = self_first ? os.epoch : self_s->epoch;
                p.trigger = true;
                break;
            }
        }
        return true;
    }
};

// Overlapping trigger pairs, by each trigger's AABB query and Box2D's overlap test.
// When incremental caching is enabled, unchanged trigger pairs are carried forward from the previous step and only
// colliders whose pose, shape, host, or filter state changed query the broadphase.
void find_trigger_pairs(std::unordered_map<uint64_t, Pair>& out) {
    static profile::Counter* p_trig = nullptr;
    profile::Scope timed(physics_counter(p_trig, "physics2d: trigger_pairs"));
    const bool symmetric = g_layer_matrix_symmetric;
    const bool incremental = substep_cache_enabled() && !g_trigger_cache_dirty;
    g_trigger_cache_dirty = false;

    if (!incremental) {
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

    for (const auto& kv : g_pairs) {
        const Pair& prev = kv.second;
        if (!prev.trigger) continue;
        Collider2D* ca = live_collider(prev.a);
        Collider2D* cb = live_collider(prev.b);
        if (!ca || !cb || ca->step_idx < 0 || cb->step_idx < 0) continue;
        const StepCol& sa = g_step_cols[size_t(ca->step_idx)];
        const StepCol& sb = g_step_cols[size_t(cb->step_idx)];
        if (sa.trigger_dirty || sb.trigger_dirty) continue;
        if (sa.epoch != prev.epoch_a || sb.epoch != prev.epoch_b) continue;
        Pair& p = out[kv.first];
        p.a = prev.a;
        p.b = prev.b;
        p.step_idx_a = ca->step_idx;
        p.step_idx_b = cb->step_idx;
        p.epoch_a = sa.epoch;
        p.epoch_b = sb.epoch;
        p.trigger = true;
    }

    if (g_step_dirty_count == 0) return;

    for (size_t si = 0; si < g_step_cols.size(); si++) {
        const StepCol& sc = g_step_cols[si];
        if (!sc.trigger_dirty) continue;
        Collider2D* c = sc.col;
        const b2Transform& xf = sc.host->GetTransform();
        if (sc.is_trigger) {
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
                    q.incremental = true;
                    q.out = &out;
                    g_world->QueryAABB(&q, f->GetAABB(child));
                }
            }
        } else {
            if (g_step_clean_trigger_count == 0) continue;
            if (!sc.moving && g_step_clean_moving_trigger_count == 0) continue;
            for (b2Fixture* f : c->fixtures) {
                const int32 nchild = f->GetShape()->GetChildCount();
                for (int32 child = 0; child < nchild; child++) {
                    DirtySolidTriggerQuery q;
                    q.self_s = &sc;
                    q.self_idx = int32_t(si);
                    q.fixture = f;
                    q.child = child;
                    q.self_xf = xf;
                    q.out = &out;
                    g_world->QueryAABB(&q, f->GetAABB(child));
                }
            }
        }
    }
}

// Touching, enabled contacts of Box2D, grouped per collider pair.
void find_collision_pairs(std::unordered_map<uint64_t, Pair>& out) {
    static profile::Counter* p_coll = nullptr;
    profile::Scope timed(physics_counter(p_coll, "physics2d: collision_pairs"));
    for (b2Contact* ct = g_world->GetContactList(); ct; ct = ct->GetNext()) {
        if (!ct->IsTouching() || !ct->IsEnabled()) continue;
        Collider2D* ca = detail::collider_of(ct->GetFixtureA());
        Collider2D* cb = detail::collider_of(ct->GetFixtureB());
        if (!ca || !cb || ca == cb) continue;
        Pair& p = out[pair_key(ca->instance_id, cb->instance_id)];
        p.a = std::min(ca->instance_id, cb->instance_id);
        p.b = std::max(ca->instance_id, cb->instance_id);
        const bool a_first = ca->instance_id == p.a;
        p.step_idx_a = a_first ? ca->step_idx : cb->step_idx;
        p.step_idx_b = a_first ? cb->step_idx : ca->step_idx;
        p.epoch_a = a_first ? ca->epoch : cb->epoch;
        p.epoch_b = a_first ? cb->epoch : ca->epoch;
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

bool asleep(const Collider2D* c) { return !c || !c->host || !c->host->IsAwake() || c->host->GetType() == b2_staticBody; }

// Exits, then Enters, then Stays; triggers before collisions in each. A pair whose kind or epochs changed is an Exit
// of the old contact and an Enter of the new one.
void make_events(const std::unordered_map<uint64_t, Pair>& now) {
    static profile::Counter* p_ev = nullptr;
    profile::Scope timed(physics_counter(p_ev, "physics2d: make_events"));
    g_events.clear();
    g_sorted_now.clear();
    g_sorted_now.reserve(now.size());
    for (const auto& kv : now) g_sorted_now.push_back({kv.first, &kv.second, false});
    std::sort(g_sorted_now.begin(), g_sorted_now.end(),
              [](const SortedPair& x, const SortedPair& y) { return x.key < y.key; });

    g_sorted_before.clear();
    g_sorted_before.reserve(g_pairs.size());
    for (const auto& kv : g_pairs) g_sorted_before.push_back({kv.first, &kv.second, false});
    std::sort(g_sorted_before.begin(), g_sorted_before.end(),
              [](const SortedPair& x, const SortedPair& y) { return x.key < y.key; });

    size_t bi = 0, ni = 0;
    while (bi < g_sorted_before.size() && ni < g_sorted_now.size()) {
        if (g_sorted_before[bi].key < g_sorted_now[ni].key) {
            bi++;
        } else if (g_sorted_now[ni].key < g_sorted_before[bi].key) {
            ni++;
        } else {
            if (same_contact(*g_sorted_before[bi].pair, *g_sorted_now[ni].pair)) {
                g_sorted_before[bi].continued = true;
                g_sorted_now[ni].continued = true;
            }
            bi++;
            ni++;
        }
    }

    auto step_col = [](int32_t idx) -> const StepCol* {
        return (idx >= 0 && size_t(idx) < g_step_cols.size()) ? &g_step_cols[size_t(idx)] : nullptr;
    };
    const bool use_default_only = !g_sink && g_default_sink != nullptr;
    // If any Exit or Enter callback can execute managed code before Stay in this step, it could add an
    // OnTriggerStay2D handler mid-step; in that rare case keep TriggerStay events so dispatch sees the new handler.
    bool any_early_callback = false;

    for (int pass = 0; pass < 2; pass++) {  // Exit
        const bool triggers = pass == 0;
        const uint8_t exit_bit = triggers ? player::kPhysicsTriggerExit2D : player::kPhysicsCollisionExit2D;
        for (const SortedPair& sp : g_sorted_before) {
            const Pair& p = *sp.pair;
            if (p.trigger != triggers || sp.continued) continue;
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
        for (const SortedPair& sp : g_sorted_now) {
            const Pair& p = *sp.pair;
            if (p.trigger != triggers || sp.continued) continue;
            const StepCol* sa = step_col(p.step_idx_a);
            const StepCol* sb = step_col(p.step_idx_b);
            if (use_default_only && !any_early_callback) {
                const uint8_t mask = (!sa || !sb) ? 0xffu : uint8_t(sa->msg_mask | sb->msg_mask);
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
        for (const SortedPair& sp : g_sorted_now) {
            const Pair& p = *sp.pair;
            if (p.trigger != triggers || !sp.continued) continue;
            const StepCol* sa = step_col(p.step_idx_a);
            const StepCol* sb = step_col(p.step_idx_b);
            if (triggers) {
                const bool has_stay =
                    !sa || !sb || (((sa->msg_mask | sb->msg_mask) & player::kPhysicsTriggerStay2D) != 0);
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
    for (const auto& kv : g_pairs) (kv.second.trigger ? triggers : touching)++;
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
    std::vector<uint64_t> pkeys;
    pkeys.reserve(g_pairs.size());
    for (const auto& kv : g_pairs) pkeys.push_back(kv.first);
    std::sort(pkeys.begin(), pkeys.end());
    for (uint64_t k : pkeys) {
        const Pair& p = g_pairs.at(k);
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
        for (Rigidbody2D* rb : g_bodies) {
            b2Body* b = rb->body;
            if (!b || !b->IsEnabled() || b->GetType() == b2_staticBody) {
                rb->move_position = rb->move_rotation = false;
                continue;
            }
            SavedBody s{rb, b->GetPosition(), b->GetLinearVelocity(), b->GetAngle(), b->GetAngularVelocity(),
                        b->GetGravityScale(), b->GetLinearDamping(), b->GetAngularDamping(), false, false, false};
            rb->interp_from = {s.pos.x, s.pos.y, s.angle};
            if (layers != 0xffffffffu && !((layers >> (rb->game_object ? rb->game_object->layer & 31 : 0)) & 1u)) {
                // Not simulated this step (Physics2D.simulationLayers): it doesn't move. Moves wait for a step that runs it.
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
    }
    {
        static profile::Counter* p_b2 = nullptr;
        profile::Scope timed(physics_counter(p_b2, "physics2d: b2World::Step"));
        w->Step(dt, g_settings.velocity_iterations, g_settings.position_iterations);
    }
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
        g_write_order.clear();
        for (Rigidbody2D* rb : g_bodies) {
            b2Body* b = rb->body;
            if (!b || b->GetType() == b2_staticBody || !b->IsEnabled()) {
                rb->interp_valid = false;
                continue;
            }
            g_write_order.push_back({depth_of(transform_of(rb)), rb});
        }
        std::stable_sort(g_write_order.begin(), g_write_order.end(),
                         [](const auto& x, const auto& y) { return x.first < y.first; });
        for (const auto& [depth, rb] : g_write_order) {
            b2Body* b = rb->body;
            write_pose(rb, b->GetPosition(), b->GetAngle());
            rb->interp_to = {b->GetPosition().x, b->GetPosition().y, b->GetAngle()};
            rb->interp_valid = rb->interpolation != 0;
        }
    }
    build_step_cols();
    g_pairs_next.clear();
    find_trigger_pairs(g_pairs_next);
    find_collision_pairs(g_pairs_next);
    make_events(g_pairs_next);
    g_pairs.swap(g_pairs_next);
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
    for (Rigidbody2D* rb : g_bodies) {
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

void prepare_query() { sync(settings().auto_sync_transforms); }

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
    g_trigger_cache_dirty = true;
    const uint64_t k = pair_key(a->instance_id, b->instance_id);
    if (ignore) g_ignored.insert(k);
    else g_ignored.erase(k);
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
            t->set_rotation(Quaternion{0, 0, std::sin(d * 0.5f), std::cos(d * 0.5f)} * t->rotation());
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

void body_changed(Rigidbody2D* rb, bool material) {
    if (!rb) return;
    if (rb->body) {
        const b2BodyType before = rb->body->GetType();
        apply_body_settings(rb);
        if (before != rb->body->GetType())  // how its colliders meet others changed
            for (Collider2D* c : g_colliders)
                if (c->host == rb->body)
                    for (b2Fixture* f : c->fixtures) f->Refilter();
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
void set_default_event_sink(EventSink sink) { g_default_sink = sink; }

bool touching(const Collider2D* a, const Collider2D* b) {
    return detail::in_world(a) && detail::in_world(b) && g_pairs.count(pair_key(a->instance_id, b->instance_id)) != 0;
}

void touching_colliders(const Collider2D* c, std::vector<int32_t>& out) {
    if (!detail::in_world(c)) return;
    for (const auto& kv : g_pairs) {
        if (kv.second.a == c->instance_id) out.push_back(kv.second.b);
        else if (kv.second.b == c->instance_id) out.push_back(kv.second.a);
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
    g_pose_sync_dirty = true;
    g_trigger_cache_dirty = true;
    for (Collider2D* c : g_colliders) c->trigger_cache.valid = false;
}

void reset_for_test() {
    g_hash_steps = 0;
    g_cum_pairs_hash = 14695981039346656037ULL;
    g_cum_events_hash = 14695981039346656037ULL;
    g_total_hashed_events = 0;
    g_step_delivered_hash = 14695981039346656037ULL;
    g_step_delivered_count = 0;
    g_cum_delivered_hash = 14695981039346656037ULL;
    g_total_delivered_callbacks = 0;
    g_substep_cache_override = -1;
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
    for (Collider2D* c : g_colliders) {
        c->fixtures.clear();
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
    delete g_world;
    g_world = nullptr;
    g_pairs.clear();
    g_pairs_next.clear();
    g_step_cols.clear();
    g_sorted_now.clear();
    g_sorted_before.clear();
    g_dispatch_events.clear();
    g_saved_bodies.clear();
    g_write_order.clear();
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
const std::vector<Rigidbody2D*>& bodies() { return g_bodies; }
bool in_world(const Collider2D* c) { return c && c->host && !c->fixtures.empty() && c->host->IsEnabled(); }
int32_t layer_of(const Collider2D* c) { return c && c->game_object ? c->game_object->layer : 0; }
float depth_of(const Collider2D* c) {
    Transform* t = transform_of(c);
    return t ? t->position().z : 0.0f;
}

}  // namespace detail

}  // namespace radical::physics2d
