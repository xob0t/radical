#include "physics3d/rigidbody.h"

#include <algorithm>
#include <cmath>
#include <tuple>

#include "assets/assets.h"
#include "core/class_cache.h"
#include "physics3d/world.h"
#include "player/active.h"
#include "player/player.h"
#include "serialize/asset_db.h"
#include "serialize/classes.h"

namespace radical::physics3d {

Rigidbody::Rigidbody(const Dynamics& authored)
    : Component(ClassID::Rigidbody, DeferRegister{}), dynamics(authored) {
    // Unity initializes these runtime-only properties on creation, including Instantiate.
    const auto& defaults = settings().body_defaults;
    dynamics.iterations = defaults.iterations;
    dynamics.velocity_iterations = defaults.velocity_iterations;
    dynamics.max_depenetration_velocity = defaults.max_depenetration_velocity;
    register_object();
}

namespace {

namespace ser = serialize;
namespace u = ser::unity;

struct BodyData {
    u::PPtr game_object;
    Dynamics dynamics;
    int32_t interpolation = 0;
};

const ser::Field kFields[] = {
    RADICAL_SER_STRUCT_OPT(BodyData, "m_GameObject", game_object, &u::PPtr::kFields),
    RADICAL_SER_FIELD_OPT(BodyData, "m_Mass", F32, dynamics.mass),
    RADICAL_SER_FIELD_OPT(BodyData, "m_Drag", F32, dynamics.drag),
    RADICAL_SER_FIELD_OPT(BodyData, "m_AngularDrag", F32, dynamics.angular_drag),
    RADICAL_SER_FIELD_OPT(BodyData, "m_UseGravity", Bool, dynamics.use_gravity),
    RADICAL_SER_FIELD_OPT(BodyData, "m_IsKinematic", Bool, dynamics.kinematic),
    RADICAL_SER_FIELD_OPT(BodyData, "m_Interpolate", I32, interpolation),
    RADICAL_SER_FIELD_OPT(BodyData, "m_Constraints", I32, dynamics.constraints),
    RADICAL_SER_FIELD_OPT(BodyData, "m_CollisionDetection", I32, dynamics.collision_mode),
};
const ser::FieldTable kBodyTable{"Rigidbody", kFields, std::size(kFields)};

Object* load_body(ser::ObjectHandle h) {
    BodyData data;
    if (!assets::db().load_into(h, kBodyTable, &data)) return nullptr;
    auto* rb = new Rigidbody(data.dynamics);
    rb->managed_class = assets::engine_class(int32_t(ClassID::Rigidbody));
    rb->sleeping = rb->dynamics.kinematic;
    rb->interpolation = data.interpolation;
    assets::adopt(h, rb);
    if (!data.game_object.null()) assets::load(h.file, data.game_object);
    return rb;
}

Component* clone_body(const Component* src) {
    auto* from = fast_object_cast<Rigidbody>(src);
    if (!from) return nullptr;
    auto* rb = new Rigidbody(from->dynamics);
    // Only authored properties are serialized. Velocity, targets and detectCollisions are runtime state.
    rb->sleeping = rb->dynamics.kinematic;
    rb->interpolation = from->interpolation;
    return rb;
}

struct ForceData {
    u::PPtr game_object;
    bool enabled = true;
    ConstantForce::Values values;
};
const ser::Field kForceFields[] = {
    RADICAL_SER_STRUCT_OPT(ForceData, "m_GameObject", game_object, &u::PPtr::kFields),
    RADICAL_SER_FIELD_OPT(ForceData, "m_Enabled", Bool, enabled),
    RADICAL_SER_STRUCT_OPT(ForceData, "m_Force", values.force, &u::Vector3::kFields),
    RADICAL_SER_STRUCT_OPT(ForceData, "m_RelativeForce", values.relative_force, &u::Vector3::kFields),
    RADICAL_SER_STRUCT_OPT(ForceData, "m_Torque", values.torque, &u::Vector3::kFields),
    RADICAL_SER_STRUCT_OPT(ForceData, "m_RelativeTorque", values.relative_torque, &u::Vector3::kFields),
};
const ser::FieldTable kForceTable{"ConstantForce", kForceFields, std::size(kForceFields)};

Object* load_force(ser::ObjectHandle h) {
    ForceData data;
    if (!assets::db().load_into(h, kForceTable, &data)) return nullptr;
    auto* c = new ConstantForce();
    c->managed_class = assets::engine_class(int32_t(c->class_id));
    c->enabled = data.enabled;
    c->values = data.values;
    assets::adopt(h, c);
    if (!data.game_object.null()) assets::load(h.file, data.game_object);
    return c;
}

Component* clone_force(const Component* src) {
    auto* from = fast_object_cast<ConstantForce>(src);
    if (!from) return nullptr;
    auto* c = new ConstantForce();
    c->enabled = from->enabled;
    c->values = from->values;
    return c;
}

void force_added(Component* c) {
    // Some builds cannot reflect the native class's RequireComponent attribute.
    // Preserve its contract even then, including on children of another body.
    auto* go = c->game_object;
    auto* body = attached_rigidbody(go->transform());
    if (body && body->game_object == go) return;
    auto* rb = new Rigidbody();
    rb->managed_class = assets::engine_class(int32_t(ClassID::Rigidbody));
    go->add_component(rb);
}

const bool registered = [] {
    assets::register_factory(ClassID::Rigidbody, load_body);
    player::register_component_maker("UnityEngine.Rigidbody", []() -> Component* { return new Rigidbody(); }, clone_body);
    assets::register_factory(ClassID::ConstantForce, load_force);
    player::register_component_maker("UnityEngine.ConstantForce", []() -> Component* { return new ConstantForce(); },
                                     clone_force, force_added);
    return true;
}();

ClassCache<Rigidbody> bodies(ClassID::Rigidbody);

auto properties(const Dynamics& d) {
    return std::tie(d.mass, d.drag, d.angular_drag, d.max_angular_velocity, d.max_depenetration_velocity, d.sleep_threshold,
                    d.iterations, d.velocity_iterations, d.constraints, d.collision_mode, d.use_gravity, d.kinematic);
}

bool same(Vector3 a, Vector3 b) { return a.x == b.x && a.y == b.y && a.z == b.z; }

bool same(Quaternion a, Quaternion b) {
    return a.x == b.x && a.y == b.y && a.z == b.z && a.w == b.w;
}

bool same(Pose a, Pose b) { return same(a.position, b.position) && same(a.rotation, b.rotation); }

// Lossy scale under a rotated parent can drift slightly during simulation.
bool near(Vector3 a, Vector3 b) {
    return std::abs(a.x - b.x) < 1e-5f && std::abs(a.y - b.y) < 1e-5f && std::abs(a.z - b.z) < 1e-5f;
}

bool same_shape(const Shape& a, const Shape& b) {
    if (a.index() != b.index()) return false;
    if (auto* box = std::get_if<Box>(&a)) return near(box->half_extents, std::get<Box>(b).half_extents);
    if (auto* sphere = std::get_if<Sphere>(&a)) return std::abs(sphere->radius - std::get<Sphere>(b).radius) < 1e-5f;
    if (auto* c = std::get_if<Convex>(&a)) {
        const auto& other = std::get<Convex>(b);
        return c->hull == other.hull && near(c->scale, other.scale);
    }
    const auto& x = std::get<Capsule>(a);
    const auto& y = std::get<Capsule>(b);
    return std::abs(x.radius - y.radius) < 1e-5f && std::abs(x.half_segment - y.half_segment) < 1e-5f;
}

bool same_attachment(const Attachment& a, const Attachment& b) {
    return a.collider == b.collider && a.trigger == b.trigger && a.layer == b.layer && a.collision_mask == b.collision_mask &&
           same_shape(a.shape, b.shape) && near(a.local.position, b.local.position) &&
           same(a.local.rotation, b.local.rotation);
}

Vector3 scale(Vector3 a, Vector3 b) { return {a.x * b.x, a.y * b.y, a.z * b.z}; }

}  // namespace

Rigidbody* attached_rigidbody(Transform* t) {
    for (; t && t->game_object; t = t->parent) {
        for (auto* c : t->game_object->components)
            if (auto* rb = fast_object_cast<Rigidbody>(c); rb && !rb->destroying) return rb;
    }
    return nullptr;
}

void Rigidbody::set_sleeping(bool sleep) {
    if (dynamics.kinematic) return;
    if (sleep) {
        forces = {};
        velocity = {};
    }
    sleeping = sleep;
    sleep_changed = true;
}

bool Rigidbodies::empty() const { return bodies.view().empty(); }

BodyId Rigidbodies::synced_dynamic(const Rigidbody& rb) const {
    auto it = actors_.find(rb.creation);
    if (it == actors_.end()) return no_body;
    const auto& entry = it->second;
    auto* t = rb.transform();
    if (entry.dynamics.kinematic || entry.dynamics.mass != rb.dynamics.mass ||
        !same(entry.transform, {t->position(), t->rotation()})) return no_body;
    return entry.id;
}

void Rigidbodies::attach(Rigidbody* rb, Transform* t, Attachment part) {
    // Accumulate the child pose in body space. Avoid subtracting large world coordinates or
    // invalidating the compound every time the actor translates or rotates.
    auto& local = part.local;
    const auto* root = rb->transform();
    if (!root) return;
    for (auto* child = t; child != root; child = child->parent) {
        auto p = rotate(child->local_rotation, scale(child->local_scale, local.position));
        auto offset = child->effective_local_position();
        local.position = {p.x + offset.x, p.y + offset.y, p.z + offset.z};
        local.rotation = child->local_rotation * local.rotation;
    }
    local.position = scale(local.position, root->lossy_scale());
    actors_[rb->creation].pending.push_back(part);
}

void Rigidbodies::sync(Scene& scene, bool simulate) {
    for (auto* rb : bodies.view()) {
        auto* go = rb->game_object;
        if (rb->destroying || rb->persistent_asset || !player::active_in_hierarchy_for_scripts(go) || go->destroying) {
            rb->forces = {};
            continue;
        }
        auto* t = rb->transform();
        if (!t) continue;
        auto& entry = actors_[rb->creation];
        entry.seen = true;
        const auto& d = rb->dynamics;
        Pose current{t->position(), t->rotation()};
        const bool shapes_changed = !std::equal(entry.shapes.begin(), entry.shapes.end(),
                                                entry.pending.begin(), entry.pending.end(), same_attachment);
        const bool rebuild = !entry.id || properties(d) != properties(entry.dynamics) || shapes_changed;
        if (rebuild) {
            if (entry.id) scene.remove(entry.id);
            entry.shapes.swap(entry.pending);
            entry.id = scene.add_moving(current, d, entry.shapes);
            entry.dynamics = d;
            entry.velocity = {};
        } else if (!same(current, entry.transform)) {
            scene.set_pose(entry.id, current);
        }
        entry.pending.clear();
        entry.transform = current;
        if (!entry.id) continue;
        if (!d.kinematic) {
            if (!same(entry.velocity.linear, rb->velocity.linear)) scene.set_velocity(entry.id, rb->velocity.linear);
            if (!same(entry.velocity.angular, rb->velocity.angular))
                scene.set_angular_velocity(entry.id, rb->velocity.angular);
            entry.velocity = rb->velocity;
        }
        if (rb->move_position || rb->move_rotation) {
            Pose target{rb->move_position.value_or(current.position), rb->move_rotation.value_or(current.rotation)};
            if (d.kinematic) scene.move_kinematic(entry.id, target);
            else scene.set_pose(entry.id, target);
        }
        if (!d.kinematic) {
            // A removed shape can leave a resting body unsupported.
            if (rb->sleep_changed || (rebuild && !shapes_changed && rb->sleeping))
                scene.set_sleeping(entry.id, rb->sleeping);
            rb->sleep_changed = false;
            if (!simulate) rb->sleeping = scene.sleeping(entry.id);
            if (simulate && rb->forces.pending) {
                scene.apply(entry.id, rb->forces);
                rb->forces = {};
            }
        }
    }
    for (auto it = actors_.begin(); it != actors_.end();) {
        if (!it->second.seen) {
            scene.remove(it->second.id);
            it = actors_.erase(it);
        } else {
            it->second.seen = false;
            ++it;
        }
    }
}

void Rigidbodies::write_back(const Scene& scene) {
    // Nested bodies are independent actors. Resolve parent world poses before converting a
    // child's result back to local space, regardless of serialized component order.
    std::vector<std::pair<unsigned, Rigidbody*>> order;
    order.reserve(actors_.size());
    for (auto* rb : bodies.view()) {
        if (!actors_.count(rb->creation)) continue;
        unsigned depth = 0;
        for (auto* p = rb->transform()->parent; p; p = p->parent) ++depth;
        order.emplace_back(depth, rb);
    }
    std::sort(order.begin(), order.end(), [](auto a, auto b) { return a.first < b.first; });
    for (auto [depth, rb] : order) {
        auto& entry = actors_.at(rb->creation);
        auto pose = scene.pose(entry.id);
        if (!pose) continue;
        auto* t = rb->transform();
        t->set_position(pose->position);
        t->set_rotation(pose->rotation);
        entry.transform = {t->position(), t->rotation()};
        if (auto v = scene.velocity(entry.id)) entry.velocity = rb->velocity = *v;
        rb->sleeping = scene.sleeping(entry.id);
        rb->move_position.reset();
        rb->move_rotation.reset();
    }
}

}  // namespace radical::physics3d
