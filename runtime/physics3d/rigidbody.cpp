#include "physics3d/rigidbody.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <tuple>

#include "assets/assets.h"
#include "core/class_cache.h"
#include "core/unity_math.h"
#include "physics3d/remove_missing.h"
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
    dynamics.max_angular_velocity = defaults.max_angular_velocity;
    dynamics.sleep_threshold = defaults.sleep_threshold;
    register_object();
}

Rigidbody* Rigidbody::create_managed(const Dynamics& authored) {
    auto* rb = new Rigidbody(authored);
    rb->notified_writes_ = true;
    return rb;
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
    auto* rb = Rigidbody::create_managed(data.dynamics);
    rb->managed_class = assets::engine_class(int32_t(ClassID::Rigidbody));
    rb->sleeping = rb->dynamics.kinematic;
    rb->interpolation = data.interpolation;
    assets::adopt(h, rb);
    assets::attach_game_object(h, data.game_object);
    return rb;
}

Component* clone_body(const Component* src) {
    auto* from = fast_object_cast<Rigidbody>(src);
    if (!from) return nullptr;
    auto* rb = Rigidbody::create_managed(from->dynamics);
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
    assets::attach_game_object(h, data.game_object);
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
    auto* rb = Rigidbody::create_managed();
    rb->managed_class = assets::engine_class(int32_t(ClassID::Rigidbody));
    go->add_component(rb);
}

const bool registered = [] {
    assets::register_factory(ClassID::Rigidbody, load_body);
    player::register_component_maker("UnityEngine.Rigidbody", []() -> Component* { return Rigidbody::create_managed(); }, clone_body);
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

unsigned hierarchy_depth(const Transform* t) {
    unsigned depth = 0;
    for (auto* p = t->parent; p; p = p->parent) ++depth;
    return depth;
}

uint64_t chain_transform_version(const Transform* t) {
    uint64_t v = t->transform_version;
    for (const Transform* p = t->parent; p; p = p->parent)
        if (p->transform_version > v) v = p->transform_version;
    return v;
}

bool same(Vector3 a, Vector3 b) { return a.x == b.x && a.y == b.y && a.z == b.z; }

bool same(Quaternion a, Quaternion b) {
    return a.x == b.x && a.y == b.y && a.z == b.z && a.w == b.w;
}

bool same(Pose a, Pose b) { return same(a.position, b.position) && same(a.rotation, b.rotation); }

// Transform::position() and rotation() share one cache. Read both after
// a single validity check, including the rounding from parent space.
Pose transform_pose(const Transform& t) {
    if (!t.parent)
        return {t.class_id == ClassID::Transform ? t.local_position : t.effective_local_position(), t.local_rotation};
    t.ensure_world_pose();
    return {t.cached_world_pos_, t.cached_world_rot_};
}

// Tight kinematic pose match used to suppress redundant PhysX setGlobalPose + dynamic-moved
// tagging when animated kinematic limbs jitter by < 1e-5 m and < 1e-7 quaternion dot delta
// (e.g. during slow-mo). Comparing against the last actually synced PhysX pose (entry.fixed)
// ensures slow steady drift still flushes once cumulative delta crosses the threshold.
bool kinematic_pose_near(const Pose& a, const Pose& b) {
    const float dx = a.position.x - b.position.x;
    const float dy = a.position.y - b.position.y;
    const float dz = a.position.z - b.position.z;
    if (dx * dx + dy * dy + dz * dz >= 1e-10f) return false;
    const double ax = a.rotation.x, ay = a.rotation.y, az = a.rotation.z, aw = a.rotation.w;
    const double bx = b.rotation.x, by = b.rotation.y, bz = b.rotation.z, bw = b.rotation.w;
    const double dot = ax * bx + ay * by + az * bz + aw * bw;
    const double la = ax * ax + ay * ay + az * az + aw * aw;
    const double lb = bx * bx + by * by + bz * bz + bw * bw;
    return la > 0.0 && lb > 0.0 && (dot * dot) > (1.0 - 2e-7) * la * lb;
}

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

bool same_shape_kind(const Shape& a, const Shape& b) {
    if (a.index() != b.index()) return false;
    if (auto* c = std::get_if<Convex>(&a)) return c->hull == std::get<Convex>(b).hull;
    return true;
}

bool same_shape_slot(const Attachment& a, const Attachment& b) {
    return a.collider == b.collider && a.trigger == b.trigger &&
           a.surface == b.surface && same_shape_kind(a.shape, b.shape);
}

bool same_relative_pose(Pose a_rel, Pose b_rel) {
    return near(a_rel.position, b_rel.position) && same(a_rel.rotation, b_rel.rotation);
}

Vector3 scale(Vector3 a, Vector3 b) { return {a.x * b.x, a.y * b.y, a.z * b.z}; }

}  // namespace

Rigidbody* attached_rigidbody(Transform* t) {
    for (; t && t->game_object; t = t->parent) {
        if (!t->game_object->has_activity_observer(GameObject::kObserverRigidbody)) continue;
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
    mark_body_state_dirty(*this);
}

namespace {
std::atomic<uint64_t> g_rigidbody_entry_epoch{1};
}  // namespace

Rigidbodies::Rigidbodies() : entry_epoch_(g_rigidbody_entry_epoch.fetch_add(1, std::memory_order_relaxed)) {}
Rigidbodies::~Rigidbodies() = default;

void Rigidbodies::bump_entry_epoch() {
    entry_epoch_ = g_rigidbody_entry_epoch.fetch_add(1, std::memory_order_relaxed);
}

void Rigidbodies::invalidate_step_slots() {
    step_slots_valid_ = false;
}

void Rigidbodies::mark_wb_slot(uint32_t idx) {
    if (idx >= step_slots_.size()) return;
    Entry* ep = step_slots_[idx].entry;
    if (!ep || ep->wb_queued) return;
    ep->wb_queued = true;
    wb_slots_.push_back(idx);
}

void Rigidbodies::mark_wb_entry(Entry& entry) {
    if (!step_slots_valid_ || entry.wb_queued) return;
    if (entry.slot_idx < step_slots_.size() && step_slots_[entry.slot_idx].entry == &entry) {
        entry.wb_queued = true;
        wb_slots_.push_back(entry.slot_idx);
    }
}

void Rigidbodies::queue_step_entry(Entry& entry) {
    if (entry.step_queued) return;
    entry.step_queued = true;  // survives a rebuild between the write and the simulation
    if (!step_slots_valid_) return;
    const uint32_t idx = entry.slot_idx;
    if (idx >= step_slots_.size() || step_slots_[idx].entry != &entry) return;
    if (!step_work_.empty() && step_work_.back() > idx) step_work_unsorted_ = true;
    step_work_.push_back(idx);
}

void Rigidbodies::queue_step(const Rigidbody& rb) {
    if (auto* ep = find_entry(rb)) queue_step_entry(*ep);
}

// Slots follow class snapshot order, leaving holes for inactive bodies. Changes
// to activity and replacement PhysX actors do not move unrelated queue entries.
bool Rigidbodies::bind_step_slot(Rigidbody& rb, Entry& entry) {
    const uint32_t idx = rb.registry_slot_;
    if (idx == ~0u || !entry.id) return false;
    if (idx >= step_slots_.size()) step_slots_.resize(size_t(idx) + 1);
    auto& slot = step_slots_[idx];
    if (slot.entry && slot.entry != &entry) return false;
    if (!slot.entry) {
        ++occupied_slots_;
        entry.slot_idx = idx;
        entry.step_queued = false;
        entry.wb_queued = false;
    } else if (slot.id != entry.id) {
        body_id_to_slot_[slot.id] = ~0u;
    }
    slot = {&rb, &entry, entry.id};
    if (entry.id >= body_id_to_slot_.size()) body_id_to_slot_.resize(size_t(entry.id) + 64, ~0u);
    body_id_to_slot_[entry.id] = idx;
    return true;
}

void Rigidbodies::release_step_slot(Entry& entry) {
    const uint32_t idx = entry.slot_idx;
    if (!step_slots_valid_ || idx >= step_slots_.size() || step_slots_[idx].entry != &entry) return;
    auto remove = [idx](auto& q) { q.erase(std::remove(q.begin(), q.end(), idx), q.end()); };
    if (entry.step_queued) remove(step_work_);
    if (entry.wb_queued) remove(wb_slots_);
    body_id_to_slot_[step_slots_[idx].id] = ~0u;
    step_slots_[idx] = {};
    --occupied_slots_;
}

void Rigidbodies::ensure_step_slots() {
    const uint64_t gen = class_generation(ClassID::Rigidbody);
    const uint64_t activity = rigidbody_activity_epoch();
    const uint64_t rep = physics3d_reparent_generation();
    if (step_slots_valid_ && slot_class_gen_ == gen && slot_activity_ == activity && slot_reparent_ == rep) return;
    const auto& active = active_bodies();
    for (const auto& s : step_slots_) {
        if (s.id < body_id_to_slot_.size()) body_id_to_slot_[s.id] = ~0u;
    }
    step_slots_.clear();
    step_slots_.reserve(active.size());
    occupied_slots_ = 0;
    step_work_.clear();
    step_work_.reserve(active.size());
    step_work_unsorted_ = false;
    wb_slots_.clear();
    // With auto-sync off a query can see a partially changed hierarchy
    // before actors are added or removed. Flush all surviving moves now,
    // but never reuse that partial snapshot on the next simulation step.
    bool complete = true;
    step_slots_valid_ = true;
    for (Rigidbody* rb : active) {
        Entry* ep = find_entry(*rb);
        // A rejected simulation dequeues inputs but leaves move targets for retry.
        const bool pending = (ep && ep->step_queued) || !rb->notified_writes_ || rb->move_position || rb->move_rotation;
        if (!ep || !bind_step_slot(*rb, *ep)) {
            complete = false;
            continue;
        }
        if (pending) queue_step_entry(*ep);
        if ((!rb->dynamics.kinematic && !rb->sleeping) || rb->move_position || rb->move_rotation ||
            ep->displayed || ep->previous ||
            (rb->dynamics.kinematic && (!same(rb->velocity.linear, {}) || !same(rb->velocity.angular, {}))))
            mark_wb_slot(ep->slot_idx);
    }
    step_slots_valid_ = complete && occupied_slots_ == actors_.size();
    slot_class_gen_ = gen;
    slot_activity_ = activity;
    slot_reparent_ = rep;
}

Rigidbodies::Entry* Rigidbodies::find_entry(const Rigidbody& rb) {
    if (rb.sync_epoch_ == entry_epoch_) return static_cast<Entry*>(rb.sync_entry_);
    auto it = actors_.find(rb.creation);
    if (it == actors_.end()) return nullptr;
    rb.sync_entry_ = &it->second;
    rb.sync_epoch_ = entry_epoch_;
    return &it->second;
}

const Rigidbodies::Entry* Rigidbodies::find_entry(const Rigidbody& rb) const {
    if (rb.sync_epoch_ == entry_epoch_) return static_cast<const Entry*>(rb.sync_entry_);
    auto it = actors_.find(rb.creation);
    if (it == actors_.end()) return nullptr;
    rb.sync_entry_ = const_cast<Entry*>(&it->second);
    rb.sync_epoch_ = entry_epoch_;
    return &it->second;
}

Rigidbodies::Entry& Rigidbodies::get_or_create_entry(const Rigidbody& rb) {
    if (rb.sync_epoch_ == entry_epoch_) return *static_cast<Entry*>(rb.sync_entry_);
    auto& entry = actors_[rb.creation];
    rb.sync_entry_ = &entry;
    rb.sync_epoch_ = entry_epoch_;
    return entry;
}

BodyId Rigidbodies::id(const Rigidbody* rb) const {
    if (!rb) return no_body;
    const auto* entry = find_entry(*rb);
    return entry ? entry->id : no_body;
}

bool Rigidbodies::empty() const { return bodies.view().empty(); }

bool Rigidbodies::generation_changed() const {
    return synced_class_gen_ != class_generation(ClassID::Rigidbody);
}

bool Rigidbodies::active_cache_current() const {
    return active_class_gen_ == class_generation(ClassID::Rigidbody) &&
           active_epoch_ == rigidbody_activity_epoch() &&
           active_reparent_gen_ == physics3d_reparent_generation();
}

const std::vector<Rigidbody*>& Rigidbodies::active_bodies() {
    if (active_cache_current()) return active_cache_;
    const uint64_t cgen = class_generation(ClassID::Rigidbody);
    const uint64_t aep = rigidbody_activity_epoch();
    const uint64_t rgen = physics3d_reparent_generation();
    active_cache_.clear();
    has_nested_ = false;
    ObjectSnapshot snap = objects_of_class_raw(ClassID::Rigidbody);
    const auto& raw = snap.objects();
    active_cache_.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        auto* rb = static_cast<Rigidbody*>(raw[i]);
        if (!rb) continue;
        rb->registry_slot_ = uint32_t(i);
        rb->first_child_ = nullptr;
        if (rb->destroying || rb->persistent_asset) continue;
        GameObject* go = rb->game_object;
        if (!go || !go->active_in_hierarchy() || go->persistent_asset || go->destroying) continue;
        active_cache_.push_back(rb);
    }
    // Children may precede their parents in the registry. Link them only after
    // clearing every old head, without changing registration or simulation order.
    for (auto* rb : active_cache_) {
        if (Transform* t = rb->transform()) {
            // The step slots can cache this hierarchy before sync_one watches its ancestors.
            if (!t->physics3d_watched) t->watch_physics3d();
            rb->active_depth_ = hierarchy_depth(t);
            if (auto* parent = attached_rigidbody(t->parent)) {
                rb->next_sibling_ = parent->first_child_;
                parent->first_child_ = rb;
                has_nested_ = true;
            }
        }
    }
    active_class_gen_ = cgen;
    active_epoch_ = aep;
    active_reparent_gen_ = rgen;
    return active_cache_;
}

BodyId Rigidbodies::synced_dynamic(const Rigidbody& rb) const {
    const auto* ep = find_entry(rb);
    if (!ep) return no_body;
    const auto& entry = *ep;
    auto* t = rb.transform();
    if (entry.pose_dirty || entry.dynamics.kinematic || entry.dynamics.mass != rb.dynamics.mass ||
        entry.dynamics.constraints != rb.dynamics.constraints) return no_body;
    // Use the same identity check as sync_one. Its fused hierarchy walk can round
    // a nested rotation differently from Transform::rotation(), even immediately
    // after syncing. Rejecting that actor again after a full sync loses the force.
    if (entry.transform_ver != chain_transform_version(t) &&
        !same(entry.transform, {t->position(), t->rotation()})) return no_body;
    return entry.id;
}

bool Rigidbodies::synced_mass_properties(const Rigidbody& rb) const {
    const auto* ep = find_entry(rb);
    if (!ep || !ep->id) return false;
    const auto& entry = *ep;
    return entry.dynamics.mass == rb.dynamics.mass &&
           entry.dynamics.constraints == rb.dynamics.constraints &&
           entry.dynamics.kinematic == rb.dynamics.kinematic;
}

Vector3 Rigidbodies::collider_scale(const Rigidbody& rb, uint64_t transform_ver) const {
    // A pose-only update retains the actor's established shape dimensions.
    const auto* ep = find_entry(rb);
    if (ep && ep->id && ep->transform_ver == transform_ver) return ep->lossy_scale;
    return root_scale(rb, transform_ver);
}

Vector3 Rigidbodies::root_scale(const Rigidbody& rb, uint64_t transform_ver) const {
    const auto* ep = find_entry(rb);
    const auto* t = rb.transform();
    return ep ? ep->sample_scale(*t, transform_ver) : t->lossy_scale();
}

void Rigidbodies::prepare_root_attach_cache(Rigidbody* rb, RootAttachCache& cache) {
    cache.entry = rb ? &get_or_create_entry(*rb) : nullptr;
}

Rigidbodies::SubtreeCache* Rigidbodies::subtree_cache(const RootAttachCache& cache) {
    return cache.entry ? &static_cast<Entry*>(cache.entry)->subtree_cache : nullptr;
}

void Rigidbodies::invalidate_subtree_cache(Rigidbody* rb) {
    if (!rb) return;
    if (auto* ep = find_entry(*rb)) ep->subtree_cache.valid = false;
}

bool Rigidbodies::can_fast_dirty_child_shape(const Rigidbody& rb, uint64_t global_struct, uint64_t reparent,
                                             uint64_t retire, uint64_t contact_listen, uint64_t col_reset,
                                             uint64_t box_cgen, uint64_t sphere_cgen, uint64_t capsule_cgen,
                                             uint64_t mesh_cgen, uint64_t rb_cgen, uint64_t rb_act_epoch,
                                             uint64_t cc_cgen, uint64_t cc_act_epoch) const {
    const auto* ep = find_entry(rb);
    if (!ep || !ep->id) return false;
    const auto& sc = ep->subtree_cache;
    const Transform* root = rb.transform();
    return sc.valid && !sc.has_nested_rb_or_cc && root && sc.root == root &&
           sc.root_subtree_ver == root->subtree_structure_version &&
           sc.global_structure_epoch == global_struct &&
           sc.reparent_epoch == reparent &&
           sc.retire_epoch == retire &&
           sc.contact_listen_epoch == contact_listen &&
           sc.colliders_reset_epoch == col_reset &&
           sc.box_cgen == box_cgen &&
           sc.sphere_cgen == sphere_cgen &&
           sc.capsule_cgen == capsule_cgen &&
           sc.mesh_cgen == mesh_cgen &&
           sc.rb_cgen == rb_cgen &&
           sc.rb_act_epoch == rb_act_epoch &&
           sc.cc_cgen == cc_cgen &&
           sc.cc_act_epoch == cc_act_epoch;
}

void Rigidbodies::clear_pending(const RootAttachCache& cache) {
    if (!cache.entry) return;
    auto& entry = *static_cast<Entry*>(cache.entry);
    entry.pending.clear();
    entry.pending_relative.clear();
    entry.pending_has_child_colliders = false;
    entry.pending_shear_sensitive = false;
}

void Rigidbodies::attach_cached(const RootAttachCache& cache, Transform* t, const Attachment& part, const Pose& rel) {
    const auto* root = cache.root;
    if (!root || !cache.entry) return;
    auto& entry = *static_cast<Entry*>(cache.entry);
    entry.pending.push_back(part);
    entry.pending_relative.push_back(rel);
    if (t != root) {
        entry.pending_has_child_colliders = true;
        entry.pending_shear_sensitive = true;
    } else if (std::holds_alternative<Convex>(part.shape)) {
        entry.pending_shear_sensitive = true;
    }
}

void Rigidbodies::attach_precomputed(const RootAttachCache& cache, Transform* t, Attachment part,
                                     Vector3 child_world_center, Quaternion child_world_rot,
                                     Attachment* out_part, Pose* out_rel) {
    const auto* root = cache.root;
    if (!root || !cache.entry) return;
    Pose rel = part.local;
    for (auto* child = t; child != root; child = child->parent) {
        auto p = rotate(child->local_rotation, scale(child->local_scale, rel.position));
        auto offset = (child->class_id == ClassID::Transform) ? child->local_position
                                                              : child->effective_local_position();
        rel.position = {p.x + offset.x, p.y + offset.y, p.z + offset.z};
        rel.rotation = child->local_rotation * rel.rotation;
    }
    if (rel.position.x != 0.f || rel.position.y != 0.f || rel.position.z != 0.f) {
        rel.position = scale(rel.position, cache.root_scale);
    }
    if (t == root) {
        part.local = rel;
    } else {
        part.local.position = rotate(cache.inv_root_rot, {child_world_center.x - cache.root_pos.x,
                                                          child_world_center.y - cache.root_pos.y,
                                                          child_world_center.z - cache.root_pos.z});
        part.local.rotation = cache.inv_root_rot * (child_world_rot * part.local.rotation);
    }
    if (out_part) *out_part = part;
    if (out_rel) *out_rel = rel;
    auto& entry = *static_cast<Entry*>(cache.entry);
    entry.pending.push_back(part);
    entry.pending_relative.push_back(rel);
    if (t != root) {
        entry.pending_has_child_colliders = true;
        entry.pending_shear_sensitive = true;
    } else if (std::holds_alternative<Convex>(part.shape)) {
        entry.pending_shear_sensitive = true;
    }
}

void Rigidbodies::attach(Rigidbody* rb, Transform* t, Attachment part, const Vector3* known_root_scale,
                         const RootAttachCache* root_cache) {
    const auto* root = rb->transform();
    if (!root) return;
    const bool use_rc = root_cache && root_cache->root == root;
    // Track the exact body-local pose for change detection so translating or rotating
    // the body never triggers spurious actor rebuilds, while passing Unity's world-derived
    // relative pose (inv(rb_world) * child_world) when creating shapes on the actor.
    Pose rel = part.local;
    for (auto* child = t; child != root; child = child->parent) {
        auto p = rotate(child->local_rotation, scale(child->local_scale, rel.position));
        auto offset = (child->class_id == ClassID::Transform) ? child->local_position
                                                              : child->effective_local_position();
        rel.position = {p.x + offset.x, p.y + offset.y, p.z + offset.z};
        rel.rotation = child->local_rotation * rel.rotation;
    }
    if (rel.position.x != 0.f || rel.position.y != 0.f || rel.position.z != 0.f) {
        const Vector3 rscale = known_root_scale ? *known_root_scale
                                                : (use_rc ? root_cache->root_scale : root->lossy_scale());
        rel.position = scale(rel.position, rscale);
    }
    if (t == root) {
        part.local = rel;
    } else {
        const auto inv_rot = use_rc ? root_cache->inv_root_rot : unity_math::inverse(root->rotation());
        const auto world_pos = t->transform_point(part.local.position);
        const auto root_pos = use_rc ? root_cache->root_pos : root->position();
        part.local.position = rotate(inv_rot, {world_pos.x - root_pos.x, world_pos.y - root_pos.y,
                                               world_pos.z - root_pos.z});
        part.local.rotation = inv_rot * (t->rotation() * part.local.rotation);
    }
    auto& entry = get_or_create_entry(*rb);
    entry.pending.push_back(part);
    entry.pending_relative.push_back(rel);
    if (t != root) {
        entry.pending_has_child_colliders = true;
        entry.pending_shear_sensitive = true;
    } else if (std::holds_alternative<Convex>(part.shape)) {
        entry.pending_shear_sensitive = true;
    }
}

Pose Rigidbodies::Entry::simulation_pose(Pose current) const {
    // A script may edit just one component of a displayed pose before SyncTransforms.
    if (displayed) {
        if (same(current.position, transform.position)) current.position = fixed.position;
        if (same(current.rotation, transform.rotation)) current.rotation = fixed.rotation;
    }
    return current;
}

Pose Rigidbodies::pose(const Rigidbody& rb, bool synchronized) const {
    auto* t = rb.transform();
    if (!t) return {};
    const auto* ep = find_entry(rb);
    // Rigidbody getters see the last synchronized pose. Direct Rigidbody
    // teleports are visible immediately, including during interpolation.
    if (synchronized && ep && ep->id && !ep->pose_dirty)
        return ep->fixed;
    Pose current{t->position(), t->rotation()};
    return !ep ? current : ep->simulation_pose(current);
}

void Rigidbodies::prepare_teleport(Rigidbody& rb) {
    auto* ep = find_entry(rb);
    if (!ep) return;
    auto& e = *ep;
    e.previous.reset();
    e.pose_dirty = true;
    e.teleport_dirty = true;
    if (!e.displayed) return;
    // Assigning the displayed position or rotation through Rigidbody is still a
    // teleport. Restore the other channel before the setter replaces its own.
    auto* t = rb.transform();
    const Pose target = e.simulation_pose({t->position(), t->rotation()});
    if (!same(t->position(), target.position)) t->set_position(target.position);
    if (!same(t->rotation(), target.rotation)) t->set_rotation(target.rotation);
    e.displayed = false;
}

void Rigidbodies::sync_detection(Scene& scene, const Rigidbody& rb) {
    auto* ep = find_entry(rb);
    if (!ep || !ep->id || ep->detect_collisions == rb.detect_collisions) return;
    scene.set_detect_collisions(ep->id, rb.detect_collisions);
    ep->detect_collisions = rb.detect_collisions;
    ep->update_query_layer_mask();
}

bool Rigidbodies::enable_trigger_listen(Scene& scene, const Rigidbody& rb, uint32_t collider_only,
                                        bool* already_stepped) {
    auto* ep = find_entry(rb);
    if (!ep || !ep->id) return false;
    bool turned_on = false;
    for (auto& s : ep->shapes) {
        if (collider_only && s.collider != collider_only) continue;
        if (!s.trigger_listen) {
            s.trigger_listen = true;
            turned_on = true;
            if (collider_only) scene.set_trigger_listen_shape(ep->id, collider_only, true);
        }
    }
    if (turned_on && !collider_only) scene.set_trigger_listen(ep->id, true);
    if (turned_on && already_stepped) *already_stepped = (ep->created_step < fixed_step_count_);
    return turned_on;
}

uint32_t Rigidbodies::query_layer_mask(const Rigidbody& rb) const {
    const auto* ep = find_entry(rb);
    return ep ? ep->query_layer_mask : 0;
}

bool Rigidbodies::has_child_colliders(const Rigidbody& rb) const {
    const auto* ep = find_entry(rb);
    return !ep || !ep->id || ep->has_child_colliders;
}

bool Rigidbodies::is_pose_dirty(const Rigidbody& rb) const {
    const auto* ep = find_entry(rb);
    return ep && ep->id && ep->pose_dirty;
}

bool Rigidbodies::is_pose_current(const Rigidbody& rb) const {
    const auto* ep = find_entry(rb);
    if (!ep || !ep->id || ep->pose_dirty) return false;
    const auto* t = rb.transform();
    if (!t) return false;
    return ep->transform_ver == chain_transform_version(t);
}

bool is_uniform_scale(Vector3 s) {
    const float tol = 1e-5f * std::max({1.f, std::abs(s.x), std::abs(s.y), std::abs(s.z)});
    return std::abs(s.x - s.y) <= tol && std::abs(s.y - s.z) <= tol;
}

void world_basis(const Transform* t, Quaternion world_rot, Vector3& bx, Vector3& by, Vector3& bz) {
    const Quaternion inv = unity_math::inverse(world_rot);
    bx = rotate(inv, t->transform_vector({1, 0, 0}));
    by = rotate(inv, t->transform_vector({0, 1, 0}));
    bz = rotate(inv, t->transform_vector({0, 0, 1}));
}

bool Rigidbodies::sync_pose(Scene& scene, Rigidbody* rb, bool force_shear_risk,
                            const Pose* known_uniform_anc_pose, uint64_t known_tver, const Vector3* known_anc_scale,
                            const KnownAffine* known_affine, bool defer_unqueryable) {
    auto* ep = find_entry(*rb);
    if (!ep || !ep->id) return false;
    auto* t = rb->transform();
    if (!t) return false;
    auto& entry = *ep;
    // Layout edits (sizeDelta/pivot/anchors) on a RectTransform root can shift anchored child
    // RectTransform colliders without changing the root's own position, rotation, or scale.
    if (t->class_id == ClassID::RectTransform && entry.has_child_colliders) return false;
    // A body with no queryable shapes cannot affect scene queries; defer its pose update
    // until the next simulation step or Rigidbody::pose() read.
    if (defer_unqueryable && (entry.shapes.empty() || !entry.detect_collisions)) {
        entry.pose_dirty = true;
        queue_step_entry(entry);
        entry.transform_ver = ~uint64_t(0);
        return true;
    }
    Pose visible;
    uint64_t tver = 0;
    bool shear_risk = force_shear_risk;
    if (known_uniform_anc_pose && known_anc_scale && !force_shear_risk) {
        if (!entry.pose_dirty && !entry.displayed && entry.transform_ver == known_tver) return true;
        if (entry.anc_non_uniform || !near(t->local_scale, entry.own_local_scale) ||
            !near(*known_anc_scale, entry.anc_scale_prod))
            return false;
        visible = *known_uniform_anc_pose;
        tver = known_tver;
    } else if (known_affine) {
        tver = known_affine->tver;
        if (!entry.pose_dirty && !entry.displayed && entry.transform_ver == tver) return true;
        visible = known_affine->pose;
        if (entry.shear_sensitive) {
            const Quaternion inv = unity_math::inverse(visible.rotation);
            const Vector3 bx = rotate(inv, known_affine->wx);
            const Vector3 by = rotate(inv, known_affine->wy);
            const Vector3 bz = rotate(inv, known_affine->wz);
            if (!near(bx, entry.basis_x) || !near(by, entry.basis_y) || !near(bz, entry.basis_z)) return false;
        } else {
            // Diagonal of R^T * W = {dot(col0(R), wx), dot(col1(R), wy), dot(col2(R), wz)}.
            const Quaternion& q = visible.rotation;
            const float x2 = q.x * 2.f, y2 = q.y * 2.f, z2 = q.z * 2.f;
            const float xx = q.x * x2, yy = q.y * y2, zz = q.z * z2;
            const float xy = q.x * y2, xz = q.x * z2, yz = q.y * z2;
            const float wx_ = q.w * x2, wy_ = q.w * y2, wz_ = q.w * z2;
            const Vector3& ax = known_affine->wx;
            const Vector3& ay = known_affine->wy;
            const Vector3& az = known_affine->wz;
            const Vector3 ls{
                (1.f - (yy + zz)) * ax.x + (xy + wz_) * ax.y + (xz - wy_) * ax.z,
                (xy - wz_) * ay.x + (1.f - (xx + zz)) * ay.y + (yz + wx_) * ay.z,
                (xz + wy_) * az.x + (yz - wx_) * az.y + (1.f - (xx + yy)) * az.z,
            };
            if (!near(ls, entry.lossy_scale)) return false;
        }
    } else if (!t->parent && t->class_id == ClassID::Transform && !force_shear_risk) {
        tver = t->transform_version;
        if (!entry.pose_dirty && !entry.displayed && entry.transform_ver == tver) return true;
        if (entry.anc_non_uniform || !near(t->local_scale, entry.own_local_scale) ||
            !near({1.f, 1.f, 1.f}, entry.anc_scale_prod))
            return false;
        visible = {t->local_position, t->local_rotation};
    } else {
        // Fused single bottom-up walk: compute pose (and basis if shear_risk) in one pass,
        // avoiding separate Transform::lossy_scale() / world_basis() multi-walks.
        tver = chain_transform_version(t);
        if (!shear_risk && !entry.pose_dirty && !entry.displayed && entry.transform_ver == tver) return true;
        Vector3 pos = (t->class_id == ClassID::Transform) ? t->local_position : t->effective_local_position();
        Quaternion rot = t->local_rotation;
        Vector3 prod{1, 1, 1};
        bool seen_dirty_below = t->physics3d_dirty();
        for (const Transform* p = t->parent; p; p = p->parent) {
            const Vector3& s = p->local_scale;
            const Quaternion& pq = p->local_rotation;
            const bool unit_scale = (s.x == 1.f && s.y == 1.f && s.z == 1.f);
            const bool ident_rot = (pq.x == 0.f && pq.y == 0.f && pq.z == 0.f && pq.w == 1.f);
            if (!ident_rot) {
                pos = unit_scale ? rotate(pq, pos) : rotate(pq, {pos.x * s.x, pos.y * s.y, pos.z * s.z});
                rot = {pq.w * rot.x + pq.x * rot.w + pq.y * rot.z - pq.z * rot.y,
                       pq.w * rot.y - pq.x * rot.z + pq.y * rot.w + pq.z * rot.x,
                       pq.w * rot.z + pq.x * rot.y - pq.y * rot.x + pq.z * rot.w,
                       pq.w * rot.w - pq.x * rot.x - pq.y * rot.y - pq.z * rot.z};
            } else if (!unit_scale) {
                pos = {pos.x * s.x, pos.y * s.y, pos.z * s.z};
            }
            const Vector3 lp = (p->class_id == ClassID::Transform) ? p->local_position : p->effective_local_position();
            pos.x += lp.x;
            pos.y += lp.y;
            pos.z += lp.z;
            if (!unit_scale) {
                prod.x *= s.x;
                prod.y *= s.y;
                prod.z *= s.z;
                if (seen_dirty_below && (s.x != s.y || s.y != s.z) && !is_uniform_scale(s)) shear_risk = true;
            }
            seen_dirty_below |= p->physics3d_dirty();
        }
        visible = {pos, rot};
        if (shear_risk) {
            Vector3 wpos, wx, wy, wz;
            Quaternion wrot;
            t->world_pose_and_basis(wpos, wrot, wx, wy, wz);
            const Quaternion inv = unity_math::inverse(visible.rotation);
            const Vector3 bx = rotate(inv, wx);
            const Vector3 by = rotate(inv, wy);
            const Vector3 bz = rotate(inv, wz);
            if (entry.shear_sensitive) {
                if (!near(bx, entry.basis_x) || !near(by, entry.basis_y) || !near(bz, entry.basis_z)) return false;
            } else if (!near({bx.x, by.y, bz.z}, entry.lossy_scale)) {
                return false;
            }
        } else if (entry.anc_non_uniform || !near(t->local_scale, entry.own_local_scale) ||
                   !near(prod, entry.anc_scale_prod)) {
            return false;
        }
    }
    const bool edited = entry.pose_dirty || !same(visible, entry.transform);
    const bool was_teleport = entry.teleport_dirty;
    entry.pose_dirty = false;
    entry.teleport_dirty = false;
    const auto current = entry.simulation_pose(visible);
    const bool skip_kinematic = edited && !was_teleport && !entry.displayed && rb->dynamics.kinematic &&
                                kinematic_pose_near(current, entry.fixed);
    if (edited && !skip_kinematic) {
        const bool autowake = !rb->dynamics.kinematic;
        if (entry.handle) {
            scene.set_pose_fast(entry.handle, current, autowake);
            if (autowake) rb->sleeping = scene.sleeping_fast(entry.handle);
        } else {
            scene.set_pose(entry.id, current);
            if (autowake) rb->sleeping = scene.sleeping(entry.id);
        }
        if (autowake && !rb->sleeping) mark_wb_entry(entry);
        entry.fixed = current;
    } else if (!edited) {
        entry.fixed = current;
    }
    entry.transform = visible;
    entry.transform_ver = (shear_risk && !known_affine) ? ~uint64_t(0) : tver;
    if ((edited && !skip_kinematic) || rb->interpolation != 1) entry.previous.reset();
    return true;
}

bool Rigidbodies::sync_one(Scene& scene, Rigidbody* rb, bool simulate, bool mark_seen,
                           bool* convex_dropped) {
    if (convex_dropped) *convex_dropped = false;
    auto* go = rb->game_object;
    if (rb->destroying || rb->persistent_asset || !player::active_in_hierarchy_for_scripts(go) || go->destroying) {
        rb->forces = {};
        return false;
    }
    auto* t = rb->transform();
    if (!t) return false;
    if (!t->physics3d_watched) t->watch_physics3d();
    auto& entry = get_or_create_entry(*rb);
    if (mark_seen) entry.seen = true;
    queue_step_entry(entry);
    const BodyId prev_id = entry.id;
    const Vector3 prev_scale = entry.lossy_scale;
    const auto& d = rb->dynamics;
    const uint8_t listen_mask = [&]() -> uint8_t {
        const uint8_t m = player::physics3d_message_mask(go);
        uint8_t bits = kContactListenNone;
        if (m & (player::kPhysicsCollisionEnter3D | player::kPhysicsCollisionExit3D)) bits |= kContactListenEnterExit;
        if (m & player::kPhysicsCollisionStay3D) bits |= kContactListenStay;
        return bits;
    }();
    for (auto& p : entry.pending) p.contact_listen = listen_mask;
    const uint64_t tver = chain_transform_version(t);
    const bool t_unchanged = entry.id && tver == entry.transform_ver;
    Pose visible;
    Vector3 prod{1, 1, 1};
    bool any_anc_non_uniform = false;
    if (t_unchanged) {
        visible = entry.transform;
    } else {
        Vector3 pos = (t->class_id == ClassID::Transform) ? t->local_position : t->effective_local_position();
        Quaternion rot = t->local_rotation;
        for (const Transform* p = t->parent; p; p = p->parent) {
            const Vector3& s = p->local_scale;
            if ((s.x != s.y || s.y != s.z) && !is_uniform_scale(s)) any_anc_non_uniform = true;
            pos = rotate(p->local_rotation, {pos.x * s.x, pos.y * s.y, pos.z * s.z});
            const Vector3 lp = (p->class_id == ClassID::Transform) ? p->local_position : p->effective_local_position();
            pos.x += lp.x;
            pos.y += lp.y;
            pos.z += lp.z;
            const Quaternion& pq = p->local_rotation;
            rot = {pq.w * rot.x + pq.x * rot.w + pq.y * rot.z - pq.z * rot.y,
                   pq.w * rot.y - pq.x * rot.z + pq.y * rot.w + pq.z * rot.x,
                   pq.w * rot.z + pq.x * rot.y - pq.y * rot.x + pq.z * rot.w,
                   pq.w * rot.w - pq.x * rot.x - pq.y * rot.y - pq.z * rot.z};
            prod.x *= s.x;
            prod.y *= s.y;
            prod.z *= s.z;
        }
        visible = {pos, rot};
    }
    const bool edited = entry.pose_dirty || (!t_unchanged && !same(visible, entry.transform));
    const bool was_teleport = entry.teleport_dirty;
    entry.pose_dirty = false;
    entry.teleport_dirty = false;
    const auto current = entry.simulation_pose(visible);
    bool shape_slot_changed = entry.shapes.size() != entry.pending.size();
    bool shape_geom_changed = false;
    bool local_pose_changed = false;
    bool filter_changed = false;
    bool basis_unchanged = true;
    bool have_basis = false;
    Vector3 bx{}, by{}, bz{};
    if (entry.id && !t_unchanged && entry.shear_sensitive &&
        (any_anc_non_uniform || entry.anc_non_uniform ||
         !is_uniform_scale(prod) || !is_uniform_scale(entry.anc_scale_prod))) {
        world_basis(t, visible.rotation, bx, by, bz);
        have_basis = true;
        basis_unchanged = near(bx, entry.basis_x) && near(by, entry.basis_y) && near(bz, entry.basis_z);
    }
    for (size_t i = 0; !shape_slot_changed && i < entry.shapes.size(); ++i) {
        const auto& a = entry.shapes[i];
        const auto& b = entry.pending[i];
        shape_slot_changed = !same_shape_slot(a, b);
        shape_geom_changed |= !same_shape(a.shape, b.shape);
        local_pose_changed |= !basis_unchanged || !same_relative_pose(entry.relative_poses[i], entry.pending_relative[i]);
        filter_changed |= a.layer != b.layer || a.collision_mask != b.collision_mask ||
                          a.trigger_listen != b.trigger_listen;
    }
    auto switched = entry.dynamics;
    switched.kinematic = d.kinematic;
    switched.collision_mode = d.collision_mode;
    switched.iterations = d.iterations;
    switched.velocity_iterations = d.velocity_iterations;
    switched.sleep_threshold = d.sleep_threshold;
    const bool body_changed = !entry.id || properties(d) != properties(entry.dynamics);
    const bool can_keep_actor = entry.id && !shape_slot_changed &&
                                (!body_changed || (properties(switched) == properties(d) && scene.has_joint(entry.id)));
    bool solid_pose_updated_in_place = false;
    if (can_keep_actor && filter_changed &&
        scene.set_layers(entry.id, entry.pending, entry.detect_collisions)) {
        for (size_t i = 0; i < entry.shapes.size(); ++i) {
            entry.shapes[i].layer = entry.pending[i].layer;
            entry.shapes[i].collision_mask = entry.pending[i].collision_mask;
            entry.shapes[i].trigger_listen = entry.pending[i].trigger_listen;
        }
        entry.update_query_layer_mask();
        filter_changed = false;
    }
    const bool will_skip_kinematic_pose =
        !body_changed && edited && !was_teleport && !entry.displayed && d.kinematic &&
        kinematic_pose_near(current, entry.fixed);
    if (can_keep_actor && (local_pose_changed || shape_geom_changed) && !filter_changed) {
        // Preserve the previous local pose for attachments whose canonical relative pose is
        // unchanged so world-space float32 round-trip noise never marks unchanged solid shapes dirty.
        uint64_t dirty_shape_mask = (entry.shapes.size() <= 64) ? 0ull : ~uint64_t(0);
        for (size_t i = 0; i < entry.shapes.size(); ++i) {
            if (basis_unchanged && same_relative_pose(entry.relative_poses[i], entry.pending_relative[i])) {
                entry.pending[i].local = entry.shapes[i].local;
                entry.pending_relative[i] = entry.relative_poses[i];
            }
            if (entry.shapes.size() <= 64) {
                const bool pose_diff = !same(entry.shapes[i].local, entry.pending[i].local);
                const bool geom_diff =
                    shape_geom_changed && !same_shape(entry.shapes[i].shape, entry.pending[i].shape);
                if (pose_diff || geom_diff) dirty_shape_mask |= (uint64_t(1) << i);
            }
        }
        if (entry.shapes.size() <= 64 && dirty_shape_mask == 0) {
            entry.relative_poses.swap(entry.pending_relative);
            local_pose_changed = false;
            shape_geom_changed = false;
        } else {
            Pose next_actor_pose = (edited && !will_skip_kinematic_pose) ? current : entry.fixed;
            if (!d.kinematic && (rb->move_position || rb->move_rotation)) {
                const Pose target{rb->move_position.value_or(current.position),
                                  rb->move_rotation.value_or(current.rotation)};
                if (std::isfinite(target.position.x) && std::isfinite(target.position.y) &&
                    std::isfinite(target.position.z) && std::isfinite(target.rotation.x) &&
                    std::isfinite(target.rotation.y) && std::isfinite(target.rotation.z) &&
                    std::isfinite(target.rotation.w) &&
                    (target.rotation.x * target.rotation.x + target.rotation.y * target.rotation.y +
                     target.rotation.z * target.rotation.z + target.rotation.w * target.rotation.w) > 0.f) {
                    next_actor_pose = target;
                }
            }
            if (scene.set_shape_local_poses(entry.id, entry.pending, d, &solid_pose_updated_in_place,
                                            nullptr, &next_actor_pose, shape_geom_changed, entry.handle,
                                            dirty_shape_mask)) {
                for (size_t i = 0; i < entry.shapes.size(); ++i) {
                    // Only overwrite published local pose / geometry when that field actually
                    // crossed its update threshold and was sent to PhysX; preserving unapplied
                    // < 1e-5 geometry deltas prevents cumulative resize drift for any shape count.
                    if (!same(entry.shapes[i].local, entry.pending[i].local)) {
                        entry.shapes[i].local = entry.pending[i].local;
                    }
                    if (shape_geom_changed && !same_shape(entry.shapes[i].shape, entry.pending[i].shape)) {
                        entry.shapes[i].shape = entry.pending[i].shape;
                    }
                }
                entry.relative_poses.swap(entry.pending_relative);
                local_pose_changed = false;
                shape_geom_changed = false;
            }
        }
    }
    const bool shapes_changed = shape_slot_changed || shape_geom_changed || local_pose_changed || filter_changed;
    const bool rebuild = body_changed || shapes_changed;
    bool skipped_kinematic_pose = false;
    if (rebuild) {
        // Recreating just one actor reorders its constraints relative to the
        // rest of a joint chain, changing the result of a finite solver pass.
        // Unjointed bodies keep the rebuild path to preserve contact ordering.
        if (entry.id && !shapes_changed && properties(switched) == properties(d) &&
            scene.has_joint(entry.id) && scene.set_motion(entry.id, d)) {
            if (edited) scene.set_pose(entry.id, current);
            entry.velocity = scene.velocity(entry.id).value_or(Velocity{});
        } else {
            if (entry.id) scene.remove(entry.id);
            entry.shapes.swap(entry.pending);
            if (convex_dropped) {
                for (const auto& old_s : entry.pending) {
                    if (const auto* old_c = std::get_if<Convex>(&old_s.shape); old_c && old_c->hull) {
                        bool kept = false;
                        for (const auto& new_s : entry.shapes) {
                            if (const auto* new_c = std::get_if<Convex>(&new_s.shape);
                                new_c && new_c->hull == old_c->hull) {
                                kept = true;
                                break;
                            }
                        }
                        if (!kept) {
                            *convex_dropped = true;
                            break;
                        }
                    }
                }
            }
            entry.relative_poses.swap(entry.pending_relative);
            entry.id = scene.add_moving(current, d, entry.shapes);
            entry.handle = entry.id ? scene.dynamic_handle(entry.id) : DynamicHandle{};
            if (!prev_id && entry.id) entry.created_step = fixed_step_count_;
            // Inertia comes from every solid shape even when contact detection is disabled.
            entry.detect_collisions = true;
            entry.contact_listen = listen_mask;
            entry.velocity = {};
            entry.update_query_layer_mask();
            if (step_slots_valid_) {
                if (slot_class_gen_ != class_generation(ClassID::Rigidbody) || !bind_step_slot(*rb, entry))
                    invalidate_step_slots();
                else queue_step_entry(entry);
            }
        }
        entry.dynamics = d;
    } else if (edited) {
        skipped_kinematic_pose = will_skip_kinematic_pose;
        if (!skipped_kinematic_pose) {
            if (entry.handle) scene.set_pose_fast(entry.handle, current, !d.kinematic);
            else scene.set_pose(entry.id, current);
        }
    }
    // A settings change can keep the actor. New actors already have this mask.
    if (entry.id && entry.contact_listen != listen_mask) {
        scene.set_contact_listen(entry.id, listen_mask);
        entry.contact_listen = listen_mask;
    }
    if (entry.detect_collisions != rb->detect_collisions) sync_detection(scene, *rb);
    const bool became_shear_sensitive = entry.pending_shear_sensitive && !entry.shear_sensitive;
    entry.shear_sensitive = entry.pending_shear_sensitive;
    entry.pending_shear_sensitive = false;
    entry.has_child_colliders = entry.pending_has_child_colliders;
    entry.pending_has_child_colliders = false;
    entry.pending.clear();
    entry.pending_relative.clear();
    entry.transform = visible;
    if (!skipped_kinematic_pose) entry.fixed = current;
    if (!t_unchanged) {
        entry.lossy_scale = entry.sample_scale(*t, tver);
        entry.own_local_scale = t->local_scale;
        entry.anc_scale_prod = prod;
        entry.anc_non_uniform = any_anc_non_uniform;
        if (entry.shear_sensitive) {
            if (have_basis) {
                entry.basis_x = bx;
                entry.basis_y = by;
                entry.basis_z = bz;
            } else {
                world_basis(t, visible.rotation, entry.basis_x, entry.basis_y, entry.basis_z);
            }
        }
        entry.transform_ver = tver;
    } else if (became_shear_sensitive) {
        world_basis(t, visible.rotation, entry.basis_x, entry.basis_y, entry.basis_z);
    }
    // Filter-only and in-place child shape-pose edits publish updates without
    // changing either endpoint of the body's displayed interpolation interval.
    if (edited || body_changed || shapes_changed || rb->interpolation != 1) entry.previous.reset();
    if (simulate && rb->interpolation == 1 && (!d.kinematic || rb->move_position || rb->move_rotation)) {
        entry.previous = current;
        any_interpolated_ = true;
    }
    if (!entry.id) return entry.id != prev_id || !near(entry.lossy_scale, prev_scale);
    if (!d.kinematic) {
        if (!same(entry.velocity.linear, rb->velocity.linear)) scene.set_velocity(entry.id, rb->velocity.linear);
        if (!same(entry.velocity.angular, rb->velocity.angular))
            scene.set_angular_velocity(entry.id, rb->velocity.angular);
        entry.velocity = rb->velocity;
    }
    if (rb->move_position || rb->move_rotation) {
        Pose target{rb->move_position.value_or(current.position), rb->move_rotation.value_or(current.rotation)};
        // Keep a pending target cancelable until the simulation consumes it.
        if (!d.kinematic) {
            scene.set_pose(entry.id, target);
        } else if (simulate && !scene.move_kinematic(entry.id, target)) {
            // Rejected invalid kinematic targets (e.g. zero/NaN quaternion) must still be consumed
            // on this fixed step so they cannot block a subsequent valid MovePosition/MoveRotation.
            rb->move_position.reset();
            rb->move_rotation.reset();
        }
    }
    if (!d.kinematic) {
        // A removed shape can leave a resting body unsupported.
        if (rb->sleep_changed || (rebuild && !shapes_changed && rb->sleeping))
            scene.set_sleeping(entry.id, rb->sleeping);
        else if (solid_pose_updated_in_place)
            rb->sleeping = scene.sleeping(entry.id);
        rb->sleep_changed = false;
        if (!simulate) rb->sleeping = scene.sleeping(entry.id);
        if (simulate && rb->forces.pending) {
            scene.apply(entry.id, rb->forces);
            rb->forces = {};
        }
    }
    if ((!d.kinematic && !rb->sleeping) || rb->move_position || rb->move_rotation ||
        entry.previous.has_value() || entry.displayed ||
        (d.kinematic && (!same(rb->velocity.linear, {}) || !same(rb->velocity.angular, {})))) {
        mark_wb_entry(entry);
    }
    return entry.id != prev_id || !near(entry.lossy_scale, prev_scale);
}

void Rigidbodies::sync(Scene& scene, bool simulate, RemovalBatch& removals) {
    if (simulate) any_interpolated_ = false;
    for (auto* rb : active_bodies()) sync_one(scene, rb, simulate, true);
    synced_class_gen_ = active_class_gen_;
    const size_t before = actors_.size();
    removals.collect(actors_);
    if (actors_.size() != before) {
        bump_entry_epoch();
        invalidate_step_slots();
    }
}

bool Rigidbodies::remove_one(uint32_t creation, RemovalBatch& removals, bool* convex_dropped) {
    auto pos = actors_.find(creation);
    if (convex_dropped) *convex_dropped = false;
    if (pos == actors_.end()) return false;
    if (convex_dropped) {
        for (const auto& s : pos->second.shapes) {
            if (std::holds_alternative<Convex>(s.shape)) {
                *convex_dropped = true;
                break;
            }
        }
    }
    release_step_slot(pos->second);
    if (!removals.collect_one(actors_, creation)) return false;
    bump_entry_epoch();
    return true;
}

void Rigidbodies::refresh_generation() {
    synced_class_gen_ = class_generation(ClassID::Rigidbody);
    // The incremental structural pass has processed every affected subtree.
    // A registry edit can reorder slots, so only acknowledge activity here.
    slot_activity_ = rigidbody_activity_epoch();
}

inline bool same_dynamics(const Dynamics& a, const Dynamics& b) {
    return a.kinematic == b.kinematic && a.constraints == b.constraints && a.collision_mode == b.collision_mode &&
           a.use_gravity == b.use_gravity && a.mass == b.mass && a.drag == b.drag &&
           a.angular_drag == b.angular_drag && a.sleep_threshold == b.sleep_threshold &&
           a.iterations == b.iterations && a.velocity_iterations == b.velocity_iterations &&
           a.max_angular_velocity == b.max_angular_velocity &&
           a.max_depenetration_velocity == b.max_depenetration_velocity;
}

bool Rigidbodies::sync_step(Scene& scene, uint64_t& visits) {
    any_interpolated_ = false;
    ensure_step_slots();
    if (!step_slots_valid_ || occupied_slots_ != actors_.size()) {
        invalidate_step_slots();
        return false;
    }
    // Visit only pending inputs and native bodies with unobservable field writes.
    // Preserve actor order for simultaneous edits.
    order_step_work();
    visits += step_work_.size();
    size_t keep = 0;
    for (uint32_t i : step_work_) {
        Rigidbody* rb = step_slots_[i].rb;
        Entry* ep = step_slots_[i].entry;
        if (!ep || !ep->id) {
            invalidate_step_slots();
            return false;
        }
        auto& entry = *ep;
        const auto& d = rb->dynamics;
        if (!same_dynamics(d, entry.dynamics) || entry.detect_collisions != rb->detect_collisions) {
            invalidate_step_slots();
            return false;
        }
        entry.step_queued = !rb->notified_writes_;
        if (entry.step_queued) step_work_[keep++] = i;
        // Fast path for steady-state kinematic and sleeping bodies whose pose, velocity,
        // forces, sleep state, and kinematic targets have not changed since the last step.
        // Stationary kinematic bodies (even with interpolation == 1) cannot be moved by step(),
        // and dynamic bodies that actually move during step() capture entry.previous from
        // entry.fixed inside write_back().
        if (!entry.pose_dirty && !rb->move_position && !rb->move_rotation &&
            !rb->sleep_changed && !rb->forces.pending) {
            if (d.kinematic) {
                if (entry.previous.has_value()) entry.previous.reset();
                continue;
            }
            if (same(entry.velocity.linear, rb->velocity.linear) &&
                same(entry.velocity.angular, rb->velocity.angular)) {
                if (rb->interpolation == 1) {
                    any_interpolated_ = true;
                } else if (entry.previous.has_value()) {
                    entry.previous.reset();
                }
                if (!rb->sleeping) mark_wb_slot(uint32_t(i));
                continue;
            }
        }
        if (entry.pose_dirty) {
            auto* t = rb->transform();
            if (!t) {
                invalidate_step_slots();
                return false;
            }
            const uint64_t tver = chain_transform_version(t);
            const Pose visible{t->position(), t->rotation()};
            const auto current = entry.simulation_pose(visible);
            const bool skip_kinematic = d.kinematic && !entry.teleport_dirty && !entry.displayed &&
                                        kinematic_pose_near(current, entry.fixed);
            if (!skip_kinematic) {
                if (entry.handle) scene.set_pose_fast(entry.handle, current, !d.kinematic);
                else scene.set_pose(entry.id, current);
                entry.fixed = current;
            }
            entry.pose_dirty = false;
            entry.teleport_dirty = false;
            entry.transform = visible;
            entry.transform_ver = tver;
            entry.previous.reset();
        }
        if (rb->interpolation == 1 && (!d.kinematic || rb->move_position || rb->move_rotation)) {
            any_interpolated_ = true;
        } else if (entry.previous.has_value()) {
            entry.previous.reset();
        }
        if (!d.kinematic) {
            if (!same(entry.velocity.linear, rb->velocity.linear)) scene.set_velocity(entry.id, rb->velocity.linear);
            if (!same(entry.velocity.angular, rb->velocity.angular))
                scene.set_angular_velocity(entry.id, rb->velocity.angular);
            entry.velocity = rb->velocity;
            if (rb->move_position || rb->move_rotation) {
                const Pose target{rb->move_position.value_or(entry.fixed.position),
                                  rb->move_rotation.value_or(entry.fixed.rotation)};
                if (entry.handle) scene.set_pose_fast(entry.handle, target, true);
                else scene.set_pose(entry.id, target);
            }
            if (rb->sleep_changed) {
                scene.set_sleeping(entry.id, rb->sleeping);
                rb->sleep_changed = false;
            }
            if (rb->forces.pending) {
                scene.apply(entry.id, rb->forces);
                rb->forces = {};
            }
            mark_wb_slot(uint32_t(i));
        } else if (rb->move_position || rb->move_rotation) {
            const Pose target{rb->move_position.value_or(entry.fixed.position),
                              rb->move_rotation.value_or(entry.fixed.rotation)};
            if (!scene.move_kinematic(entry.id, target)) {
                rb->move_position.reset();
                rb->move_rotation.reset();
            } else {
                mark_wb_slot(uint32_t(i));
            }
        }
    }
    step_work_.resize(keep);
    return true;
}

void Rigidbodies::order_step_work() {
    if (!step_work_unsorted_) return;
    std::sort(step_work_.begin(), step_work_.end());
    step_work_unsorted_ = false;
}

void Rigidbodies::flush_dynamic_moves(Scene& scene) {
    ensure_step_slots();
    order_step_work();
    for (uint32_t idx : step_work_) {
        auto* rb = step_slots_[idx].rb;
        if (rb->dynamics.kinematic || (!rb->move_position && !rb->move_rotation)) continue;
        auto* ep = step_slots_[idx].entry;
        if (!ep || !ep->id) continue;
        const Pose target{rb->move_position.value_or(ep->fixed.position),
                          rb->move_rotation.value_or(ep->fixed.rotation)};
        if (ep->handle) scene.set_pose_fast(ep->handle, target, true);
        else scene.set_pose(ep->id, target);
    }
}

bool Rigidbodies::needs_write_back_without_step() const {
    return has_history_ || presenting_ || any_interpolated_;
}

void Rigidbodies::write_back(const Scene& scene, bool stepped) {
    has_history_ = false;
    interp_bodies_.clear();
    ensure_step_slots();
    if (stepped) {
        for (BodyId id : scene.step_active_bodies()) {
            if (id < body_id_to_slot_.size()) {
                const uint32_t idx = body_id_to_slot_[id];
                if (idx != ~0u) mark_wb_slot(idx);
            }
        }
    }
    if (wb_slots_.empty()) return;
    const uint64_t cur_flush = graveyard_flush_epoch();
    auto note_history = [&](Rigidbody* rb, const Entry& e) {
        if (e.previous.has_value()) {
            has_history_ = true;
            interp_bodies_.push_back({rb, rb->instance_id, rb->creation, cur_flush});
        }
    };
    // Nested bodies are independent actors. Resolve parent world poses before converting a
    // child's result back to local space, regardless of serialized component order.
    wb_order_.clear();
    wb_order_.reserve(wb_slots_.size());
    for (uint32_t idx : wb_slots_) {
        const StepSlot& slot = step_slots_[idx];
        Rigidbody* rb = slot.rb;
        Entry* ep = slot.entry;
        if (!ep || !ep->id) continue;
        // A kinematic body without a MovePosition/MoveRotation target (and not displayed)
        // cannot be moved by PhysX::simulate; only its velocity can drop back to zero on the
        // step after a MovePosition/MoveRotation.
        if (rb->dynamics.kinematic && !rb->move_position && !rb->move_rotation && !ep->displayed) {
            if (!same(rb->velocity.linear, {}) || !same(rb->velocity.angular, {})) {
                if (ep->handle) ep->velocity = rb->velocity = scene.velocity_fast(ep->handle);
                else if (auto v = scene.velocity(ep->id)) ep->velocity = rb->velocity = *v;
            }
            if (ep->previous.has_value()) ep->previous.reset();
            continue;
        }
        // A dynamic body that entered the step sleeping and stayed sleeping did not move.
        if (!rb->dynamics.kinematic && !ep->displayed && rb->sleeping && ep->handle &&
            scene.sleeping_fast(ep->handle)) {
            if (ep->previous.has_value()) ep->previous.reset();
            rb->move_position.reset();
            rb->move_rotation.reset();
            continue;
        }
        // Activity-only updates can leave the interpolation hierarchy cache
        // stale. Resolve depth for just the actors that actually moved.
        wb_order_.push_back({active_epoch_ == slot_activity_ ? rb->active_depth_ : hierarchy_depth(rb->transform()),
                             rb, ep});
    }
    if (!wb_order_.empty()) {
        if ((active_epoch_ != slot_activity_ || has_nested_) && wb_order_.size() > 1) {
            auto shallower = [](const WriteBackItem& a, const WriteBackItem& b) { return a.depth < b.depth; };
            if (!std::is_sorted(wb_order_.begin(), wb_order_.end(), shallower))
                std::sort(wb_order_.begin(), wb_order_.end(), shallower);
        }
        Physics3DDirtySuppressGuard guard;
        for (const auto& item : wb_order_) {
            Rigidbody* rb = item.rb;
            Entry& entry = *item.entry;
            Pose pose;
            bool now_sleeping;
            if (entry.handle) {
                pose = scene.pose_fast(entry.handle);
                now_sleeping = scene.sleeping_fast(entry.handle);
            } else {
                auto p = scene.pose(entry.id);
                if (!p) continue;
                pose = *p;
                now_sleeping = scene.sleeping(entry.id);
            }
            auto* t = rb->transform();
            const Pose pre_step = entry.fixed;
            const bool moved = !same(pre_step.position, pose.position);
            const bool turned = !same(pre_step.rotation, pose.rotation);
            // If both channels change we must write both anyway. Otherwise
            // even a stationary child needs conversion after a parent write.
            const bool write_both = (moved && turned) || entry.displayed ||
                                    chain_transform_version(t) != entry.transform_ver;
            if (!write_both && !moved && !turned) {
                // Unchanged resting/kinematic body: avoid dirtying Transform/render caches.
                if (!now_sleeping || !rb->sleeping) {
                    if (entry.handle) entry.velocity = rb->velocity = scene.velocity_fast(entry.handle);
                    else if (auto v = scene.velocity(entry.id)) entry.velocity = rb->velocity = *v;
                }
                rb->sleeping = now_sleeping;
                if (entry.previous.has_value()) entry.previous.reset();
                rb->move_position.reset();
                rb->move_rotation.reset();
                continue;
            }
            if (!t->parent && t->class_id == ClassID::Transform) {
                if ((write_both || moved) && !same(t->local_position, pose.position)) t->set_local_position(pose.position);
                if ((write_both || turned) && !same(t->local_rotation, pose.rotation)) t->set_local_rotation(pose.rotation);
                entry.transform = {t->local_position, t->local_rotation};
                entry.transform_ver = t->transform_version;
            } else {
                const uint64_t before = t->transform_version;
                if (write_both || moved) t->set_position(pose.position);
                if (write_both || turned) t->set_rotation(pose.rotation);
                entry.transform = transform_pose(*t);
                // A local write is newer than every ancestor. A setter can
                // also be an exact no-op, e.g. after moving with the parent.
                entry.transform_ver = before != t->transform_version ? t->transform_version : chain_transform_version(t);
            }
            entry.fixed = pose;
            entry.displayed = false;
            if (rb->interpolation == 1 && (moved || turned)) {
                entry.previous = pre_step;
                queue_step_entry(entry);
                note_history(rb, entry);
            } else if (entry.previous.has_value()) {
                entry.previous.reset();
            }
            if (entry.handle) entry.velocity = rb->velocity = scene.velocity_fast(entry.handle);
            else if (auto v = scene.velocity(entry.id)) entry.velocity = rb->velocity = *v;
            rb->sleeping = now_sleeping;
            rb->move_position.reset();
            rb->move_rotation.reset();
        }
    }
    // Retain only bodies that can still change or require post-step cleanup on the next fixed step;
    // stationary kinematic and sleeping dynamic bodies are skipped in O(1) until woken/moved.
    size_t keep = 0;
    for (size_t i = 0; i < wb_slots_.size(); ++i) {
        const uint32_t idx = wb_slots_[i];
        const StepSlot& slot = step_slots_[idx];
        Rigidbody* rb = slot.rb;
        Entry* ep = slot.entry;
        const bool stay = ep && ep->id &&
                          ((!rb->dynamics.kinematic && !rb->sleeping) ||
                           ep->displayed || ep->previous.has_value() ||
                           (rb->dynamics.kinematic &&
                            (!same(rb->velocity.linear, {}) || !same(rb->velocity.angular, {}))));
        if (stay) {
            wb_slots_[keep++] = idx;
        } else if (ep) {
            ep->wb_queued = false;
        }
    }
    wb_slots_.resize(keep);
}

void Rigidbodies::interpolate(float fraction) {
    if (!has_history_ || interp_bodies_.empty()) return;
    apply_poses(false, std::clamp(fraction, 0.f, 1.f));
    presenting_ = !displayed_bodies_.empty();
}

void Rigidbodies::reset_interpolation() {
    if (!presenting_) return;
    apply_poses(true, 0);
    presenting_ = false;
}

void Rigidbodies::collect_pose_descendants(bool cached) {
    // Each target covers its own subtree. Stop at other targets but continue
    // through unsynced or edited intermediates that have no pose of their own.
    descendants_.clear();
    for (const auto& item : pose_targets_) item.rb->pose_targeted_ = true;
    if (cached) {
        auto append_children = [&](Rigidbody* parent) {
            for (auto* rb = parent->first_child_; rb; rb = rb->next_sibling_)
                if (!rb->pose_targeted_) descendants_.push_back(rb);
        };
        for (const auto& item : pose_targets_) append_children(item.rb);
        for (size_t i = 0; i < descendants_.size(); ++i) append_children(descendants_[i]);
    } else {
        // Never follow stale actor links. sync_one watches every synced body
        // and its ancestors, and reparenting propagates the watch to new parents.
        auto append_children = [&](Transform* t) {
            for (auto* child : t->children)
                if (child && child->physics3d_watched) pose_stack_.push_back(child);
        };
        for (const auto& item : pose_targets_) append_children(item.t);
        while (!pose_stack_.empty()) {
            auto* t = pose_stack_.back();
            pose_stack_.pop_back();
            auto* go = t->game_object;
            if (t->destroyed || t->destroying || !player::active_in_hierarchy_for_scripts(go) || go->destroying)
                continue;
            bool targeted = false;
            if (go->has_activity_observer(GameObject::kObserverRigidbody)) {
                for (auto* c : go->components) {
                    auto* rb = fast_object_cast<Rigidbody>(c);
                    if (!rb || rb->destroyed || rb->destroying || rb->persistent_asset) continue;
                    if (rb->pose_targeted_) targeted = true;
                    else descendants_.push_back(rb);
                }
            }
            if (!targeted) append_children(t);
        }
    }
    for (const auto& item : pose_targets_) item.rb->pose_targeted_ = false;
}

void Rigidbodies::apply_poses(bool restore, float fraction) {
    // Collect world targets before changing any Transform. A child with interpolation
    // disabled must also stay at its own world pose while an interpolated ancestor is displayed.
    pose_targets_.clear();
    bool any_nested = false;
    const uint64_t cur_flush = graveyard_flush_epoch();
    auto resolve_ref = [cur_flush](const BodyRef& ref) -> Rigidbody* {
        if (ref.ptr && ref.flush_epoch == cur_flush) {
            if (!ref.ptr->destroyed && !ref.ptr->destroying && ref.ptr->creation == ref.creation) return ref.ptr;
            return nullptr;
        }
        auto* rb = fast_object_cast<Rigidbody>(find_object(ref.instance_id));
        return (rb && !rb->destroyed && !rb->destroying && rb->creation == ref.creation) ? rb : nullptr;
    };
    if (restore) {
        if (displayed_bodies_.empty()) return;
        for (const BodyRef& ref : displayed_bodies_) {
            Rigidbody* rb = resolve_ref(ref);
            if (!rb) continue;
            Transform* t = rb->transform();
            if (!t) continue;
            Entry* ep = find_entry(*rb);
            if (!ep || !ep->id || !ep->displayed || ep->pose_dirty) continue;
            Entry& e = *ep;
            uint64_t tver = t->transform_version;
            unsigned depth = 0;
            for (auto* p = t->parent; p; p = p->parent) {
                tver = std::max(tver, p->transform_version);
                ++depth;
            }
            Pose target;
            bool edited = false;
            if (e.transform_ver != ~uint64_t(0) && e.transform_ver == tver) {
                target = e.fixed;
            } else {
                const Pose current = transform_pose(*t);
                if (!same(current, e.transform)) {
                    e.previous.reset();
                    e.pose_dirty = true;
                    queue_step_entry(e);
                    edited = true;
                }
                target = e.simulation_pose(current);
            }
            any_nested |= (depth > 0);
            pose_targets_.push_back({depth, rb, t, &e, target, !edited});
        }
        displayed_bodies_.clear();
    } else {
        if (interp_bodies_.empty()) return;
        // Presentation can run after unrelated activity or registry changes.
        // Leave rebuilding the global snapshot to the next sync that needs it.
        const bool cached = active_cache_current();
        auto depth = [cached](Rigidbody* rb, Transform* t) {
            return cached ? rb->active_depth_ : hierarchy_depth(t);
        };
        for (const BodyRef& ref : interp_bodies_) {
            Rigidbody* rb = resolve_ref(ref);
            if (!rb || rb->interpolation != 1) continue;
            if (!player::active_in_hierarchy_for_scripts(rb->game_object)) continue;
            Transform* t = rb->transform();
            if (!t) continue;
            Entry* ep = find_entry(*rb);
            if (!ep || !ep->id || ep->pose_dirty || !ep->previous) continue;
            Entry& e = *ep;
            const uint64_t tver = chain_transform_version(t);
            Pose current;
            if (e.transform_ver != ~uint64_t(0) && e.transform_ver == tver) {
                current = e.transform;
            } else {
                current = transform_pose(*t);
                if (!same(current, e.transform)) {
                    e.previous.reset();
                    continue;  // unsynchronized script edit after the step
                }
            }
            Pose target = e.simulation_pose(current);
            e.fixed = target;
            const auto& a = *e.previous;
            const auto p = a.position, q = target.position;
            target.position = {p.x + (q.x - p.x) * fraction, p.y + (q.y - p.y) * fraction,
                               p.z + (q.z - p.z) * fraction};
            if (!same(a.rotation, target.rotation)) {
                // Unity uses normalized linear interpolation for small physics
                // turns. The quarter-step probe brackets the switch at 36.38 to 36.40 degrees.
                const auto& b = target.rotation;
                target.rotation = std::abs(unity_math::qdot(a.rotation, b)) > 0.95f
                    ? unity_math::lerp_unclamped(a.rotation, b, fraction)
                    : unity_math::slerp_unclamped(a.rotation, b, fraction);
            }
            if (same(target, current)) continue;
            pose_targets_.push_back({depth(rb, t), rb, t, &e, target, true});
        }
        if (pose_targets_.empty()) return;
        if (!cached || has_nested_) {
            any_nested = true;
            collect_pose_descendants(cached);
            for (auto* rb : descendants_) {
                if (rb->destroying) continue;
                Transform* t = rb->transform();
                if (!t) continue;
                Entry* ep = find_entry(*rb);
                if (!ep || !ep->id || ep->pose_dirty) continue;
                const Pose current = transform_pose(*t);
                if (!same(current, ep->transform)) {
                    ep->previous.reset();
                    continue;
                }
                Pose target = ep->simulation_pose(current);
                ep->fixed = target;
                pose_targets_.push_back({depth(rb, t), rb, t, ep, target, true});
            }
        }
        displayed_bodies_.clear();
    }
    if (pose_targets_.empty()) return;
    if (any_nested && pose_targets_.size() > 1) {
        // Restore normally consumes the already ordered display list. A script can
        // change the hierarchy (even deactivate a displayed body) between calls.
        auto shallower = [](const PoseTarget& a, const PoseTarget& b) { return a.depth < b.depth; };
        if (!std::is_sorted(pose_targets_.begin(), pose_targets_.end(), shallower))
            std::sort(pose_targets_.begin(), pose_targets_.end(), shallower);
    }
    auto presentation_version = [](const Transform* t) {
        uint64_t version = t->transform_version;
        for (const Transform* p = t->parent; p; p = p->parent) {
            const Vector3& s = p->local_scale;
            if (s.x != s.y || s.y != s.z) return ~uint64_t(0);
            version = std::max(version, p->transform_version);
        }
        return version;
    };
    for (auto& item : pose_targets_) {
        Transform* t = item.t;
        Entry* entry = item.entry;
        const Pose& target = item.pose;
        // Compare after all shallower writes. A child may already have
        // arrived at its target by following its parent exactly.
        const Pose current = transform_pose(*t);
        const bool pos_diff = !same(current.position, target.position);
        const bool rot_diff = !same(current.rotation, target.rotation);
        if (pos_diff || rot_diff) {
            std::optional<Physics3DDirtySuppressGuard> guard;
            if (item.suppress_dirty) guard.emplace();
            if (!t->parent && t->class_id == ClassID::Transform) {
                if (pos_diff) t->set_local_position(target.position);
                if (rot_diff) t->set_local_rotation(target.rotation);
            } else {
                if (pos_diff) t->set_position(target.position);
                if (rot_diff) t->set_rotation(target.rotation);
            }
            entry->transform = transform_pose(*t);
        } else {
            entry->transform = current;
        }
        entry->transform_ver = presentation_version(t);
        entry->displayed = !restore;
        if (!restore) {
            mark_wb_entry(*entry);
            displayed_bodies_.push_back({item.rb, item.rb->instance_id, item.rb->creation, cur_flush});
        }
    }
    pose_targets_.clear();
}

}  // namespace radical::physics3d
