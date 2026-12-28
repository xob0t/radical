#include "physics3d/world.h"

#include <algorithm>
#include <cmath>
#include <limits>

#include "assets/assets.h"
#include "core/log.h"
#include "player/player.h"
#include "render/objects.h"
#include "serialize/asset_db.h"
#include "serialize/classes.h"

namespace radical::physics3d {
namespace {

namespace ser = serialize;
namespace u = ser::unity;

struct MaterialData {
    static constexpr int32_t kClassId = 134;
    static const ser::FieldTable kFields;
    std::string name;
    Surface surface;
    int32_t legacy_friction = 0, legacy_bounce = 0;
};
const ser::Field kMaterialFields[] = {
    RADICAL_SER_FIELD_OPT(MaterialData, "m_Name", String, name),
    RADICAL_SER_FIELD_OPT(MaterialData, "dynamicFriction", F32, surface.dynamic_friction),
    RADICAL_SER_FIELD_OPT(MaterialData, "staticFriction", F32, surface.static_friction),
    RADICAL_SER_FIELD_OPT(MaterialData, "bounciness", F32, surface.bounciness),
    RADICAL_SER_FIELD_OPT(MaterialData, "frictionCombine", I32, legacy_friction),
    RADICAL_SER_FIELD_OPT(MaterialData, "bounceCombine", I32, legacy_bounce),
    // Unity 6 renamed the asset and serialized fields, retaining class ID 134.
    RADICAL_SER_FIELD_OPT(MaterialData, "m_DynamicFriction", F32, surface.dynamic_friction),
    RADICAL_SER_FIELD_OPT(MaterialData, "m_StaticFriction", F32, surface.static_friction),
    RADICAL_SER_FIELD_OPT(MaterialData, "m_Bounciness", F32, surface.bounciness),
    RADICAL_SER_FIELD_OPT(MaterialData, "m_FrictionCombine", I32, surface.friction_combine),
    RADICAL_SER_FIELD_OPT(MaterialData, "m_BounceCombine", I32, surface.bounce_combine),
};
const ser::FieldTable MaterialData::kFields{"PhysicMaterial", kMaterialFields, std::size(kMaterialFields)};

std::optional<Surface> decode_surface(const MaterialData& data) {
    auto s = data.surface;
    if (!std::isfinite(s.bounciness)) return {};
    // Unity 2020 assets can store +infinity for grip. Unity 6 writes the largest
    // finite float instead. Keep the contact response without passing infinity to PhysX.
    auto friction = [](float value) {
        return value > 0 ? std::min(value, std::numeric_limits<float>::max()) : 0.f;
    };
    s.static_friction = friction(s.static_friction);
    s.dynamic_friction = friction(s.dynamic_friction);
    s.bounciness = std::clamp(s.bounciness, 0.f, 1.f);
    // The unprefixed fields use PhysX order. Unity 6's m_ fields use managed enum order.
    auto legacy_mode = [](int32_t value) {
        if (value == 1) return Combine::Minimum;
        if (value == 2) return Combine::Multiply;
        return value == 3 ? Combine::Maximum : Combine::Average;
    };
    if (data.legacy_friction) s.friction_combine = legacy_mode(data.legacy_friction);
    if (data.legacy_bounce) s.bounce_combine = legacy_mode(data.legacy_bounce);
    return s;
}

Object* load_physics_material(ser::ObjectHandle h) {
    MaterialData d;
    if (!assets::db().load_into(h, MaterialData::kFields, &d)) return nullptr;
    auto* m = new PhysicsMaterial();
    m->managed_class = assets::engine_class(int32_t(ClassID::PhysicsMaterial));
    m->name = d.name;
    if (auto s = decode_surface(d)) m->surface = *s;
    assets::adopt(h, m);
    return m;
}

template<class Shape>
struct ColliderData {
    u::PPtr game_object, material;
    bool enabled = true;
    bool is_trigger = false;
    Shape shape;
};
struct MeshColliderData {
    u::PPtr game_object, mesh, material;
    bool enabled = true;
    bool is_trigger = false;
    bool convex = false;
    int32_t cooking_options = 0;
};
const ser::Field kMeshFields[] = {
    RADICAL_SER_STRUCT_OPT(MeshColliderData, "m_GameObject", game_object, &u::PPtr::kFields),
    RADICAL_SER_STRUCT_OPT(MeshColliderData, "m_Material", material, &u::PPtr::kFields),
    RADICAL_SER_FIELD_OPT(MeshColliderData, "m_Enabled", Bool, enabled),
    RADICAL_SER_FIELD_OPT(MeshColliderData, "m_IsTrigger", Bool, is_trigger),
    RADICAL_SER_FIELD_OPT(MeshColliderData, "m_Convex", Bool, convex),
    RADICAL_SER_FIELD_OPT(MeshColliderData, "m_CookingOptions", I32, cooking_options),
    RADICAL_SER_STRUCT_OPT(MeshColliderData, "m_Mesh", mesh, &u::PPtr::kFields),
};
const ser::FieldTable kMeshTable{"MeshCollider", kMeshFields, std::size(kMeshFields)};

Object* load_mesh_collider(ser::ObjectHandle h) {
    MeshColliderData d;
    if (!assets::db().load_into(h, kMeshTable, &d)) return nullptr;
    auto* c = new MeshCollider();
    c->managed_class = assets::engine_class(int32_t(c->class_id));
    c->enabled = d.enabled;
    c->is_trigger = d.is_trigger;
    c->convex = d.convex;
    c->cooking_options = d.cooking_options;
    c->material_id = load_material_id(h.file, d.material);
    assets::adopt(h, c);
    assets::attach_game_object(h, d.game_object);
    if (auto* mesh = fast_object_cast<render::Mesh>(assets::load(h.file, d.mesh))) c->mesh_id = mesh->instance_id;
    return c;
}

Component* clone_mesh_collider(const Component* src) {
    auto* s = fast_object_cast<MeshCollider>(src);
    if (!s) return nullptr;
    auto* c = new MeshCollider();
    c->enabled = s->enabled;
    c->is_trigger = s->is_trigger;
    c->convex = s->convex;
    c->cooking_options = s->cooking_options;
    c->mesh_id = s->mesh_id;
    c->material_id = s->material_id;
    c->material_instanced = false;
    return c;
}

using SphereData = ColliderData<SphereShape>;
const ser::Field kSphereFields[] = {
    RADICAL_SER_STRUCT_OPT(SphereData, "m_GameObject", game_object, &u::PPtr::kFields),
    RADICAL_SER_STRUCT_OPT(SphereData, "m_Material", material, &u::PPtr::kFields),
    RADICAL_SER_FIELD_OPT(SphereData, "m_Enabled", Bool, enabled),
    RADICAL_SER_FIELD_OPT(SphereData, "m_IsTrigger", Bool, is_trigger),
    RADICAL_SER_STRUCT_OPT(SphereData, "m_Center", shape.center, &u::Vector3::kFields),
    RADICAL_SER_FIELD_OPT(SphereData, "m_Radius", F32, shape.radius),
};
const ser::FieldTable kSphereTable{"SphereCollider", kSphereFields, std::size(kSphereFields)};

using CapsuleData = ColliderData<CapsuleShape>;
const ser::Field kCapsuleFields[] = {
    RADICAL_SER_STRUCT_OPT(CapsuleData, "m_GameObject", game_object, &u::PPtr::kFields),
    RADICAL_SER_STRUCT_OPT(CapsuleData, "m_Material", material, &u::PPtr::kFields),
    RADICAL_SER_FIELD_OPT(CapsuleData, "m_Enabled", Bool, enabled),
    RADICAL_SER_FIELD_OPT(CapsuleData, "m_IsTrigger", Bool, is_trigger),
    RADICAL_SER_STRUCT_OPT(CapsuleData, "m_Center", shape.center, &u::Vector3::kFields),
    RADICAL_SER_FIELD_OPT(CapsuleData, "m_Radius", F32, shape.radius),
    RADICAL_SER_FIELD_OPT(CapsuleData, "m_Height", F32, shape.height),
    RADICAL_SER_FIELD_OPT(CapsuleData, "m_Direction", I32, shape.direction),
};
const ser::FieldTable kCapsuleTable{"CapsuleCollider", kCapsuleFields, std::size(kCapsuleFields)};

template<class Collider, const ser::FieldTable& table>
Object* load_collider(ser::ObjectHandle h) {
    ColliderData<decltype(Collider::shape)> d;
    if (!assets::db().load_into(h, table, &d)) return nullptr;
    auto* c = new Collider();
    c->managed_class = assets::engine_class(int32_t(c->class_id));
    c->enabled = d.enabled;
    c->is_trigger = d.is_trigger;
    c->shape = d.shape;
    c->material_id = load_material_id(h.file, d.material);
    assets::adopt(h, c);
    assets::attach_game_object(h, d.game_object);
    return c;
}

template<class Collider>
Component* clone_collider(const Component* src) {
    auto* s = fast_object_cast<Collider>(src);
    if (!s) return nullptr;
    auto* c = new Collider();
    c->enabled = s->enabled;
    c->is_trigger = s->is_trigger;
    c->shape = s->shape;
    c->material_id = s->material_id;
    c->material_instanced = false;
    return c;
}

struct ControllerData {
    u::PPtr game_object;
    bool enabled = true;
    ControllerShape shape;
};
const ser::Field kControllerFields[] = {
    RADICAL_SER_STRUCT_OPT(ControllerData, "m_GameObject", game_object, &u::PPtr::kFields),
    RADICAL_SER_FIELD_OPT(ControllerData, "m_Enabled", Bool, enabled),
    RADICAL_SER_STRUCT_OPT(ControllerData, "m_Center", shape.center, &u::Vector3::kFields),
    RADICAL_SER_FIELD_OPT(ControllerData, "m_Radius", F32, shape.radius),
    RADICAL_SER_FIELD_OPT(ControllerData, "m_Height", F32, shape.height),
    RADICAL_SER_FIELD_OPT(ControllerData, "m_SlopeLimit", F32, shape.slope_limit),
    RADICAL_SER_FIELD_OPT(ControllerData, "m_StepOffset", F32, shape.step_offset),
    RADICAL_SER_FIELD_OPT(ControllerData, "m_SkinWidth", F32, shape.skin_width),
    RADICAL_SER_FIELD_OPT(ControllerData, "m_MinMoveDistance", F32, shape.min_move_distance),
};
const ser::FieldTable kControllerTable{"CharacterController", kControllerFields, std::size(kControllerFields)};

Object* load_controller(ser::ObjectHandle h) {
    ControllerData d;
    if (!assets::db().load_into(h, kControllerTable, &d)) return nullptr;
    auto* c = new CharacterController();
    c->managed_class = assets::engine_class(int32_t(ClassID::CharacterController));
    c->enabled = d.enabled;
    c->shape = d.shape;
    assets::adopt(h, c);
    assets::attach_game_object(h, d.game_object);
    return c;
}

Component* make_controller() { return new CharacterController(); }

Component* clone_controller(const Component* src) {
    auto* s = fast_object_cast<CharacterController>(src);
    if (!s) return nullptr;
    auto* c = new CharacterController();
    c->enabled = s->enabled;
    c->shape = s->shape;
    return c;
}

const bool g_registered = [] {
    assets::register_factory(ClassID::PhysicsMaterial, load_physics_material);
    assets::register_factory(ClassID::MeshCollider, load_mesh_collider);
    player::register_component_maker("UnityEngine.MeshCollider", []() -> Component* { return new MeshCollider(); },
                                     clone_mesh_collider);
    assets::register_factory(ClassID::SphereCollider, load_collider<SphereCollider, kSphereTable>);
    player::register_component_maker("UnityEngine.SphereCollider", []() -> Component* { return new SphereCollider(); },
                                     clone_collider<SphereCollider>);
    assets::register_factory(ClassID::CapsuleCollider, load_collider<CapsuleCollider, kCapsuleTable>);
    player::register_component_maker("UnityEngine.CapsuleCollider", []() -> Component* { return new CapsuleCollider(); },
                                     clone_collider<CapsuleCollider>);
    assets::register_factory(ClassID::CharacterController, load_controller);
    player::register_component_maker("UnityEngine.CharacterController", make_controller, clone_controller);
    return true;
}();

using Matrix = std::vector<uint32_t>;
struct ManagerData {
    float contact_offset = 0, bounce_threshold = -1, max_depenetration_velocity = 0;
    float max_angular_speed = -1, sleep_threshold = -1;
    int32_t iterations = Dynamics{}.iterations, velocity_iterations = Dynamics{}.velocity_iterations;
    u::Vector3 gravity{0, -9.81f, 0};
    Matrix matrix;
    bool queries_hit_triggers = true;
    bool queries_hit_backfaces = false;
    bool enable_adaptive_force = false;
    bool enable_enhanced_determinism = false;
    int32_t contacts_generation = 1;  // 0 = Legacy SAT, 1 = PCM
    int32_t friction_type = 0;        // 0 = Patch, 1 = OneDirectional, 2 = TwoDirectional
    int32_t solver_type = 0;          // 0 = PGS, 1 = TGS
    bool auto_sync_transforms = false;
    u::PPtr default_material;
};
const ser::Field kRow[] = {{"", ser::FieldKind::U32, 0}};
const ser::FieldTable kRowTable{"unsigned int", kRow, 1};
const ser::ArrayOps kMatrix{&kRowTable, ser::vec_resize<Matrix>, ser::vec_at<Matrix>};
const ser::Field kManagerFields[] = {
    RADICAL_SER_FIELD_OPT(ManagerData, "m_DefaultContactOffset", F32, contact_offset),
    RADICAL_SER_FIELD_OPT(ManagerData, "m_BounceThreshold", F32, bounce_threshold),
    RADICAL_SER_FIELD_OPT(ManagerData, "m_DefaultMaxDepenetrationVelocity", F32, max_depenetration_velocity),
    RADICAL_SER_FIELD_OPT(ManagerData, "m_DefaultMaxAngularSpeed", F32, max_angular_speed),
    RADICAL_SER_FIELD_OPT(ManagerData, "m_SleepThreshold", F32, sleep_threshold),
    RADICAL_SER_FIELD_OPT(ManagerData, "m_DefaultSolverIterations", I32, iterations),
    RADICAL_SER_FIELD_OPT(ManagerData, "m_DefaultSolverVelocityIterations", I32, velocity_iterations),
    RADICAL_SER_STRUCT_OPT(ManagerData, "m_Gravity", gravity, &u::Vector3::kFields),
    RADICAL_SER_FIELD_OPT(ManagerData, "m_QueriesHitBackfaces", Bool, queries_hit_backfaces),
    RADICAL_SER_FIELD_OPT(ManagerData, "m_QueriesHitTriggers", Bool, queries_hit_triggers),
    RADICAL_SER_FIELD_OPT(ManagerData, "m_EnableAdaptiveForce", Bool, enable_adaptive_force),
    RADICAL_SER_FIELD_OPT(ManagerData, "m_ContactsGeneration", I32, contacts_generation),
    RADICAL_SER_FIELD_OPT(ManagerData, "m_AutoSyncTransforms", Bool, auto_sync_transforms),
    RADICAL_SER_FIELD_OPT(ManagerData, "m_FrictionType", I32, friction_type),
    RADICAL_SER_FIELD_OPT(ManagerData, "m_EnableEnhancedDeterminism", Bool, enable_enhanced_determinism),
    RADICAL_SER_FIELD_OPT(ManagerData, "m_SolverType", I32, solver_type),
    RADICAL_SER_ARRAY_OPT(ManagerData, "m_LayerCollisionMatrix", matrix, &kMatrix),
    RADICAL_SER_STRUCT_OPT(ManagerData, "m_DefaultMaterial", default_material, &u::PPtr::kFields),
};
const ser::FieldTable kManagerTable{"PhysicsManager", kManagerFields, std::size(kManagerFields)};

}  // namespace

std::optional<Surface> load_surface(ser::SerializedFile* file, const u::PPtr& material) {
    if (material.null()) return {};
    auto* data = assets::db().get<MaterialData>(file, material);
    if (!data) return {};
    // Copy the five values so a prefab or clone may outlive the serialized file's object table.
    return decode_surface(*data);
}

int32_t load_material_id(ser::SerializedFile* file, const u::PPtr& material) {
    if (material.null()) return 0;
    if (auto* pm = fast_object_cast<PhysicsMaterial>(assets::load(file, material))) return pm->instance_id;
    return 0;
}

Settings load_settings() {
    Settings result;
    auto* ggm = assets::is_open() ? assets::db().file("globalgamemanagers") : nullptr;
    if (!ggm) return result;
    for (const auto& o : ggm->objects()) {
        if (ggm->object_class_id(o) != 55) continue;  // PhysicsManager
        ManagerData d;
        if (!assets::db().load_into(ser::ObjectHandle{ggm, &o}, kManagerTable, &d)) {
            RWARN("physics3d", "Could not read PhysicsManager, using defaults");
            break;
        }
        if (d.contact_offset > 0 && std::isfinite(d.contact_offset)) result.contact_offset = d.contact_offset;
        if (d.bounce_threshold >= 0 && std::isfinite(d.bounce_threshold)) result.bounce_threshold = d.bounce_threshold;
        auto& body = result.body_defaults;
        if (d.max_depenetration_velocity > 0 && std::isfinite(d.max_depenetration_velocity))
            body.max_depenetration_velocity = d.max_depenetration_velocity;
        if (d.max_angular_speed >= 0 && std::isfinite(d.max_angular_speed))
            body.max_angular_velocity = d.max_angular_speed;
        if (d.sleep_threshold >= 0 && std::isfinite(d.sleep_threshold)) body.sleep_threshold = d.sleep_threshold;
        body.iterations = std::clamp(d.iterations, 1, 255);
        body.velocity_iterations = std::clamp(d.velocity_iterations, 1, 255);
        result.queries_hit_triggers = d.queries_hit_triggers;
        result.queries_hit_backfaces = d.queries_hit_backfaces;
        result.auto_sync_transforms = d.auto_sync_transforms;
        result.scene_options.enable_pcm = (d.contacts_generation != 0);
        result.scene_options.enable_adaptive_force = d.enable_adaptive_force;
        result.scene_options.enable_enhanced_determinism = d.enable_enhanced_determinism;
        result.scene_options.friction_type = (d.friction_type == 1)
            ? FrictionType::OneDirectional
            : (d.friction_type == 2 ? FrictionType::TwoDirectional : FrictionType::Patch);
        result.scene_options.solver_type = (d.solver_type == 1) ? SolverType::TGS : SolverType::PGS;
        result.gravity = {d.gravity.x, d.gravity.y, d.gravity.z};
        std::copy_n(d.matrix.begin(), std::min(d.matrix.size(), result.layers.size()), result.layers.begin());
        result.default_material_id = load_material_id(ggm, d.default_material);
        if (auto* pm = physics_material(result.default_material_id)) result.default_material = pm->surface;
        else if (auto m = load_surface(ggm, d.default_material)) result.default_material = *m;
        break;
    }
    return result;
}

}  // namespace radical::physics3d
