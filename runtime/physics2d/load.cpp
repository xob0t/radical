// Physics2D objects from serialized data (scenes and prefabs), and their copies for AddComponent and Instantiate.
#include <cstddef>

#include "assets/assets.h"
#include "core/log.h"
#include "physics2d/physics2d.h"
#include "player/player.h"
#include "serialize/asset_db.h"
#include "serialize/classes.h"

namespace radical::physics2d {

namespace {

namespace ser = serialize;
namespace u = serialize::unity;

#define FLD(T, path, kind, m) RADICAL_SER_FIELD_OPT(T, path, kind, m)
#define PPTR(T, path, m) RADICAL_SER_STRUCT_OPT(T, path, m, &u::PPtr::kFields)
#define VEC2(T, path, m) RADICAL_SER_STRUCT_OPT(T, path, m, &u::Vector2::kFields)
#define TABLE(T, name, fields) const ser::FieldTable T = {name, fields, sizeof(fields) / sizeof(fields[0])}

void attach(ser::ObjectHandle h, const u::PPtr& game_object) {
    assets::attach_game_object(h, game_object);
}

int32_t load_id(ser::ObjectHandle h, const u::PPtr& p) {
    if (p.null()) return 0;
    Object* o = assets::load(h.file, p);
    return o ? o->instance_id : 0;
}

// --- PhysicsMaterial2D ------------------------------------------------------------------------------------------

struct MaterialData {
    std::string name;
    float friction = 0.4f, bounciness = 0;
    int32_t friction_combine = Mean, bounce_combine = Maximum;
};
const ser::Field kMaterialFields[] = {
    FLD(MaterialData, "m_Name", String, name),
    FLD(MaterialData, "friction", F32, friction),
    FLD(MaterialData, "bounciness", F32, bounciness),
    FLD(MaterialData, "m_FrictionCombine", I32, friction_combine),
    FLD(MaterialData, "m_BounceCombine", I32, bounce_combine),
};
TABLE(kMaterialTable, "PhysicsMaterial2D", kMaterialFields);

Object* load_material(ser::ObjectHandle h) {
    MaterialData d;
    if (!assets::db().load_into(h, kMaterialTable, &d)) return nullptr;
    auto* m = new PhysicsMaterial2D();
    m->managed_class = assets::engine_class(int32_t(ClassID::PhysicsMaterial2D));
    m->name = d.name;
    m->friction = d.friction;
    m->bounciness = d.bounciness;
    m->friction_combine = d.friction_combine;
    m->bounce_combine = d.bounce_combine;
    assets::adopt(h, m);
    return m;
}

// --- Rigidbody2D ------------------------------------------------------------------------------------------------

struct BodyData {
    u::PPtr game_object;
    int32_t body_type = 0;
    bool is_kinematic = false;  // before Unity 5.5: m_IsKinematic
    bool simulated = true, full_kinematic_contacts = false, auto_mass = false;
    float mass = 1, linear_damping = 0, angular_damping = 0.05f, gravity_scale = 1;
    u::PPtr material;
    uint32_t include_layers = 0, exclude_layers = 0;
    int32_t interpolate = 0, sleeping_mode = 1, collision_detection = 0, constraints = 0;
};
const ser::Field kBodyFields[] = {
    PPTR(BodyData, "m_GameObject", game_object),
    FLD(BodyData, "m_BodyType", I32, body_type),
    FLD(BodyData, "m_IsKinematic", Bool, is_kinematic),
    FLD(BodyData, "m_Simulated", Bool, simulated),
    FLD(BodyData, "m_UseFullKinematicContacts", Bool, full_kinematic_contacts),
    FLD(BodyData, "m_UseAutoMass", Bool, auto_mass),
    FLD(BodyData, "m_Mass", F32, mass),
    FLD(BodyData, "m_LinearDamping|m_LinearDrag", F32, linear_damping),
    FLD(BodyData, "m_AngularDamping|m_AngularDrag", F32, angular_damping),
    FLD(BodyData, "m_GravityScale", F32, gravity_scale),
    PPTR(BodyData, "m_Material", material),
    FLD(BodyData, "m_IncludeLayers.m_Bits", U32, include_layers),
    FLD(BodyData, "m_ExcludeLayers.m_Bits", U32, exclude_layers),
    FLD(BodyData, "m_Interpolate", I32, interpolate),
    FLD(BodyData, "m_SleepingMode", I32, sleeping_mode),
    FLD(BodyData, "m_CollisionDetection", I32, collision_detection),
    FLD(BodyData, "m_Constraints", I32, constraints),
};
TABLE(kBodyTable, "Rigidbody2D", kBodyFields);

Object* load_body(ser::ObjectHandle h) {
    BodyData d;
    if (!assets::db().load_into(h, kBodyTable, &d)) return nullptr;
    auto* rb = new Rigidbody2D();
    rb->managed_class = assets::engine_class(int32_t(ClassID::Rigidbody2D));
    rb->body_type = d.is_kinematic && d.body_type == 0 ? 1 : d.body_type;
    rb->simulated = d.simulated;
    rb->use_full_kinematic_contacts = d.full_kinematic_contacts;
    rb->use_auto_mass = d.auto_mass;
    rb->mass = d.mass;
    rb->linear_damping = d.linear_damping;
    rb->angular_damping = d.angular_damping;
    rb->gravity_scale = d.gravity_scale;
    rb->include_layers = d.include_layers;
    rb->exclude_layers = d.exclude_layers;
    rb->interpolation = d.interpolate;
    rb->sleep_mode = d.sleeping_mode;
    rb->collision_detection = d.collision_detection;
    rb->constraints = d.constraints;
    assets::adopt(h, rb);
    rb->material_id = load_id(h, d.material);
    attach(h, d.game_object);
    return rb;
}

// --- Colliders --------------------------------------------------------------------------------------------------

struct ColliderData {
    u::PPtr game_object;
    bool enabled = true;
    float density = 1;
    u::PPtr material;
    uint32_t include_layers = 0, exclude_layers = 0;
    int32_t layer_override_priority = 0;
    uint32_t force_send = 0xffffffffu, force_receive = 0xffffffffu, contact_capture = 0xffffffffu;
    uint32_t callback_layers = 0xffffffffu;
    bool is_trigger = false, used_by_effector = false, used_by_composite = false;
    int32_t composite_operation = -1, composite_order = 0;
    u::Vector2 offset;
    // Box, Capsule
    u::Vector2 size{1, 1};
    float edge_radius = 0;
    bool auto_tiling = false;
    // Circle
    float radius = 0.5f;
    // Capsule
    int32_t direction = 0;
    // Polygon
    std::vector<std::vector<u::Vector2>> paths;
    bool use_delaunay = false;
    // Edge
    std::vector<u::Vector2> points;
    u::Vector2 adjacent_start, adjacent_end;
    bool use_adjacent_start = false, use_adjacent_end = false;
};
const ser::ArrayOps kVec2Vec = {&u::Vector2::kFields, ser::vec_resize<std::vector<u::Vector2>>,
                                ser::vec_at<std::vector<u::Vector2>>};
const ser::Field kPathElemFields[] = {{"", ser::FieldKind::Array, 0, nullptr, &kVec2Vec}};
const ser::FieldTable kPathElem = {"Path", kPathElemFields, 1};
const ser::ArrayOps kPathVec = {&kPathElem, ser::vec_resize<std::vector<std::vector<u::Vector2>>>,
                                ser::vec_at<std::vector<std::vector<u::Vector2>>>};

const ser::Field kColliderFields[] = {
    PPTR(ColliderData, "m_GameObject", game_object),
    FLD(ColliderData, "m_Enabled", Bool, enabled),
    FLD(ColliderData, "m_Density", F32, density),
    PPTR(ColliderData, "m_Material", material),
    FLD(ColliderData, "m_IncludeLayers.m_Bits", U32, include_layers),
    FLD(ColliderData, "m_ExcludeLayers.m_Bits", U32, exclude_layers),
    FLD(ColliderData, "m_LayerOverridePriority", I32, layer_override_priority),
    FLD(ColliderData, "m_ForceSendLayers.m_Bits", U32, force_send),
    FLD(ColliderData, "m_ForceReceiveLayers.m_Bits", U32, force_receive),
    FLD(ColliderData, "m_ContactCaptureLayers.m_Bits", U32, contact_capture),
    FLD(ColliderData, "m_CallbackLayers.m_Bits", U32, callback_layers),
    FLD(ColliderData, "m_IsTrigger", Bool, is_trigger),
    FLD(ColliderData, "m_UsedByEffector", Bool, used_by_effector),
    FLD(ColliderData, "m_UsedByComposite", Bool, used_by_composite),
    FLD(ColliderData, "m_CompositeOperation", I32, composite_operation),
    FLD(ColliderData, "m_CompositeOrder", I32, composite_order),
    VEC2(ColliderData, "m_Offset", offset),
    VEC2(ColliderData, "m_Size", size),
    FLD(ColliderData, "m_EdgeRadius", F32, edge_radius),
    FLD(ColliderData, "m_AutoTiling", Bool, auto_tiling),
    FLD(ColliderData, "m_Radius", F32, radius),
    FLD(ColliderData, "m_Direction", I32, direction),
    RADICAL_SER_ARRAY_OPT(ColliderData, "m_Points.m_Paths", paths, &kPathVec),
    FLD(ColliderData, "m_UseDelaunayMesh", Bool, use_delaunay),
    VEC2(ColliderData, "m_AdjacentStartPoint", adjacent_start),
    VEC2(ColliderData, "m_AdjacentEndPoint", adjacent_end),
    FLD(ColliderData, "m_UseAdjacentStartPoint", Bool, use_adjacent_start),
    FLD(ColliderData, "m_UseAdjacentEndPoint", Bool, use_adjacent_end),
};
// EdgeCollider2D's m_Points is a plain vector (PolygonCollider2D's is a Polygon2D with m_Paths): a table of its own.
const ser::Field kEdgePointsFields[] = {
    RADICAL_SER_ARRAY_OPT(ColliderData, "m_Points", points, &kVec2Vec),
};
TABLE(kColliderTable, "Collider2D", kColliderFields);
TABLE(kEdgePointsTable, "EdgeCollider2D points", kEdgePointsFields);

Vector2 v2(const u::Vector2& v) { return {v.x, v.y}; }

Object* load_collider(ser::ObjectHandle h) {
    ColliderData d;
    if (!assets::db().load_into(h, kColliderTable, &d)) return nullptr;
    const int32_t cid = h.class_id();
    const auto cls = ClassID(cid);
    if (cls == ClassID::EdgeCollider2D) assets::db().load_into(h, kEdgePointsTable, &d);
    auto* c = new Collider2D(cls);
    c->managed_class = assets::engine_class(cid);
    c->enabled = d.enabled;
    c->density = d.density;
    c->include_layers = d.include_layers;
    c->exclude_layers = d.exclude_layers;
    c->layer_override_priority = d.layer_override_priority;
    c->force_send_layers = d.force_send;
    c->force_receive_layers = d.force_receive;
    c->contact_capture_layers = d.contact_capture;
    c->callback_layers = d.callback_layers;
    c->is_trigger = d.is_trigger;
    c->used_by_effector = d.used_by_effector;
    c->composite_operation = d.composite_operation >= 0 ? d.composite_operation : (d.used_by_composite ? 1 : 0);
    c->composite_order = d.composite_order;
    c->offset = v2(d.offset);
    c->size = v2(d.size);
    c->edge_radius = d.edge_radius;
    c->auto_tiling = d.auto_tiling;
    c->radius = d.radius;
    c->direction = d.direction;
    c->use_delaunay_mesh = d.use_delaunay;
    c->paths.reserve(d.paths.size());
    for (const auto& path : d.paths) {
        std::vector<Vector2> p;
        p.reserve(path.size());
        for (const u::Vector2& v : path) p.push_back(v2(v));
        c->paths.push_back(std::move(p));
    }
    for (const u::Vector2& v : d.points) c->points.push_back(v2(v));
    c->adjacent_start = v2(d.adjacent_start);
    c->adjacent_end = v2(d.adjacent_end);
    c->use_adjacent_start = d.use_adjacent_start;
    c->use_adjacent_end = d.use_adjacent_end;
    assets::adopt(h, c);
    c->material_id = load_id(h, d.material);
    attach(h, d.game_object);
    return c;
}

// --- PlatformEffector2D -----------------------------------------------------------------------------------------

struct EffectorData {
    u::PPtr game_object;
    bool enabled = true, use_collider_mask = true;
    uint32_t collider_mask = 0xffffffffu;
    float rotational_offset = 0;
    bool use_one_way = true, use_one_way_grouping = false;
    float surface_arc = 180;
    bool use_side_friction = false, use_side_bounce = false;
    float side_arc = 1;
};
const ser::Field kEffectorFields[] = {
    PPTR(EffectorData, "m_GameObject", game_object),
    FLD(EffectorData, "m_Enabled", Bool, enabled),
    FLD(EffectorData, "m_UseColliderMask", Bool, use_collider_mask),
    FLD(EffectorData, "m_ColliderMask.m_Bits", U32, collider_mask),
    FLD(EffectorData, "m_RotationalOffset", F32, rotational_offset),
    FLD(EffectorData, "m_UseOneWay", Bool, use_one_way),
    FLD(EffectorData, "m_UseOneWayGrouping", Bool, use_one_way_grouping),
    FLD(EffectorData, "m_SurfaceArc", F32, surface_arc),
    FLD(EffectorData, "m_UseSideFriction", Bool, use_side_friction),
    FLD(EffectorData, "m_UseSideBounce", Bool, use_side_bounce),
    FLD(EffectorData, "m_SideArc", F32, side_arc),
};
TABLE(kEffectorTable, "PlatformEffector2D", kEffectorFields);

Object* load_effector(ser::ObjectHandle h) {
    EffectorData d;
    if (!assets::db().load_into(h, kEffectorTable, &d)) return nullptr;
    auto* e = new PlatformEffector2D();
    e->managed_class = assets::engine_class(int32_t(ClassID::PlatformEffector2D));
    e->enabled = d.enabled;
    e->use_collider_mask = d.use_collider_mask;
    e->collider_mask = d.collider_mask;
    e->rotational_offset = d.rotational_offset;
    e->use_one_way = d.use_one_way;
    e->use_one_way_grouping = d.use_one_way_grouping;
    e->surface_arc = d.surface_arc;
    e->use_side_friction = d.use_side_friction;
    e->use_side_bounce = d.use_side_bounce;
    e->side_arc = d.side_arc;
    assets::adopt(h, e);
    attach(h, d.game_object);
    return e;
}

// --- Joint2D (SpringJoint2D, HingeJoint2D, RelativeJoint2D, TargetJoint2D) --------------------------------------

struct JointData {
    u::PPtr game_object;
    bool enabled = true, enable_collision = false;
    u::PPtr connected_body;
    float break_force = std::numeric_limits<float>::infinity(), break_torque = std::numeric_limits<float>::infinity();
    int32_t break_action = 3;
    bool auto_configure_connected_anchor = true;
    u::Vector2 anchor, connected_anchor;
    bool auto_configure_distance = true;
    float distance = 1, damping_ratio = 0, frequency = 1;
};
const ser::Field kJointFields[] = {
    PPTR(JointData, "m_GameObject", game_object),
    FLD(JointData, "m_Enabled", Bool, enabled),
    FLD(JointData, "m_EnableCollision", Bool, enable_collision),
    PPTR(JointData, "m_ConnectedRigidBody", connected_body),
    FLD(JointData, "m_BreakForce", F32, break_force),
    FLD(JointData, "m_BreakTorque", F32, break_torque),
    FLD(JointData, "m_BreakAction", I32, break_action),
    FLD(JointData, "m_AutoConfigureConnectedAnchor", Bool, auto_configure_connected_anchor),
    VEC2(JointData, "m_Anchor", anchor),
    VEC2(JointData, "m_ConnectedAnchor", connected_anchor),
    FLD(JointData, "m_AutoConfigureDistance", Bool, auto_configure_distance),
    FLD(JointData, "m_Distance", F32, distance),
    FLD(JointData, "m_DampingRatio", F32, damping_ratio),
    FLD(JointData, "m_Frequency", F32, frequency),
};
TABLE(kJointTable, "SpringJoint2D", kJointFields);

Object* load_joint(ser::ObjectHandle h) {
    JointData d;
    if (!assets::db().load_into(h, kJointTable, &d)) return nullptr;
    auto* j = new Joint2D(ClassID::SpringJoint2D);
    j->managed_class = assets::engine_class(int32_t(ClassID::SpringJoint2D));
    j->enabled = d.enabled;
    j->enable_collision = d.enable_collision;
    j->break_force = d.break_force;
    j->break_torque = d.break_torque;
    j->break_action = d.break_action;
    j->auto_configure_connected_anchor = d.auto_configure_connected_anchor;
    j->anchor = {d.anchor.x, d.anchor.y};
    j->connected_anchor = {d.connected_anchor.x, d.connected_anchor.y};
    j->auto_configure_distance = d.auto_configure_distance;
    j->distance = d.distance;
    j->damping_ratio = d.damping_ratio;
    j->frequency = d.frequency;
    assets::adopt(h, j);
    j->connected_body_id = load_id(h, d.connected_body);
    attach(h, d.game_object);
    return j;
}

struct HingeJointData {
    u::PPtr game_object;
    bool enabled = true, enable_collision = false;
    u::PPtr connected_body;
    float break_force = std::numeric_limits<float>::infinity(), break_torque = std::numeric_limits<float>::infinity();
    int32_t break_action = 3;
    bool auto_configure_connected_anchor = true;
    u::Vector2 anchor, connected_anchor;
    bool use_connected_anchor = true;
    bool use_motor = false;
    float motor_speed = 0, motor_max_torque = 10000;
    bool use_limits = false;
    float limits_min = 0, limits_max = 359;
};
const ser::Field kHingeJointFields[] = {
    PPTR(HingeJointData, "m_GameObject", game_object),
    FLD(HingeJointData, "m_Enabled", Bool, enabled),
    FLD(HingeJointData, "m_EnableCollision", Bool, enable_collision),
    PPTR(HingeJointData, "m_ConnectedRigidBody", connected_body),
    FLD(HingeJointData, "m_BreakForce", F32, break_force),
    FLD(HingeJointData, "m_BreakTorque", F32, break_torque),
    FLD(HingeJointData, "m_BreakAction", I32, break_action),
    FLD(HingeJointData, "m_AutoConfigureConnectedAnchor", Bool, auto_configure_connected_anchor),
    VEC2(HingeJointData, "m_Anchor", anchor),
    VEC2(HingeJointData, "m_ConnectedAnchor", connected_anchor),
    FLD(HingeJointData, "m_UseConnectedAnchor", Bool, use_connected_anchor),
    FLD(HingeJointData, "m_UseMotor", Bool, use_motor),
    FLD(HingeJointData, "m_Motor.m_MotorSpeed", F32, motor_speed),
    FLD(HingeJointData, "m_Motor.m_MaximumMotorForce", F32, motor_max_torque),
    FLD(HingeJointData, "m_UseLimits", Bool, use_limits),
    FLD(HingeJointData, "m_AngleLimits.m_LowerAngle", F32, limits_min),
    FLD(HingeJointData, "m_AngleLimits.m_UpperAngle", F32, limits_max),
};
TABLE(kHingeJointTable, "HingeJoint2D", kHingeJointFields);

Object* load_hinge_joint(ser::ObjectHandle h) {
    HingeJointData d;
    if (!assets::db().load_into(h, kHingeJointTable, &d)) return nullptr;
    auto* j = new Joint2D(ClassID::HingeJoint2D);
    j->managed_class = assets::engine_class(int32_t(ClassID::HingeJoint2D));
    j->enabled = d.enabled;
    j->enable_collision = d.enable_collision;
    j->break_force = d.break_force;
    j->break_torque = d.break_torque;
    j->break_action = d.break_action;
    j->auto_configure_connected_anchor = d.auto_configure_connected_anchor;
    j->anchor = {d.anchor.x, d.anchor.y};
    j->connected_anchor = {d.connected_anchor.x, d.connected_anchor.y};
    j->use_connected_anchor = d.use_connected_anchor;
    j->use_motor = d.use_motor;
    j->motor_speed = d.motor_speed;
    j->motor_max_torque = d.motor_max_torque;
    j->use_limits = d.use_limits;
    j->limits_min = d.limits_min;
    j->limits_max = d.limits_max;
    assets::adopt(h, j);
    j->connected_body_id = load_id(h, d.connected_body);
    attach(h, d.game_object);
    return j;
}

struct RelativeJointData {
    u::PPtr game_object;
    bool enabled = true, enable_collision = false;
    u::PPtr connected_body;
    float break_force = std::numeric_limits<float>::infinity(), break_torque = std::numeric_limits<float>::infinity();
    int32_t break_action = 3;
    float max_force = 10000, max_torque = 10000, correction_scale = 0.3f;
    bool auto_configure_offset = true;
    u::Vector2 linear_offset;
    float angular_offset = 0;
};
const ser::Field kRelativeJointFields[] = {
    PPTR(RelativeJointData, "m_GameObject", game_object),
    FLD(RelativeJointData, "m_Enabled", Bool, enabled),
    FLD(RelativeJointData, "m_EnableCollision", Bool, enable_collision),
    PPTR(RelativeJointData, "m_ConnectedRigidBody", connected_body),
    FLD(RelativeJointData, "m_BreakForce", F32, break_force),
    FLD(RelativeJointData, "m_BreakTorque", F32, break_torque),
    FLD(RelativeJointData, "m_BreakAction", I32, break_action),
    FLD(RelativeJointData, "m_MaxForce", F32, max_force),
    FLD(RelativeJointData, "m_MaxTorque", F32, max_torque),
    FLD(RelativeJointData, "m_CorrectionScale", F32, correction_scale),
    FLD(RelativeJointData, "m_AutoConfigureOffset", Bool, auto_configure_offset),
    VEC2(RelativeJointData, "m_LinearOffset", linear_offset),
    FLD(RelativeJointData, "m_AngularOffset", F32, angular_offset),
};
TABLE(kRelativeJointTable, "RelativeJoint2D", kRelativeJointFields);

Object* load_relative_joint(ser::ObjectHandle h) {
    RelativeJointData d;
    if (!assets::db().load_into(h, kRelativeJointTable, &d)) return nullptr;
    auto* j = new Joint2D(ClassID::RelativeJoint2D);
    j->managed_class = assets::engine_class(int32_t(ClassID::RelativeJoint2D));
    j->enabled = d.enabled;
    j->enable_collision = d.enable_collision;
    j->break_force = d.break_force;
    j->break_torque = d.break_torque;
    j->break_action = d.break_action;
    j->max_force = d.max_force;
    j->max_torque = d.max_torque;
    j->correction_scale = d.correction_scale;
    j->auto_configure_offset = d.auto_configure_offset;
    j->linear_offset = {d.linear_offset.x, d.linear_offset.y};
    j->angular_offset = d.angular_offset;
    assets::adopt(h, j);
    j->connected_body_id = load_id(h, d.connected_body);
    attach(h, d.game_object);
    return j;
}

struct TargetJointData {
    u::PPtr game_object;
    bool enabled = true, enable_collision = false;
    u::PPtr connected_body;
    float break_force = std::numeric_limits<float>::infinity(), break_torque = std::numeric_limits<float>::infinity();
    int32_t break_action = 3;
    u::Vector2 anchor, target;
    bool auto_configure_target = true;
    float max_force = 10000, damping_ratio = 1, frequency = 1;
};
const ser::Field kTargetJointFields[] = {
    PPTR(TargetJointData, "m_GameObject", game_object),
    FLD(TargetJointData, "m_Enabled", Bool, enabled),
    FLD(TargetJointData, "m_EnableCollision", Bool, enable_collision),
    PPTR(TargetJointData, "m_ConnectedRigidBody", connected_body),
    FLD(TargetJointData, "m_BreakForce", F32, break_force),
    FLD(TargetJointData, "m_BreakTorque", F32, break_torque),
    FLD(TargetJointData, "m_BreakAction", I32, break_action),
    VEC2(TargetJointData, "m_Anchor", anchor),
    VEC2(TargetJointData, "m_Target", target),
    FLD(TargetJointData, "m_AutoConfigureTarget", Bool, auto_configure_target),
    FLD(TargetJointData, "m_MaxForce", F32, max_force),
    FLD(TargetJointData, "m_DampingRatio", F32, damping_ratio),
    FLD(TargetJointData, "m_Frequency", F32, frequency),
};
TABLE(kTargetJointTable, "TargetJoint2D", kTargetJointFields);

Object* load_target_joint(ser::ObjectHandle h) {
    TargetJointData d;
    if (!assets::db().load_into(h, kTargetJointTable, &d)) return nullptr;
    auto* j = new Joint2D(ClassID::TargetJoint2D);
    j->managed_class = assets::engine_class(int32_t(ClassID::TargetJoint2D));
    j->enabled = d.enabled;
    j->enable_collision = d.enable_collision;
    j->break_force = d.break_force;
    j->break_torque = d.break_torque;
    j->break_action = d.break_action;
    j->anchor = {d.anchor.x, d.anchor.y};
    j->target = {d.target.x, d.target.y};
    j->auto_configure_target = d.auto_configure_target;
    j->max_force = d.max_force;
    j->damping_ratio = d.damping_ratio;
    j->frequency = d.frequency;
    assets::adopt(h, j);
    j->connected_body_id = load_id(h, d.connected_body);
    attach(h, d.game_object);
    return j;
}

// --- AddComponent and Instantiate -------------------------------------------------------------------------------

template <ClassID K>
Component* make_collider() {
    auto* c = new Collider2D(K);
    if (K == ClassID::EdgeCollider2D) c->points = {{-0.5f, 0}, {0.5f, 0}};
    if (K == ClassID::PolygonCollider2D) c->paths = {{{-0.5f, -0.5f}, {0.5f, -0.5f}, {0.5f, 0.5f}, {-0.5f, 0.5f}}};
    return c;
}
Component* make_body() { return new Rigidbody2D(); }
Component* make_effector() { return new PlatformEffector2D(); }
template <ClassID K>
Component* make_joint() {
    return new Joint2D(K);
}
void on_joint_added(Component* c) {
    if (auto* j = fast_object_cast<Joint2D>(c)) configure_joint(j, true, true);
}

const bool g_registered = [] {
    assets::register_factory(ClassID::PhysicsMaterial2D, load_material);
    assets::register_factory(ClassID::Rigidbody2D, load_body);
    for (ClassID id : {ClassID::CircleCollider2D, ClassID::PolygonCollider2D, ClassID::BoxCollider2D,
                       ClassID::CompositeCollider2D, ClassID::EdgeCollider2D, ClassID::CapsuleCollider2D})
        assets::register_factory(id, load_collider);
    assets::register_factory(ClassID::PlatformEffector2D, load_effector);
    assets::register_factory(ClassID::SpringJoint2D, load_joint);
    assets::register_factory(ClassID::HingeJoint2D, load_hinge_joint);
    assets::register_factory(ClassID::RelativeJoint2D, load_relative_joint);
    assets::register_factory(ClassID::TargetJoint2D, load_target_joint);
    player::register_component_maker("UnityEngine.Rigidbody2D", make_body, clone_component);
    player::register_component_maker("UnityEngine.CircleCollider2D", make_collider<ClassID::CircleCollider2D>,
                                     clone_component);
    player::register_component_maker("UnityEngine.PolygonCollider2D", make_collider<ClassID::PolygonCollider2D>,
                                     clone_component);
    player::register_component_maker("UnityEngine.BoxCollider2D", make_collider<ClassID::BoxCollider2D>,
                                     clone_component);
    player::register_component_maker("UnityEngine.CompositeCollider2D", make_collider<ClassID::CompositeCollider2D>,
                                     clone_component);
    player::register_component_maker("UnityEngine.EdgeCollider2D", make_collider<ClassID::EdgeCollider2D>,
                                     clone_component);
    player::register_component_maker("UnityEngine.CapsuleCollider2D", make_collider<ClassID::CapsuleCollider2D>,
                                     clone_component);
    player::register_component_maker("UnityEngine.PlatformEffector2D", make_effector, clone_component);
    // Unity configures a joint it adds (AddComponent) at once, from where its bodies are then.
    player::register_component_maker("UnityEngine.SpringJoint2D", make_joint<ClassID::SpringJoint2D>, clone_component,
                                     on_joint_added);
    player::register_component_maker("UnityEngine.HingeJoint2D", make_joint<ClassID::HingeJoint2D>, clone_component,
                                     on_joint_added);
    player::register_component_maker("UnityEngine.RelativeJoint2D", make_joint<ClassID::RelativeJoint2D>,
                                     clone_component, on_joint_added);
    player::register_component_maker("UnityEngine.TargetJoint2D", make_joint<ClassID::TargetJoint2D>, clone_component,
                                     on_joint_added);
    return true;
}();

}  // namespace

Component* clone_component(const Component* src) {
    if (!src) return nullptr;
    if (auto* s = fast_object_cast<Rigidbody2D>(src)) {
        auto* d = new Rigidbody2D();
        d->body_type = s->body_type;
        d->simulated = s->simulated;
        d->use_full_kinematic_contacts = s->use_full_kinematic_contacts;
        d->use_auto_mass = s->use_auto_mass;
        d->mass = s->mass;
        d->linear_damping = s->linear_damping;
        d->angular_damping = s->angular_damping;
        d->gravity_scale = s->gravity_scale;
        d->material_id = s->material_id;
        d->include_layers = s->include_layers;
        d->exclude_layers = s->exclude_layers;
        d->interpolation = s->interpolation;
        d->sleep_mode = s->sleep_mode;
        d->collision_detection = s->collision_detection;
        d->constraints = s->constraints;
        d->velocity = body_velocity(const_cast<Rigidbody2D*>(s));
        d->angular_velocity = body_angular_velocity(const_cast<Rigidbody2D*>(s));
        d->inertia_override = s->inertia_override;
        d->center_of_mass_set = s->center_of_mass_set;
        d->center_of_mass = s->center_of_mass;
        return d;
    }
    if (auto* s = fast_object_cast<Collider2D>(src)) {
        auto* d = new Collider2D(s->class_id);
        d->enabled = s->enabled;
        d->density = s->density;
        d->material_id = s->material_id;
        d->include_layers = s->include_layers;
        d->exclude_layers = s->exclude_layers;
        d->layer_override_priority = s->layer_override_priority;
        d->force_send_layers = s->force_send_layers;
        d->force_receive_layers = s->force_receive_layers;
        d->contact_capture_layers = s->contact_capture_layers;
        d->callback_layers = s->callback_layers;
        d->is_trigger = s->is_trigger;
        d->used_by_effector = s->used_by_effector;
        d->composite_operation = s->composite_operation;
        d->composite_order = s->composite_order;
        d->offset = s->offset;
        d->size = s->size;
        d->edge_radius = s->edge_radius;
        d->radius = s->radius;
        d->direction = s->direction;
        d->paths = s->paths;
        d->points = s->points;
        d->use_adjacent_start = s->use_adjacent_start;
        d->use_adjacent_end = s->use_adjacent_end;
        d->adjacent_start = s->adjacent_start;
        d->adjacent_end = s->adjacent_end;
        d->auto_tiling = s->auto_tiling;
        d->use_delaunay_mesh = s->use_delaunay_mesh;
        return d;
    }
    if (auto* s = fast_object_cast<PlatformEffector2D>(src)) {
        auto* d = new PlatformEffector2D();
        d->enabled = s->enabled;
        d->use_collider_mask = s->use_collider_mask;
        d->collider_mask = s->collider_mask;
        d->rotational_offset = s->rotational_offset;
        d->use_one_way = s->use_one_way;
        d->use_one_way_grouping = s->use_one_way_grouping;
        d->surface_arc = s->surface_arc;
        d->use_side_friction = s->use_side_friction;
        d->use_side_bounce = s->use_side_bounce;
        d->side_arc = s->side_arc;
        return d;
    }
    if (auto* s = fast_object_cast<Joint2D>(src)) {
        auto* d = new Joint2D(s->class_id);
        d->enabled = s->enabled;
        d->enable_collision = s->enable_collision;
        d->connected_body_id = s->connected_body_id;  // the instantiating code remaps it into the clone
        d->break_force = s->break_force;
        d->break_torque = s->break_torque;
        d->break_action = s->break_action;
        d->auto_configure_connected_anchor = s->auto_configure_connected_anchor;
        d->anchor = s->anchor;
        d->connected_anchor = s->connected_anchor;
        d->auto_configure_distance = s->auto_configure_distance;
        d->distance = s->distance;
        d->damping_ratio = s->damping_ratio;
        d->frequency = s->frequency;
        d->use_connected_anchor = s->use_connected_anchor;
        d->use_motor = s->use_motor;
        d->motor_speed = s->motor_speed;
        d->motor_max_torque = s->motor_max_torque;
        d->use_limits = s->use_limits;
        d->limits_min = s->limits_min;
        d->limits_max = s->limits_max;
        d->target = s->target;
        d->auto_configure_target = s->auto_configure_target;
        d->max_force = s->max_force;
        d->max_torque = s->max_torque;
        d->correction_scale = s->correction_scale;
        d->auto_configure_offset = s->auto_configure_offset;
        d->linear_offset = s->linear_offset;
        d->angular_offset = s->angular_offset;
        return d;
    }
    return nullptr;
}

}  // namespace radical::physics2d
