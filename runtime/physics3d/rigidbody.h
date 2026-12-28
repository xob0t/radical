// Unity Rigidbody components and their scene-local actors.
#pragma once

#include <unordered_map>

#include "core/object.h"
#include "physics3d/scene.h"

namespace radical::physics3d {

class ConstantForce final : public Behaviour {
public:
    ConstantForce() : Behaviour(ClassID::ConstantForce, DeferRegister{}) { register_object(); }
    ~ConstantForce() override { begin_destroy(); }

    struct Values {
        Vector3 force{}, relative_force{}, torque{}, relative_torque{};
    } values;
    std::optional<uint32_t> fixed_activation;  // GameObject activation at the start of FixedUpdate
};

class Rigidbody final : public Component {
public:
    explicit Rigidbody(const Dynamics& authored = {});
    ~Rigidbody() override { begin_destroy(); }
    // Runtime factories route post-creation writes through bindings and Rigidbody methods.
    // Native callers constructing bodies directly may also edit the fields between steps.
    static Rigidbody* create_managed(const Dynamics& authored = {});

    Dynamics dynamics;
    int32_t interpolation = 0;
    bool detect_collisions = true;
    Velocity velocity;
    Forces forces;
    bool sleeping = false;
    bool sleep_changed = false;
    // Per-flush pose-sync dedup (top 30 bits = flush stamp, bottom 2 bits = flags).
    uint32_t sync_visit_ = 0;
    std::optional<Vector3> move_position;
    std::optional<Quaternion> move_rotation;
    // Cached pointer into Rigidbodies::actors_ (validated by sync_epoch_).
    mutable void* sync_entry_ = nullptr;
    mutable uint64_t sync_epoch_ = 0;

    Transform* transform() const { return game_object ? game_object->transform() : nullptr; }
    Pose pose() const;
    Pose query_pose() const;
    MassProperties mass_properties() const;
    Vector3 world_center_of_mass() const;
    void prepare_teleport();
    void set_sleeping(bool sleep);
    void set_detect_collisions(bool enabled);
    void set_constraints(int32_t flags);
    void add_force(ForceMode mode, Vector3 force, Vector3 torque = {}, const Vector3* position = nullptr);
    void add_explosion_force(float explosion_force, Vector3 explosion_position, float explosion_radius,
                             float upwards_modifier, ForceMode mode);

private:
    friend class Rigidbodies;
    bool notified_writes_ = false;
    bool pose_targeted_ = false;  // already has its own interpolated world target
    uint32_t registry_slot_ = ~0u;  // position in the last Rigidbody class snapshot, including inactive bodies
    unsigned active_depth_ = 0;  // valid while in the current active_bodies() cache
    Rigidbody* first_child_ = nullptr;  // same lifetime, skipping non-Rigidbody links
    Rigidbody* next_sibling_ = nullptr;
};

// Includes colliders on child objects up to the next Rigidbody.
Rigidbody* attached_rigidbody(Transform* t);

class Rigidbodies {
public:
    Rigidbodies();
    ~Rigidbodies();
    Rigidbodies(const Rigidbodies&) = delete;
    Rigidbodies& operator=(const Rigidbodies&) = delete;
    Rigidbodies(Rigidbodies&&) = default;
    Rigidbodies& operator=(Rigidbodies&&) = default;

    bool empty() const;
    bool generation_changed() const;
    BodyId id(const Rigidbody* rb) const;
    struct RootAttachCache {
        void* entry = nullptr;
        const Transform* root = nullptr;
        Vector3 root_pos{};
        Quaternion inv_root_rot{0, 0, 0, 1};
        Vector3 root_scale{1, 1, 1};
    };
    struct SubtreeColliderRef {
        Component* comp = nullptr;
        Transform* tr = nullptr;
        GameObject* go = nullptr;
        ClassID class_id = ClassID::Object;
        uint32_t comp_creation = 0;
        bool go_trigger_listen = false;
        bool owner_synced = false;
        // Per-item cached attachment & body-relative pose (valid while rel_tver, root_geom_epoch,
        // collider params, layer, mask, trigger, material, and trigger_listen are unchanged).
        uint64_t cached_rel_tver = ~uint64_t(0);
        uint64_t cached_root_geom_epoch = 0;
        Vector3 cached_center{};
        Vector3 cached_params{};
        int32_t cached_direction = 0;
        int32_t cached_material_id = 0;
        bool cached_has_part = false;
        bool cached_geometry_ok = false;
        Attachment cached_part{};
        Pose cached_rel{};
    };
    struct SubtreeCache {
        bool valid = false;
        bool has_nested_rb_or_cc = false;
        const Transform* root = nullptr;
        uint32_t root_subtree_ver = 0;
        uint64_t global_structure_epoch = 0;
        uint64_t reparent_epoch = 0;
        uint64_t retire_epoch = 0;
        uint64_t contact_listen_epoch = 0;
        uint64_t colliders_reset_epoch = 0;
        uint64_t box_cgen = 0;
        uint64_t sphere_cgen = 0;
        uint64_t capsule_cgen = 0;
        uint64_t mesh_cgen = 0;
        uint64_t rb_cgen = 0;
        uint64_t rb_act_epoch = 0;
        uint64_t cc_cgen = 0;
        uint64_t cc_act_epoch = 0;
        uint64_t cached_root_chain_tver = ~uint64_t(0);
        uint64_t root_geom_epoch = 1;
        Vector3 cached_root_scale{1, 1, 1};
        Vector3 cached_root_local_scale{1, 1, 1};
        bool cached_root_uniform_anc = false;
        std::vector<SubtreeColliderRef> items;
    };
    void prepare_root_attach_cache(Rigidbody* rb, RootAttachCache& cache);
    SubtreeCache* subtree_cache(const RootAttachCache& cache);
    void invalidate_subtree_cache(Rigidbody* rb);
    bool can_fast_dirty_child_shape(const Rigidbody& rb, uint64_t global_struct, uint64_t reparent,
                                    uint64_t retire, uint64_t contact_listen, uint64_t col_reset,
                                    uint64_t box_cgen, uint64_t sphere_cgen, uint64_t capsule_cgen,
                                    uint64_t mesh_cgen, uint64_t rb_cgen, uint64_t rb_act_epoch,
                                    uint64_t cc_cgen, uint64_t cc_act_epoch) const;
    void clear_pending(const RootAttachCache& cache);
    void attach_cached(const RootAttachCache& cache, Transform* t, const Attachment& part, const Pose& rel);
    void attach_precomputed(const RootAttachCache& cache, Transform* t, Attachment part,
                            Vector3 child_world_center, Quaternion child_world_rot,
                            Attachment* out_part = nullptr, Pose* out_rel = nullptr);
    void attach(Rigidbody* rb, Transform* t, Attachment part, const Vector3* known_root_scale = nullptr,
                const RootAttachCache* root_cache = nullptr);
    Vector3 root_scale(const Rigidbody& rb, uint64_t transform_ver) const;
    Vector3 collider_scale(const Rigidbody& rb, uint64_t transform_ver) const;
    BodyId synced_dynamic(const Rigidbody& rb) const;
    bool synced_mass_properties(const Rigidbody& rb) const;
    void sync(Scene& scene, bool simulate, class RemovalBatch& removals);
    // Incremental simulation-step sync when no structural collider/body changes occurred.
    // Returns false if any active body requires a full structural sync_world(true).
    bool sync_step(Scene& scene, uint64_t& visits);
    void queue_step(const Rigidbody& rb);
    void invalidate_step_slots();
    // Flushes pending non-kinematic MovePosition/MoveRotation targets before a scene query.
    void flush_dynamic_moves(Scene& scene);
    struct KnownAffine {
        Pose pose{};
        Vector3 wx{1, 0, 0}, wy{0, 1, 0}, wz{0, 0, 1};
        uint64_t tver = 0;
    };
    // Incremental pose-only sync for a dirty Rigidbody whose scale and child colliders did not change.
    // When known_uniform_anc_pose is provided, every strict ancestor has near-uniform scale with
    // cumulative product known_anc_scale, and known_tver is the max transform_version along the
    // ancestor chain including rb->transform().
    // When known_affine is provided, top-down affine propagation already computed the world pose and
    // world-space linear basis (wx/wy/wz), avoiding bottom-up walks and upfront basis rotations.
    // Returns false if the caller must collect this body's subtree colliders and call sync_one().
    bool sync_pose(Scene& scene, Rigidbody* rb, bool force_shear_risk = false,
                   const Pose* known_uniform_anc_pose = nullptr, uint64_t known_tver = 0,
                   const Vector3* known_anc_scale = nullptr,
                   const KnownAffine* known_affine = nullptr,
                   bool defer_unqueryable = true);
    // Updates trigger_listen hint on all synced shapes of rb (or one specific collider shape) in-place.
    // Returns true if any shape transitioned from false -> true, and sets *already_stepped when the actor
    // existed before the latest fixed step.
    bool enable_trigger_listen(Scene& scene, const Rigidbody& rb, uint32_t collider_only = 0,
                               bool* already_stepped = nullptr);
    void note_fixed_step() { ++fixed_step_count_; }
    // Bitmask of Unity layers (0..31) currently queryable on this Rigidbody's synced actor.
    uint32_t query_layer_mask(const Rigidbody& rb) const;
    // True if rb is unsynced or has at least one collider on a strict descendant Transform.
    bool has_child_colliders(const Rigidbody& rb) const;
    bool is_pose_dirty(const Rigidbody& rb) const;
    bool is_pose_current(const Rigidbody& rb) const;
    // Incremental full sync for one Rigidbody after the caller has populated its pending attachments.
    // Returns true if the actor's BodyId or lossy_scale changed (callers may need to re-sync joints).
    bool sync_one(Scene& scene, Rigidbody* rb, bool simulate, bool mark_seen = true,
                  bool* convex_dropped = nullptr);
    bool remove_one(uint32_t creation, class RemovalBatch& removals, bool* convex_dropped = nullptr);
    void refresh_generation();
    void sync_detection(Scene& scene, const Rigidbody& rb);
    void write_back(const Scene& scene, bool stepped = true);
    // True when write_back() still has interpolation history or displayed poses to maintain
    // even if Scene::step() was skipped (e.g. interpolated kinematic bodies).
    bool needs_write_back_without_step() const;
    Pose pose(const Rigidbody& rb, bool synchronized = false) const;
    void prepare_teleport(Rigidbody& rb);
    void interpolate(float fraction);
    void reset_interpolation();

private:
    struct Entry {
        // Hot per-step fields packed into the first cache lines (sync_step / sync_pose / write_back).
        BodyId id = no_body;
        uint32_t query_layer_mask = 0;
        uint32_t slot_idx = ~0u;
        DynamicHandle handle{};
        uint64_t transform_ver = ~uint64_t(0);
        bool pose_dirty = false;
        bool teleport_dirty = false;
        bool displayed = false;
        bool wb_queued = false;
        bool step_queued = false;
        bool detect_collisions = true;
        bool shear_sensitive = false;
        bool pending_shear_sensitive = false;
        bool has_child_colliders = false;
        bool pending_has_child_colliders = false;
        bool anc_non_uniform = false;
        bool seen = false;
        uint8_t contact_listen = kContactListenAll;
        Dynamics dynamics;
        Velocity velocity;
        std::optional<Pose> previous;
        Pose transform;  // last Transform readback, including parent-space rounding
        Pose fixed;      // simulation pose before presentation
        Vector3 own_local_scale{1, 1, 1};
        Vector3 anc_scale_prod{1, 1, 1};
        Vector3 lossy_scale{1, 1, 1};
        // Cold / structural fields:
        // The actor scale above may predate the current pose (writeback and
        // interpolation). Only share exact samples for the same hierarchy version.
        mutable uint64_t sampled_scale_ver = ~uint64_t(0);
        mutable Vector3 sampled_scale{};
        Vector3 sample_scale(const Transform& t, uint64_t version) const {
            if (sampled_scale_ver != version) {
                sampled_scale = t.lossy_scale();
                sampled_scale_ver = version;
            }
            return sampled_scale;
        }
        Vector3 basis_x{1, 0, 0}, basis_y{0, 1, 0}, basis_z{0, 0, 1};
        uint64_t created_step = 0;
        Pose simulation_pose(Pose current) const;
        std::vector<Attachment> shapes, pending;
        std::vector<Pose> relative_poses, pending_relative;
        SubtreeCache subtree_cache;
        void update_query_layer_mask() {
            uint32_t m = 0;
            if (id && detect_collisions) {
                for (const auto& s : shapes)
                    if (s.layer < 32) m |= (1u << s.layer);
            }
            query_layer_mask = m;
        }
    };
    struct PoseTarget {
        unsigned depth;
        Rigidbody* rb;
        Transform* t;
        Entry* entry;
        Pose pose;
        bool suppress_dirty;
    };
    struct BodyRef {
        Rigidbody* ptr = nullptr;
        int32_t instance_id = 0;
        uint32_t creation = 0;
        uint64_t flush_epoch = 0;
    };
    struct StepSlot {
        Rigidbody* rb = nullptr;
        Entry* entry = nullptr;
        BodyId id = no_body;
    };
    struct WriteBackItem {
        unsigned depth;
        Rigidbody* rb;
        Entry* entry;
    };
    bool has_history_ = false;
    bool presenting_ = false;
    bool any_interpolated_ = false;
    bool step_slots_valid_ = false;
    uint64_t synced_class_gen_ = ~uint64_t(0);
    uint64_t slot_class_gen_ = 0;
    uint64_t slot_activity_ = 0;
    uint64_t slot_reparent_ = 0;
    size_t occupied_slots_ = 0;
    uint64_t active_class_gen_ = ~uint64_t(0);
    uint64_t active_epoch_ = ~uint64_t(0);
    uint64_t active_reparent_gen_ = ~uint64_t(0);
    std::vector<Rigidbody*> active_cache_;
    bool has_nested_ = false;
    std::vector<Rigidbody*> descendants_;  // scratch for interpolation, only affected subtrees
    std::vector<Transform*> pose_stack_;
    std::vector<StepSlot> step_slots_;
    std::vector<uint32_t> step_work_;
    bool step_work_unsorted_ = false;
    std::vector<uint32_t> body_id_to_slot_;
    std::vector<uint32_t> wb_slots_;
    std::vector<WriteBackItem> wb_order_;
    std::vector<PoseTarget> pose_targets_;
    std::vector<BodyRef> interp_bodies_;
    std::vector<BodyRef> displayed_bodies_;
    bool active_cache_current() const;
    const std::vector<Rigidbody*>& active_bodies();
    void ensure_step_slots();
    bool bind_step_slot(Rigidbody& rb, Entry& entry);
    void release_step_slot(Entry& entry);
    void order_step_work();
    void mark_wb_slot(uint32_t idx);
    void mark_wb_entry(Entry& entry);
    void queue_step_entry(Entry& entry);
    void collect_pose_descendants(bool cached);
    void apply_poses(bool restore, float fraction);
    Entry* find_entry(const Rigidbody& rb);
    const Entry* find_entry(const Rigidbody& rb) const;
    Entry& get_or_create_entry(const Rigidbody& rb);
    void bump_entry_epoch();
    uint64_t entry_epoch_ = 0;
    uint64_t fixed_step_count_ = 0;
    std::unordered_map<uint32_t, Entry> actors_;  // component creation serials, never raw pointers
};

}  // namespace radical::physics3d

namespace radical {
RADICAL_OBJECT_CAST_CLASS_ID(physics3d::ConstantForce, ClassID::ConstantForce);
RADICAL_OBJECT_CAST_CLASS_ID(physics3d::Rigidbody, ClassID::Rigidbody);
}
