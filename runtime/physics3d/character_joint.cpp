#include "physics3d/character_joint.h"

#include <cmath>
#include <tuple>

#include "assets/assets.h"
#include "core/class_cache.h"
#include "physics3d/remove_missing.h"
#include "physics3d/world.h"
#include "player/active.h"
#include "player/player.h"
#include "serialize/asset_db.h"
#include "serialize/classes.h"

namespace radical::physics3d {
namespace {

namespace ser = serialize;
namespace u = ser::unity;

const ser::Field kLimitFields[] = {
    RADICAL_SER_FIELD_OPT(JointLimit, "limit", F32, limit),
    RADICAL_SER_FIELD_OPT(JointLimit, "bounciness", F32, bounciness),
    RADICAL_SER_FIELD_OPT(JointLimit, "contactDistance", F32, contact_distance),
};
const ser::FieldTable kLimit{"SoftJointLimit", kLimitFields, std::size(kLimitFields)};
const ser::Field kSpringFields[] = {
    RADICAL_SER_FIELD_OPT(LimitSpring, "spring", F32, spring),
    RADICAL_SER_FIELD_OPT(LimitSpring, "damper", F32, damper),
};
const ser::FieldTable kSpring{"SoftJointLimitSpring", kSpringFields, std::size(kSpringFields)};

struct JointData {
    u::PPtr game_object, connected, articulation;
    CharacterConstraint settings;
    bool auto_anchor = true;
};
const ser::Field kFields[] = {
    RADICAL_SER_STRUCT_OPT(JointData, "m_GameObject", game_object, &u::PPtr::kFields),
    RADICAL_SER_STRUCT_OPT(JointData, "m_ConnectedBody", connected, &u::PPtr::kFields),
    RADICAL_SER_STRUCT_OPT(JointData, "m_ConnectedArticulationBody", articulation, &u::PPtr::kFields),
    RADICAL_SER_STRUCT_OPT(JointData, "m_Anchor", settings.anchor, &u::Vector3::kFields),
    RADICAL_SER_STRUCT_OPT(JointData, "m_Axis", settings.axis, &u::Vector3::kFields),
    RADICAL_SER_FIELD_OPT(JointData, "m_AutoConfigureConnectedAnchor", Bool, auto_anchor),
    RADICAL_SER_STRUCT_OPT(JointData, "m_ConnectedAnchor", settings.connected_anchor, &u::Vector3::kFields),
    RADICAL_SER_STRUCT_OPT(JointData, "m_SwingAxis", settings.swing_axis, &u::Vector3::kFields),
    RADICAL_SER_STRUCT_OPT(JointData, "m_TwistLimitSpring", settings.twist_spring, &kSpring),
    RADICAL_SER_STRUCT_OPT(JointData, "m_LowTwistLimit", settings.low, &kLimit),
    RADICAL_SER_STRUCT_OPT(JointData, "m_HighTwistLimit", settings.high, &kLimit),
    RADICAL_SER_STRUCT_OPT(JointData, "m_SwingLimitSpring", settings.swing_spring, &kSpring),
    RADICAL_SER_STRUCT_OPT(JointData, "m_Swing1Limit", settings.swing1, &kLimit),
    RADICAL_SER_STRUCT_OPT(JointData, "m_Swing2Limit", settings.swing2, &kLimit),
    RADICAL_SER_FIELD_OPT(JointData, "m_EnableCollision", Bool, settings.collision),
    RADICAL_SER_FIELD_OPT(JointData, "m_EnablePreprocessing", Bool, settings.preprocessing),
    RADICAL_SER_FIELD_OPT(JointData, "m_EnableProjection", Bool, settings.projection),
    RADICAL_SER_FIELD_OPT(JointData, "m_ProjectionDistance", F32, settings.projection_distance),
    RADICAL_SER_FIELD_OPT(JointData, "m_ProjectionAngle", F32, settings.projection_angle),
    RADICAL_SER_FIELD_OPT(JointData, "m_MassScale", F32, settings.mass_scale),
    RADICAL_SER_FIELD_OPT(JointData, "m_ConnectedMassScale", F32, settings.connected_mass_scale),
};
const ser::FieldTable kTable{"CharacterJoint", kFields, std::size(kFields)};

Object* load_joint(ser::ObjectHandle h) {
    JointData d;
    if (!assets::db().load_into(h, kTable, &d)) return nullptr;
    auto* j = new CharacterJoint();
    j->managed_class = assets::engine_class(int32_t(ClassID::CharacterJoint));
    assets::adopt(h, j);
    if (j->persistent_asset) j->source_order = h.path_id();
    j->settings = d.settings;
    j->auto_anchor = d.auto_anchor;
    if (!d.game_object.null()) assets::load(h.file, d.game_object);
    auto* body = d.connected.null() ? nullptr : fast_object_cast<Rigidbody>(assets::load(h.file, d.connected));
    j->restore_connection(body, d.connected.null() && d.articulation.null());
    return j;
}

Component* clone_joint(const Component* src) {
    auto* from = fast_object_cast<CharacterJoint>(src);
    if (!from) return nullptr;
    auto* j = new CharacterJoint();
    j->restore_connection(from->connected_body(), from->world_connection);
    j->settings = from->settings;
    j->source_order = from->source_order;
    j->auto_anchor = from->auto_anchor;
    return j;
}

const bool registered = [] {
    assets::register_factory(ClassID::CharacterJoint, load_joint);
    player::register_component_maker("UnityEngine.CharacterJoint", []() -> Component* { return new CharacterJoint(); },
                                     clone_joint, [](Component* c) {
                                         static_cast<CharacterJoint*>(c)->capture_frame();
                                     });
    return true;
}();

ClassCache<CharacterJoint> joints(ClassID::CharacterJoint);

Vector3 scaled(Vector3 anchor, Vector3 scale) {
    return {anchor.x * scale.x, anchor.y * scale.y, anchor.z * scale.z};
}

bool near(Vector3 a, Vector3 b) {
    return std::abs(a.x - b.x) < 1e-5f && std::abs(a.y - b.y) < 1e-5f && std::abs(a.z - b.z) < 1e-5f;
}

uint64_t joint_transform_version(const Transform* t) {
    uint64_t version = 0;
    for (auto* p = t; p; p = p->parent) version = std::max(version, p->transform_version);
    return version;
}

}  // namespace

Rigidbody* CharacterJoint::connected_body() const {
    auto* rb = object_cast<Rigidbody>(connected_ptr_);
    return rb && rb->creation == connected_creation_ && !rb->destroying ? rb : nullptr;
}

void CharacterJoint::restore_connection(Rigidbody* body, bool world) {
    connected_ptr_ = reinterpret_cast<intptr_t>(body);
    connected_creation_ = body ? body->creation : 0;
    world_connection = world;
    owner_creation_ = 0;
    ++revision;
}

void CharacterJoint::connect(Rigidbody* body) {
    if (owner_creation_ && (body ? connected_body() == body : world_connection)) return;
    restore_connection(body, !body);
    capture_frame();
}

// Scene loading can start at any child and recurse through its parent before
// finishing that child. Number a tree once, after all children are attached.
void CharacterJoint::capture_scene_order() {
    if (source_order || !game_object) return;
    auto* root = game_object->transform();
    if (!root) return;
    while (root->parent) root = root->parent;
    std::vector<Transform*> pending{root};
    int64_t order = 0;
    while (!pending.empty()) {
        auto* node = pending.back();
        pending.pop_back();
        if (!node || !node->game_object) continue;
        for (auto* component : node->game_object->components) {
            if (auto* joint = fast_object_cast<CharacterJoint>(component)) {
                joint->group_creation = root->creation;
                joint->source_order = ++order;
            }
        }
        pending.insert(pending.end(), node->children.rbegin(), node->children.rend());
    }
}

void CharacterJoint::capture_frame() {
    auto* t = game_object ? game_object->transform() : nullptr;
    auto* owner = attached_rigidbody(t);
    auto* other = connected_body();
    auto* target = other ? other->transform() : nullptr;
    if (!owner || owner->game_object != game_object || (!target && !world_connection)) return;
    owner_creation_ = owner->creation;
    const auto q = target ? target->rotation() : Quaternion{0, 0, 0, 1};
    rest_ = Quaternion{-q.x, -q.y, -q.z, q.w} * t->rotation();
    configure_anchor();
}

void CharacterJoint::configure_anchor() {
    if (auto_anchor && game_object && game_object->transform()) {
        const auto world = game_object->transform()->transform_point(settings.anchor);
        if (world_connection) settings.connected_anchor = world;
        else if (auto* rb = connected_body(); rb && rb->transform())
            settings.connected_anchor = rb->transform()->inverse_transform_point(world);
    }
    solver_anchor_ = settings.connected_anchor;
}

void CharacterJoint::reorient() {
    // A Unity 2020 axis write refreshes the reported automatic anchor, but only
    // the rotations of the existing constraint frames change in the solver.
    const auto previous = solver_anchor_;
    const auto owner = owner_creation_;
    capture_frame();
    if (owner && owner == owner_creation_) solver_anchor_ = previous;
}

bool CharacterJoints::empty() const { return entries_.empty() && joints.view().empty(); }

bool CharacterJoints::generation_changed() const {
    return joints.generation() != class_generation(ClassID::CharacterJoint);
}

bool CharacterJoints::has_unlinked() const {
    return any_unlinked_ ||
           active_class_gen_ != class_generation(ClassID::CharacterJoint) ||
           active_epoch_ != joint_activity_epoch();
}

const std::vector<CharacterJoint*>& CharacterJoints::active_joints() {
    const uint64_t cgen = class_generation(ClassID::CharacterJoint);
    const uint64_t aep = joint_activity_epoch();
    if (cgen == active_class_gen_ && aep == active_epoch_) return active_cache_;
    auto order = [](const CharacterJoint* j) {
        return std::tuple{j->group_creation ? j->group_creation : j->creation,
                          j->source_order, j->creation};
    };
    active_cache_.clear();
    for (auto* j : joints.view([&](auto* a, auto* b) { return order(a) < order(b); })) {
        if (j && !j->persistent_asset && j->game_object && j->game_object->active_in_hierarchy() &&
            !j->game_object->persistent_asset)
            active_cache_.push_back(j);
    }
    active_class_gen_ = cgen;
    active_epoch_ = aep;
    any_unlinked_ = true;
    return active_cache_;
}

void CharacterJoints::sync_one(CharacterJoint* j, Scene& scene, const Rigidbodies& bodies, RemovalBatch& removals,
                               bool mark_seen) {
    if (j->destroying || j->persistent_asset || !j->game_object ||
        !player::active_in_hierarchy_for_scripts(j->game_object)) return;
    auto* t = j->game_object->transform();
    auto* rb = attached_rigidbody(t);
    if (!rb || rb->game_object != j->game_object) {
        any_unlinked_ = true;
        return;
    }
    auto* other = j->connected_body();
    const BodyId owner = bodies.id(rb), connected = bodies.id(other);
    if (!owner || (!connected && !j->world_connection) || owner == connected) {
        any_unlinked_ = true;
        return;
    }

    auto& e = entries_[j->creation];
    if (mark_seen) e.seen = true;
    removals.replace_disabled_joint(j->creation, e.id);
    auto* target = other ? other->transform() : nullptr;
    // Only a late or replacement Rigidbody needs a new frame. Actor rebuilds keep it.
    if (j->owner_creation_ != rb->creation) j->capture_frame();
    jointed_bodies_.insert(rb->creation);
    if (other) jointed_bodies_.insert(other->creation);
    const uint64_t tv = joint_transform_version(t);
    const uint64_t tgt_v = target ? joint_transform_version(target) : 0;
    if (e.id != no_joint && e.owner == owner && e.connected == connected && e.revision == j->revision &&
        e.t_version == tv && e.target_version == tgt_v) return;
    auto c = j->settings;
    c.anchor = scaled(c.anchor, bodies.collider_scale(*rb, tv));
    c.connected_anchor = target ? scaled(j->solver_anchor_, bodies.collider_scale(*other, tgt_v)) : j->solver_anchor_;
    e.t_version = tv;
    e.target_version = tgt_v;
    if (e.id != no_joint && e.owner == owner && e.connected == connected && e.revision == j->revision &&
        near(e.anchor, c.anchor) && near(e.connected_anchor, c.connected_anchor)) return;
    if (e.id != no_joint) scene.remove_joint(e.id);
    e.id = scene.add_character_joint(owner, connected, j->rest_, c);
    e.owner = owner;
    e.connected = connected;
    e.anchor = c.anchor;
    e.connected_anchor = c.connected_anchor;
    e.revision = j->revision;
    if (e.id == no_joint) any_unlinked_ = true;
}

void CharacterJoints::sync(Scene& scene, const Rigidbodies& bodies, RemovalBatch& removals) {
    // D6 insertion order affects the iterative solve. Restore each group's order
    // without changing component creation or script scheduling.
    const auto& list = active_joints();
    any_unlinked_ = false;
    jointed_bodies_.clear();
    for (auto* j : list) {
        sync_one(j, scene, bodies, removals, true);
    }
    removals.collect(entries_);
}

void CharacterJoints::sync_for_bodies(Scene& scene, const Rigidbodies& bodies, RemovalBatch& removals,
                                      const uint32_t* changed_creations, size_t changed_count) {
    if (!changed_creations || changed_count == 0) return;
    const auto& list = active_joints();
    if (!any_unlinked_) {
        bool any_hit = false;
        for (size_t i = 0; i < changed_count; ++i) {
            if (changed_creations[i] && jointed_bodies_.find(changed_creations[i]) != jointed_bodies_.end()) {
                any_hit = true;
                break;
            }
        }
        if (!any_hit) return;
    }
    auto is_changed = [&](uint32_t c) -> bool {
        if (!c) return false;
        for (size_t i = 0; i < changed_count; ++i)
            if (changed_creations[i] == c) return true;
        return false;
    };
    const bool had_unlinked = any_unlinked_;
    if (had_unlinked) any_unlinked_ = false;
    for (auto* j : list) {
        if (!had_unlinked && j->owner_creation_ != 0 &&
            !is_changed(j->owner_creation_) && !is_changed(j->connected_creation_)) {
            continue;
        }
        sync_one(j, scene, bodies, removals, false);
    }
}

}  // namespace radical::physics3d
