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
#include "physics2d/geometry.h"
#include "physics2d/physics2d.h"
#include "physics2d/world_internal.h"
#include "player/player.h"
#include "serialize/asset_db.h"
#include "serialize/classes.h"

namespace radical::physics2d {

namespace {

constexpr float kPi = 3.14159265358979f;
constexpr float kDeg = kPi / 180.0f;

b2World* g_world = nullptr;
bool g_dirty = true;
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
    bool trigger = false;
    Event info;            // contacts etc. of this step (collisions)
};
std::unordered_map<uint64_t, Pair> g_pairs;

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
        if (o.class_id != kPhysics2DSettingsClassId) continue;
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
    g_dirty = true;
    register_object();
}
Rigidbody2D::~Rigidbody2D() {
    begin_destroy();
    destroy_body(this);
    registry_remove(g_bodies, this);
}
void Rigidbody2D::on_retire() {
    destroy_body(this);
    registry_remove(g_bodies, this);
    g_dirty = true;
    Component::on_retire();
}

Collider2D::Collider2D(ClassID shape) : Behaviour(shape, DeferRegister{}) {
    registry_add(g_colliders, this);
    g_dirty = true;
    register_object();
}
Collider2D::~Collider2D() {
    begin_destroy();
    destroy_fixtures(this);
    registry_remove(g_colliders, this);
}
void Collider2D::on_retire() {
    destroy_fixtures(this);
    registry_remove(g_colliders, this);
    g_dirty = true;
    Behaviour::on_retire();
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
    // Origin and the X and Y axes carried up the parent chain together.
    Vector3 p = t->effective_local_position();
    Vector3 ex{1, 0, 0}, ey{0, 1, 0};
    for (const Transform* cur = t; cur; cur = cur->parent) {
        const Vector3 s = cur->local_scale;
        ex = rotate(cur->local_rotation, {ex.x * s.x, ex.y * s.y, ex.z * s.z});
        ey = rotate(cur->local_rotation, {ey.x * s.x, ey.y * s.y, ey.z * s.z});
        if (cur != t) {
            p = rotate(cur->local_rotation, {p.x * s.x, p.y * s.y, p.z * s.z});
            const Vector3 lp = cur->effective_local_position();
            p = {p.x + lp.x, p.y + lp.y, p.z + lp.z};
        }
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

void write_pose(Rigidbody2D* rb, const b2Vec2& p, float angle) {
    Transform* t = transform_of(rb);
    if (!t) return;
    const Pose before = rb->synced;
    const float delta = wrap_angle(angle - before.angle);
    bool wrote = false;
    if (std::fabs(p.x - before.x) > 1e-7f || std::fabs(p.y - before.y) > 1e-7f) {
        const float z = t->position().z;
        t->set_position({p.x, p.y, z});
        wrote = true;
    }
    if (std::fabs(delta) > 1e-7f) {
        const Quaternion q{0, 0, std::sin(delta * 0.5f), std::cos(delta * 0.5f)};
        t->set_rotation(q * t->rotation());
        wrote = true;
    }
    if (wrote) rb->synced = {p.x, p.y, wrap_angle(before.angle + delta)};
}

// --- Fixtures ---------------------------------------------------------------------------------------------------

b2BodyType box2d_type(int32_t t) { return t == 1 ? b2_kinematicBody : t == 2 ? b2_staticBody : b2_dynamicBody; }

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
void make_shapes(const Collider2D* c, const Affine& m, std::vector<std::unique_ptr<b2Shape>>& out) {
    const float weld = 0.5f * b2_linearSlop;
    const float min_area = b2_linearSlop * b2_linearSlop;
    auto polygon = [&](const geom::Path& pts, float extra_radius) {
        geom::Path hull = geom::convex_hull(pts, weld);
        if (hull.size() < 3 || geom::signed_area(hull) < min_area || hull.size() > size_t(b2_maxPolygonVertices)) return;
        b2Vec2 v[b2_maxPolygonVertices];
        for (size_t i = 0; i < hull.size(); i++) v[i] = {hull[i].x, hull[i].y};
        auto s = std::make_unique<b2PolygonShape>();
        s->Set(v, int32(hull.size()));
        s->m_radius = b2_polygonRadius + std::max(0.0f, extra_radius);
        out.push_back(std::move(s));
    };
    auto circle = [&](Vector2 center, float r) {
        if (!(r > 0) || !std::isfinite(center.x) || !std::isfinite(center.y)) return;
        auto s = std::make_unique<b2CircleShape>();
        s->m_p = to_b2(center);
        s->m_radius = r;
        out.push_back(std::move(s));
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
            polygon(pts, c->edge_radius * std::max(sx, sy));
            break;
        }
        case ClassID::CircleCollider2D:
            circle(m.apply(c->offset), c->radius * std::max(sx, sy));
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
                circle(center, r);
                break;
            }
            const Vector2 p0{center.x - axis.x * half, center.y - axis.y * half};
            const Vector2 p1{center.x + axis.x * half, center.y + axis.y * half};
            circle(p0, r);
            circle(p1, r);
            const Vector2 n{-axis.y * r, axis.x * r};
            polygon({{p0.x + n.x, p0.y + n.y}, {p0.x - n.x, p0.y - n.y}, {p1.x - n.x, p1.y - n.y}, {p1.x + n.x, p1.y + n.y}},
                    -1);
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
                polygon(piece, -1);
            if (st.dropped || st.forced_ears || st.self_crossings) {
                static int logged = 0;
                if (logged++ < 32)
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
                if (!std::isfinite(w.x) || !std::isfinite(w.y)) continue;
                if (!pts.empty() && b2DistanceSquared(pts.back(), to_b2(w)) <= b2_linearSlop * b2_linearSlop) continue;
                pts.push_back(to_b2(w));
            }
            const float radius = std::max(b2_polygonRadius, c->edge_radius * std::max(sx, sy));
            // Unity's edges collide from both sides, so they are two-sided Box2D edges (Box2D's one-sided chains
            // with ghost vertices would let bodies through from behind). Adjacent points are not modelled.
            for (size_t i = 0; i + 1 < pts.size(); i++) {
                auto s = std::make_unique<b2EdgeShape>();
                s->SetTwoSided(pts[i], pts[i + 1]);
                s->m_radius = radius;
                out.push_back(std::move(s));
            }
            break;
        }
        default:  // CompositeCollider2D: not modelled (its children keep their own shapes)
            break;
    }
}

void apply_mass(Rigidbody2D* rb) {
    b2Body* b = rb->body;
    if (!b || b->GetType() != b2_dynamicBody) return;
    b->ResetMassData();
    if (rb->use_auto_mass && rb->inertia_override < 0 && !rb->center_of_mass_set) return;
    b2MassData md = b->GetMassData();
    const float auto_mass = md.mass;
    const float target = rb->use_auto_mass ? auto_mass : std::max(rb->mass, 0.0001f);
    float i_center = md.I - md.mass * b2Dot(md.center, md.center);
    if (auto_mass > 0) i_center *= target / auto_mass;
    if (rb->center_of_mass_set) md.center = to_b2(rb->center_of_mass);
    if (rb->inertia_override >= 0) i_center = rb->inertia_override;
    md.mass = target;
    md.I = i_center + target * b2Dot(md.center, md.center);
    b->SetMassData(&md);
}

void destroy_fixtures(Collider2D* c) {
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
    resolve_material(c, rb);
    std::vector<std::unique_ptr<b2Shape>> shapes;
    make_shapes(c, c->built_relative, shapes);
    const bool dynamic = c->host->GetType() == b2_dynamicBody;
    for (const auto& s : shapes) {
        b2FixtureDef fd;
        fd.shape = s.get();
        fd.isSensor = c->is_trigger;
        fd.density = c->is_trigger ? 0.0f : (rb && rb->use_auto_mass ? std::max(0.0f, c->density) : 1.0f);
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
    if (b->GetType() != box2d_type(rb->body_type)) b->SetType(box2d_type(rb->body_type));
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
    bd.type = box2d_type(rb->body_type);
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
    rb->interp_valid = false;
}

void destroy_body(Rigidbody2D* rb) {
    if (!rb->body) return;
    b2Body* b = rb->body;
    // Its colliders become static colliders of their own at the next sync.
    for (Collider2D* c : g_colliders)
        if (c->host == b) destroy_fixtures(c);
    rb->velocity = {b->GetLinearVelocity().x, b->GetLinearVelocity().y};
    rb->angular_velocity = b->GetAngularVelocity() / kDeg;
    g_world->DestroyBody(b);
    rb->body = nullptr;
    rb->has_synced = false;
    g_dirty = true;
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

void structural() {
    g_dirty = false;
    for (Rigidbody2D* rb : std::vector<Rigidbody2D*>(g_bodies)) {
        const bool want = body_wanted(rb);
        if (want && !rb->body) {
            create_body(rb);
        } else if (!want && rb->body) {
            destroy_body(rb);
        }
    }
    g_dirty = false;
    for (Collider2D* c : g_colliders) {
        if (!collider_wanted(c)) {
            if (c->host) destroy_fixtures(c);
            c->attached_id = 0;
            continue;
        }
        Rigidbody2D* rb = find_attached(c);
        b2Body* want_host = rb && rb->body ? rb->body : nullptr;
        if (c->host && ((want_host && c->host != want_host) || (!want_host && !c->own_body) ||
                        c->attached_id != (rb ? rb->instance_id : 0)))
            destroy_fixtures(c);
        if (!c->host) build_fixtures(c, rb);
    }
}

void pose_sync() {
    for (Rigidbody2D* rb : g_bodies) {
        if (!rb->body) continue;
        Transform* t = transform_of(rb);
        if (!t) continue;
        const Pose p = transform_pose(t);
        if (!rb->has_synced || pose_differs(p, rb->synced)) {
            rb->body->SetTransform({p.x, p.y}, p.angle);
            if (rb->body->GetType() != b2_staticBody) rb->body->SetAwake(true);
            rb->synced = p;
            rb->has_synced = true;
        }
    }
    for (Collider2D* c : g_colliders) {
        if (!c->host) continue;
        Transform* t = transform_of(c);
        if (!t) continue;
        const Affine w = world_affine(t);
        Pose host_pose;
        Rigidbody2D* rb = nullptr;
        if (c->own_body) {
            host_pose = transform_pose(t);
            const b2Vec2 bp = c->host->GetPosition();
            if (pose_differs(host_pose, {bp.x, bp.y, c->host->GetAngle()}))
                c->host->SetTransform({host_pose.x, host_pose.y}, host_pose.angle);
        } else {
            rb = rigidbody_of(c);
            if (!rb) continue;
            host_pose = rb->synced;
        }
        if (c->built_version != c->shape_version || affine_differs(relative_to(host_pose, w), c->built_relative)) {
            destroy_fixtures(c);
            build_fixtures(c, rb);
        } else if (c->game_object->layer != c->built_layer) {
            c->built_layer = c->game_object->layer;
            for (b2Fixture* f : c->fixtures) f->Refilter();
        }
    }
}

void sync(bool poses) {
    if (!g_world) {
        if (g_bodies.empty() && g_colliders.empty()) return;
        ensure_world();
    }
    if (g_dirty) structural();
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

bool may_contact(const Collider2D* a, const Collider2D* b) {
    if (!a || !b || a == b) return false;
    if (!g_ignored.empty() && g_ignored.count(pair_key(a->instance_id, b->instance_id))) return false;
    const int32_t la = detail::layer_of(a) & 31, lb = detail::layer_of(b) & 31;
    if (((exclude_of(a) >> lb) & 1u) || ((exclude_of(b) >> la) & 1u)) return false;
    if (((include_of(a) >> lb) & 1u) || ((include_of(b) >> la) & 1u)) return true;
    return ((g_settings.layer_collision[la] >> lb) & 1u) != 0;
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

class Filter final : public b2ContactFilter {
public:
    bool ShouldCollide(b2Fixture* fa, b2Fixture* fb) override {
        if (fa->IsSensor() || fb->IsSensor()) return false;  // triggers: overlap tests of our own
        return may_contact(detail::collider_of(fa), detail::collider_of(fb));
    }
};

class Listener final : public b2ContactListener {
public:
    void EndContact(b2Contact* ct) override { g_one_way.erase(ct); }

    void PreSolve(b2Contact* ct, const b2Manifold*) override {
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
            b2WorldManifold wm;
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
    g_dirty = true;
    return g_world;
}

// --- The step ---------------------------------------------------------------------------------------------------

bool trigger_pair_allowed(const Collider2D* a, const Collider2D* b) {
    if (!a->host || !b->host) return false;
    // Colliders on one Rigidbody2D never meet; two static colliders never do either.
    if (!a->own_body && a->host == b->host) return false;
    auto moving = [](const Collider2D* c) { return !c->own_body && c->host->GetType() != b2_staticBody; };
    if (!moving(a) && !moving(b)) return false;
    return may_contact(a, b);
}

Vector2 velocity_of(const Collider2D* c) {
    if (!c || !c->host || c->own_body) return {0, 0};
    const b2Vec2 v = c->host->GetLinearVelocity();
    return {v.x, v.y};
}

struct TriggerQuery final : b2QueryCallback {
    Collider2D* self = nullptr;
    b2Fixture* fixture = nullptr;
    int32 child = 0;
    std::unordered_map<uint64_t, Pair>* out = nullptr;
    bool ReportFixture(b2Fixture* g) override {
        Collider2D* o = detail::collider_of(g);
        if (!o || o == self) return true;
        const uint64_t key = pair_key(self->instance_id, o->instance_id);
        if (out->count(key) || !trigger_pair_allowed(self, o)) return true;
        for (int32 gc = 0; gc < g->GetShape()->GetChildCount(); gc++) {
            if (b2TestOverlap(fixture->GetShape(), child, g->GetShape(), gc, fixture->GetBody()->GetTransform(),
                              g->GetBody()->GetTransform())) {
                Pair& p = (*out)[key];
                p.a = std::min(self->instance_id, o->instance_id);
                p.b = std::max(self->instance_id, o->instance_id);
                p.trigger = true;
                break;
            }
        }
        return true;
    }
};

// Overlapping trigger pairs, by each trigger's AABB query and Box2D's overlap test.
void find_trigger_pairs(std::unordered_map<uint64_t, Pair>& out) {
    for (Collider2D* c : g_colliders) {
        if (!c->is_trigger || c->fixtures.empty() || !c->host->IsEnabled()) continue;
        for (b2Fixture* f : c->fixtures) {
            for (int32 child = 0; child < f->GetShape()->GetChildCount(); child++) {
                TriggerQuery q;
                q.self = c;
                q.fixture = f;
                q.child = child;
                q.out = &out;
                g_world->QueryAABB(&q, f->GetAABB(child));
            }
        }
    }
}

// Touching, enabled contacts of Box2D, grouped per collider pair.
void find_collision_pairs(std::unordered_map<uint64_t, Pair>& out) {
    for (b2Contact* ct = g_world->GetContactList(); ct; ct = ct->GetNext()) {
        if (!ct->IsTouching() || !ct->IsEnabled()) continue;
        Collider2D* ca = detail::collider_of(ct->GetFixtureA());
        Collider2D* cb = detail::collider_of(ct->GetFixtureB());
        if (!ca || !cb || ca == cb) continue;
        Pair& p = out[pair_key(ca->instance_id, cb->instance_id)];
        p.a = std::min(ca->instance_id, cb->instance_id);
        p.b = std::max(ca->instance_id, cb->instance_id);
        p.info.friction = ct->GetFriction();
        p.info.bounciness = ct->GetRestitution();
        b2WorldManifold wm;
        ct->GetWorldManifold(&wm);
        const b2Manifold* m = ct->GetManifold();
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

void fill_event(Event& e, const Pair& p) {
    e.collider_a = p.a;
    e.collider_b = p.b;
    Collider2D* a = live_collider(p.a);
    Collider2D* b = live_collider(p.b);
    e.body_a = a ? a->attached_id : 0;
    e.body_b = b ? b->attached_id : 0;
    e.velocity_a = velocity_of(a);
    e.velocity_b = velocity_of(b);
}

void make_events(const std::unordered_map<uint64_t, Pair>& now) {
    g_events.clear();
    std::vector<uint64_t> keys_now, keys_before;  // in key order: a stable dispatch order
    for (const auto& kv : now) keys_now.push_back(kv.first);
    for (const auto& kv : g_pairs) keys_before.push_back(kv.first);
    std::sort(keys_now.begin(), keys_now.end());
    std::sort(keys_before.begin(), keys_before.end());
    for (int pass = 0; pass < 2; pass++) {
        const bool triggers = pass == 0;
        for (uint64_t k : keys_now) {  // Enter
            const Pair& p = now.at(k);
            if (p.trigger != triggers || g_pairs.count(k)) continue;
            Event e = p.info;
            e.kind = triggers ? EventKind::TriggerEnter : EventKind::CollisionEnter;
            fill_event(e, p);
            g_events.push_back(std::move(e));
        }
        for (uint64_t k : keys_now) {  // Stay
            const Pair& p = now.at(k);
            auto before = g_pairs.find(k);
            if (p.trigger != triggers || before == g_pairs.end()) continue;
            Event e = p.info;
            e.kind = triggers ? EventKind::TriggerStay : EventKind::CollisionStay;
            fill_event(e, p);
            g_events.push_back(std::move(e));
        }
        for (uint64_t k : keys_before) {  // Exit
            const Pair& p = g_pairs.at(k);
            if (p.trigger != triggers || now.count(k)) continue;
            if (!g_settings.callbacks_on_disable) {
                Collider2D* a = live_collider(p.a);
                Collider2D* b = live_collider(p.b);
                if (!a || !b || !a->host || !b->host) continue;  // disabled or destroyed: no Exit
            }
            Event e;
            e.kind = triggers ? EventKind::TriggerExit : EventKind::CollisionExit;
            fill_event(e, p);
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
    static const bool all = [] {
        const char* v = std::getenv("RADICAL_PHYSICS2D_LOG");
        return v && *v == '1';
    }();
    static int logged = 0;
    for (const Event& e : g_events) {
        const bool stay = e.kind == EventKind::TriggerStay || e.kind == EventKind::CollisionStay;
        if (stay && !all) continue;
        if (!all && logged >= 64) return;
        if (!all && ++logged == 64) RLOG("physics2d", "(further events not logged; RADICAL_PHYSICS2D_LOG=1 logs all)");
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

void dispatch() {
    log_events();
    log_summary();
    EventSink sink = g_sink ? g_sink : g_default_sink;
    if (!sink) return;
    const std::vector<Event> events = g_events;  // a handler may query, or try to step (refused)
    for (const Event& e : events) sink(e);
}

void step(float dt) {
    b2World* w = g_world;
    // Before the step: MovePosition/MoveRotation as velocities, frozen axes.
    struct Saved {
        Rigidbody2D* rb;
        b2Vec2 pos, vel;
        float ang_vel;
        bool restore_vel, restore_ang;
    };
    std::vector<Saved> saved;
    for (Rigidbody2D* rb : g_bodies) {
        b2Body* b = rb->body;
        if (!b || !b->IsEnabled() || b->GetType() == b2_staticBody) {
            rb->move_position = rb->move_rotation = false;
            continue;
        }
        Saved s{rb, b->GetPosition(), b->GetLinearVelocity(), b->GetAngularVelocity(), false, false};
        rb->interp_from = {s.pos.x, s.pos.y, b->GetAngle()};
        if (rb->move_position && dt > 0) {
            b->SetLinearVelocity({(rb->move_target.x - s.pos.x) / dt, (rb->move_target.y - s.pos.y) / dt});
            s.restore_vel = true;
        }
        if (rb->move_rotation && dt > 0) {
            b->SetAngularVelocity(wrap_angle(rb->move_angle - b->GetAngle()) / dt);
            s.restore_ang = true;
        }
        rb->move_position = rb->move_rotation = false;
        if (rb->constraints & 3) {
            b2Vec2 v = b->GetLinearVelocity();
            if (rb->constraints & 1) v.x = 0;
            if (rb->constraints & 2) v.y = 0;
            b->SetLinearVelocity(v);
        }
        saved.push_back(s);
    }
    w->Step(dt, g_settings.velocity_iterations, g_settings.position_iterations);
    for (const Saved& s : saved) {
        b2Body* b = s.rb->body;
        if (!b) continue;
        if (s.rb->constraints & 3) {
            b2Vec2 p = b->GetPosition(), v = b->GetLinearVelocity();
            if (s.rb->constraints & 1) p.x = s.pos.x, v.x = 0;
            if (s.rb->constraints & 2) p.y = s.pos.y, v.y = 0;
            b->SetTransform(p, b->GetAngle());
            b->SetLinearVelocity(v);
        }
        if (s.restore_vel) b->SetLinearVelocity(s.vel);
        if (s.restore_ang) b->SetAngularVelocity(s.ang_vel);
    }
    // Moved bodies write their poses back to their Transforms.
    for (Rigidbody2D* rb : g_bodies) {
        b2Body* b = rb->body;
        if (!b || b->GetType() == b2_staticBody || !b->IsEnabled()) {
            if (rb) rb->interp_valid = false;
            continue;
        }
        write_pose(rb, b->GetPosition(), b->GetAngle());
        rb->interp_to = {b->GetPosition().x, b->GetPosition().y, b->GetAngle()};
        rb->interp_valid = rb->interpolation != 0;
    }
    std::unordered_map<uint64_t, Pair> now;
    find_trigger_pairs(now);
    find_collision_pairs(now);
    make_events(now);
    g_pairs.swap(now);
}

}  // namespace

// --- Public API -------------------------------------------------------------------------------------------------

bool simulate(float dt, uint32_t layers) {
    (void)layers;
    if (g_stepping) {
        RWARN("physics2d", "Physics2D.Simulate called while the world is stepping; ignored");
        return false;
    }
    if (!g_world && g_bodies.empty() && g_colliders.empty()) return false;
    if (!(dt > 0)) return false;
    ensure_world();
    g_stepping = true;
    sync(true);
    step(dt);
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
    if (simulate(dt)) {
        g_step_time = fixed_time;
        g_step_dt = dt;
    }
}

void frame_update(float dt, double time) {
    if (settings().simulation_mode == 1) simulate(dt);
    else if (settings().simulation_mode == 0 && g_world) interpolate(time);
}

void sync_transforms() { sync(true); }

void prepare_query() { sync(settings().auto_sync_transforms); }

void mark_dirty() { g_dirty = true; }

bool has_world() { return g_world != nullptr; }

void settings_changed() {
    if (g_world) g_world->SetGravity({g_settings.gravity.x, g_settings.gravity.y});
}

void layer_matrix_changed() {
    for (Collider2D* c : g_colliders)
        for (b2Fixture* f : c->fixtures) f->Refilter();
}

void set_ignore_collision(Collider2D* a, Collider2D* b, bool ignore) {
    if (!a || !b) return;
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
    if (now && c->host && g_world) {
        Rigidbody2D* rb = rigidbody_of(c);
        destroy_fixtures(c);
        build_fixtures(c, rb);
    }
}

const std::vector<Event>& last_events() { return g_events; }
void set_event_sink(EventSink sink) { g_sink = sink; }
void set_default_event_sink(EventSink sink) { g_default_sink = sink; }

bool touching(const Collider2D* a, const Collider2D* b) {
    return a && b && g_pairs.count(pair_key(a->instance_id, b->instance_id)) != 0;
}

void touching_colliders(const Collider2D* c, std::vector<int32_t>& out) {
    if (!c) return;
    for (const auto& kv : g_pairs) {
        if (kv.second.a == c->instance_id) out.push_back(kv.second.b);
        else if (kv.second.b == c->instance_id) out.push_back(kv.second.a);
    }
}

void reset_for_test() {
    for (Collider2D* c : g_colliders) {
        c->fixtures.clear();
        c->host = nullptr;
        c->own_body = false;
    }
    for (Rigidbody2D* rb : g_bodies) {
        rb->body = nullptr;
        rb->has_synced = false;
    }
    delete g_world;
    g_world = nullptr;
    g_pairs.clear();
    g_events.clear();
    g_one_way.clear();
    g_ignored.clear();
    g_settings = Settings();
    g_settings_read = true;  // tests set what they need
    g_dirty = true;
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
