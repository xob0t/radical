// Unity's shared 3D physics scene. The PC player only links this with RADICAL_PHYSICS3D.
#pragma once

#include <array>

#include "core/object.h"
#include "physics3d/scene.h"

namespace radical::physics3d {

void clear_ignored_collisions(uint32_t collider_serial);

class PhysicsMaterial final : public Object {
public:
    PhysicsMaterial() : Object(ClassID::PhysicsMaterial, DeferRegister{}) { register_object(); }
    ~PhysicsMaterial() override { begin_destroy(); }

    Surface surface{};
};

PhysicsMaterial* physics_material(int32_t id);
int32_t load_material_id(serialize::SerializedFile* file, const serialize::unity::PPtr& material);
Surface surface_of(int32_t material_id);
void note_material_changed(const PhysicsMaterial* m);

class MeshCollider final : public Behaviour {
public:
    MeshCollider() : Behaviour(ClassID::MeshCollider, DeferRegister{}) { register_object(); }
    ~MeshCollider() override {
        clear_ignored_collisions(creation);
        begin_destroy();
    }
    void on_retire() override {
        clear_ignored_collisions(creation);
        Behaviour::on_retire();
    }

    // Unity 2020.3 default MeshCollider.cookingOptions for runtime-created components:
    // CookForFasterSimulation | EnableMeshCleaning | WeldColocatedVertices | UseFastMidphase (30).
    // Older serialized assets without m_CookingOptions still load as 0 in load.cpp.
    static constexpr int32_t kDefaultCookingOptions = (1 << 1) | (1 << 2) | (1 << 3) | (1 << 4);
    int32_t cooking_options = kDefaultCookingOptions;
    bool fast_midphase() const { return (cooking_options & (1 << 4)) != 0; }

    int32_t mesh_id = 0;
    bool convex = false;
    bool is_trigger = false;
    int32_t material_id = 0;
    bool material_instanced = false;
    mutable uint32_t physics3d_slot_ = ~0u;
    mutable uint32_t physics3d_convex_slot_ = ~0u;
};

struct SphereShape {
    Vector3 center{};
    float radius = 0.5f;
};

class SphereCollider final : public Behaviour {
public:
    SphereCollider() : Behaviour(ClassID::SphereCollider, DeferRegister{}) { register_object(); }
    ~SphereCollider() override {
        clear_ignored_collisions(creation);
        begin_destroy();
    }
    void on_retire() override {
        clear_ignored_collisions(creation);
        Behaviour::on_retire();
    }

    bool is_trigger = false;
    SphereShape shape;
    int32_t material_id = 0;
    bool material_instanced = false;
    mutable uint32_t physics3d_slot_ = ~0u;
};

float scaled_radius(const SphereShape& shape, Vector3 scale);
bool* trigger_flag(Object* collider);

struct CapsuleShape {
    Vector3 center{};
    float radius = 0.5f;
    float height = 2;
    int32_t direction = 1;  // X, Y, Z
};

class CapsuleCollider final : public Behaviour {
public:
    CapsuleCollider() : Behaviour(ClassID::CapsuleCollider, DeferRegister{}) { register_object(); }
    ~CapsuleCollider() override {
        clear_ignored_collisions(creation);
        begin_destroy();
    }
    void on_retire() override {
        clear_ignored_collisions(creation);
        Behaviour::on_retire();
    }

    bool is_trigger = false;
    CapsuleShape shape;
    int32_t material_id = 0;
    bool material_instanced = false;
    mutable uint32_t physics3d_slot_ = ~0u;
};

struct CapsuleGeometry {
    float radius, half_segment;
    Quaternion rotation;  // scene capsule Y to the selected local axis
};
CapsuleGeometry scaled_capsule(const CapsuleShape& shape, Vector3 scale);

struct ControllerShape {
    Vector3 center{};
    float height = 2;
    float radius = 0.5f;
    float slope_limit = 45;
    float step_offset = 0.3f;
    float skin_width = 0.08f;
    float min_move_distance = 0;
};

class CharacterController final : public Behaviour {
public:
    CharacterController() : Behaviour(ClassID::CharacterController, DeferRegister{}) { register_object(); }
    ~CharacterController() override {
        clear_ignored_collisions(creation);
        begin_destroy();
    }
    void on_retire() override {
        clear_ignored_collisions(creation);
        Behaviour::on_retire();
    }

    ControllerShape shape;
    int32_t collision_flags = 0;  // the last Move, never copied to a clone
    Vector3 velocity{};  // world displacement of the last Move per scaled second
};

struct Settings {
    float contact_offset = kDefaultContactOffset;
    float bounce_threshold = kDefaultBounceThreshold;
    Dynamics body_defaults;
    Vector3 gravity{0, -9.81f, 0};
    std::array<uint32_t, 32> layers;
    bool queries_hit_triggers = true;
    bool queries_hit_backfaces = false;
    bool auto_sync_transforms = false;
    SceneOptions scene_options{};
    Surface default_material{};
    int32_t default_material_id = 0;
    Settings() { layers.fill(~0u); }
};

Settings load_settings();
Settings& settings();
void set_gravity(Vector3 gravity);
void set_bounce_threshold(float threshold);
void set_ignore_collision(Behaviour* a, Behaviour* b, bool ignore);
bool get_ignore_collision(const Behaviour* a, const Behaviour* b);
size_t ignored_pair_count_for_test();
// Records relative order only. The next normal sync decides what has left the scene.
void note_disabled(const Component* c);
void note_disabled(const GameObject* go);
void note_destroyed_hierarchy(const GameObject* root);
// Called when a Behaviour's enabled state flips or a 3D physics property is mutated through bindings.
void note_state_changed(const Component* c);
// Records a dynamics-property change on a single Rigidbody without forcing a full scene sync on queries
// or scanning unrelated colliders on the next fixed step.
void note_body_dirty(class Rigidbody* rb);
// Records a CharacterJoint property/connection change without forcing a full collider rescan.
void note_joints_dirty();
void mark_dirty();
// Marks runtime Rigidbody state (velocity, force, sleep, MovePosition/MoveRotation) without
// forcing a full structural collider walk on queries or fixed steps.
void mark_body_state_dirty(const Rigidbody& rb, bool dynamic_move = false);
uint64_t rigidbody_activity_epoch();
uint64_t joint_activity_epoch();
void sync_transforms();
void sync_transforms_if_needed();
const Scene* query_scene();
const Scene* query_scene(uint32_t layer_mask);
struct SyncStats {
    uint64_t full_syncs = 0;
    uint64_t dirty_syncs = 0;
    uint64_t dirty_visits = 0;
    uint64_t step_body_visits = 0;
    uint64_t sim_steps = 0;
    uint64_t trigger_evals = 0;
    uint64_t listener_events = 0;
    uint64_t hull_prunes = 0;
    uint64_t overlapped_2d_steps = 0;
};
SyncStats sync_stats_for_test();
void reset_sync_stats_for_test();
size_t hull_cache_size_for_test();
int32_t collider_instance_id(const Hit& hit);
Il2CppObject* collision_argument(const ContactReport& report, bool flip, Behaviour* self,
                                 Behaviour* other, Component* other_body);
// ConstantForce participates in ScriptRunBehaviourFixedUpdate, before the later PhysX step.
bool prepare_constant_forces();
void apply_constant_forces();
void reset_interpolation();
void interpolate(float fraction);
void fixed_update(float seconds);
// Split FixedUpdate entry points for overlapping async PxScene::simulate() on a background
// worker with disjoint Physics2D simulation on the main thread. fixed_update_begin() returns
// true ONLY when an async PhysX step is in flight and fixed_update_finish() must be called.
bool fixed_update_begin(float seconds, bool allow_overlap_2d = false);
void fixed_update_finish();
int32_t move(CharacterController* controller, Vector3 displacement);
void shutdown();

}  // namespace radical::physics3d

namespace radical {
RADICAL_OBJECT_CAST_CLASS_ID(physics3d::PhysicsMaterial, ClassID::PhysicsMaterial);
RADICAL_OBJECT_CAST_CLASS_ID(physics3d::MeshCollider, ClassID::MeshCollider);
RADICAL_OBJECT_CAST_CLASS_ID(physics3d::SphereCollider, ClassID::SphereCollider);
RADICAL_OBJECT_CAST_CLASS_ID(physics3d::CapsuleCollider, ClassID::CapsuleCollider);
RADICAL_OBJECT_CAST_CLASS_ID(physics3d::CharacterController, ClassID::CharacterController);
}
