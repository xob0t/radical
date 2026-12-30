#include "physics3d/world.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>
#include <unordered_map>
#include <unordered_set>

#include "bindings/box_collider.h"
#include "core/class_cache.h"
#include "core/frame_workers.h"
#include "core/log.h"
#include "core/profile.h"
#include "core/unity_math.h"
#include "physics3d/character_joint.h"
#include "physics3d/remove_missing.h"
#include "physics3d/rigidbody.h"
#include "physics3d/scene.h"
#include "player/active.h"
#include "player/player.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "scripting/managed.h"

namespace radical::physics3d {

float scaled_radius(const SphereShape& shape, Vector3 scale) {
    return shape.radius * std::max({std::abs(scale.x), std::abs(scale.y), std::abs(scale.z)});
}

bool* trigger_flag(Object* obj) {
    if (auto* c = fast_object_cast<MeshCollider>(obj)) return &c->is_trigger;
    if (auto* c = fast_object_cast<BoxCollider>(obj)) return &c->is_trigger;
    if (auto* c = fast_object_cast<SphereCollider>(obj)) return &c->is_trigger;
    if (auto* c = fast_object_cast<CapsuleCollider>(obj)) return &c->is_trigger;
    return nullptr;
}

PhysicsMaterial* physics_material(int32_t id) {
    if (!id) return nullptr;
    auto* m = fast_object_cast<PhysicsMaterial>(find_object(id));
    return m && !m->is_destroyed() ? m : nullptr;
}

Surface surface_of(int32_t material_id) {
    if (auto* m = physics_material(material_id)) return m->surface;
    const auto& s = settings();
    if (auto* def = physics_material(s.default_material_id)) return def->surface;
    return s.default_material;
}

CapsuleGeometry scaled_capsule(const CapsuleShape& shape, Vector3 scale) {
    const float x = std::abs(scale.x), y = std::abs(scale.y), z = std::abs(scale.z);
    constexpr float q = 0.70710678f;
    auto dimensions = [&](float axial, float radial, Quaternion rotation) {
        const float radius = shape.radius * radial;
        return CapsuleGeometry{radius, std::max(0.f, 0.5f * shape.height * axial - radius), rotation};
    };
    switch (shape.direction) {
        case 0: return dimensions(x, std::max(y, z), {0, 0, -q, q});
        case 2: return dimensions(z, std::max(x, y), {q, 0, 0, q});
        default: return dimensions(y, std::max(x, z), {0, 0, 0, 1});
    }
}

namespace {

struct BoxShape { Vector3 center, size; };

struct HullEntry {
    Vector3 x, y, z;  // signed basis in the collider's rotation frame, without axis lengths
    std::shared_ptr<const ConvexHull> hull;
};

struct ConvexShape {
    uint64_t revision = 0;
    Convex geometry;
};

struct TriangleMeshShape {
    uint64_t revision = 0;
    bool fast_midphase = false;
    std::shared_ptr<const CookedTriangleMesh> mesh;  // null when baked per-instance (sheared/extreme scale)
};

template<class T>
struct StaticCollider {
    BodyId id = no_body;
    StaticHandle handle{};
    uint64_t version = ~uint64_t(0);
    T shape{};
    unsigned layer = 0;
    uint32_t mask = 0;
    bool trigger = false;
    bool trigger_listen = true;
    bool seen = false;
    Surface surface{};
    uint8_t contact_listen = kContactListenAll;
    Vector3 cached_scale{1, 1, 1};
    Quaternion cached_shape_rot{0, 0, 0, 1};
    Pose cached_pose{};
    Vector3 basis_a{1, 0, 0}, basis_b{0, 1, 0}, basis_c{0, 0, 1};
    int32_t mesh_id = 0;
    render::Mesh* mesh_ptr = nullptr;
    uint64_t mesh_flush_epoch = 0;
    uint64_t created_step = 0;
};

struct ControllerEntry {
    ControllerId id = no_controller;
    BodyId query_body = no_body;
    CapsuleController capsule;
    bool seen = false;
    uint64_t created_step = 0;
};

using ColliderPair = std::pair<uint32_t, uint32_t>;
struct Touch {
    BodyId actor_a, actor_b;
    uint32_t body_a, body_b;  // Rigidbody creation serials, zero for static
};

template<class T>
struct ActiveList {
    uint64_t class_gen = ~uint64_t(0);
    uint64_t act_epoch = ~uint64_t(0);
    std::vector<T*> items;

    const std::vector<T*>& get(const std::vector<T*>& live, uint64_t cgen, uint64_t aep) {
        if (cgen == class_gen && aep == act_epoch) return items;
        items.clear();
        for (auto* c : live)
            if (c && !c->persistent_asset && player::active_in_hierarchy_for_scripts(c->game_object))
                items.push_back(c);
        class_gen = cgen;
        act_epoch = aep;
        return items;
    }
};

static constexpr uint64_t kNoQueryLayerBit = uint64_t(1) << 32;
static constexpr uint64_t kAllSyncLayers = ~uint64_t(0);

struct AffineWalkState {
    Pose pose{};
    Vector3 wx{1.f, 0.f, 0.f}, wy{0.f, 1.f, 0.f}, wz{0.f, 0.f, 1.f};
    uint64_t tver = 0;
};

struct WalkItem {
    Transform* node;
    Rigidbody* ancestor_rb;
    bool dirty_below_rb;
    bool shear_risk;
    bool parent_uniform_scale = false;
    int32_t parent_affine_idx = -1;
    Vector3 parent_scale{1.f, 1.f, 1.f};
    Pose parent_pose{};
    uint64_t parent_tver = 0;
};

struct DirtyCandidate {
    Transform* t;
    bool shear_risk;
    bool below_rb;
    bool covered;
    bool dyn_compound;
};

struct DirtyBodyItem {
    Rigidbody* rb;
    bool shear_risk;
    bool has_pose = false;
    int32_t affine_idx = -1;
    Pose pose{};
    uint64_t tver = 0;
    Vector3 anc_scale{1.f, 1.f, 1.f};
};

template<class T>
struct DirtyStaticItem {
    T* c;
    bool has_pose = false;
    Pose pose{};
    Vector3 scale{1, 1, 1};
    uint64_t tver = 0;
};

struct DeferredRoot {
    Transform* ptr = nullptr;
    int32_t instance_id = 0;
    uint32_t creation = 0;
    uint64_t flush_epoch = 0;
    uint64_t layers = 0;
    bool shear_risk = false;
    bool below_rb = false;
};

template<class T>
struct DeferredComp {
    T* ptr = nullptr;
    int32_t instance_id = 0;
    uint32_t creation = 0;
    uint64_t flush_epoch = 0;
    uint64_t layers = 0;
    bool shear_risk = false;
};

struct DeferredBody {
    Rigidbody* ptr = nullptr;
    int32_t instance_id = 0;
    uint32_t creation = 0;
    uint64_t flush_epoch = 0;
    uint64_t layers = 0;
    bool shear_risk = false;
    bool has_pose = false;
    Pose pose{};
    uint64_t tver = 0;
    Vector3 anc_scale{1.f, 1.f, 1.f};
    uint64_t saved_tf_epoch = 0;
};

struct ColliderRef {
    int32_t instance_id = 0;
    Behaviour* ptr = nullptr;
    uint64_t flush_epoch = 0;
    // Last synced owning Rigidbody (0 if static), so retiring an already-unlinked body collider
    // can enqueue that Rigidbody incrementally instead of forcing a full sync_world().
    uint32_t owner_rb_creation = 0;
    int32_t owner_rb_id = 0;
    Rigidbody* owner_rb_ptr = nullptr;
    uint64_t owner_rb_flush = 0;
    // Cached participant & physics-message metadata for fast trigger stay filtering.
    uint64_t meta_epoch = 0;
    GameObject* go = nullptr;
    Rigidbody* body = nullptr;
    bool is_trigger = false;
    bool valid = false;
    uint8_t trig_stay_mask = 0;  // 1 if collider go or body go has OnTriggerStay
    uint64_t forget_pass_epoch = 0;
    bool forget_valid = false;
};

// Full scene synchronization publishes the entire reverse index at once.
// Keep the metadata dense and clear only the smaller table of 1-based indices
// on a rebuild. No deletion or rehash is needed between publications.
struct ColliderIndex {
    struct Entry {
        uint32_t serial;
        ColliderRef ref;
    };
    std::vector<Entry> entries;
    std::vector<uint32_t> slots;
    uint64_t reset_epoch = 0;

    void reset(size_t count) {
        ++reset_epoch;
        size_t capacity = 8;
        while (capacity < count * 2) capacity *= 2;
        slots.assign(capacity, 0);
        entries.clear();
        if (entries.capacity() < count) entries.reserve(capacity / 2);
    }

    size_t slot(uint32_t serial) const {
        const size_t mask = slots.size() - 1;
        size_t i = (serial * 2654435761u) & mask;
        while (slots[i] && entries[slots[i] - 1].serial != serial) i = (i + 1) & mask;
        return i;
    }

    void add(Behaviour* collider, uint64_t flush) {
        const auto serial = collider->creation;
        auto& index = slots[slot(serial)];
        entries.push_back({serial, {collider->instance_id, collider, flush}});
        index = static_cast<uint32_t>(entries.size());
    }

    void upsert(Behaviour* collider, uint64_t flush) {
        const auto serial = collider->creation;
        if (slots.empty() || (entries.size() + 1) * 2 > slots.size()) {
            size_t capacity = std::max<size_t>(8, slots.size() * 2);
            while (capacity < (entries.size() + 1) * 2) capacity *= 2;
            slots.assign(capacity, 0);
            for (size_t i = 0; i < entries.size(); ++i)
                slots[slot(entries[i].serial)] = static_cast<uint32_t>(i + 1);
        }
        auto& index = slots[slot(serial)];
        if (index) {
            auto& ref = entries[index - 1].ref;
            ref.instance_id = collider->instance_id;
            ref.ptr = collider;
            ref.flush_epoch = flush;
            ref.meta_epoch = 0;
        } else {
            entries.push_back({serial, {collider->instance_id, collider, flush}});
            index = static_cast<uint32_t>(entries.size());
        }
    }

    void ensure_owner_rb(Behaviour* collider, Rigidbody* rb, uint64_t flush) {
        const auto serial = collider->creation;
        if (auto* ref = find(serial)) {
            if (ref->ptr == collider && ref->instance_id == collider->instance_id &&
                ref->flush_epoch == flush && ref->owner_rb_creation == rb->creation &&
                ref->owner_rb_ptr == rb && ref->owner_rb_flush == flush) {
                return;
            }
            ref->instance_id = collider->instance_id;
            ref->ptr = collider;
            ref->flush_epoch = flush;
            ref->meta_epoch = 0;
            ref->owner_rb_creation = rb->creation;
            ref->owner_rb_id = rb->instance_id;
            ref->owner_rb_ptr = rb;
            ref->owner_rb_flush = flush;
            return;
        }
        upsert(collider, flush);
        set_owner_rb(serial, rb, flush);
    }

    void set_owner_rb(uint32_t serial, Rigidbody* rb, uint64_t flush) {
        if (auto* ref = find(serial)) {
            if (rb) {
                ref->owner_rb_creation = rb->creation;
                ref->owner_rb_id = rb->instance_id;
                ref->owner_rb_ptr = rb;
                ref->owner_rb_flush = flush;
            } else {
                ref->owner_rb_creation = 0;
                ref->owner_rb_id = 0;
                ref->owner_rb_ptr = nullptr;
                ref->owner_rb_flush = 0;
            }
        }
    }

    ColliderRef* find(uint32_t serial) {
        if (entries.empty()) return nullptr;
        const auto index = slots[slot(serial)];
        return index ? &entries[index - 1].ref : nullptr;
    }
};

// Generation-stamped flat open-addressed map from Transform::creation -> subtree layer mask.
// O(1) clear without freeing buckets, avoiding unordered_map node chasing on ARMv7.
struct SubtreeLayerTable {
    struct Entry {
        uint32_t key = 0;
        uint32_t gen = 0;
        uint64_t val = 0;
    };
    std::vector<Entry> table;
    uint32_t gen = 1;
    size_t count = 0;

    bool empty() const { return count == 0; }
    void clear() {
        count = 0;
        if (++gen == 0) {
            for (Entry& e : table) e.gen = 0;
            gen = 1;
        }
    }
    void grow() {
        const size_t new_cap = table.empty() ? 128 : table.size() * 2;
        std::vector<Entry> next(new_cap);
        const size_t mask = new_cap - 1;
        for (const Entry& e : table) {
            if (e.gen != gen) continue;
            size_t i = (e.key * 2654435761u) & mask;
            while (next[i].gen == gen) i = (i + 1) & mask;
            next[i] = e;
        }
        table.swap(next);
    }
    bool find(uint32_t key, uint64_t& out) const {
        if (count == 0) return false;
        const size_t mask = table.size() - 1;
        size_t i = (key * 2654435761u) & mask;
        while (table[i].gen == gen) {
            if (table[i].key == key) {
                out = table[i].val;
                return true;
            }
            i = (i + 1) & mask;
        }
        return false;
    }
    void emplace(uint32_t key, uint64_t val) {
        if (count * 2 >= table.size()) grow();
        const size_t mask = table.size() - 1;
        size_t i = (key * 2654435761u) & mask;
        while (table[i].gen == gen) {
            if (table[i].key == key) {
                table[i].val = val;
                return;
            }
            i = (i + 1) & mask;
        }
        table[i] = {key, gen, val};
        ++count;
    }
    void erase(uint32_t key) {
        if (count == 0) return;
        const size_t mask = table.size() - 1;
        size_t i = (key * 2654435761u) & mask;
        while (table[i].gen == gen) {
            if (table[i].key == key) {
                // Backward-shift delete to keep linear-probe chains intact.
                size_t hole = i;
                size_t cur = (hole + 1) & mask;
                while (table[cur].gen == gen) {
                    const size_t home = (table[cur].key * 2654435761u) & mask;
                    if (((cur - home) & mask) >= ((cur - hole) & mask)) {
                        table[hole] = table[cur];
                        hole = cur;
                    }
                    cur = (cur + 1) & mask;
                }
                table[hole].gen = 0;
                --count;
                return;
            }
            i = (i + 1) & mask;
        }
    }
};

// Generation-stamped flat open-addressed map from uint32_t creation -> uint32_t vector index.
// O(1) duplicate checks for deferred pending lists without heap churn.
struct PendingIndexTable {
    struct Entry {
        uint32_t key = 0;
        uint32_t gen = 0;
        uint32_t val = 0;
    };
    std::vector<Entry> table;
    uint32_t gen = 1;
    size_t count = 0;

    void clear() {
        count = 0;
        if (++gen == 0) {
            for (Entry& e : table) e.gen = 0;
            gen = 1;
        }
    }
    void grow() {
        const size_t new_cap = table.empty() ? 64 : table.size() * 2;
        std::vector<Entry> next(new_cap);
        const size_t mask = new_cap - 1;
        for (const Entry& e : table) {
            if (e.gen != gen) continue;
            size_t i = (e.key * 2654435761u) & mask;
            while (next[i].gen == gen) i = (i + 1) & mask;
            next[i] = e;
        }
        table.swap(next);
    }
    bool find(uint32_t key, uint32_t& out) const {
        if (count == 0) return false;
        const size_t mask = table.size() - 1;
        size_t i = (key * 2654435761u) & mask;
        while (table[i].gen == gen) {
            if (table[i].key == key) {
                out = table[i].val;
                return true;
            }
            i = (i + 1) & mask;
        }
        return false;
    }
    void emplace(uint32_t key, uint32_t val) {
        if (count * 2 >= table.size()) grow();
        const size_t mask = table.size() - 1;
        size_t i = (key * 2654435761u) & mask;
        while (table[i].gen == gen) {
            if (table[i].key == key) {
                table[i].val = val;
                return;
            }
            i = (i + 1) & mask;
        }
        table[i] = {key, gen, val};
        ++count;
    }
};

// Dense open-addressed table keyed by globally-unique monotonic component creation serial,
// supporting O(1) validated slot hints on Collider objects with zero dangling-pointer risk.
template<class T>
struct StaticTable {
    static constexpr size_t npos = ~size_t(0);
    struct Item {
        uint32_t serial = 0;
        T value{};
    };
    std::vector<Item> entries;
    std::vector<uint32_t> slots;  // 1-based index into entries, 0 = empty

    bool empty() const { return entries.empty(); }
    size_t size() const { return entries.size(); }
    T& at(size_t idx) { return entries[idx].value; }
    const T& at(size_t idx) const { return entries[idx].value; }
    uint32_t serial_at(size_t idx) const { return entries[idx].serial; }
    void clear() {
        entries.clear();
        slots.clear();
    }

    void rehash(size_t cap) {
        slots.assign(cap, 0);
        const size_t mask = cap - 1;
        for (size_t i = 0; i < entries.size(); ++i) {
            size_t pos = (entries[i].serial * 2654435761u) & mask;
            while (slots[pos]) pos = (pos + 1) & mask;
            slots[pos] = uint32_t(i + 1);
        }
    }

    size_t find_index(uint32_t serial) const {
        if (entries.empty()) return npos;
        const size_t mask = slots.size() - 1;
        size_t pos = (serial * 2654435761u) & mask;
        while (uint32_t idx1 = slots[pos]) {
            if (entries[idx1 - 1].serial == serial) return size_t(idx1 - 1);
            pos = (pos + 1) & mask;
        }
        return npos;
    }

    bool count(uint32_t serial) const { return find_index(serial) != npos; }

    T* find_ptr(uint32_t serial) {
        const size_t idx = find_index(serial);
        return idx != npos ? &entries[idx].value : nullptr;
    }

    T* find_ptr(uint32_t serial, uint32_t& hint) {
        if (hint < entries.size() && entries[hint].serial == serial) return &entries[hint].value;
        const size_t idx = find_index(serial);
        if (idx == npos) return nullptr;
        hint = uint32_t(idx);
        return &entries[idx].value;
    }

    T& get_or_create(uint32_t serial, uint32_t& hint) {
        if (hint < entries.size() && entries[hint].serial == serial) return entries[hint].value;
        if (slots.empty() || (entries.size() + 1) * 2 > slots.size()) {
            size_t cap = std::max<size_t>(16, slots.size() * 2);
            while (cap < (entries.size() + 1) * 2) cap *= 2;
            rehash(cap);
        }
        const size_t mask = slots.size() - 1;
        size_t pos = (serial * 2654435761u) & mask;
        while (uint32_t idx1 = slots[pos]) {
            if (entries[idx1 - 1].serial == serial) {
                hint = idx1 - 1;
                return entries[idx1 - 1].value;
            }
            pos = (pos + 1) & mask;
        }
        const uint32_t idx = uint32_t(entries.size());
        entries.push_back({serial, T{}});
        slots[pos] = idx + 1;
        hint = idx;
        return entries[idx].value;
    }

    void erase_at(size_t idx) {
        const uint32_t serial = entries[idx].serial;
        const size_t mask = slots.size() - 1;
        size_t pos = (serial * 2654435761u) & mask;
        while (slots[pos] != uint32_t(idx + 1)) pos = (pos + 1) & mask;
        size_t hole = pos;
        size_t cur = (hole + 1) & mask;
        while (uint32_t idx1 = slots[cur]) {
            const size_t home = (entries[idx1 - 1].serial * 2654435761u) & mask;
            if (((cur - home) & mask) >= ((cur - hole) & mask)) {
                slots[hole] = idx1;
                hole = cur;
            }
            cur = (cur + 1) & mask;
        }
        slots[hole] = 0;

        const size_t last = entries.size() - 1;
        if (idx != last) {
            const uint32_t moved_serial = entries[last].serial;
            entries[idx] = std::move(entries[last]);
            size_t mpos = (moved_serial * 2654435761u) & mask;
            while (slots[mpos] != uint32_t(last + 1)) mpos = (mpos + 1) & mask;
            slots[mpos] = uint32_t(idx + 1);
        }
        entries.pop_back();
    }

    bool erase_serial(uint32_t serial) {
        const size_t idx = find_index(serial);
        if (idx == npos) return false;
        erase_at(idx);
        return true;
    }
};

// Key components by creation serial. A retired component can be freed between
// two syncs, and both its address and its Unity instance ID can be reused.
struct World {
    std::unique_ptr<Scene> scene;
    Rigidbodies bodies;
    CharacterJoints joints;
    RemovalBatch removals;
    StaticTable<StaticCollider<TriangleMeshShape>> meshes;  // geometry revision + shared cooked mesh
    StaticTable<StaticCollider<ConvexShape>> convexes;
    std::unordered_multimap<uint64_t, HullEntry> hulls;  // shared across instances of one mesh revision
    // Separate revision caches for legacy and fast triangle mesh midphases.
    std::unordered_map<uint64_t, std::shared_ptr<const CookedTriangleMesh>> tri_meshes[2];
    StaticTable<StaticCollider<BoxShape>> boxes;
    StaticTable<StaticCollider<SphereShape>> spheres;
    StaticTable<StaticCollider<CapsuleShape>> capsules;
    std::unordered_map<uint32_t, ControllerEntry> controllers;
    ColliderIndex colliders;
    std::unordered_set<uint64_t> ignored_pairs;
    std::unordered_map<uint32_t, uint32_t> ignored_counts;
    std::vector<TriggerPair> overlaps;
    std::vector<TriggerPair> trigger_scratch, previous_scratch;
    std::vector<ContactReport> contact_scratch;
    std::map<ColliderPair, Touch> touching;
    ActiveList<MeshCollider> active_meshes;
    ActiveList<BoxCollider> active_boxes;
    ActiveList<SphereCollider> active_spheres;
    ActiveList<CapsuleCollider> active_capsules;
    // Active colliders currently attached to an ancestor Rigidbody (tiny subset of active_*).
    // Allows sync_world() to skip scanning untouched static level colliders while still feeding
    // all compound Rigidbody attachments in creation order.
    std::vector<MeshCollider*> body_attached_meshes;
    std::vector<BoxCollider*> body_attached_boxes;
    std::vector<SphereCollider*> body_attached_spheres;
    std::vector<CapsuleCollider*> body_attached_capsules;
    bool has_triggers_meshes = false;
    bool has_triggers_boxes = false;
    bool has_triggers_spheres = false;
    bool has_triggers_capsules = false;
    std::vector<DeferredComp<Rigidbody>> dirty_state_bodies;
    struct DirtyStructItem {
        Object* ptr = nullptr;
        int32_t instance_id = 0;
        uint32_t creation = 0;
        uint64_t flush_epoch = 0;
        ClassID class_id = ClassID::Object;
    };
    std::vector<DirtyStructItem> dirty_struct;
    bool dirty_controller_layers = false;  // Queries see controller changes even with autoSyncTransforms off.
    std::unordered_set<uint32_t> notified_destroying_colliders;
    bool dirty_joints = false;
    bool force_full_struct_sync = true;
    // Reusable scratch buffers for incremental dirty-transform sync (zero steady-state allocations).
    std::vector<Transform*> dirty_buf, subtree_stack;
    std::vector<uint32_t> controller_self_colliders;
    std::vector<DirtyCandidate> dirty_candidates;
    std::vector<WalkItem> walk_stack;
    std::vector<AffineWalkState> walk_affine;
    std::vector<Rigidbodies::KnownAffine> dirty_body_affines;
    uint32_t walk_visit_gen = 0;
    std::vector<uint32_t> changed_body_creations;
    bool drain_had_overlap_risk = false;
    struct AncMemoSlot {
        const Transform* key = nullptr;
        uint32_t stamp = 0;
        uint8_t info = 0;
        Rigidbody* rb = nullptr;
    };
    std::vector<AncMemoSlot> drain_anc_table;
    uint32_t drain_anc_stamp = 0;
    std::vector<const Transform*> drain_chain;
    std::vector<Rigidbody*> direct_dirty_body_shapes;
    std::vector<MeshCollider*> dirty_meshes;
    std::vector<BoxCollider*> dirty_boxes;
    std::vector<SphereCollider*> dirty_spheres;
    std::vector<CapsuleCollider*> dirty_capsules;
    std::vector<DirtyStaticItem<BoxCollider>> dirty_static_boxes;
    std::vector<DirtyStaticItem<SphereCollider>> dirty_static_spheres;
    std::vector<DirtyStaticItem<CapsuleCollider>> dirty_static_capsules;
    std::vector<DirtyBodyItem> dirty_bodies;
    std::vector<Rigidbody*> dirty_body_shapes;
    std::vector<CharacterController*> dirty_controllers;
    // Layer-filtered deferred dirty state: queries only flush transforms/components matching their layer mask.
    std::vector<DeferredRoot> pending_roots;
    PendingIndexTable pending_roots_idx;
    std::vector<DeferredComp<MeshCollider>> pending_meshes;
    std::vector<DeferredComp<BoxCollider>> pending_boxes;
    std::vector<DeferredComp<SphereCollider>> pending_spheres;
    std::vector<DeferredComp<CapsuleCollider>> pending_capsules;
    std::vector<DeferredBody> pending_bodies;
    PendingIndexTable pending_bodies_idx;
    std::vector<DeferredComp<Rigidbody>> pending_body_shapes;
    std::vector<DeferredComp<CharacterController>> pending_controllers;
    uint64_t pending_dirty_layers = 0;
    // Cached active subtree query layer bitmask per Transform creation serial (cleared on structural sync).
    SubtreeLayerTable subtree_layers;
    bool has_triggers = false;
    bool async_fixed_in_flight = false;
    uint64_t col_listener_mb_gen = ~uint64_t(0);
    bool has_any_col_listener = false;
    bool has_pending_dynamic_move = false;
    uint64_t instance_epoch = 0;
    uint64_t layer_epoch = 0;
    uint64_t transform_epoch = 0;
    uint64_t reparent_epoch = 0;
    uint64_t structure_epoch = 0;
    uint64_t global_structure_epoch = 0;
    uint64_t mesh_act_epoch = 0;
    uint64_t box_act_epoch = 0;
    uint64_t sphere_act_epoch = 0;
    uint64_t capsule_act_epoch = 0;
    uint64_t contact_listen_epoch = 0;
    uint64_t mesh_rev_epoch = 0;
    uint64_t controller_activity_epoch = 0;
    uint64_t last_removal_epoch = 0;
    uint64_t trigger_meta_epoch = 1;
    uint64_t trig_meta_flush = 0;
    uint64_t trig_meta_act = 0;
    uint64_t trig_meta_struct = 0;
    uint64_t trig_meta_reparent = 0;
    uint64_t trig_meta_mb_gen = 0;
    uint64_t forget_pass_epoch = 0;
    uint64_t fixed_step_count = 0;
    uint64_t mb_listen_gen = 0;
    std::array<uint32_t, 32> synced_layers{};
};
World world;
std::optional<Settings> project;
ClassCache<MeshCollider> meshes(ClassID::MeshCollider);
ClassCache<BoxCollider> boxes(ClassID::BoxCollider);
ClassCache<SphereCollider> spheres(ClassID::SphereCollider);
ClassCache<CapsuleCollider> capsules(ClassID::CapsuleCollider);
ClassCache<CharacterController> controllers(ClassID::CharacterController);
ClassCache<ConstantForce> constant_forces(ClassID::ConstantForce);

std::atomic<uint64_t> g_activity_epoch{1};
std::atomic<uint64_t> g_rigidbody_activity_epoch{1};
std::atomic<uint64_t> g_joint_activity_epoch{1};
std::atomic<uint64_t> g_structure_epoch{1};
std::atomic<uint64_t> g_global_structure_epoch{1};
std::atomic<uint64_t> g_mesh_act_epoch{1};
std::atomic<uint64_t> g_box_act_epoch{1};
std::atomic<uint64_t> g_sphere_act_epoch{1};
std::atomic<uint64_t> g_capsule_act_epoch{1};
std::atomic<uint64_t> g_contact_listen_epoch{1};
std::atomic<uint64_t> g_controller_activity_epoch{1};
SyncStats g_sync_stats{};

void bump_collider_class_epoch(ClassID id) {
    switch (id) {
        case ClassID::MeshCollider: g_mesh_act_epoch.fetch_add(1, std::memory_order_relaxed); break;
        case ClassID::BoxCollider: g_box_act_epoch.fetch_add(1, std::memory_order_relaxed); break;
        case ClassID::SphereCollider: g_sphere_act_epoch.fetch_add(1, std::memory_order_relaxed); break;
        case ClassID::CapsuleCollider: g_capsule_act_epoch.fetch_add(1, std::memory_order_relaxed); break;
        default: break;
    }
}

void bump_subtree_collider_epochs(const Transform* root) {
    if (!root) return;
    std::vector<const Transform*> stack;
    stack.push_back(root);
    while (!stack.empty()) {
        const Transform* t = stack.back();
        stack.pop_back();
        if (!t) continue;
        if (const GameObject* go = t->game_object; go && go->has_activity_observer(GameObject::kObserverPhysics3D)) {
            for (const Component* c : go->components)
                if (c) bump_collider_class_epoch(c->class_id);
        }
        for (const Transform* ch : t->children)
            if (ch) stack.push_back(ch);
    }
}

bool is_physics3d_collider(ClassID id) {
    switch (id) {
        case ClassID::MeshCollider:
        case ClassID::BoxCollider:
        case ClassID::SphereCollider:
        case ClassID::CapsuleCollider:
        case ClassID::CharacterController:
            return true;
        default: return false;
    }
}

bool is_physics3d_component(ClassID id) {
    return id == ClassID::Rigidbody || id == ClassID::CharacterJoint || is_physics3d_collider(id);
}

void enqueue_struct_item(const Component* c, uint64_t flush) {
    if (world.dirty_struct.size() >= 2048) {
        world.force_full_struct_sync = true;
        return;
    }
    world.dirty_struct.push_back({const_cast<Component*>(c), c->instance_id, c->creation, flush, c->class_id});
}

void enqueue_struct_dirty_one(const Component* c) {
    if (!c || world.force_full_struct_sync || !world.scene) return;
    switch (c->class_id) {
        case ClassID::BoxCollider:
        case ClassID::SphereCollider:
        case ClassID::CapsuleCollider:
        case ClassID::MeshCollider:
        case ClassID::Rigidbody:
            break;
        case ClassID::CharacterJoint:
            // CharacterJoints are synced incrementally via world.joints.sync() inside try_sync_structural_incremental().
            world.dirty_joints = true;
            return;
        case ClassID::CharacterController:
            return;
        default:
            return;
    }
    const uint64_t cur_flush = graveyard_flush_epoch();
    if (c->class_id != ClassID::Rigidbody && !c->game_object) {
        // Component already unlinked from its GameObject (e.g., Component::on_retire after note_destroyed_hierarchy,
        // or direct retire_object): if note_disabled() already handled it while its GameObject was still linked,
        // or if it was never synced into the physics scene, skip redundant work in O(1); otherwise fall back to
        // full sync only when an unnotified synced non-static collider is retired directly.
        if (world.notified_destroying_colliders.erase(c->creation)) return;
        ColliderRef* ref = world.colliders.find(c->creation);
        if (!ref) return;
        if (ref->owner_rb_creation != 0) {
            // Queue the owning Rigidbody even for body-attached convex MeshColliders, which also
            // hold a hull cache entry in world.convexes.
            world.dirty_struct.push_back({ref->owner_rb_ptr, ref->owner_rb_id, ref->owner_rb_creation,
                                          ref->owner_rb_flush, ClassID::Rigidbody});
            ref->owner_rb_creation = 0;
        } else {
            bool in_static = false;
            if (c->class_id == ClassID::BoxCollider) in_static = world.boxes.count(c->creation) != 0;
            else if (c->class_id == ClassID::SphereCollider) in_static = world.spheres.count(c->creation) != 0;
            else if (c->class_id == ClassID::CapsuleCollider) in_static = world.capsules.count(c->creation) != 0;
            else if (c->class_id == ClassID::MeshCollider)
                in_static = world.meshes.count(c->creation) != 0 || world.convexes.count(c->creation) != 0;
            if (!in_static) {
                // Collider is neither a synced static actor nor attached to any synced Rigidbody
                // (e.g. a disabled or inactive collider that was never materialized in PhysX).
                return;
            }
        }
    }
    enqueue_struct_item(c, cur_flush);
    if (c->class_id != ClassID::Rigidbody) {
        if (c->game_object) {
            if (Transform* t = c->game_object->transform()) {
                t->watch_physics3d();
                if (Rigidbody* rb = attached_rigidbody(t); rb && !rb->destroyed) enqueue_struct_item(rb, cur_flush);
            }
        }
    } else if (c->game_object) {
        if (Transform* t = c->game_object->transform()) t->watch_physics3d();
    }
}

void enqueue_struct_subtree(const Transform* root) {
    if (!root || world.force_full_struct_sync || !world.scene) return;
    std::vector<const Transform*> stack;
    stack.push_back(root);
    while (!stack.empty() && !world.force_full_struct_sync) {
        const Transform* t = stack.back();
        stack.pop_back();
        if (!t) continue;
        if (const GameObject* go = t->game_object; go && go->has_activity_observer(GameObject::kObserverPhysics3D)) {
            for (const Component* c : go->components) {
                if (c) enqueue_struct_dirty_one(c);
                if (world.force_full_struct_sync) return;
            }
        }
        for (const Transform* ch : t->children)
            if (ch) stack.push_back(ch);
    }
}

void on_game_object_activity(GameObject* go) {
    if (!go || !go->has_activity_observer(GameObject::kObserverPhysics3D)) return;
    g_activity_epoch.fetch_add(1, std::memory_order_relaxed);
    g_structure_epoch.fetch_add(1, std::memory_order_relaxed);
    const bool has_rb = go->has_activity_observer(GameObject::kObserverRigidbody);
    if (has_rb) g_rigidbody_activity_epoch.fetch_add(1, std::memory_order_relaxed);
    if (!go->active_in_hierarchy() && has_rb) {
        for (auto* c : go->components)
            if (auto* rb = fast_object_cast<Rigidbody>(c)) rb->forces = {};
    }
    if (has_rb) {
        bump_subtree_collider_epochs(go->transform());
        enqueue_struct_subtree(go->transform());
    }
    if (Transform* t = go->transform()) {
        if (Rigidbody* anc = attached_rigidbody(t)) world.bodies.invalidate_subtree_cache(anc);
        if (has_rb && t->parent) {
            if (Rigidbody* parent_rb = attached_rigidbody(t->parent); parent_rb && !parent_rb->destroyed) {
                world.bodies.invalidate_subtree_cache(parent_rb);
                enqueue_struct_dirty_one(parent_rb);
            }
        }
    }
    for (auto* c : go->components) {
        if (!c) continue;
        bump_collider_class_epoch(c->class_id);
        if (!has_rb) enqueue_struct_dirty_one(c);
        if (c->class_id == ClassID::CharacterController) {
            g_controller_activity_epoch.fetch_add(1, std::memory_order_relaxed);
        } else if (c->class_id == ClassID::CharacterJoint) {
            g_joint_activity_epoch.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

uint8_t contact_listen_for(const GameObject* go) {
    const uint8_t m = player::physics3d_message_mask(go);
    uint8_t bits = kContactListenNone;
    if (m & (player::kPhysicsCollisionEnter3D | player::kPhysicsCollisionExit3D)) bits |= kContactListenEnterExit;
    if (m & player::kPhysicsCollisionStay3D) bits |= kContactListenStay;
    return bits;
}

bool trigger_listen_for(const GameObject* go) {
    constexpr uint8_t kAnyTrig = player::kPhysicsTriggerEnter3D | player::kPhysicsTriggerStay3D |
                                 player::kPhysicsTriggerExit3D;
    return (player::physics3d_message_mask(go) & kAnyTrig) != 0;
}

void merge_overlaps(const std::vector<TriggerPair>& added) {
    if (added.empty()) return;
    world.overlaps.insert(world.overlaps.end(), added.begin(), added.end());
    std::sort(world.overlaps.begin(), world.overlaps.end());
    world.overlaps.erase(std::unique(world.overlaps.begin(), world.overlaps.end()), world.overlaps.end());
}

void refresh_listeners_for_go(GameObject* go) {
    if (!world.scene || !go || go->destroyed || go->destroying || go->persistent_asset) return;
    auto update_static = [&](auto& table, uint32_t creation) {
        auto* e = table.find_ptr(creation);
        if (!e || !e->id || e->trigger_listen) return;
        e->trigger_listen = true;
        world.scene->set_trigger_listen(e->id, true);
        if (e->created_step < world.fixed_step_count) {
            merge_overlaps(world.scene->trigger_pairs_for_actor(e->id));
        }
    };
    Transform* t = go->transform();
    Rigidbody* own_rb = nullptr;
    for (Component* comp : go->components) {
        if (!comp || comp->destroyed || comp->destroying) continue;
        switch (comp->class_id) {
            case ClassID::Rigidbody:
                own_rb = static_cast<Rigidbody*>(comp);
                break;
            case ClassID::BoxCollider:
                update_static(world.boxes, comp->creation);
                break;
            case ClassID::SphereCollider:
                update_static(world.spheres, comp->creation);
                break;
            case ClassID::CapsuleCollider:
                update_static(world.capsules, comp->creation);
                break;
            case ClassID::MeshCollider:
                update_static(world.meshes, comp->creation);
                update_static(world.convexes, comp->creation);
                break;
            case ClassID::CharacterController: {
                auto it = world.controllers.find(comp->creation);
                if (it != world.controllers.end() && it->second.id != no_controller &&
                    !it->second.capsule.trigger_listen) {
                    it->second.capsule.trigger_listen = true;
                    world.scene->set_controller_trigger_listen(it->second.id, true);
                    if (it->second.created_step < world.fixed_step_count) {
                        merge_overlaps(world.scene->trigger_pairs_for_controller(it->second.id));
                    }
                }
                break;
            }
            default: break;
        }
    }
    if (own_rb) {
        bool already_stepped = false;
        if (world.bodies.enable_trigger_listen(*world.scene, *own_rb, 0, &already_stepped) && already_stepped) {
            if (BodyId bid = world.bodies.id(own_rb))
                merge_overlaps(world.scene->trigger_pairs_for_actor(bid));
        }
    } else if (t) {
        if (Rigidbody* anc_rb = attached_rigidbody(t)) {
            bool seeded_rb = false;
            bool already_stepped = false;
            for (Component* comp : go->components) {
                if (!comp || comp->destroyed || comp->destroying) continue;
                bool* tf = trigger_flag(comp);
                if (tf && *tf) {
                    if (world.bodies.enable_trigger_listen(*world.scene, *anc_rb, comp->creation, &already_stepped))
                        seeded_rb = true;
                }
            }
            if (seeded_rb && already_stepped) {
                if (BodyId bid = world.bodies.id(anc_rb))
                    merge_overlaps(world.scene->trigger_pairs_for_actor(bid));
            }
        }
    }
}

int listener_reader;

void refresh_new_monobehaviour_listeners() {
    if (class_generation(ClassID::MonoBehaviour) == world.mb_listen_gen) return;
    if (!world.scene) return;  // Initial scene sync discovers all existing listeners.

    const auto changes = drain_class_delta(ClassID::MonoBehaviour, &listener_reader);
    world.mb_listen_gen = changes.generation;
    g_sync_stats.listener_events += changes.events.size();
    // A removal can invalidate earlier addresses. Validate those additions
    // against the live registry before dereferencing. Repeated visits after
    // address reuse or managed reclassification are idempotent.
    bool saw_removal = false;
    constexpr uint8_t kAnyTrig = player::kPhysicsTriggerEnter3D | player::kPhysicsTriggerStay3D |
                                 player::kPhysicsTriggerExit3D;
    for (auto it = changes.events.rbegin(); it != changes.events.rend(); ++it) {
        const auto [obj, added] = *it;
        if (!added) {
            saw_removal = true;
            continue;
        }
        Object* live = saw_removal ? object_from_ptr(reinterpret_cast<intptr_t>(obj)) : obj;
        auto* mb = fast_object_cast<MonoBehaviour>(live);
        if (!mb || mb->destroying || mb->persistent_asset) continue;
        GameObject* go = mb->game_object;
        if (!go || !go->has_activity_observer(GameObject::kObserverPhysics3D)) continue;
        if (player::physics3d_message_mask(go) & kAnyTrig) {
            refresh_listeners_for_go(go);
        }
    }
}

void on_component_attach(Component* c) {
    if (!c) return;
    if (c->class_id == ClassID::CharacterJoint) {
        g_activity_epoch.fetch_add(1, std::memory_order_relaxed);
        g_joint_activity_epoch.fetch_add(1, std::memory_order_relaxed);
        g_contact_listen_epoch.fetch_add(1, std::memory_order_relaxed);
        world.dirty_joints = true;
        return;
    }
    if (is_physics3d_component(c->class_id)) {
        g_activity_epoch.fetch_add(1, std::memory_order_relaxed);
        g_structure_epoch.fetch_add(1, std::memory_order_relaxed);
        bump_collider_class_epoch(c->class_id);
        enqueue_struct_dirty_one(c);
        if (c->class_id == ClassID::Rigidbody) {
            g_rigidbody_activity_epoch.fetch_add(1, std::memory_order_relaxed);
            if (c->game_object) {
                Transform* t = c->game_object->transform();
                bump_subtree_collider_epochs(t);
                enqueue_struct_subtree(t);
                if (t && t->parent) {
                    if (Rigidbody* anc_rb = attached_rigidbody(t->parent); anc_rb && !anc_rb->destroyed) {
                        world.bodies.invalidate_subtree_cache(anc_rb);
                        enqueue_struct_dirty_one(anc_rb);
                    }
                }
            }
        }
        if (c->class_id == ClassID::CharacterController)
            g_controller_activity_epoch.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (c->class_id == ClassID::MonoBehaviour && c->game_object &&
        c->game_object->has_activity_observer(GameObject::kObserverPhysics3D)) {
        Il2CppClass* klass = c->managed_class.load(std::memory_order_acquire);
        const uint8_t msg_mask = klass ? player::physics3d_message_mask(c->game_object) : 0x3Fu;
        constexpr uint8_t kAnyCol = player::kPhysicsCollisionEnter3D | player::kPhysicsCollisionStay3D |
                                    player::kPhysicsCollisionExit3D;
        constexpr uint8_t kAnyTrig = player::kPhysicsTriggerEnter3D | player::kPhysicsTriggerStay3D |
                                     player::kPhysicsTriggerExit3D;
        if (msg_mask & (kAnyCol | kAnyTrig)) {
            // Listener bits only affect simulation steps, not scene queries or CharacterController.Move.
            // Bump only the collider classes on this GameObject (and its subtree if it owns a Rigidbody)
            // so untouched static collider classes stay clean during sync_world().
            g_contact_listen_epoch.fetch_add(1, std::memory_order_relaxed);
            for (const Component* comp : c->game_object->components) {
                if (!comp) continue;
                bump_collider_class_epoch(comp->class_id);
                enqueue_struct_dirty_one(comp);
                if (comp->class_id == ClassID::CharacterController)
                    g_controller_activity_epoch.fetch_add(1, std::memory_order_relaxed);
            }
            if (c->game_object->has_activity_observer(GameObject::kObserverRigidbody)) {
                bump_subtree_collider_epochs(c->game_object->transform());
                enqueue_struct_subtree(c->game_object->transform());
            }
        }
    }
}

void on_physics3d_reparent(Transform* t, Transform* old_parent) {
    if (!t) {
        bump_physics3d_reparent_generation();
        world.force_full_struct_sync = true;
        return;
    }
    g_activity_epoch.fetch_add(1, std::memory_order_relaxed);
    g_structure_epoch.fetch_add(1, std::memory_order_relaxed);
    if (old_parent) {
        if (Rigidbody* rb = attached_rigidbody(old_parent); rb && !rb->destroyed) {
            world.bodies.invalidate_subtree_cache(rb);
            enqueue_struct_dirty_one(rb);
        }
    }
    if (t->parent && t->parent != old_parent) {
        if (Rigidbody* rb = attached_rigidbody(t->parent); rb && !rb->destroyed) {
            world.bodies.invalidate_subtree_cache(rb);
            enqueue_struct_dirty_one(rb);
        }
    }
    if (Rigidbody* rb = attached_rigidbody(t); rb && !rb->destroyed) world.bodies.invalidate_subtree_cache(rb);
    // Single-pass subtree walk: bumps collider class epochs, enqueues structural items, and
    // checks for controllers and changes to Rigidbody nesting without per-call heap allocations.
    static std::vector<const Transform*> reparent_stack;
    reparent_stack.clear();
    reparent_stack.push_back(t);
    bool ctrl_touched = false;
    bool rb_touched = false;
    while (!reparent_stack.empty()) {
        const Transform* cur = reparent_stack.back();
        reparent_stack.pop_back();
        if (!cur) continue;
        if (const GameObject* go = cur->game_object; go && go->has_activity_observer(GameObject::kObserverPhysics3D)) {
            for (const Component* comp : go->components) {
                if (!comp) continue;
                bump_collider_class_epoch(comp->class_id);
                enqueue_struct_dirty_one(comp);
                if (comp->class_id == ClassID::CharacterController) ctrl_touched = true;
                if (comp->class_id == ClassID::Rigidbody) rb_touched = true;
            }
        }
        for (const Transform* ch : cur->children)
            if (ch) reparent_stack.push_back(ch);
    }
    if (ctrl_touched) g_controller_activity_epoch.fetch_add(1, std::memory_order_relaxed);
    if (rb_touched) g_rigidbody_activity_epoch.fetch_add(1, std::memory_order_relaxed);
}

void on_physics3d_layer_changed(GameObject* go) {
    if (!go || !go->has_activity_observer(GameObject::kObserverPhysics3D) ||
        !player::active_in_hierarchy_for_scripts(go) || go->destroying) return;

    // Layers belong to each collider's GameObject. A compound needs one refresh of
    // its owning actor, even for multiple local shapes. No child inherits the edit.
    bool changed = false;
    bool owner_queued = false;
    for (auto* c : go->components) {
        if (!c || c->destroyed || c->destroying || c->persistent_asset) continue;
        if (!is_physics3d_collider(c->class_id) || !static_cast<Behaviour*>(c)->enabled) continue;
        Component* target = c;
        if (c->class_id == ClassID::CharacterController) {
            world.dirty_controller_layers = true;
        } else {
            bump_collider_class_epoch(c->class_id);
            if (owner_queued) continue;
            if (Rigidbody* rb = attached_rigidbody(go->transform())) {
                world.bodies.invalidate_subtree_cache(rb);
                target = rb;
                owner_queued = true;
            }
        }
        changed = true;
        if (world.scene && !world.force_full_struct_sync)
            enqueue_struct_item(target, graveyard_flush_epoch());
    }
    if (changed) {
        g_activity_epoch.fetch_add(1, std::memory_order_relaxed);
        g_structure_epoch.fetch_add(1, std::memory_order_relaxed);
    }
}

const bool hooks_registered = [] {
    add_game_object_activity_hook(on_game_object_activity, GameObject::kObserverPhysics3D);
    add_component_attach_hook(on_component_attach);
    set_physics3d_reparent_hook(on_physics3d_reparent);
    set_physics3d_layer_hook(on_physics3d_layer_changed);
    return true;
}();

Transform* active_transform(const Behaviour* c) {
    auto* go = c->game_object;
    if (!c->enabled || c->destroyed || c->destroying || c->persistent_asset ||
        !player::active_in_hierarchy_for_scripts(go) || go->destroying || unsigned(go->layer) >= 32)
        return nullptr;
    return go->transform();
}

bool same(Vector3 a, Vector3 b) { return a.x == b.x && a.y == b.y && a.z == b.z; }
bool near_scale(Vector3 a, Vector3 b) {
    return std::abs(a.x - b.x) < 1e-5f && std::abs(a.y - b.y) < 1e-5f && std::abs(a.z - b.z) < 1e-5f;
}
bool same_pose(Pose a, Pose b) {
    return same(a.position, b.position) && a.rotation.x == b.rotation.x && a.rotation.y == b.rotation.y &&
           a.rotation.z == b.rotation.z && a.rotation.w == b.rotation.w;
}

bool same(const BoxShape& a, const BoxShape& b) { return same(a.center, b.center) && same(a.size, b.size); }
bool same(const SphereShape& a, const SphereShape& b) { return same(a.center, b.center) && a.radius == b.radius; }
bool same(const CapsuleShape& a, const CapsuleShape& b) {
    return same(a.center, b.center) && a.radius == b.radius && a.height == b.height && a.direction == b.direction;
}

bool geometry(const BoxShape& box, Vector3 scale, Attachment& part) {
    Vector3 half{std::abs(box.size.x * scale.x) * 0.5f, std::abs(box.size.y * scale.y) * 0.5f,
                 std::abs(box.size.z * scale.z) * 0.5f};
    part.shape = Box{half};
    return half.x > 0 && half.y > 0 && half.z > 0;
}

bool geometry(const SphereShape& shape, Vector3 scale, Attachment& part) {
    const float radius = scaled_radius(shape, scale);
    if (!(radius > 0) || !std::isfinite(radius)) return false;
    part.shape = Sphere{radius};
    return true;
}

bool geometry(const CapsuleShape& shape, Vector3 scale, Attachment& part) {
    auto c = scaled_capsule(shape, scale);
    if (!(c.radius > 0) || !std::isfinite(c.radius) || !std::isfinite(c.half_segment)) return false;
    // PhysX requires a positive segment. At or below the diameter the solid is a sphere.
    if (c.half_segment == 0) part.shape = Sphere{c.radius};
    else {
        part.shape = Capsule{c.radius, c.half_segment};
        part.local.rotation = c.rotation;
    }
    return true;
}

Rigidbody* attached_body_and_version(Transform* t, uint64_t& out_version) {
    uint64_t version = 0;
    Rigidbody* rb = nullptr;
    for (Transform* p = t; p; p = p->parent) {
        if (p->transform_version > version) version = p->transform_version;
        if (!rb && p->game_object && p->game_object->has_activity_observer(GameObject::kObserverRigidbody)) {
            for (auto* c : p->game_object->components) {
                if (auto* body = fast_object_cast<Rigidbody>(c); body && !body->destroying) {
                    rb = body;
                    break;
                }
            }
        }
    }
    out_version = version;
    return rb;
}

render::Mesh* resolve_mesh_fast(int32_t mesh_id, int32_t& cached_id, render::Mesh*& cached_ptr,
                                uint64_t& cached_flush, uint64_t cur_flush) {
    if (mesh_id == 0) return nullptr;
    if (cached_ptr && cached_id == mesh_id && cached_flush == cur_flush) {
        if (!cached_ptr->is_destroyed() && cached_ptr->instance_id == mesh_id) return cached_ptr;
        cached_ptr = nullptr;
    }
    auto* mesh = fast_object_cast<render::Mesh>(find_object(mesh_id));
    if (!mesh || mesh->is_destroyed()) {
        cached_ptr = nullptr;
        cached_id = 0;
        cached_flush = 0;
        return nullptr;
    }
    cached_id = mesh_id;
    cached_ptr = mesh;
    cached_flush = cur_flush;
    return mesh;
}

Convex convex_geometry(const render::Mesh& mesh, const Transform& t) {
    using namespace unity_math;
    // PhysX only accepts positive convex scales. Leave axis lengths on the shape,
    // and cook any reflection or shear into the points. Rigid motion cancels out.
    const auto inv = inverse(t.rotation());
    const auto a = rotate(inv, t.transform_vector({1, 0, 0}));
    const auto b = rotate(inv, t.transform_vector({0, 1, 0}));
    const auto c = rotate(inv, t.transform_vector({0, 0, 1}));
    const float det = dot(a, cross(b, c));
    if (!std::isfinite(det) || det == 0) return {};
    Vector3 x{a.x, b.x, c.x}, y{a.y, b.y, c.y}, z{a.z, b.z, c.z};
    const Vector3 lengths{length(x), length(y), length(z)};
    x = normalized(x);
    y = normalized(y);
    z = normalized(z);
    // Allow the same small rotation roundoff as Rigidbody attachment comparisons.
    auto close = [](Vector3 a, Vector3 b) { auto d = sub(a, b); return dot(d, d) < 1e-10f; };
    auto range = world.hulls.equal_range(mesh.revision());
    for (auto it = range.first; it != range.second; ++it) {
        const auto& h = it->second;
        if (close(h.x, x) && close(h.y, y) && close(h.z, z)) return {h.hull, lengths};
    }
    if (!mesh.ensure_cpu_data()) return {};
    const auto* positions = mesh.channel(0);
    if (!positions || !mesh.has_cpu_data() || positions->count() < 3) return {};
    std::vector<Vector3> points;
    points.reserve(positions->count());
    for (uint32_t i = 0; i < positions->count(); ++i) {
        float p[4];
        positions->read_floats(i, p);
        const Vector3 v{p[0], p[1], p[2]};
        points.push_back({dot(x, v), dot(y, v), dot(z, v)});
    }
    auto hull = world.scene->cook_convex(points);
    if (hull) world.hulls.emplace(mesh.revision(), HullEntry{x, y, z, hull});
    return {hull, lengths};
}

bool sync_convex(MeshCollider* c, Transform* t, const render::Mesh& mesh, Rigidbody* rb, uint64_t version,
                 bool mark_seen = true, bool* trigger_out = nullptr, bool attach_bodies = true) {
    if (rb && rb->persistent_asset) return false;
    auto& entry = world.convexes.get_or_create(c->creation, c->physics3d_convex_slot_);
    if (mark_seen) entry.seen = true;
    const unsigned layer = c->game_object->layer;
    const auto mask = settings().layers[layer];
    const bool changed = version != entry.version || entry.shape.revision != mesh.revision();
    const auto surface = surface_of(c->material_id);
    const uint8_t listen = rb ? uint8_t(kContactListenAll) : contact_listen_for(c->game_object);
    const bool trig_listen = rb
        ? (c->is_trigger ? (trigger_listen_for(c->game_object) || trigger_listen_for(rb->game_object))
                         : trigger_listen_for(rb->game_object))
        : trigger_listen_for(c->game_object);
    world.has_triggers |= c->is_trigger;
    if (trigger_out) *trigger_out |= c->is_trigger;
    if (!rb && entry.id && !changed && layer == entry.layer && mask == entry.mask &&
        entry.trigger == c->is_trigger && entry.surface == surface) {
        if (entry.contact_listen != listen) {
            world.scene->set_contact_listen(entry.id, listen);
            entry.contact_listen = listen;
        }
        if (entry.trigger_listen != trig_listen) {
            world.scene->set_trigger_listen(entry.id, trig_listen);
            entry.trigger_listen = trig_listen;
        }
        return false;
    }
    Convex next_geom = changed ? convex_geometry(mesh, *t) : entry.shape.geometry;
    // Static convex collider whose geometry, layer, mask, trigger and surface are unchanged only
    // needs an in-place pose update (avoids remove/add and static pruner rebuilds).
    if (!rb && entry.id && layer == entry.layer && mask == entry.mask &&
        entry.trigger == c->is_trigger && entry.surface == surface &&
        next_geom.hull == entry.shape.geometry.hull && same(next_geom.scale, entry.shape.geometry.scale)) {
        entry.version = version;
        entry.shape.revision = mesh.revision();
        if (entry.contact_listen != listen) {
            world.scene->set_contact_listen(entry.id, listen);
            entry.contact_listen = listen;
        }
        if (entry.trigger_listen != trig_listen) {
            world.scene->set_trigger_listen(entry.id, trig_listen);
            entry.trigger_listen = trig_listen;
        }
        world.scene->set_static_pose(entry.id, {t->position(), t->rotation()});
        return false;
    }
    const bool hull_changed = next_geom.hull != entry.shape.geometry.hull;
    const bool had_id = entry.id != no_body;
    if (entry.id) world.scene->remove(entry.id);
    if (changed) entry.shape = {mesh.revision(), std::move(next_geom)};
    entry.version = version;
    entry.layer = layer;
    entry.mask = mask;
    entry.trigger = c->is_trigger;
    entry.trigger_listen = trig_listen;
    entry.surface = surface;
    entry.contact_listen = listen;
    entry.id = no_body;
    const auto& shape = entry.shape.geometry;
    if (!shape.valid()) return hull_changed;
    if (rb) {
        world.colliders.set_owner_rb(c->creation, rb, graveyard_flush_epoch());
        if (attach_bodies)
            world.bodies.attach(rb, t, {shape, {}, layer, mask, c->creation, c->is_trigger, surface, listen, trig_listen});
    } else {
        world.colliders.set_owner_rb(c->creation, nullptr, 0);
        entry.id = world.scene->add({shape, {t->position(), t->rotation()}, Motion::Static,
                                     1, layer, mask, c->creation, c->is_trigger, surface, listen, trig_listen});
        if (!had_id && entry.id) entry.created_step = world.fixed_step_count;
    }
    return hull_changed;
}

constexpr uint8_t kSyncMeshConvexChanged = 1u << 0;
constexpr uint8_t kSyncMeshTriChanged = 1u << 1;

// Share a single local-space cooked PxTriangleMesh across orthogonal (unskewed) static instances
// via PxMeshScale (including negative/mirrored scales, which PhysX flips automatically). Only
// sheared or out-of-range scales fall back to baking the linear basis per instance. Keeping rigid
// translation and rotation on the PxRigidStatic actor lets moving or rotating static MeshColliders
// update in-place without re-cooking or recreating the actor.
uint8_t sync_mesh(MeshCollider* c, bool mark_seen = true, uint64_t cur_flush = 0,
                  std::vector<MeshCollider*>* body_attached = nullptr, bool* trigger_out = nullptr,
                  bool attach_bodies = true) {
    auto* t = active_transform(c);
    if (!t) return 0;
    if (!t->physics3d_watched) t->watch_physics3d();
    uint64_t version = 0;
    auto* rb = attached_body_and_version(t, version);
    if (rb && body_attached) body_attached->push_back(c);
    if (c->convex) {
        auto& centry = world.convexes.get_or_create(c->creation, c->physics3d_convex_slot_);
        const uint64_t flush = cur_flush ? cur_flush : graveyard_flush_epoch();
        auto* mesh = resolve_mesh_fast(c->mesh_id, centry.mesh_id, centry.mesh_ptr, centry.mesh_flush_epoch, flush);
        if (!mesh) {
            if (!mark_seen && centry.shape.geometry.hull) {
                if (centry.id) world.scene->remove(centry.id);
                world.convexes.erase_serial(c->creation);
                return kSyncMeshConvexChanged;
            }
            return 0;
        }
        mesh->watch_physics3d();
        return sync_convex(c, t, *mesh, rb, version, mark_seen, trigger_out, attach_bodies) ? kSyncMeshConvexChanged : 0;
    }
    if (c->is_trigger || rb) return 0;
    const uint64_t flush = cur_flush ? cur_flush : graveyard_flush_epoch();
    auto* existing = world.meshes.find_ptr(c->creation, c->physics3d_slot_);
    render::Mesh* mesh = nullptr;
    if (existing) {
        mesh = resolve_mesh_fast(c->mesh_id, existing->mesh_id, existing->mesh_ptr, existing->mesh_flush_epoch, flush);
    } else if (c->mesh_id != 0) {
        int32_t cid = 0;
        render::Mesh* cptr = nullptr;
        uint64_t cflush = 0;
        mesh = resolve_mesh_fast(c->mesh_id, cid, cptr, cflush, flush);
    }
    if (!mesh) {
        if (!mark_seen && existing) {
            const bool had_tri = existing->shape.mesh != nullptr;
            if (existing->id) world.scene->remove(existing->id);
            world.meshes.erase_serial(c->creation);
            return had_tri ? kSyncMeshTriChanged : 0;
        }
        return 0;
    }
    auto& entry = existing ? *existing : world.meshes.get_or_create(c->creation, c->physics3d_slot_);
    entry.mesh_id = c->mesh_id;
    entry.mesh_ptr = mesh;
    entry.mesh_flush_epoch = flush;
    mesh->watch_physics3d();
    if (mark_seen) entry.seen = true;
    const unsigned layer = c->game_object->layer;
    const auto mask = settings().layers[layer];
    const auto surface = surface_of(c->material_id);
    const uint8_t listen = contact_listen_for(c->game_object);
    const bool trig_listen = trigger_listen_for(c->game_object);
    const bool fast = c->fast_midphase() && supports_fast_midphase();
    const bool same_geometry = entry.shape.revision == mesh->revision() && entry.shape.fast_midphase == fast;
    if (entry.version == version && same_geometry && entry.layer == layer &&
        entry.mask == mask && entry.surface == surface) {
        if (entry.id && entry.contact_listen != listen) {
            world.scene->set_contact_listen(entry.id, listen);
            entry.contact_listen = listen;
        }
        if (entry.id && entry.trigger_listen != trig_listen) {
            world.scene->set_trigger_listen(entry.id, trig_listen);
            entry.trigger_listen = trig_listen;
        }
        return 0;
    }
    Vector3 pos, wa, wb, wc;
    Quaternion rot;
    t->world_pose_and_basis(pos, rot, wa, wb, wc);
    // Normalize before conjugating (matching Transform::lossy_scale() / Unity GetWorldScaleLossy())
    // so near-unit quaternions (len2 = 1 + 1 ULP) do not shrink PxMeshScale by 3 ULPs.
    const Quaternion qn = unity_math::qnormalize(rot);
    const Quaternion inv{-qn.x, -qn.y, -qn.z, qn.w};
    const Vector3 a = rotate(inv, wa);
    const Vector3 b = rotate(inv, wb);
    const Vector3 cv = rotate(inv, wc);
    auto basis_close = [](Vector3 u, Vector3 v) {
        const Vector3 d{u.x - v.x, u.y - v.y, u.z - v.z};
        return d.x * d.x + d.y * d.y + d.z * d.z < 1e-10f;
    };
    if (entry.id && same_geometry && entry.layer == layer && entry.mask == mask &&
        entry.surface == surface && basis_close(entry.basis_a, a) && basis_close(entry.basis_b, b) &&
        basis_close(entry.basis_c, cv)) {
        entry.version = version;
        if (entry.contact_listen != listen) {
            world.scene->set_contact_listen(entry.id, listen);
            entry.contact_listen = listen;
        }
        if (entry.trigger_listen != trig_listen) {
            world.scene->set_trigger_listen(entry.id, trig_listen);
            entry.trigger_listen = trig_listen;
        }
        world.scene->set_static_pose(entry.id, {pos, rot});
        return 0;
    }

    const uint64_t prev_created_step = entry.id ? entry.created_step : world.fixed_step_count;
    const auto prev_mesh = entry.shape.mesh;
    if (entry.id) world.scene->remove(entry.id);
    const int32_t cached_mesh_id = entry.mesh_id;
    render::Mesh* cached_mesh_ptr = entry.mesh_ptr;
    const uint64_t cached_flush = entry.mesh_flush_epoch;
    entry = {};
    entry.version = version;
    entry.shape.revision = mesh->revision();
    entry.shape.fast_midphase = fast;
    entry.layer = layer;
    entry.mask = mask;
    entry.seen = mark_seen;
    entry.surface = surface;
    entry.contact_listen = listen;
    entry.trigger_listen = trig_listen;
    entry.created_step = prev_created_step;
    entry.basis_a = a;
    entry.basis_b = b;
    entry.basis_c = cv;
    entry.mesh_id = cached_mesh_id;
    entry.mesh_ptr = cached_mesh_ptr;
    entry.mesh_flush_epoch = cached_flush;

    const float det = unity_math::dot(a, unity_math::cross(b, cv));
    if (!std::isfinite(det) || det == 0) return prev_mesh ? kSyncMeshTriChanged : 0;

    // Orthogonal axis-aligned scale (no shear) within PhysX PxMeshScale limits [1e-6, 1e6] can
    // share one local-space cooked PxTriangleMesh across all instances of this Mesh revision.
    const float sx = a.x, sy = b.y, sz = cv.z;
    const float off_a = a.y * a.y + a.z * a.z;
    const float off_b = b.x * b.x + b.z * b.z;
    const float off_c = cv.x * cv.x + cv.y * cv.y;
    const float ax = std::abs(sx), ay = std::abs(sy), az = std::abs(sz);
    const bool can_share_cooked =
        std::isfinite(sx) && std::isfinite(sy) && std::isfinite(sz) &&
        ax >= 1e-6f && ax <= 1e6f && ay >= 1e-6f && ay <= 1e6f && az >= 1e-6f && az <= 1e6f &&
        off_a <= 1e-10f * sx * sx && off_b <= 1e-10f * sy * sy && off_c <= 1e-10f * sz * sz;

    if (can_share_cooked) {
        std::shared_ptr<const CookedTriangleMesh> cooked;
        auto& cache = world.tri_meshes[fast];
        if (auto it = cache.find(mesh->revision()); it != cache.end()) {
            cooked = it->second;
        } else {
            if (!mesh->ensure_cpu_data()) return prev_mesh ? kSyncMeshTriChanged : 0;
            const auto* positions = mesh->channel(0);
            if (!positions || !mesh->has_cpu_data() || positions->count() < 3)
                return prev_mesh ? kSyncMeshTriChanged : 0;
            TriangleMesh data;
            data.fast_midphase = fast;
            data.vertices.reserve(positions->count());
            for (uint32_t i = 0; i < positions->count(); ++i) {
                float p[4];
                positions->read_floats(i, p);
                data.vertices.push_back({p[0], p[1], p[2]});
            }
            std::vector<uint32_t> indices;
            for (int s = 0; s < mesh->submesh_count(); ++s) {
                if (mesh->topology(s) != 0) continue;  // MeshTopology.Triangles
                if (!mesh->read_indices(s, true, indices) || indices.size() % 3)
                    return prev_mesh ? kSyncMeshTriChanged : 0;
                data.indices.insert(data.indices.end(), indices.begin(), indices.end());
            }
            if (data.indices.empty()) return prev_mesh ? kSyncMeshTriChanged : 0;
            cooked = world.scene->cook_triangle_mesh(data);
            if (cooked) cache.emplace(mesh->revision(), cooked);
        }
        if (cooked) {
            entry.id = world.scene->add_static_mesh(cooked, {sx, sy, sz}, {pos, rot}, layer, mask, c->creation,
                                                    surface, listen, trig_listen);
            if (entry.id) entry.shape.mesh = cooked;
        }
        return ((prev_mesh && prev_mesh != entry.shape.mesh) || (cooked && !entry.id)) ? kSyncMeshTriChanged : 0;
    }

    if (!mesh->ensure_cpu_data()) return prev_mesh ? kSyncMeshTriChanged : 0;
    const auto* positions = mesh->channel(0);
    if (!positions || !mesh->has_cpu_data() || positions->count() < 3)
        return prev_mesh ? kSyncMeshTriChanged : 0;
    TriangleMesh data;
    data.fast_midphase = fast;
    data.vertices.reserve(positions->count());
    for (uint32_t i = 0; i < positions->count(); ++i) {
        float p[4];
        positions->read_floats(i, p);
        data.vertices.push_back({a.x * p[0] + b.x * p[1] + cv.x * p[2],
                                 a.y * p[0] + b.y * p[1] + cv.y * p[2],
                                 a.z * p[0] + b.z * p[1] + cv.z * p[2]});
    }
    std::vector<uint32_t> indices;
    for (int s = 0; s < mesh->submesh_count(); ++s) {
        if (mesh->topology(s) != 0) continue;  // MeshTopology.Triangles
        if (!mesh->read_indices(s, true, indices) || indices.size() % 3)
            return prev_mesh ? kSyncMeshTriChanged : 0;
        data.indices.insert(data.indices.end(), indices.begin(), indices.end());
    }
    if (data.indices.empty()) return prev_mesh ? kSyncMeshTriChanged : 0;
    if (det < 0) {
        for (size_t i = 0; i < data.indices.size(); i += 3) std::swap(data.indices[i + 1], data.indices[i + 2]);
    }
    entry.id = world.scene->add_static_mesh(data, {pos, rot}, layer, mask, c->creation, surface, listen, trig_listen);
    return prev_mesh ? kSyncMeshTriChanged : 0;
}

template<class C, class T>
void sync_collider(C* c, const T& shape, StaticTable<StaticCollider<T>>& statics,
                   bool mark_seen = true, std::vector<C*>* body_attached = nullptr, bool* trigger_out = nullptr,
                   const Pose* known_static_pose = nullptr, const Vector3* known_static_scale = nullptr,
                   uint64_t known_version = 0, bool check_listen = true, bool attach_bodies = true,
                   Rigidbody* known_rb = nullptr, const Rigidbodies::RootAttachCache* root_cache = nullptr) {
    auto* t = active_transform(c);
    if (!t) return;
    if (!t->physics3d_watched) t->watch_physics3d();
    Attachment part;
    part.layer = c->game_object->layer;
    part.collision_mask = settings().layers[part.layer];
    part.collider = c->creation;
    part.trigger = c->is_trigger;
    part.surface = surface_of(c->material_id);
    world.has_triggers |= part.trigger;
    if (trigger_out) *trigger_out |= part.trigger;
    part.local.position = shape.center;
    uint64_t version = known_version;
    if (!known_static_pose) {
        Rigidbody* rb = known_rb;
        if (!rb) {
            rb = attached_body_and_version(t, version);
        } else if (t == rb->transform() && version == 0) {
            uint64_t v = t->transform_version;
            for (const Transform* p = t->parent; p; p = p->parent)
                if (p->transform_version > v) v = p->transform_version;
            version = v;
        }
        if (rb) {
            world.colliders.set_owner_rb(c->creation, rb, graveyard_flush_epoch());
            if (body_attached) body_attached->push_back(c);
            if (attach_bodies && !rb->persistent_asset) {
                part.trigger_listen = part.trigger
                    ? (trigger_listen_for(c->game_object) || trigger_listen_for(rb->game_object))
                    : trigger_listen_for(rb->game_object);
                const bool same_root = (t == rb->transform());
                const Vector3 ls = same_root ? world.bodies.collider_scale(*rb, version) : t->lossy_scale();
                if (geometry(shape, ls, part))
                    world.bodies.attach(rb, t, part, same_root ? &ls : nullptr, root_cache);
            }
            return;
        }
        world.colliders.set_owner_rb(c->creation, nullptr, 0);
    }

    auto& entry = statics.get_or_create(c->creation, c->physics3d_slot_);
    if (mark_seen) entry.seen = true;
    const uint8_t listen = (check_listen || !entry.id) ? contact_listen_for(c->game_object) : entry.contact_listen;
    const bool trig_listen = (check_listen || !entry.id) ? trigger_listen_for(c->game_object) : entry.trigger_listen;
    // Transform versions use one monotonic counter, including reparenting. Avoid rebuilding unchanged statics.
    if (version == entry.version && same(shape, entry.shape) && part.layer == entry.layer &&
        part.collision_mask == entry.mask && part.trigger == entry.trigger && part.surface == entry.surface) {
        if (entry.id && entry.contact_listen != listen) {
            world.scene->set_contact_listen(entry.id, listen);
            entry.contact_listen = listen;
        }
        if (entry.id && entry.trigger_listen != trig_listen) {
            world.scene->set_trigger_listen(entry.id, trig_listen);
            entry.trigger_listen = trig_listen;
        }
        return;
    }

    Vector3 ls;
    Vector3 wcenter;
    Quaternion wrot;
    if (known_static_pose && known_static_scale) {
        ls = *known_static_scale;
        wrot = known_static_pose->rotation;
        if (shape.center.x == 0.f && shape.center.y == 0.f && shape.center.z == 0.f) {
            wcenter = known_static_pose->position;
        } else {
            const Vector3 off = rotate(wrot, {shape.center.x * ls.x, shape.center.y * ls.y, shape.center.z * ls.z});
            wcenter = {known_static_pose->position.x + off.x, known_static_pose->position.y + off.y,
                       known_static_pose->position.z + off.z};
        }
    } else {
        t->world_point_rot_lossy_scale(shape.center, wcenter, wrot, ls);
    }
    if (entry.id && same(shape, entry.shape) && near_scale(ls, entry.cached_scale) && part.layer == entry.layer &&
        part.collision_mask == entry.mask && part.trigger == entry.trigger && part.surface == entry.surface) {
        entry.version = version;
        if (entry.contact_listen != listen) {
            world.scene->set_contact_listen(entry.id, listen);
            entry.contact_listen = listen;
        }
        if (entry.trigger_listen != trig_listen) {
            world.scene->set_trigger_listen(entry.id, trig_listen);
            entry.trigger_listen = trig_listen;
        }
        const Pose next_pose{wcenter, wrot * entry.cached_shape_rot};
        if (!same_pose(next_pose, entry.cached_pose)) {
            entry.cached_pose = next_pose;
            if (entry.handle) world.scene->set_static_pose_fast(entry.handle, entry.id, next_pose, entry.trigger);
            else world.scene->set_static_pose(entry.id, next_pose);
        }
        return;
    }

    const uint64_t prev_created_step = entry.id ? entry.created_step : world.fixed_step_count;
    if (entry.id) world.scene->remove(entry.id);
    entry = {};
    entry.version = version;
    entry.shape = shape;
    entry.layer = part.layer;
    entry.mask = part.collision_mask;
    entry.trigger = part.trigger;
    entry.trigger_listen = trig_listen;
    entry.seen = mark_seen;
    entry.surface = part.surface;
    entry.contact_listen = listen;
    entry.cached_scale = ls;
    entry.created_step = prev_created_step;
    if (!geometry(shape, ls, part)) return;
    entry.cached_shape_rot = part.local.rotation;
    Body body;
    body.shape = part.shape;
    body.pose = {wcenter, wrot * part.local.rotation};
    entry.cached_pose = body.pose;
    body.layer = part.layer;
    body.collision_mask = part.collision_mask;
    body.collider = part.collider;
    body.trigger = part.trigger;
    body.surface = part.surface;
    body.contact_listen = listen;
    body.trigger_listen = trig_listen;
    entry.id = world.scene->add(body);
    entry.handle = entry.id ? world.scene->static_handle(entry.id) : StaticHandle{};
}

void remove_controller(const ControllerEntry& entry) {
    if (entry.query_body) world.scene->remove(entry.query_body);
    if (entry.id != no_controller) world.scene->remove_controller(entry.id);
}

void sync_controller(CharacterController* c, Transform* t, bool mark_seen = true) {
    t->watch_physics3d();
    auto& entry = world.controllers[c->creation];
    if (mark_seen) entry.seen = true;
    const auto& shape = c->shape;
    const auto scale = t->lossy_scale();
    CapsuleController next;
    next.collider = c->creation;
    next.position = t->transform_point(shape.center);
    next.radius = shape.radius * std::max(std::abs(scale.x), std::abs(scale.z));
    // PhysX requires a nonzero length between the two cap centres, even for a crouched capsule.
    next.height = std::max(shape.height * std::abs(scale.y), 2 * next.radius + 0.0001f);
    next.skin_width = std::max(shape.skin_width, 0.0001f);
    next.step_offset = std::clamp(shape.step_offset, 0.f, next.height);
    next.slope_limit_degrees = std::clamp(shape.slope_limit, 0.f, 90.f);
    next.layer = c->game_object->layer;
    next.collision_mask = settings().layers[next.layer];
    next.trigger_listen = trigger_listen_for(c->game_object);

    const auto& old = entry.capsule;
    if (entry.id != no_controller && same(old.position, next.position) && old.radius == next.radius &&
        old.height == next.height && old.skin_width == next.skin_width && old.step_offset == next.step_offset &&
        old.slope_limit_degrees == next.slope_limit_degrees && old.layer == next.layer &&
        old.collision_mask == next.collision_mask) {
        if (old.trigger_listen != next.trigger_listen) {
            world.scene->set_controller_trigger_listen(entry.id, next.trigger_listen);
            entry.capsule.trigger_listen = next.trigger_listen;
        }
        return;
    }
    const uint64_t prev_created_step = entry.id != no_controller ? entry.created_step : world.fixed_step_count;
    remove_controller(entry);
    entry = {world.scene->add_controller(next), no_body, next, mark_seen, prev_created_step};
    if (entry.id == no_controller) return;

    // Unity queries see 80% of both dimensions (physics3d-controller probe).
    // A zero simulation mask keeps the query body out of contacts, controller
    // sweeps and trigger pairs. Movement and triggers still use the full capsule.
    constexpr float query_scale = 0.8f;
    Body body;
    body.shape = Capsule{query_scale * next.radius, query_scale * (next.height * 0.5f - next.radius)};
    body.pose.position = next.position;
    body.motion = Motion::Kinematic;
    body.layer = next.layer;
    body.collision_mask = 0;
    body.collider = next.collider;
    entry.query_body = world.scene->add(body);
}

struct Participant {
    Behaviour* collider = nullptr;
    Rigidbody* body = nullptr;
    bool trigger = false;
    uint32_t body_id() const { return body ? body->creation : 0; }
    bool dynamic() const { return body && !body->dynamics.kinematic; }
};

Participant participant(uint32_t serial) {
    auto* hit = world.colliders.find(serial);
    if (!hit) return {};
    auto& ref = *hit;
    Object* obj = nullptr;
    const uint64_t cur_flush = graveyard_flush_epoch();
    if (ref.ptr && ref.flush_epoch == cur_flush) {
        obj = ref.ptr;
        if (obj->destroyed || obj->destroying || obj->creation != serial) return {};
    } else {
        obj = find_object(ref.instance_id);
        if (!obj || obj->creation != serial) return {};
        ref.ptr = static_cast<Behaviour*>(obj);
        ref.flush_epoch = cur_flush;
    }
    // Only supported collider classes enter the reverse index.
    auto* c = static_cast<Behaviour*>(obj);
    auto* t = active_transform(c);
    if (!t) return {};
    if (fast_object_cast<CharacterController>(c)) return {c};
    auto* rb = attached_rigidbody(t);
    if (rb && (!rb->detect_collisions || rb->destroying || rb->game_object->destroying)) return {};
    auto* trigger = trigger_flag(c);
    return {c, rb, trigger && *trigger};
}

// A trigger sends to its own GameObject and its Rigidbody. A solid child sends
// only to the body. Resolve both sides again after every call into game code.
bool send_trigger_pair(uint32_t first, uint32_t second, player::Physics3DMessage message) {
    const uint8_t msg_bit = uint8_t(1u << uint8_t(message));
    bool invoked = false;
    auto send = [message, msg_bit, &invoked](GameObject* go, Behaviour* collider) {
        if ((player::physics3d_message_mask(go) & msg_bit) == 0) return;
        if (auto* arg = managed::wrapper_of(collider)) {
            invoked = true;
            player::send_physics_message(go, message, arg);
        }
    };
    auto a = participant(first);
    auto b = participant(second);
    if (!a.collider || !b.collider) return false;

    auto dispatch_one = [&](uint32_t self_id, uint32_t other_id, Participant& self, Participant& other) {
        if (self.trigger || !self.body) {
            const bool compound = self.body && self.body->game_object != self.collider->game_object;
            const bool before = invoked;
            send(self.collider->game_object, other.collider);
            if (!compound) return;
            if (invoked != before) {
                self = participant(self_id);
                other = participant(other_id);
                if (!self.body || !other.collider || self.body->game_object == self.collider->game_object) return;
            }
        }
        send(self.body->game_object, other.collider);
    };

    dispatch_one(first, second, a, b);
    if (invoked) {
        b = participant(second);
        a = participant(first);
        if (!b.collider || !a.collider) return true;
    }
    dispatch_one(second, first, b, a);
    return invoked;
}

bool solid_pair(const Participant& a, const Participant& b) {
    if (!a.collider || !b.collider || a.trigger || b.trigger || a.body == b.body ||
        !(a.dynamic() || b.dynamic())) return false;
    const auto x = a.collider->game_object->layer, y = b.collider->game_object->layer;
    const auto& masks = settings().layers;
    return (masks[x] & (1u << y)) && (masks[y] & (1u << x));
}

// Removal does not send Exit. Forget the pair even if the collider is enabled again
// before the next fixed step, including when game code synchronized inside a callback.
void forget_inactive_pairs() {
    if (world.overlaps.empty() && world.touching.empty()) return;
    if (!world.overlaps.empty()) {
        const uint64_t pass = ++world.forget_pass_epoch;
        auto is_valid = [pass](uint32_t serial) -> bool {
            if (auto* ref = world.colliders.find(serial)) {
                if (ref->forget_pass_epoch == pass) return ref->forget_valid;
                const bool ok = participant(serial).collider != nullptr;
                ref->forget_pass_epoch = pass;
                ref->forget_valid = ok;
                return ok;
            }
            return false;
        };
        auto& pairs = world.overlaps;
        pairs.erase(std::remove_if(pairs.begin(), pairs.end(), [&is_valid](TriggerPair pair) {
            return !is_valid(pair.first) || !is_valid(pair.second);
        }), pairs.end());
    }
    for (auto it = world.touching.begin(); it != world.touching.end();) {
        auto a = participant(it->first.first), b = participant(it->first.second);
        if (!solid_pair(a, b) || a.body_id() != it->second.body_a || b.body_id() != it->second.body_b)
            it = world.touching.erase(it);
        else ++it;
    }
}

void forget_inactive_pairs_for_body(uint32_t body_serial) {
    if (!world.overlaps.empty()) {
        auto& pairs = world.overlaps;
        pairs.erase(std::remove_if(pairs.begin(), pairs.end(), [](TriggerPair pair) {
            return !participant(pair.first).collider || !participant(pair.second).collider;
        }), pairs.end());
    }
    for (auto it = world.touching.begin(); it != world.touching.end();) {
        if (it->second.body_a == body_serial || it->second.body_b == body_serial)
            it = world.touching.erase(it);
        else
            ++it;
    }
}

void dispatch_collisions() {
    struct Event {
        ContactReport report;
        player::Physics3DMessage message;
        uint32_t body_a, body_b;
        Participant cached_a, cached_b;
        bool has_cached;
    };
    static std::vector<Event> events;
    events.clear();
    // A changed shape, mass or static pose replaces a PhysX actor. Keep the
    // logical contact across replacements if the same colliders still touch.
    auto pair_ignored = [](uint32_t a, uint32_t b) {
        if (world.ignored_pairs.empty() || !a || !b || a == b) return false;
        const uint64_t key = a < b ? (uint64_t(a) << 32) | b : (uint64_t(b) << 32) | a;
        return world.ignored_pairs.find(key) != world.ignored_pairs.end();
    };
    world.scene->take_contacts(world.contact_scratch);
    for (auto& r : world.contact_scratch) {
        const ColliderPair key = std::minmax(r.first, r.second);
        auto a = participant(r.first), b = participant(r.second);
        if (!solid_pair(a, b)) continue;
        if (!r.lost && pair_ignored(r.first, r.second)) continue;
        player::Physics3DMessage message;
        if (r.lost) {
            if (!world.touching.erase(key)) continue;
            message = player::Physics3DMessage::CollisionExit;
        } else {
            Touch touch{r.actor_a, r.actor_b, a.body_id(), b.body_id()};
            if (r.first != key.first) std::swap(touch.body_a, touch.body_b);
            bool entered = world.touching.insert_or_assign(key, touch).second;
            message = entered ? player::Physics3DMessage::CollisionEnter
                              : player::Physics3DMessage::CollisionStay;
        }
        events.push_back({std::move(r), message, a.body_id(), b.body_id(), a, b, true});
    }
    // A removed actor cannot report a usable lost pair. A sleeping pair also
    // has no report, but both its actors are still present and must stay paired.
    // Only scan world.touching when at least one actor was removed since the last check.
    const uint64_t rem_ep = world.scene->removal_epoch();
    if (rem_ep != world.last_removal_epoch) {
        world.last_removal_epoch = rem_ep;
        for (auto it = world.touching.begin(); it != world.touching.end();) {
            const auto& t = it->second;
            if (world.scene->has_body(t.actor_a) && world.scene->has_body(t.actor_b)) {
                ++it;
                continue;
            }
            const auto [a, b] = it->first;
            events.push_back({{a, b, 0, 0, true, {}, {}, {}}, player::Physics3DMessage::CollisionExit,
                              t.body_a, t.body_b, {}, {}, false});
            it = world.touching.erase(it);
        }
    }
    bool invoked_any = false;
    for (const auto& e : events) {
        Participant a, b;
        if (!invoked_any && e.has_cached) {
            a = e.cached_a;
            b = e.cached_b;
        } else {
            a = participant(e.report.first);
            b = participant(e.report.second);
            if (!solid_pair(a, b) || a.body_id() != e.body_a || b.body_id() != e.body_b) continue;
        }
        const uint8_t msg_bit = uint8_t(1u << uint8_t(e.message));
        bool invoked_first = false;
        {
            auto* go = a.body ? a.body->game_object : a.collider->game_object;
            if (player::physics3d_message_mask(go) & msg_bit) {
                auto* arg = collision_argument(e.report, false, a.collider, b.collider, b.body);
                invoked_first = true;
                invoked_any = true;
                player::send_physics_message(go, e.message, arg);
            }
        }
        if (invoked_first) {
            // A previous recipient can destroy or reparent either collider, or resynchronize the scene.
            a = participant(e.report.first);
            b = participant(e.report.second);
            if (!solid_pair(a, b) || a.body_id() != e.body_a || b.body_id() != e.body_b) continue;
            if (e.message != player::Physics3DMessage::CollisionExit &&
                pair_ignored(e.report.first, e.report.second)) continue;
        }
        {
            auto* go = b.body ? b.body->game_object : b.collider->game_object;
            if (player::physics3d_message_mask(go) & msg_bit) {
                auto* arg = collision_argument(e.report, true, b.collider, a.collider, a.body);
                invoked_any = true;
                player::send_physics_message(go, e.message, arg);
            }
        }
    }
}

static bool collider_wants_trigger_stay(uint32_t serial, uint64_t meta_epoch) {
    auto* hit = world.colliders.find(serial);
    if (!hit) return false;
    auto& ref = *hit;
    if (ref.meta_epoch == meta_epoch) return ref.trig_stay_mask != 0;
    ref.meta_epoch = meta_epoch;
    auto p = participant(serial);
    ref.valid = (p.collider != nullptr);
    ref.go = p.collider ? p.collider->game_object : nullptr;
    ref.body = p.body;
    ref.is_trigger = p.trigger;
    uint8_t stay = 0;
    if (p.collider) {
        if (p.trigger || !p.body) {
            if (player::physics3d_message_mask(p.collider->game_object) & player::kPhysicsTriggerStay3D)
                stay = 1;
        }
        if (!stay && p.body) {
            if (player::physics3d_message_mask(p.body->game_object) & player::kPhysicsTriggerStay3D)
                stay = 1;
        }
    }
    ref.trig_stay_mask = stay;
    return stay != 0;
}

void dispatch_triggers(const std::vector<TriggerPair>& current) {
    const uint64_t str0 = g_structure_epoch.load(std::memory_order_relaxed);
    const uint64_t act0 = g_activity_epoch.load(std::memory_order_relaxed);
    const uint64_t rep0 = physics3d_reparent_generation();
    const uint64_t flush0 = graveyard_flush_epoch();
    const uint64_t mb0 = class_generation(ClassID::MonoBehaviour);
    if (flush0 != world.trig_meta_flush || act0 != world.trig_meta_act ||
        str0 != world.trig_meta_struct || rep0 != world.trig_meta_reparent ||
        mb0 != world.trig_meta_mb_gen) {
        ++world.trigger_meta_epoch;
        world.trig_meta_flush = flush0;
        world.trig_meta_act = act0;
        world.trig_meta_struct = str0;
        world.trig_meta_reparent = rep0;
        world.trig_meta_mb_gen = mb0;
    }
    bool invoked_any = false;
    // No iterators into the world or PhysX objects survive a callback. A handler
    // can destroy either collider, move a controller or call SyncTransforms.
    auto send = [&invoked_any](TriggerPair pair, player::Physics3DMessage message) {
        if (send_trigger_pair(pair.first, pair.second, message)) {
            invoked_any = true;
            const uint64_t str = g_structure_epoch.load(std::memory_order_relaxed);
            const uint64_t act = g_activity_epoch.load(std::memory_order_relaxed);
            const uint64_t rep = physics3d_reparent_generation();
            const uint64_t fl = graveyard_flush_epoch();
            const uint64_t mb = class_generation(ClassID::MonoBehaviour);
            if (fl != world.trig_meta_flush || act != world.trig_meta_act ||
                str != world.trig_meta_struct || rep != world.trig_meta_reparent ||
                mb != world.trig_meta_mb_gen) {
                ++world.trigger_meta_epoch;
                world.trig_meta_flush = fl;
                world.trig_meta_act = act;
                world.trig_meta_struct = str;
                world.trig_meta_reparent = rep;
                world.trig_meta_mb_gen = mb;
            }
        }
    };
    // Compare against live overlaps even on a cached sample. Collision callbacks can remove
    // pairs. Only changes require a snapshot and the two sorted passes (Exits before Enters).
    if (world.overlaps != current) {
        std::vector<TriggerPair> previous;
        previous.swap(world.previous_scratch);
        previous.swap(world.overlaps);
        world.overlaps = current;
        size_t pi = 0, ci = 0;
        const size_t pn = previous.size(), cn = current.size();
        while (pi < pn) {
            while (ci < cn && current[ci] < previous[pi]) ++ci;
            if (ci < cn && current[ci] == previous[pi]) {
                ++pi;
                ++ci;
            } else {
                send(previous[pi++], player::Physics3DMessage::TriggerExit);
            }
        }
        pi = ci = 0;
        while (ci < cn) {
            while (pi < pn && previous[pi] < current[ci]) ++pi;
            if (pi < pn && previous[pi] == current[ci]) {
                ++pi;
                ++ci;
            } else {
                send(current[ci++], player::Physics3DMessage::TriggerEnter);
            }
        }
        previous.swap(world.previous_scratch);
    }
    // Unity also sends Stay on the entering step (physics3d-trigger probe).
    for (auto pair : current) {
        const uint64_t mep = world.trigger_meta_epoch;
        if (!collider_wants_trigger_stay(pair.first, mep) &&
            !collider_wants_trigger_stay(pair.second, mep))
            continue;
        send(pair, player::Physics3DMessage::TriggerStay);
    }
    if (invoked_any) {
        const bool dirty =
            g_structure_epoch.load(std::memory_order_relaxed) != str0 ||
            g_activity_epoch.load(std::memory_order_relaxed) != act0 ||
            physics3d_reparent_generation() != rep0 ||
            !world.removals.empty();
        if (dirty) forget_inactive_pairs();
    }
}

}  // namespace

Settings& settings() {
    if (!project) project = load_settings();
    return *project;
}

void set_gravity(Vector3 gravity) {
    if (!std::isfinite(gravity.x) || !std::isfinite(gravity.y) || !std::isfinite(gravity.z)) return;
    if (world.scene) world.scene->set_gravity(gravity);
    settings().gravity = gravity;
}

void set_bounce_threshold(float threshold) {
    if (!std::isfinite(threshold) || threshold < 0) return;
    if (world.scene) world.scene->set_bounce_threshold(threshold);
    settings().bounce_threshold = threshold;
}

static uint64_t ignored_pair_key(uint32_t a, uint32_t b) {
    return a < b ? (uint64_t(a) << 32) | b : (uint64_t(b) << 32) | a;
}

static void decrement_ignored_count(uint32_t serial) {
    auto it = world.ignored_counts.find(serial);
    if (it != world.ignored_counts.end() && --it->second == 0) world.ignored_counts.erase(it);
}

void set_ignore_collision(Behaviour* a, Behaviour* b, bool ignore) {
    if (!a || !b || a == b || a->is_destroyed() || b->is_destroyed()) return;
    const uint32_t ca = a->creation, cb = b->creation;
    if (!ca || !cb || ca == cb) return;
    const uint64_t key = ignored_pair_key(ca, cb);
    if (ignore) {
        if (!world.ignored_pairs.insert(key).second) return;
        ++world.ignored_counts[ca];
        ++world.ignored_counts[cb];
    } else {
        if (!world.ignored_pairs.erase(key)) return;
        decrement_ignored_count(ca);
        decrement_ignored_count(cb);
    }
    if (world.scene) world.scene->set_ignore_collision(ca, cb, ignore);
}

bool get_ignore_collision(const Behaviour* a, const Behaviour* b) {
    if (!a || !b || a == b || a->is_destroyed() || b->is_destroyed() || world.ignored_pairs.empty()) return false;
    const uint32_t ca = a->creation, cb = b->creation;
    if (!ca || !cb || ca == cb) return false;
    return world.ignored_pairs.find(ignored_pair_key(ca, cb)) != world.ignored_pairs.end();
}

void clear_ignored_collisions(uint32_t collider_serial) {
    if (!collider_serial || world.ignored_counts.empty()) return;
    if (world.ignored_counts.find(collider_serial) == world.ignored_counts.end()) return;
    for (auto it = world.ignored_pairs.begin(); it != world.ignored_pairs.end();) {
        const uint32_t lo = uint32_t(*it >> 32);
        const uint32_t hi = uint32_t(*it);
        if (lo == collider_serial || hi == collider_serial) {
            decrement_ignored_count(lo == collider_serial ? hi : lo);
            it = world.ignored_pairs.erase(it);
        } else {
            ++it;
        }
    }
    world.ignored_counts.erase(collider_serial);
    if (world.scene) world.scene->clear_ignored_collisions(collider_serial);
}

size_t ignored_pair_count_for_test() { return world.ignored_pairs.size(); }

void note_disabled(const Component* c) {
    if (!c || !is_physics3d_component(c->class_id)) return;
    g_structure_epoch.fetch_add(1, std::memory_order_relaxed);
    bump_collider_class_epoch(c->class_id);
    enqueue_struct_dirty_one(c);
    if (world.scene && c->game_object && (c->destroying || c->game_object->destroying) &&
        (c->class_id == ClassID::BoxCollider || c->class_id == ClassID::SphereCollider ||
         c->class_id == ClassID::CapsuleCollider || c->class_id == ClassID::MeshCollider)) {
        world.notified_destroying_colliders.insert(c->creation);
    }
    if (c->class_id == ClassID::CharacterController)
        g_controller_activity_epoch.fetch_add(1, std::memory_order_relaxed);
    if (c->class_id == ClassID::CharacterJoint)
        g_joint_activity_epoch.fetch_add(1, std::memory_order_relaxed);
    if (c->class_id == ClassID::Rigidbody) {
        g_rigidbody_activity_epoch.fetch_add(1, std::memory_order_relaxed);
        const_cast<Rigidbody*>(static_cast<const Rigidbody*>(c))->forces = {};
        if (c->game_object) {
            Transform* t = c->game_object->transform();
            bump_subtree_collider_epochs(t);
            enqueue_struct_subtree(t);
            if (t && t->parent) {
                if (Rigidbody* anc_rb = attached_rigidbody(t->parent); anc_rb && !anc_rb->destroyed) {
                    world.bodies.invalidate_subtree_cache(anc_rb);
                    enqueue_struct_dirty_one(anc_rb);
                }
            }
        }
    }
    if (world.scene) world.removals.disabled(c->creation);
}

void note_state_changed(const Component* c) {
    if (!c || !is_physics3d_component(c->class_id)) return;
    g_structure_epoch.fetch_add(1, std::memory_order_relaxed);
    bump_collider_class_epoch(c->class_id);
    enqueue_struct_dirty_one(c);
    if (c->class_id == ClassID::Rigidbody && c->game_object) {
        Transform* t = c->game_object->transform();
        bump_subtree_collider_epochs(t);
        enqueue_struct_subtree(t);
        if (t && t->parent) {
            if (Rigidbody* anc_rb = attached_rigidbody(t->parent); anc_rb && !anc_rb->destroyed) {
                world.bodies.invalidate_subtree_cache(anc_rb);
                enqueue_struct_dirty_one(anc_rb);
            }
        }
    }
    if (c->class_id == ClassID::CharacterController)
        g_controller_activity_epoch.fetch_add(1, std::memory_order_relaxed);
}

void note_body_dirty(Rigidbody* rb) {
    if (!rb) return;
    world.bodies.queue_step(*rb);
    if (!world.scene || world.dirty_state_bodies.size() >= 1024) {
        mark_dirty();
        return;
    }
    const uint64_t cur_flush = graveyard_flush_epoch();
    for (auto& item : world.dirty_state_bodies) {
        if (item.creation == rb->creation) {
            item.ptr = rb;
            item.instance_id = rb->instance_id;
            item.flush_epoch = cur_flush;
            return;
        }
    }
    world.dirty_state_bodies.push_back({rb, rb->instance_id, rb->creation, cur_flush, 0, false});
}

void note_joints_dirty() {
    world.dirty_joints = true;
}

void note_material_changed(const PhysicsMaterial* m) {
    if (!m) return;
    const int32_t id = m->instance_id;
    if (project && project->default_material_id == id) {
        project->default_material = m->surface;
        mark_dirty();
        return;
    }
    for (auto* c : meshes.view())
        if (c && c->material_id == id) note_state_changed(c);
    for (auto* c : boxes.view())
        if (c && c->material_id == id) note_state_changed(c);
    for (auto* c : spheres.view())
        if (c && c->material_id == id) note_state_changed(c);
    for (auto* c : capsules.view())
        if (c && c->material_id == id) note_state_changed(c);
}

void mark_dirty() {
    g_structure_epoch.fetch_add(1, std::memory_order_relaxed);
    g_global_structure_epoch.fetch_add(1, std::memory_order_relaxed);
    world.force_full_struct_sync = true;
}

void mark_body_state_dirty(const Rigidbody& rb, bool dynamic_move) {
    world.bodies.queue_step(rb);
    if (dynamic_move) world.has_pending_dynamic_move = true;
}

uint64_t rigidbody_activity_epoch() {
    return g_rigidbody_activity_epoch.load(std::memory_order_relaxed);
}

uint64_t joint_activity_epoch() {
    return g_joint_activity_epoch.load(std::memory_order_relaxed);
}

SyncStats sync_stats_for_test() { return g_sync_stats; }
void reset_sync_stats_for_test() { g_sync_stats = {}; }
size_t hull_cache_size_for_test() { return world.hulls.size(); }

void note_disabled(const GameObject* go) {
    // Every synchronized actor marks its Transform. Skip unrelated hierarchies.
    const auto* t = go->transform();
    if (!t || !t->physics3d_watched) return;
    for (const auto* c : go->components)
        if (c && !c->destroyed) note_disabled(c);
}

// Destroy releases children before parents, preserving sibling order in each branch.
// RemovalBatch::flush releases pending joints before actors in this recorded order.
static void note_destroyed(const GameObject* go) {
    const auto* t = go->transform();
    if (!t) return;
    for (auto* child : t->children)
        if (child && child->game_object) note_destroyed(child->game_object);
    note_disabled(go);
}

void note_destroyed_hierarchy(const GameObject* root) {
    if (!world.scene) return;
    note_destroyed(root);
}

static void prune_unused_hulls() {
    ++g_sync_stats.hull_prunes;
    for (auto it = world.hulls.begin(); it != world.hulls.end();) {
        if (it->second.hull.use_count() == 1) it = world.hulls.erase(it);
        else ++it;
    }
}

static void prune_unused_tri_meshes() {
    for (auto& cache : world.tri_meshes) {
        for (auto it = cache.begin(); it != cache.end();) {
            if (it->second.use_count() == 1) it = cache.erase(it);
            else ++it;
        }
    }
}

static void clear_pending_dirty() {
    world.pending_roots.clear();
    world.pending_roots_idx.clear();
    world.pending_meshes.clear();
    world.pending_boxes.clear();
    world.pending_spheres.clear();
    world.pending_capsules.clear();
    world.pending_bodies.clear();
    world.pending_bodies_idx.clear();
    world.pending_body_shapes.clear();
    world.pending_controllers.clear();
    world.direct_dirty_body_shapes.clear();
    world.pending_dirty_layers = 0;
    world.subtree_layers.clear();
}

static void mark_dirty_subtree_collider_classes(Transform* root, bool& m_dirty, bool& b_dirty,
                                                bool& s_dirty, bool& c_dirty) {
    if (!root) return;
    world.subtree_stack.clear();
    world.subtree_stack.push_back(root);
    while (!world.subtree_stack.empty()) {
        Transform* node = world.subtree_stack.back();
        world.subtree_stack.pop_back();
        if (!node || node->destroyed || node->destroying || !node->physics3d_watched) continue;
        if (GameObject* go = node->game_object; go && go->has_activity_observer(GameObject::kObserverPhysics3D)) {
            for (Component* comp : go->components) {
                if (!comp) continue;
                switch (comp->class_id) {
                    case ClassID::MeshCollider: m_dirty = true; break;
                    case ClassID::BoxCollider: b_dirty = true; break;
                    case ClassID::SphereCollider: s_dirty = true; break;
                    case ClassID::CapsuleCollider: c_dirty = true; break;
                    default: break;
                }
            }
        }
        if (m_dirty && b_dirty && s_dirty && c_dirty) return;
        for (Transform* ch : node->children)
            if (ch) world.subtree_stack.push_back(ch);
    }
}

static bool sync_body_subtree_shapes(Rigidbody* rb, bool transforms_only = false);

static void sync_world(bool simulate, bool force_all = false) {
    ++g_sync_stats.full_syncs;
    const uint64_t cur_reparent = physics3d_reparent_generation();
    const uint64_t cur_structure = g_structure_epoch.load(std::memory_order_relaxed);
    const uint64_t cur_global_structure = g_global_structure_epoch.load(std::memory_order_relaxed);
    const uint64_t cur_contact_listen = g_contact_listen_epoch.load(std::memory_order_relaxed);
    const uint64_t cur_mesh_rev = render::Mesh::physics3d_revision();
    const uint64_t cur_controller_act = g_controller_activity_epoch.load(std::memory_order_relaxed);
    const uint64_t cur_instance = instance_id_change_epoch();
    const uint64_t cur_layer = physics3d_layer_generation();
    const uint64_t cur_mesh_act = g_mesh_act_epoch.load(std::memory_order_relaxed);
    const uint64_t cur_box_act = g_box_act_epoch.load(std::memory_order_relaxed);
    const uint64_t cur_sphere_act = g_sphere_act_epoch.load(std::memory_order_relaxed);
    const uint64_t cur_capsule_act = g_capsule_act_epoch.load(std::memory_order_relaxed);
    const uint64_t cur_flush = graveyard_flush_epoch();

    const bool had_scene = world.scene != nullptr;
    // A query or explicit sync can run before the next fixed step. Seed
    // established overlaps before a shape update flips its listener bit.
    if (had_scene) refresh_new_monobehaviour_listeners();
    bool can_skip_clean = !force_all && had_scene &&
                          world.reparent_epoch == cur_reparent &&
                          world.layer_epoch == cur_layer &&
                          world.synced_layers == settings().layers &&
                          world.instance_epoch == cur_instance &&
                          world.global_structure_epoch == cur_global_structure;

    bool dirty_tf_meshes = !world.pending_meshes.empty();
    bool dirty_tf_boxes = !world.pending_boxes.empty();
    bool dirty_tf_spheres = !world.pending_spheres.empty();
    bool dirty_tf_capsules = !world.pending_capsules.empty();
    if (can_skip_clean) {
        if (take_physics3d_dirty_transforms(world.dirty_buf)) {
            clear_physics3d_dirty_flags(world.dirty_buf);
            can_skip_clean = false;
        } else {
            for (Transform* t : world.dirty_buf)
                mark_dirty_subtree_collider_classes(t, dirty_tf_meshes, dirty_tf_boxes, dirty_tf_spheres,
                                                    dirty_tf_capsules);
            clear_physics3d_dirty_flags(world.dirty_buf);
            for (const auto& r : world.pending_roots) {
                if (dirty_tf_meshes && dirty_tf_boxes && dirty_tf_spheres && dirty_tf_capsules) break;
                Transform* t = (r.ptr && r.flush_epoch == cur_flush)
                                   ? ((!r.ptr->destroyed && !r.ptr->destroying && r.ptr->creation == r.creation) ? r.ptr : nullptr)
                                   : fast_object_cast<Transform>(find_object(r.instance_id));
                if (t && !t->destroyed && !t->destroying && t->creation == r.creation)
                    mark_dirty_subtree_collider_classes(t, dirty_tf_meshes, dirty_tf_boxes, dirty_tf_spheres,
                                                        dirty_tf_capsules);
            }
        }
    } else {
        clear_physics3d_dirty_transforms();
    }
    clear_pending_dirty();
    world.dirty_state_bodies.clear();
    world.dirty_struct.clear();
    world.dirty_controller_layers = false;
    world.dirty_joints = false;
    world.force_full_struct_sync = false;
    world.transform_epoch = Transform::physics3d_change_generation.load(std::memory_order_relaxed);
    world.reparent_epoch = cur_reparent;
    world.structure_epoch = cur_structure;
    world.global_structure_epoch = cur_global_structure;
    world.contact_listen_epoch = cur_contact_listen;
    const bool mesh_rev_changed = world.mesh_rev_epoch != cur_mesh_rev;
    world.mesh_rev_epoch = cur_mesh_rev;
    world.controller_activity_epoch = cur_controller_act;
    bool meshes_changed, boxes_changed, spheres_changed, capsules_changed, controllers_changed;
    const auto& live = controllers.view(&controllers_changed);
    auto by_creation = [](const auto* a, const auto* b) { return a->creation < b->creation; };
    const auto& live_meshes = meshes.view(by_creation, &meshes_changed);
    const auto& live_boxes = boxes.view(by_creation, &boxes_changed);
    const auto& live_spheres = spheres.view(by_creation, &spheres_changed);
    const auto& live_capsules = capsules.view(by_creation, &capsules_changed);
    if (live.empty() && live_meshes.empty() && live_boxes.empty() && live_spheres.empty() && live_capsules.empty() &&
        world.bodies.empty()) {
        if (world.scene) world = {};
        return;
    }
    if (!world.scene) {
        world.scene = Scene::create(settings().gravity, settings().contact_offset, settings().bounce_threshold,
                                    -1, settings().scene_options);
        if (!world.scene) {
            RERROR("physics3d", "Could not create PhysX scene");
            return;
        }
        {
            const char* env = std::getenv("RADICAL_PARALLEL_TRIGGERS");
            const bool par_trig = !env || (env[0] != '0' || env[1] != '\0');
            if (par_trig && FrameWorkers::available()) {
                world.scene->set_parallel_dispatch(&FrameWorkers::dispatch, FrameWorkers::count());
            }
        }
        for (uint64_t k : world.ignored_pairs)
            world.scene->set_ignore_collision(uint32_t(k >> 32), uint32_t(k), true);
    }
    // Every PhysX shape carries its own creation serial, even when multiple shapes share an actor.
    const size_t count = live_meshes.size() + live_boxes.size() + live_spheres.size() +
                         live_capsules.size() + live.size();
    if (meshes_changed || boxes_changed || spheres_changed || capsules_changed || controllers_changed ||
        world.instance_epoch != cur_instance ||
        world.colliders.entries.size() != count) {
        world.colliders.reset(count);
        for (auto* c : live_meshes) world.colliders.add(c, cur_flush);
        for (auto* c : live_boxes) world.colliders.add(c, cur_flush);
        for (auto* c : live_spheres) world.colliders.add(c, cur_flush);
        for (auto* c : live_capsules) world.colliders.add(c, cur_flush);
        for (auto* c : live) world.colliders.add(c, cur_flush);
    }

    const bool run_meshes = !can_skip_clean || meshes_changed || world.mesh_act_epoch != cur_mesh_act ||
                            mesh_rev_changed || dirty_tf_meshes;
    const bool run_boxes = !can_skip_clean || boxes_changed || world.box_act_epoch != cur_box_act || dirty_tf_boxes;
    const bool run_spheres =
        !can_skip_clean || spheres_changed || world.sphere_act_epoch != cur_sphere_act || dirty_tf_spheres;
    const bool run_capsules =
        !can_skip_clean || capsules_changed || world.capsule_act_epoch != cur_capsule_act || dirty_tf_capsules;
    world.mesh_act_epoch = cur_mesh_act;
    world.box_act_epoch = cur_box_act;
    world.sphere_act_epoch = cur_sphere_act;
    world.capsule_act_epoch = cur_capsule_act;

    if (run_meshes) {
        world.body_attached_meshes.clear();
        world.has_triggers_meshes = false;
        const auto& act_meshes = world.active_meshes.get(live_meshes, meshes.generation(), cur_mesh_act);
        for (auto* mesh : act_meshes)
            sync_mesh(mesh, true, cur_flush, &world.body_attached_meshes, &world.has_triggers_meshes, false);
        world.removals.collect_table(world.meshes);
        world.removals.collect_table(world.convexes);
    }
    if (run_boxes) {
        world.body_attached_boxes.clear();
        world.has_triggers_boxes = false;
        const auto& act_boxes = world.active_boxes.get(live_boxes, boxes.generation(), cur_box_act);
        for (auto* box : act_boxes)
            sync_collider(box, BoxShape{box->center, box->size}, world.boxes, true,
                          &world.body_attached_boxes, &world.has_triggers_boxes, nullptr, nullptr, 0, true, false);
        world.removals.collect_table(world.boxes);
    }
    if (run_spheres) {
        world.body_attached_spheres.clear();
        world.has_triggers_spheres = false;
        const auto& act_spheres = world.active_spheres.get(live_spheres, spheres.generation(), cur_sphere_act);
        for (auto* sphere : act_spheres)
            sync_collider(sphere, sphere->shape, world.spheres, true,
                          &world.body_attached_spheres, &world.has_triggers_spheres, nullptr, nullptr, 0, true, false);
        world.removals.collect_table(world.spheres);
    }
    if (run_capsules) {
        world.body_attached_capsules.clear();
        world.has_triggers_capsules = false;
        const auto& act_capsules = world.active_capsules.get(live_capsules, capsules.generation(), cur_capsule_act);
        for (auto* capsule : act_capsules)
            sync_collider(capsule, capsule->shape, world.capsules, true,
                          &world.body_attached_capsules, &world.has_triggers_capsules, nullptr, nullptr, 0, true, false);
        world.removals.collect_table(world.capsules);
    }
    world.has_triggers = world.has_triggers_meshes | world.has_triggers_boxes |
                         world.has_triggers_spheres | world.has_triggers_capsules;
    bool body_convex_changed = false;
    for (Rigidbody* rb : objects_of_class<Rigidbody>(ClassID::Rigidbody)) {
        if (!rb || rb->destroying || rb->persistent_asset || !rb->game_object ||
            !player::active_in_hierarchy_for_scripts(rb->game_object) || rb->game_object->destroying)
            continue;
        body_convex_changed |= sync_body_subtree_shapes(rb);
    }
    world.bodies.sync(*world.scene, simulate, world.removals);
    if (run_meshes || body_convex_changed) {
        prune_unused_hulls();
        if (run_meshes) prune_unused_tri_meshes();
    }
    world.joints.sync(*world.scene, world.bodies, world.removals);
    world.instance_epoch = cur_instance;
    world.layer_epoch = cur_layer;
    world.synced_layers = settings().layers;
    for (auto* c : live) {
        if (auto* t = active_transform(c)) sync_controller(c, t);
        else c->collision_flags = 0;
    }
    world.removals.collect(world.controllers);
    world.removals.flush(*world.scene);
    world.has_pending_dynamic_move = false;
    if (!had_scene) world.mb_listen_gen = reset_class_delta(ClassID::MonoBehaviour, &listener_reader);
    forget_inactive_pairs();
}

static bool query_structural_sync_needed() {
    return !world.scene ||
           meshes.generation() != class_generation(ClassID::MeshCollider) ||
           boxes.generation() != class_generation(ClassID::BoxCollider) ||
           spheres.generation() != class_generation(ClassID::SphereCollider) ||
           capsules.generation() != class_generation(ClassID::CapsuleCollider) ||
           controllers.generation() != class_generation(ClassID::CharacterController) ||
           world.instance_epoch != instance_id_change_epoch() ||
           world.layer_epoch != physics3d_layer_generation() ||
           world.synced_layers != settings().layers ||
           world.dirty_controller_layers ||
           world.controller_activity_epoch != g_controller_activity_epoch.load(std::memory_order_relaxed);
}

static bool query_full_sync_needed() {
    return query_structural_sync_needed() ||
           world.bodies.generation_changed() ||
           world.reparent_epoch != physics3d_reparent_generation() ||
           world.structure_epoch != g_structure_epoch.load(std::memory_order_relaxed) ||
           world.mesh_rev_epoch != render::Mesh::physics3d_revision() ||
           !world.removals.empty();
}

static bool full_sync_needed() {
    return query_full_sync_needed() ||
           world.dirty_joints ||
           world.joints.generation_changed() ||
           world.contact_listen_epoch != g_contact_listen_epoch.load(std::memory_order_relaxed);
}

static Rigidbody* own_rigidbody(GameObject* go) {
    if (!go || !go->has_activity_observer(GameObject::kObserverRigidbody)) return nullptr;
    for (auto* c : go->components)
        if (auto* rb = fast_object_cast<Rigidbody>(c); rb && !rb->destroying) return rb;
    return nullptr;
}

static bool is_uniform_scale_vec(Vector3 s);

static uint64_t rel_transform_version_to_root(const Transform* t, const Transform* root, bool& out_has_rect) {
    uint64_t v = 0;
    out_has_rect = (root->class_id == ClassID::RectTransform);
    for (const Transform* p = t; p && p != root; p = p->parent) {
        if (p->transform_version > v) v = p->transform_version;
        if (p->class_id == ClassID::RectTransform) out_has_rect = true;
    }
    return v;
}

static bool sync_body_subtree_shapes(Rigidbody* rb, bool transforms_only) {
    if (!rb || rb->destroyed || rb->destroying || rb->persistent_asset) return false;
    Transform* root = rb->transform();
    if (!root || !rb->game_object || rb->game_object->destroying ||
        !player::active_in_hierarchy_for_scripts(rb->game_object))
        return false;
    const uint64_t cur_flush = graveyard_flush_epoch();
    const uint32_t cur_root_subver = root->subtree_structure_version;
    const uint64_t cur_global_struct = g_global_structure_epoch.load(std::memory_order_relaxed);
    const uint64_t cur_reparent = physics3d_reparent_generation();
    const uint64_t cur_contact = g_contact_listen_epoch.load(std::memory_order_relaxed);
    const uint64_t cur_col_reset = world.colliders.reset_epoch;
    const uint64_t cur_box_cgen = class_generation(ClassID::BoxCollider);
    const uint64_t cur_sphere_cgen = class_generation(ClassID::SphereCollider);
    const uint64_t cur_capsule_cgen = class_generation(ClassID::CapsuleCollider);
    const uint64_t cur_mesh_cgen = class_generation(ClassID::MeshCollider);
    const uint64_t cur_rb_cgen = class_generation(ClassID::Rigidbody);
    const uint64_t cur_rb_act = g_rigidbody_activity_epoch.load(std::memory_order_relaxed);
    const uint64_t cur_cc_cgen = class_generation(ClassID::CharacterController);
    const uint64_t cur_cc_act = g_controller_activity_epoch.load(std::memory_order_relaxed);
    Vector3 root_pos, root_scale;
    Quaternion root_rot;
    uint64_t root_chain_tver = root->transform_version;
    bool root_uniform_anc = true;
    if (!root->parent && root->class_id == ClassID::Transform) {
        root_pos = root->local_position;
        root_rot = root->local_rotation;
        const bool ident_rot = (root_rot.x == 0.f && root_rot.y == 0.f && root_rot.z == 0.f);
        root_scale = ident_rot ? root->local_scale : root->lossy_scale();
    } else {
        for (const Transform* p = root->parent; p; p = p->parent) {
            if (p->transform_version > root_chain_tver) root_chain_tver = p->transform_version;
            const Vector3& ps = p->local_scale;
            if ((ps.x != ps.y || ps.y != ps.z) && !is_uniform_scale_vec(ps)) root_uniform_anc = false;
        }
        root->world_point_rot_lossy_scale({0, 0, 0}, root_pos, root_rot, root_scale);
    }
    Rigidbodies::RootAttachCache root_cache;
    root_cache.root = root;
    root_cache.root_pos = root_pos;
    root_cache.inv_root_rot = unity_math::inverse(root_rot);
    root_cache.root_scale = root_scale;
    world.bodies.prepare_root_attach_cache(rb, root_cache);
    const bool rb_trig_listen = trigger_listen_for(rb->game_object);
    const auto& s = settings();
    const auto& layer_masks = s.layers;
    const int32_t def_mat_id = s.default_material_id;
    const Surface def_surface = (def_mat_id == 0) ? s.default_material : surface_of(0);
    auto fast_surface_of = [&](int32_t mat_id) -> Surface {
        return (mat_id == 0) ? def_surface : surface_of(mat_id);
    };

    Rigidbodies::SubtreeCache* scache = world.bodies.subtree_cache(root_cache);
    if (transforms_only && scache && scache->valid && scache->root == root &&
        scache->root_subtree_ver == cur_root_subver && scache->global_structure_epoch == cur_global_struct &&
        scache->reparent_epoch == cur_reparent && scache->retire_epoch == cur_flush &&
        scache->contact_listen_epoch == cur_contact && scache->colliders_reset_epoch == cur_col_reset &&
        scache->box_cgen == cur_box_cgen && scache->sphere_cgen == cur_sphere_cgen &&
        scache->capsule_cgen == cur_capsule_cgen && scache->mesh_cgen == cur_mesh_cgen &&
        scache->rb_cgen == cur_rb_cgen && scache->rb_act_epoch == cur_rb_act &&
        scache->cc_cgen == cur_cc_cgen && scache->cc_act_epoch == cur_cc_act) {
        const bool root_geom_invariant =
            (root_chain_tver == scache->cached_root_chain_tver) ||
            (root_uniform_anc && scache->cached_root_uniform_anc &&
             same(root_scale, scache->cached_root_scale) &&
             same(root->local_scale, scache->cached_root_local_scale));
        if (!root_geom_invariant) {
            ++scache->root_geom_epoch;
            scache->cached_root_scale = root_scale;
            scache->cached_root_local_scale = root->local_scale;
            scache->cached_root_uniform_anc = root_uniform_anc;
        }
        scache->cached_root_chain_tver = root_chain_tver;
        const uint64_t cur_geom_epoch = scache->root_geom_epoch;
        bool ok = true;
        bool cached_convex_changed = false;
        for (auto& item : scache->items) {
            Component* comp = item.comp;
            Transform* t = item.tr;
            GameObject* go = item.go;
            if (!comp || comp->destroyed || comp->destroying || comp->creation != item.comp_creation ||
                !t || t->destroyed || t->destroying || !go || go->destroying ||
                (t != root && !go->active_self())) {
                ok = false;
                break;
            }
            auto emit_cached = [&](auto* c, const auto& shape, Vector3 center, Vector3 params, int32_t dir) {
                if (!c->enabled || c->persistent_asset) return;
                if (!t->physics3d_watched) t->watch_physics3d();
                if (!item.owner_synced) {
                    world.colliders.ensure_owner_rb(c, rb, cur_flush);
                    item.owner_synced = true;
                }
                const unsigned layer = unsigned(go->layer);
                const uint32_t mask = layer_masks[layer];
                const bool trig = c->is_trigger;
                const bool trig_listen = trig ? (rb_trig_listen || item.go_trigger_listen) : rb_trig_listen;
                const int32_t mat_id = c->material_id;
                world.has_triggers |= trig;
                bool chain_has_rect = (root->class_id == ClassID::RectTransform);
                const uint64_t rel_tver =
                    (t == root) ? 0ull : rel_transform_version_to_root(t, root, chain_has_rect);
                if (!chain_has_rect && item.cached_has_part && item.cached_root_geom_epoch == cur_geom_epoch &&
                    item.cached_rel_tver == rel_tver &&
                    same(item.cached_center, center) && same(item.cached_params, params) &&
                    item.cached_direction == dir && item.cached_material_id == mat_id &&
                    item.cached_part.layer == layer && item.cached_part.collision_mask == mask &&
                    item.cached_part.trigger == trig && item.cached_part.trigger_listen == trig_listen) {
                    if (item.cached_geometry_ok)
                        world.bodies.attach_cached(root_cache, t, item.cached_part, item.cached_rel);
                    return;
                }
                Attachment part;
                part.layer = layer;
                part.collision_mask = mask;
                part.collider = item.comp_creation;
                part.trigger = trig;
                part.surface = fast_surface_of(mat_id);
                part.local.position = center;
                part.trigger_listen = trig_listen;
                item.cached_rel_tver = rel_tver;
                item.cached_root_geom_epoch = cur_geom_epoch;
                item.cached_center = center;
                item.cached_params = params;
                item.cached_direction = dir;
                item.cached_material_id = mat_id;
                item.cached_has_part = !chain_has_rect;
                Vector3 wcenter, ls;
                Quaternion wrot;
                if (t == root) {
                    ls = root_scale;
                    wcenter = root_pos;
                    wrot = root_rot;
                } else {
                    t->world_point_rot_lossy_scale(center, wcenter, wrot, ls);
                }
                if (geometry(shape, ls, part)) {
                    item.cached_geometry_ok = true;
                    world.bodies.attach_precomputed(root_cache, t, part, wcenter, wrot, &item.cached_part,
                                                    &item.cached_rel);
                } else {
                    item.cached_geometry_ok = false;
                    item.cached_part = part;
                    item.cached_rel = {};
                }
            };
            switch (item.class_id) {
                case ClassID::MeshCollider: {
                    auto* mc = static_cast<MeshCollider*>(comp);
                    if (mc->enabled && !mc->persistent_asset && mc->convex) {
                        if (!item.owner_synced) {
                            world.colliders.ensure_owner_rb(mc, rb, cur_flush);
                            item.owner_synced = true;
                        }
                        cached_convex_changed |= (sync_mesh(mc, false, cur_flush) & kSyncMeshConvexChanged) != 0;
                    }
                    break;
                }
                case ClassID::BoxCollider: {
                    auto* bc = static_cast<BoxCollider*>(comp);
                    emit_cached(bc, BoxShape{bc->center, bc->size}, bc->center, bc->size, 0);
                    break;
                }
                case ClassID::SphereCollider: {
                    auto* sc = static_cast<SphereCollider*>(comp);
                    emit_cached(sc, sc->shape, sc->shape.center, {sc->shape.radius, 0.f, 0.f}, 0);
                    break;
                }
                case ClassID::CapsuleCollider: {
                    auto* cc = static_cast<CapsuleCollider*>(comp);
                    emit_cached(cc, cc->shape, cc->shape.center, {cc->shape.radius, cc->shape.height, 0.f},
                                cc->shape.direction);
                    break;
                }
                default:
                    ok = false;
                    break;
            }
            if (!ok) break;
        }
        if (ok) return cached_convex_changed;
        scache->valid = false;
        world.bodies.clear_pending(root_cache);
    }

    if (scache) {
        scache->valid = false;
        scache->has_nested_rb_or_cc = false;
        scache->items.clear();
        ++scache->root_geom_epoch;
        scache->cached_root_chain_tver = root_chain_tver;
        scache->cached_root_scale = root_scale;
        scache->cached_root_local_scale = root->local_scale;
        scache->cached_root_uniform_anc = root_uniform_anc;
    }
    const uint64_t init_geom_epoch = scache ? scache->root_geom_epoch : 0;
    auto attach_prim = [&](auto* c, Transform* t, GameObject* go, const auto& shape, bool go_trig,
                           Rigidbodies::SubtreeColliderRef* cache_ref, Vector3 center, Vector3 params, int32_t dir) {
        if (!t->physics3d_watched) t->watch_physics3d();
        if (transforms_only) {
            world.colliders.ensure_owner_rb(c, rb, cur_flush);
        } else {
            world.colliders.upsert(c, cur_flush);
            world.colliders.set_owner_rb(c->creation, rb, cur_flush);
        }
        Attachment part;
        part.layer = go->layer;
        part.collision_mask = layer_masks[part.layer];
        part.collider = c->creation;
        part.trigger = c->is_trigger;
        part.surface = fast_surface_of(c->material_id);
        world.has_triggers |= part.trigger;
        part.local.position = center;
        part.trigger_listen = part.trigger ? (rb_trig_listen || go_trig) : rb_trig_listen;
        Vector3 wcenter, ls;
        Quaternion wrot;
        if (t == root) {
            ls = root_scale;
            wcenter = root_pos;
            wrot = root_rot;
        } else {
            t->world_point_rot_lossy_scale(center, wcenter, wrot, ls);
        }
        if (cache_ref) {
            bool chain_has_rect = (root->class_id == ClassID::RectTransform);
            cache_ref->cached_rel_tver =
                (t == root) ? 0ull : rel_transform_version_to_root(t, root, chain_has_rect);
            cache_ref->cached_root_geom_epoch = init_geom_epoch;
            cache_ref->cached_center = center;
            cache_ref->cached_params = params;
            cache_ref->cached_direction = dir;
            cache_ref->cached_material_id = c->material_id;
            cache_ref->cached_has_part = !chain_has_rect;
        }
        if (geometry(shape, ls, part)) {
            if (cache_ref) {
                cache_ref->cached_geometry_ok = true;
                world.bodies.attach_precomputed(root_cache, t, part, wcenter, wrot, &cache_ref->cached_part,
                                                &cache_ref->cached_rel);
            } else {
                world.bodies.attach_precomputed(root_cache, t, part, wcenter, wrot);
            }
        } else if (cache_ref) {
            cache_ref->cached_geometry_ok = false;
            cache_ref->cached_part = part;
            cache_ref->cached_rel = {};
        }
    };
    bool convex_changed = false;
    bool found_nested_rb_or_cc = false;
    world.subtree_stack.clear();
    world.subtree_stack.push_back(root);
    while (!world.subtree_stack.empty()) {
        Transform* node = world.subtree_stack.back();
        world.subtree_stack.pop_back();
        if (!node || node->destroyed || node->destroying) continue;
        GameObject* go = node->game_object;
        if (!go || go->destroying || (node != root && !go->active_self())) continue;
        if (node != root && own_rigidbody(go)) {
            found_nested_rb_or_cc = true;
            continue;
        }
        if (go->has_activity_observer(GameObject::kObserverPhysics3D)) {
            int8_t go_trig_cached = -1;
            auto get_go_trig = [&]() -> bool {
                if (go_trig_cached < 0) go_trig_cached = trigger_listen_for(go) ? 1 : 0;
                return go_trig_cached != 0;
            };
            for (Component* comp : go->components) {
                if (!comp || comp->destroyed || comp->destroying) continue;
                switch (comp->class_id) {
                    case ClassID::CharacterController: {
                        auto* ctrl = static_cast<CharacterController*>(comp);
                        if (!ctrl->persistent_asset) found_nested_rb_or_cc = true;
                        break;
                    }
                    case ClassID::MeshCollider: {
                        auto* mc = static_cast<MeshCollider*>(comp);
                        if (!mc->persistent_asset) {
                            const bool en = mc->enabled && mc->convex;
                            if (en) {
                                if (transforms_only) world.colliders.ensure_owner_rb(mc, rb, cur_flush);
                                else world.colliders.upsert(mc, cur_flush);
                                convex_changed |= (sync_mesh(mc, false, cur_flush) & kSyncMeshConvexChanged) != 0;
                            }
                            if (scache) scache->items.push_back({mc, node, go, ClassID::MeshCollider, mc->creation, false, en});
                        }
                        break;
                    }
                    case ClassID::BoxCollider: {
                        auto* bc = static_cast<BoxCollider*>(comp);
                        if (!bc->persistent_asset) {
                            const bool en = bc->enabled;
                            const bool gt = get_go_trig();
                            Rigidbodies::SubtreeColliderRef* ref = nullptr;
                            if (scache) {
                                scache->items.push_back({bc, node, go, ClassID::BoxCollider, bc->creation, gt, en});
                                ref = &scache->items.back();
                            }
                            if (en) attach_prim(bc, node, go, BoxShape{bc->center, bc->size}, gt, ref, bc->center, bc->size, 0);
                        }
                        break;
                    }
                    case ClassID::SphereCollider: {
                        auto* sc = static_cast<SphereCollider*>(comp);
                        if (!sc->persistent_asset) {
                            const bool en = sc->enabled;
                            const bool gt = get_go_trig();
                            Rigidbodies::SubtreeColliderRef* ref = nullptr;
                            if (scache) {
                                scache->items.push_back({sc, node, go, ClassID::SphereCollider, sc->creation, gt, en});
                                ref = &scache->items.back();
                            }
                            if (en) attach_prim(sc, node, go, sc->shape, gt, ref, sc->shape.center, {sc->shape.radius, 0.f, 0.f}, 0);
                        }
                        break;
                    }
                    case ClassID::CapsuleCollider: {
                        auto* cc = static_cast<CapsuleCollider*>(comp);
                        if (!cc->persistent_asset) {
                            const bool en = cc->enabled;
                            const bool gt = get_go_trig();
                            Rigidbodies::SubtreeColliderRef* ref = nullptr;
                            if (scache) {
                                scache->items.push_back({cc, node, go, ClassID::CapsuleCollider, cc->creation, gt, en});
                                ref = &scache->items.back();
                            }
                            if (en) attach_prim(cc, node, go, cc->shape, gt, ref, cc->shape.center,
                                                {cc->shape.radius, cc->shape.height, 0.f}, cc->shape.direction);
                        }
                        break;
                    }
                    default: break;
                }
            }
        }
        // Structural sync discovers new attachments and watches their entire ancestor chain.
        // A later pose/scale edit only needs the branches that can already own a collider.
        // Push children in reverse so pre-order DFS matches Unity's hierarchy attachment order.
        for (size_t ci = node->children.size(); ci-- > 0;) {
            Transform* ch = node->children[ci];
            if (ch && (!transforms_only || ch->physics3d_watched)) world.subtree_stack.push_back(ch);
        }
    }
    if (scache) {
        scache->valid = true;
        scache->has_nested_rb_or_cc = found_nested_rb_or_cc;
        scache->root = root;
        scache->root_subtree_ver = cur_root_subver;
        scache->global_structure_epoch = cur_global_struct;
        scache->reparent_epoch = cur_reparent;
        scache->retire_epoch = cur_flush;
        scache->contact_listen_epoch = cur_contact;
        scache->colliders_reset_epoch = cur_col_reset;
        scache->box_cgen = cur_box_cgen;
        scache->sphere_cgen = cur_sphere_cgen;
        scache->capsule_cgen = cur_capsule_cgen;
        scache->mesh_cgen = cur_mesh_cgen;
        scache->rb_cgen = cur_rb_cgen;
        scache->rb_act_epoch = cur_rb_act;
        scache->cc_cgen = cur_cc_cgen;
        scache->cc_act_epoch = cur_cc_act;
    }
    return convex_changed;
}

struct BodyStructuralChange {
    bool structural = false;
    bool replaced_jointed = false;
    bool convex_rebuilt = false;
};

static BodyStructuralChange sync_body_subtree_and_actor(Rigidbody* rb, BodyId prev_id,
                                                         bool transforms_only = false) {
    const bool had_joint = prev_id && !world.joints.empty() && world.scene->has_joint(prev_id);
    const bool convex_rebuilt = sync_body_subtree_shapes(rb, transforms_only);
    bool convex_dropped = false;
    const bool changed = world.bodies.sync_one(*world.scene, rb, false, false, &convex_dropped);
    return {changed, changed && had_joint, convex_rebuilt || convex_dropped};
}

static void finish_body_structural_sync(bool structural, bool replaced_jointed,
                                        const uint32_t* changed_creations = nullptr, size_t changed_count = 0) {
    if (!structural) return;
    world.subtree_layers.clear();
    if (replaced_jointed) {
        if (changed_creations && changed_count > 0) {
            world.joints.sync_for_bodies(*world.scene, world.bodies, world.removals, changed_creations, changed_count);
        } else {
            world.joints.sync(*world.scene, world.bodies, world.removals);
        }
        world.removals.flush(*world.scene);
    } else if (!world.joints.empty() && world.joints.has_unlinked()) {
        world.dirty_joints = true;
    }
}

static void sync_single_body_structural(Rigidbody* rb) {
    const BodyId prev_id = !world.joints.empty() ? world.bodies.id(rb) : no_body;
    const auto res = sync_body_subtree_and_actor(rb, prev_id);
    if (res.convex_rebuilt) prune_unused_hulls();
    const uint32_t c = rb->creation;
    finish_body_structural_sync(res.structural, res.replaced_jointed, &c, 1);
}

static bool is_uniform_scale_vec(Vector3 s) {
    const float tol = 1e-5f * std::max({1.f, std::abs(s.x), std::abs(s.y), std::abs(s.z)});
    return std::abs(s.x - s.y) <= tol && std::abs(s.y - s.z) <= tol;
}

static uint64_t body_dirty_layers(const Rigidbody& rb) {
    const uint32_t qm = world.bodies.query_layer_mask(rb);
    return qm ? uint64_t(qm) : kNoQueryLayerBit;
}

template<class T>
static T* resolve_deferred_obj(T* ptr, int32_t id, uint32_t creation, uint64_t saved_flush, uint64_t cur_flush) {
    if (ptr && saved_flush == cur_flush) {
        if (!ptr->destroyed && !ptr->destroying && ptr->creation == creation) return ptr;
        return nullptr;
    }
    auto* obj = fast_object_cast<T>(find_object(id));
    return (obj && !obj->destroyed && !obj->destroying && obj->creation == creation) ? obj : nullptr;
}

static void add_pending_root(Transform* t, uint64_t cur_flush, uint64_t layers, bool shear_risk, bool below_rb) {
    if (!layers) return;
    world.pending_dirty_layers |= layers;
    uint32_t idx = 0;
    if (world.pending_roots_idx.find(t->creation, idx) && idx < world.pending_roots.size()) {
        auto& existing = world.pending_roots[idx];
        existing.ptr = t;
        existing.instance_id = t->instance_id;
        existing.flush_epoch = cur_flush;
        existing.layers |= layers;
        existing.shear_risk |= shear_risk;
        existing.below_rb |= below_rb;
        return;
    }
    world.pending_roots_idx.emplace(t->creation, uint32_t(world.pending_roots.size()));
    world.pending_roots.push_back({t, t->instance_id, t->creation, cur_flush, layers, shear_risk, below_rb});
}

static void add_pending_body(Rigidbody* rb, uint64_t cur_flush, uint64_t layers, bool shear_risk,
                             bool has_pose, Pose pose, uint64_t tver, Vector3 anc_scale) {
    if (!layers) return;
    const uint64_t tf_ep = world.transform_epoch;
    uint32_t idx = 0;
    if (world.pending_bodies_idx.find(rb->creation, idx) && idx < world.pending_bodies.size()) {
        auto& existing = world.pending_bodies[idx];
        existing.ptr = rb;
        existing.instance_id = rb->instance_id;
        existing.flush_epoch = cur_flush;
        existing.layers |= layers;
        existing.shear_risk |= shear_risk;
        if (existing.shear_risk) {
            existing.has_pose = false;
        } else if (has_pose) {
            existing.has_pose = true;
            existing.pose = pose;
            existing.tver = tver;
            existing.anc_scale = anc_scale;
            existing.saved_tf_epoch = tf_ep;
        }
        return;
    }
    world.pending_bodies_idx.emplace(rb->creation, uint32_t(world.pending_bodies.size()));
    world.pending_bodies.push_back(
        {rb, rb->instance_id, rb->creation, cur_flush, layers, shear_risk, has_pose && !shear_risk, pose, tver,
         anc_scale, tf_ep});
}

template<class T>
static void add_pending_comp(std::vector<DeferredComp<T>>& list, T* c, uint64_t cur_flush, uint64_t layers,
                             bool shear_risk = false) {
    if (!layers) return;
    for (auto& existing : list) {
        if (existing.creation == c->creation) {
            existing.ptr = c;
            existing.instance_id = c->instance_id;
            existing.flush_epoch = cur_flush;
            existing.layers |= layers;
            existing.shear_risk |= shear_risk;
            return;
        }
    }
    list.push_back({c, c->instance_id, c->creation, cur_flush, layers, shear_risk});
}

static void recompute_pending_dirty_layers() {
    uint64_t mask = 0;
    for (const auto& r : world.pending_roots) mask |= r.layers;
    for (const auto& x : world.pending_meshes) mask |= x.layers;
    for (const auto& x : world.pending_boxes) mask |= x.layers;
    for (const auto& x : world.pending_spheres) mask |= x.layers;
    for (const auto& x : world.pending_capsules) mask |= x.layers;
    for (const auto& x : world.pending_bodies) mask |= x.layers;
    for (const auto& x : world.pending_body_shapes) mask |= x.layers;
    for (const auto& x : world.pending_controllers) mask |= x.layers;
    world.pending_dirty_layers = mask;
}

static uint64_t compute_subtree_layers_rec(Transform* node, Rigidbody* anc_rb, bool dirty_below_rb) {
    if (!node || node->destroyed || node->destroying || !node->physics3d_watched) return 0;
    GameObject* go = node->game_object;
    if (!go || go->destroying || !player::active_in_hierarchy_for_scripts(go)) return 0;

    Rigidbody* own_rb = nullptr;
    if (go->has_activity_observer(GameObject::kObserverRigidbody)) {
        for (Component* comp : go->components) {
            if (auto* rb = fast_object_cast<Rigidbody>(comp); rb && !rb->destroying) {
                own_rb = rb;
                break;
            }
        }
    }
    const bool cacheable = (anc_rb == nullptr || own_rb != nullptr || dirty_below_rb);
    if (cacheable) {
        uint64_t cached = 0;
        if (world.subtree_layers.find(node->creation, cached)) return cached;
    }

    uint64_t mask = 0;
    Rigidbody* cur_rb = own_rb ? own_rb : anc_rb;
    const bool cur_dirty_below = own_rb ? false : dirty_below_rb;
    if (own_rb && !own_rb->persistent_asset) mask |= body_dirty_layers(*own_rb);

    if (go->has_activity_observer(GameObject::kObserverPhysics3D)) {
        const uint64_t go_layer_bit = unsigned(go->layer) < 32 ? (uint64_t(1) << go->layer) : 0;
        for (Component* comp : go->components) {
            if (!comp || comp->destroyed || comp->destroying) continue;
            switch (comp->class_id) {
                case ClassID::MeshCollider: {
                    auto* mc = static_cast<MeshCollider*>(comp);
                    if (!mc->enabled || mc->persistent_asset) break;
                    if (cur_rb) {
                        if (mc->convex && !cur_rb->persistent_asset) {
                            if (cur_dirty_below) mask |= body_dirty_layers(*cur_rb);
                            if (cur_rb->detect_collisions) mask |= go_layer_bit;
                        }
                    } else {
                        mask |= go_layer_bit;
                    }
                    break;
                }
                case ClassID::BoxCollider: {
                    auto* bc = static_cast<BoxCollider*>(comp);
                    if (!bc->enabled || bc->persistent_asset) break;
                    if (cur_rb) {
                        if (!cur_rb->persistent_asset) {
                            if (cur_dirty_below) mask |= body_dirty_layers(*cur_rb);
                            if (cur_rb->detect_collisions) mask |= go_layer_bit;
                        }
                    } else {
                        mask |= go_layer_bit;
                    }
                    break;
                }
                case ClassID::SphereCollider: {
                    auto* sc = static_cast<SphereCollider*>(comp);
                    if (!sc->enabled || sc->persistent_asset) break;
                    if (cur_rb) {
                        if (!cur_rb->persistent_asset) {
                            if (cur_dirty_below) mask |= body_dirty_layers(*cur_rb);
                            if (cur_rb->detect_collisions) mask |= go_layer_bit;
                        }
                    } else {
                        mask |= go_layer_bit;
                    }
                    break;
                }
                case ClassID::CapsuleCollider: {
                    auto* cc = static_cast<CapsuleCollider*>(comp);
                    if (!cc->enabled || cc->persistent_asset) break;
                    if (cur_rb) {
                        if (!cur_rb->persistent_asset) {
                            if (cur_dirty_below) mask |= body_dirty_layers(*cur_rb);
                            if (cur_rb->detect_collisions) mask |= go_layer_bit;
                        }
                    } else {
                        mask |= go_layer_bit;
                    }
                    break;
                }
                case ClassID::CharacterController: {
                    auto* ctrl = static_cast<CharacterController*>(comp);
                    if (ctrl->enabled && !ctrl->persistent_asset) mask |= go_layer_bit;
                    break;
                }
                default: break;
            }
        }
    }

    for (Transform* ch : node->children) {
        if (ch && ch->physics3d_watched)
            mask |= compute_subtree_layers_rec(ch, cur_rb, cur_dirty_below);
    }
    if (cacheable) world.subtree_layers.emplace(node->creation, mask);
    return mask;
}

static uint64_t cached_subtree_layers(Transform* root) {
    uint64_t cached = 0;
    if (world.subtree_layers.find(root->creation, cached)) return cached;
    Rigidbody* anc_rb = root->parent ? attached_rigidbody(root->parent) : nullptr;
    const uint64_t mask = compute_subtree_layers_rec(root, anc_rb, anc_rb != nullptr);
    world.subtree_layers.emplace(root->creation, mask);
    return mask;
}

// Drains newly modified physics3d-watched Transforms. When direct_all is true (kAllSyncLayers),
// candidates remain in world.dirty_candidates for immediate consumption by flush_pending_dirty()
// without computing cached_subtree_layers or staging through world.pending_roots.
// Returns true if an overflow forced a full sync_world(false).
static bool drain_dirty_transforms(uint64_t query_layers) {
    const bool direct_all = query_layers == kAllSyncLayers;
    const uint64_t gen = Transform::physics3d_change_generation.load(std::memory_order_relaxed);
    if (take_physics3d_dirty_transforms(world.dirty_buf)) {
        clear_physics3d_dirty_flags(world.dirty_buf);
        sync_world(false);
        return true;
    }
    world.dirty_candidates.clear();
    world.direct_dirty_body_shapes.clear();
    world.drain_had_overlap_risk = false;
    if (world.dirty_buf.empty()) {
        world.transform_epoch = gen;
        return false;
    }
    // A single root body between casts has no ancestor or child work to defer.
    // Keep pending edits, controller proxies and scale changes on the general path.
    if (world.dirty_buf.size() == 1 && !world.pending_dirty_layers) {
        Transform* t = world.dirty_buf.front();
        if (t && !t->parent && t->children.empty() && t->physics3d_watched &&
            !t->destroyed && !t->destroying && t->class_id == ClassID::Transform) {
            auto* go = t->game_object;
            auto* rb = own_rigidbody(go);
            if (rb && !rb->persistent_asset && !go->destroying && !go->persistent_asset &&
                go->active_in_hierarchy() && (body_dirty_layers(*rb) & query_layers) &&
                std::none_of(go->components.begin(), go->components.end(), [](const Component* c) {
                    return c && c->class_id == ClassID::CharacterController;
                }) &&
                world.bodies.sync_pose(*world.scene, rb, false, nullptr, 0, nullptr, nullptr, !direct_all)) {
                clear_physics3d_dirty_flags(world.dirty_buf);
                world.transform_epoch = gen;
                ++g_sync_stats.dirty_syncs;
                ++g_sync_stats.dirty_visits;
                return false;
            }
        }
    }
    const uint64_t cur_flush = graveyard_flush_epoch();
    bool fast_epochs_loaded = false;
    uint64_t cur_global_struct = 0, cur_reparent = 0, cur_contact = 0, cur_col_reset = 0;
    uint64_t cur_box_cgen = 0, cur_sphere_cgen = 0, cur_capsule_cgen = 0, cur_mesh_cgen = 0;
    uint64_t cur_rb_cgen = 0, cur_rb_act = 0, cur_cc_cgen = 0, cur_cc_act = 0;
    auto ensure_fast_epochs = [&]() {
        if (fast_epochs_loaded) return;
        fast_epochs_loaded = true;
        cur_global_struct = g_global_structure_epoch.load(std::memory_order_relaxed);
        cur_reparent = physics3d_reparent_generation();
        cur_contact = g_contact_listen_epoch.load(std::memory_order_relaxed);
        cur_col_reset = world.colliders.reset_epoch;
        cur_box_cgen = class_generation(ClassID::BoxCollider);
        cur_sphere_cgen = class_generation(ClassID::SphereCollider);
        cur_capsule_cgen = class_generation(ClassID::CapsuleCollider);
        cur_mesh_cgen = class_generation(ClassID::MeshCollider);
        cur_rb_cgen = class_generation(ClassID::Rigidbody);
        cur_rb_act = g_rigidbody_activity_epoch.load(std::memory_order_relaxed);
        cur_cc_cgen = class_generation(ClassID::CharacterController);
        cur_cc_act = g_controller_activity_epoch.load(std::memory_order_relaxed);
    };
    auto push_direct_body_shape = [&](Rigidbody* rb) {
        for (Rigidbody* existing : world.direct_dirty_body_shapes)
            if (existing == rb) return;
        world.direct_dirty_body_shapes.push_back(rb);
    };
    // Deduplicate dirty Transforms while physics3d_dirty() flags are still set.
    // Memoize ancestor summary bits (covered / rb-at-or-before-dirty / non-uniform-at-or-before-dirty)
    // when multiple transforms are dirty so sibling bones in a skeleton never re-walk shared ancestors.
    const bool use_memo = world.dirty_buf.size() > 4;
    size_t memo_mask = 0;
    uint32_t memo_stamp = 0;
    if (use_memo) {
        size_t need = 64;
        const size_t target = world.dirty_buf.size() * 4;
        while (need < target) need <<= 1;
        if (world.drain_anc_table.size() < need) {
            world.drain_anc_table.assign(need, {});
            world.drain_anc_stamp = 0;
        }
        if (++world.drain_anc_stamp == 0) {
            for (auto& slot : world.drain_anc_table) slot.stamp = 0;
            world.drain_anc_stamp = 1;
        }
        memo_mask = world.drain_anc_table.size() - 1;
        memo_stamp = world.drain_anc_stamp;
    }
    auto memo_hash = [memo_mask](const Transform* p) -> size_t {
        const uintptr_t x = reinterpret_cast<uintptr_t>(p) >> 4;
        return size_t((x * 2654435761u) & memo_mask);
    };
    auto memo_find = [&](const Transform* p, uint8_t& out, Rigidbody*& out_rb) -> bool {
        size_t idx = memo_hash(p);
        for (size_t probes = 0; probes < 16; ++probes) {
            const auto& slot = world.drain_anc_table[idx];
            if (slot.stamp != memo_stamp) return false;
            if (slot.key == p) {
                out = slot.info;
                out_rb = slot.rb;
                return true;
            }
            idx = (idx + 1) & memo_mask;
        }
        return false;
    };
    auto memo_put = [&](const Transform* p, uint8_t info, Rigidbody* rb) {
        size_t idx = memo_hash(p);
        for (size_t probes = 0; probes < 16; ++probes) {
            auto& slot = world.drain_anc_table[idx];
            if (slot.stamp != memo_stamp || slot.key == p) {
                slot.key = p;
                slot.stamp = memo_stamp;
                slot.info = info;
                slot.rb = rb;
                return;
            }
            idx = (idx + 1) & memo_mask;
        }
    };
    constexpr uint8_t kAncCovered = 1u;
    constexpr uint8_t kAncRb = 2u;
    constexpr uint8_t kAncNonUniform = 4u;
    constexpr uint8_t kAncDynCompound = 8u;

    for (Transform* t : world.dirty_buf) {
        if (!t || t->destroyed || t->destroying || !t->physics3d_watched) continue;
        GameObject* tgo = t->game_object;
        if (!tgo || tgo->destroying || tgo->persistent_asset) continue;
        uint8_t anc_info = 0;
        Rigidbody* anc_rb = nullptr;
        if (!use_memo) {
            bool seen_rb = false;
            for (Transform* p = t->parent; p; p = p->parent) {
                if (!seen_rb) {
                    if (Rigidbody* prb = own_rigidbody(p->game_object)) {
                        seen_rb = true;
                        if (world.bodies.has_child_colliders(*prb)) {
                            anc_info |= kAncRb;
                            anc_rb = prb;
                            if (!prb->dynamics.kinematic) anc_info |= kAncDynCompound;
                        }
                    }
                }
                const Vector3& s = p->local_scale;
                if ((s.x != s.y || s.y != s.z) && !is_uniform_scale_vec(s)) anc_info |= kAncNonUniform;
                if (p->physics3d_dirty() && !p->destroyed && !p->destroying) {
                    anc_info |= kAncCovered;
                    break;
                }
            }
        } else {
            world.drain_chain.clear();
            for (const Transform* p = t->parent; p; p = p->parent) {
                if (memo_find(p, anc_info, anc_rb)) break;
                if (p->physics3d_dirty() && !p->destroyed && !p->destroying) {
                    uint8_t info = kAncCovered;
                    Rigidbody* drb = nullptr;
                    if (Rigidbody* prb = own_rigidbody(p->game_object)) {
                        if (world.bodies.has_child_colliders(*prb)) {
                            info |= kAncRb;
                            drb = prb;
                            if (!prb->dynamics.kinematic) info |= kAncDynCompound;
                        }
                    }
                    const Vector3& s = p->local_scale;
                    if ((s.x != s.y || s.y != s.z) && !is_uniform_scale_vec(s)) info |= kAncNonUniform;
                    memo_put(p, info, drb);
                    anc_info = info;
                    anc_rb = drb;
                    break;
                }
                world.drain_chain.push_back(p);
            }
            for (size_t ci = world.drain_chain.size(); ci-- > 0;) {
                const Transform* p = world.drain_chain[ci];
                if (Rigidbody* prb = own_rigidbody(p->game_object)) {
                    anc_info &= ~(kAncRb | kAncDynCompound);
                    anc_rb = nullptr;
                    if (world.bodies.has_child_colliders(*prb)) {
                        anc_info |= kAncRb;
                        anc_rb = prb;
                        if (!prb->dynamics.kinematic) anc_info |= kAncDynCompound;
                    }
                }
                const Vector3& s = p->local_scale;
                if ((s.x != s.y || s.y != s.z) && !is_uniform_scale_vec(s)) anc_info |= kAncNonUniform;
                memo_put(p, anc_info, anc_rb);
            }
        }
        const bool covered = (anc_info & kAncCovered) != 0;
        Rigidbody* self_rb = own_rigidbody(tgo);
        const bool need_below_rb = ((anc_info & kAncRb) != 0) && (self_rb == nullptr);
        const bool dyn_compound =
            (self_rb && !self_rb->dynamics.kinematic && world.bodies.has_child_colliders(*self_rb)) ||
            (need_below_rb && ((anc_info & kAncDynCompound) != 0));
        // When a dirty ancestor covers this Transform and it does not need dirty_below_rb
        // propagation for an ancestor Rigidbody, walking that dirty ancestor already visits
        // this Transform with up-to-date shear_risk (and skips inactive subtrees).
        if (covered && !need_below_rb) continue;
        if (!tgo->active_in_hierarchy()) continue;
        // Fast-path for animated bones under a compound Rigidbody whose SubtreeCache is valid
        // and contains no nested Rigidbodies or CharacterControllers: enqueue the owning body
        // directly instead of walking the bone subtree through dirty_candidates/walk_stack.
        // For narrow-layer queries (!direct_all), only dynamic compounds (whose layer mask is
        // already kAllSyncLayers) bypass pending_roots so kinematic per-bone layer deferral stays exact.
        if ((direct_all || dyn_compound) && need_below_rb && anc_rb && !anc_rb->persistent_asset) {
            ensure_fast_epochs();
            if (world.bodies.can_fast_dirty_child_shape(*anc_rb, cur_global_struct, cur_reparent, cur_flush,
                                                        cur_contact, cur_col_reset, cur_box_cgen, cur_sphere_cgen,
                                                        cur_capsule_cgen, cur_mesh_cgen, cur_rb_cgen, cur_rb_act,
                                                        cur_cc_cgen, cur_cc_act)) {
                if (direct_all) {
                    push_direct_body_shape(anc_rb);
                } else {
                    world.pending_dirty_layers |= kAllSyncLayers;
                    add_pending_comp(world.pending_body_shapes, anc_rb, cur_flush, kAllSyncLayers);
                }
                continue;
            }
        }
        const bool need_shear_risk = (anc_info & kAncNonUniform) != 0;
        if (covered) world.drain_had_overlap_risk = true;
        world.dirty_candidates.push_back({t, need_shear_risk, need_below_rb, covered, dyn_compound});
    }
    clear_physics3d_dirty_flags(world.dirty_buf);
    if (!direct_all) {
        for (const auto& cand : world.dirty_candidates) {
            const uint64_t layers = cand.dyn_compound ? kAllSyncLayers : cached_subtree_layers(cand.t);
            add_pending_root(cand.t, cur_flush, layers, cand.shear_risk, cand.below_rb);
        }
        world.dirty_candidates.clear();
    }
    world.transform_epoch = gen;
    return false;
}

template<class T, class PushFn>
static void drain_matching_pending(std::vector<DeferredComp<T>>& list, uint64_t query_layers, uint64_t cur_flush,
                                   PushFn&& push) {
    size_t keep = 0;
    for (size_t i = 0; i < list.size(); ++i) {
        const auto& item = list[i];
        if ((item.layers & query_layers) == 0) {
            if (keep != i) list[keep] = item;
            ++keep;
            continue;
        }
        if (auto* obj = resolve_deferred_obj(item.ptr, item.instance_id, item.creation, item.flush_epoch, cur_flush))
            push(obj, item.shear_risk);
    }
    list.resize(keep);
}

static uint64_t chain_tver_fast(const Transform* t) {
    uint64_t v = t->transform_version;
    for (const Transform* p = t->parent; p; p = p->parent)
        if (p->transform_version > v) v = p->transform_version;
    return v;
}

static void quat_scaled_basis(const Quaternion& q, const Vector3& s, Vector3& bx, Vector3& by, Vector3& bz) {
    const float xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
    const float xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
    const float wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
    bx = {(1.f - 2.f * (yy + zz)) * s.x, (2.f * (xy + wz)) * s.x, (2.f * (xz - wy)) * s.x};
    by = {(2.f * (xy - wz)) * s.y, (1.f - 2.f * (xx + zz)) * s.y, (2.f * (yz + wx)) * s.y};
    bz = {(2.f * (xz + wy)) * s.z, (2.f * (yz - wx)) * s.z, (1.f - 2.f * (xx + yy)) * s.z};
}

// Resolves a Transform's nearest ancestor Rigidbody together with its world pose, max version,
// and whether every Transform along the ancestor chain has near-uniform scale (matching sync_pose).
// For non-uniform ancestor chains, also computes the full world linear basis (out_wx/wy/wz) once.
static Rigidbody* ancestor_rb_and_uniform_pose(Transform* parent, bool& out_uniform_scale, Vector3& out_scale,
                                               Pose& out_pose, uint64_t& out_tver,
                                               Vector3& out_wx, Vector3& out_wy, Vector3& out_wz) {
    Rigidbody* rb = nullptr;
    out_uniform_scale = true;
    out_scale = {1.f, 1.f, 1.f};
    out_pose = {{0.f, 0.f, 0.f}, {0.f, 0.f, 0.f, 1.f}};
    out_tver = 0;
    out_wx = {1.f, 0.f, 0.f};
    out_wy = {0.f, 1.f, 0.f};
    out_wz = {0.f, 0.f, 1.f};
    if (!parent) return nullptr;
    Vector3 pos = (parent->class_id == ClassID::Transform) ? parent->local_position : parent->effective_local_position();
    Quaternion rot = parent->local_rotation;
    out_tver = parent->transform_version;
    for (Transform* p = parent; p; p = p->parent) {
        if (!rb && p->game_object && p->game_object->has_activity_observer(GameObject::kObserverRigidbody)) {
            for (Component* c : p->game_object->components) {
                if (auto* body = fast_object_cast<Rigidbody>(c); body && !body->destroying) {
                    rb = body;
                    break;
                }
            }
        }
        const Vector3& s = p->local_scale;
        const bool p_uniform = (s.x == s.y && s.y == s.z) || is_uniform_scale_vec(s);
        if (!p_uniform) out_uniform_scale = false;
        if (p == parent) {
            if (out_uniform_scale) out_scale = s;
            continue;
        }
        if (p->transform_version > out_tver) out_tver = p->transform_version;
        if (out_uniform_scale) {
            out_scale.x *= s.x;
            out_scale.y *= s.y;
            out_scale.z *= s.z;
            const Quaternion& pq = p->local_rotation;
            const bool ident_rot = (pq.x == 0.f && pq.y == 0.f && pq.z == 0.f && pq.w == 1.f);
            const bool unit_s = (s.x == 1.f && s.y == 1.f && s.z == 1.f);
            if (!ident_rot) {
                pos = unit_s ? rotate(pq, pos) : rotate(pq, {pos.x * s.x, pos.y * s.y, pos.z * s.z});
                rot = {pq.w * rot.x + pq.x * rot.w + pq.y * rot.z - pq.z * rot.y,
                       pq.w * rot.y - pq.x * rot.z + pq.y * rot.w + pq.z * rot.x,
                       pq.w * rot.z + pq.x * rot.y - pq.y * rot.x + pq.z * rot.w,
                       pq.w * rot.w - pq.x * rot.x - pq.y * rot.y - pq.z * rot.z};
            } else if (!unit_s) {
                pos.x *= s.x;
                pos.y *= s.y;
                pos.z *= s.z;
            }
            const Vector3 lp = (p->class_id == ClassID::Transform) ? p->local_position : p->effective_local_position();
            pos.x += lp.x;
            pos.y += lp.y;
            pos.z += lp.z;
        }
    }
    if (out_uniform_scale) {
        out_pose = {pos, rot};
    } else {
        parent->world_pose_and_basis(out_pose.position, out_pose.rotation, out_wx, out_wy, out_wz);
    }
    return rb;
}

static void flush_pending_dirty(uint64_t query_layers, bool consume_candidates = false) {
    ++g_sync_stats.dirty_syncs;
    const uint64_t cur_flush = graveyard_flush_epoch();

    world.dirty_meshes.clear();
    world.dirty_static_boxes.clear();
    world.dirty_static_spheres.clear();
    world.dirty_static_capsules.clear();
    world.dirty_bodies.clear();
    world.dirty_body_affines.clear();
    world.dirty_body_shapes.clear();
    world.dirty_controllers.clear();
    world.walk_stack.clear();
    world.walk_affine.clear();
    // Bump inline visit generation (top 29 bits on Transform::physics3d_visit, top 30 bits on Rigidbody::sync_visit_).
    // 29-bit stamp gives 536M flushes before wrap; reset all live objects on wrap.
    if (++world.walk_visit_gen >= (1u << 29)) {
        world.walk_visit_gen = 1;
        for (Transform* o : objects_of_class<Transform>(ClassID::Transform))
            if (o) o->physics3d_visit = 0;
        for (Transform* o : objects_of_class<Transform>(ClassID::RectTransform))
            if (o) o->physics3d_visit = 0;
        for (Rigidbody* o : objects_of_class<Rigidbody>(ClassID::Rigidbody))
            if (o) o->sync_visit_ = 0;
    }
    const uint32_t node_stamp = world.walk_visit_gen << 3;
    const uint32_t body_stamp = world.walk_visit_gen << 2;

    constexpr uint32_t kVisitSeen = 1u;
    constexpr uint32_t kVisitBelowRb = 2u;
    constexpr uint32_t kVisitShear = 4u;
    constexpr uint32_t kBodySynced = 1u;
    constexpr uint32_t kBodySyncedShear = 2u;
    auto node_mark_visited = [node_stamp](Transform* t, uint32_t flags) -> bool {
        const uint32_t cur = t->physics3d_visit;
        if ((cur & ~7u) == node_stamp) {
            if ((cur & flags) == flags) return true;
            t->physics3d_visit = cur | flags;
            return false;
        }
        t->physics3d_visit = node_stamp | flags;
        return false;
    };
    auto node_has_visited = [node_stamp](const Transform* t, uint32_t flags) -> bool {
        const uint32_t cur = t->physics3d_visit;
        return (cur & ~7u) == node_stamp && (cur & flags) == flags;
    };
    auto body_mark_synced = [body_stamp](Rigidbody* rb, uint32_t flags) -> bool {
        const uint32_t cur = rb->sync_visit_;
        if ((cur & ~3u) == body_stamp) {
            if ((cur & flags) == flags) return true;
            rb->sync_visit_ = cur | flags;
            return false;
        }
        rb->sync_visit_ = body_stamp | flags;
        return false;
    };
    auto body_has_synced = [body_stamp](const Rigidbody* rb, uint32_t flags) -> bool {
        const uint32_t cur = rb->sync_visit_;
        return (cur & ~3u) == body_stamp && (cur & flags) == flags;
    };

    struct AncCache {
        Transform* parent = nullptr;
        Rigidbody* anc_rb = nullptr;
        bool uniform = false;
        int32_t affine_idx = -1;
        Vector3 scale{1.f, 1.f, 1.f};
        Pose pose{};
        uint64_t tver = 0;
    };
    AncCache anc_cache[16];
    int anc_cache_count = 0;

    auto push_walk_root = [&](Transform* root, bool shear_risk, bool below_rb) {
        if (!root || root->destroyed || root->destroying || !root->physics3d_watched) return;
        GameObject* rgo = root->game_object;
        if (!rgo || rgo->destroying || !rgo->active_in_hierarchy() || rgo->persistent_asset) return;
        Transform* rp = root->parent;
        Rigidbody* anc = nullptr;
        bool parent_uniform = true;
        int32_t parent_affine_idx = -1;
        Vector3 parent_scale{1.f, 1.f, 1.f};
        Pose parent_pose{{0.f, 0.f, 0.f}, {0.f, 0.f, 0.f, 1.f}};
        uint64_t parent_tver = 0;
        if (rp) {
            int hit = -1;
            for (int ci = 0; ci < anc_cache_count; ++ci) {
                if (anc_cache[ci].parent == rp) {
                    hit = ci;
                    break;
                }
            }
            if (hit >= 0) {
                anc = anc_cache[hit].anc_rb;
                parent_uniform = anc_cache[hit].uniform;
                parent_affine_idx = anc_cache[hit].affine_idx;
                parent_scale = anc_cache[hit].scale;
                parent_pose = anc_cache[hit].pose;
                parent_tver = anc_cache[hit].tver;
            } else {
                Vector3 wx, wy, wz;
                anc = ancestor_rb_and_uniform_pose(rp, parent_uniform, parent_scale, parent_pose, parent_tver,
                                                     wx, wy, wz);
                if (!parent_uniform) {
                    parent_affine_idx = int32_t(world.walk_affine.size());
                    world.walk_affine.push_back({parent_pose, wx, wy, wz, parent_tver});
                }
                if (anc_cache_count < 16) {
                    anc_cache[anc_cache_count++] = {rp, anc, parent_uniform, parent_affine_idx, parent_scale,
                                                    parent_pose, parent_tver};
                }
            }
        }
        const bool use_uniform = parent_uniform && !shear_risk;
        if (!use_uniform && parent_affine_idx < 0 && rp) {
            Vector3 wx, wy, wz;
            quat_scaled_basis(parent_pose.rotation, parent_scale, wx, wy, wz);
            parent_affine_idx = int32_t(world.walk_affine.size());
            world.walk_affine.push_back({parent_pose, wx, wy, wz, parent_tver});
        }
        world.walk_stack.push_back(
            {root, anc, below_rb || anc != nullptr, shear_risk, use_uniform, parent_affine_idx, parent_scale,
             parent_pose, parent_tver});
    };

    const auto& live_ctrls = controllers.view();
    const size_t ctrl_count = live_ctrls.size();
    const GameObject* single_ctrl_go = (ctrl_count == 1 && live_ctrls[0]) ? live_ctrls[0]->game_object : nullptr;
    const bool filter_layers = (query_layers != kAllSyncLayers);
    const uint64_t flush_global_struct = !filter_layers ? g_global_structure_epoch.load(std::memory_order_relaxed) : 0;
    const uint64_t flush_reparent = !filter_layers ? physics3d_reparent_generation() : 0;
    const uint64_t flush_contact = !filter_layers ? g_contact_listen_epoch.load(std::memory_order_relaxed) : 0;
    const uint64_t flush_col_reset = !filter_layers ? world.colliders.reset_epoch : 0;
    const uint64_t flush_box_cgen = !filter_layers ? class_generation(ClassID::BoxCollider) : 0;
    const uint64_t flush_sphere_cgen = !filter_layers ? class_generation(ClassID::SphereCollider) : 0;
    const uint64_t flush_capsule_cgen = !filter_layers ? class_generation(ClassID::CapsuleCollider) : 0;
    const uint64_t flush_mesh_cgen = !filter_layers ? class_generation(ClassID::MeshCollider) : 0;
    const uint64_t flush_rb_cgen = !filter_layers ? class_generation(ClassID::Rigidbody) : 0;
    const uint64_t flush_rb_act = !filter_layers ? g_rigidbody_activity_epoch.load(std::memory_order_relaxed) : 0;
    const uint64_t flush_cc_cgen = !filter_layers ? class_generation(ClassID::CharacterController) : 0;
    const uint64_t flush_cc_act = !filter_layers ? g_controller_activity_epoch.load(std::memory_order_relaxed) : 0;

    // Drain pending component lists before walking (so any pre-existing pending_body_shapes are included).
    drain_matching_pending(world.pending_meshes, query_layers, cur_flush,
                           [](MeshCollider* mc, bool) { world.dirty_meshes.push_back(mc); });
    drain_matching_pending(world.pending_boxes, query_layers, cur_flush,
                           [](BoxCollider* bc, bool) { world.dirty_static_boxes.push_back({bc}); });
    drain_matching_pending(world.pending_spheres, query_layers, cur_flush,
                           [](SphereCollider* sc, bool) { world.dirty_static_spheres.push_back({sc}); });
    drain_matching_pending(world.pending_capsules, query_layers, cur_flush,
                           [](CapsuleCollider* cc, bool) { world.dirty_static_capsules.push_back({cc}); });
    drain_matching_pending(world.pending_body_shapes, query_layers, cur_flush,
                           [](Rigidbody* rb, bool) { world.dirty_body_shapes.push_back(rb); });
    drain_matching_pending(world.pending_controllers, query_layers, cur_flush,
                           [](CharacterController* ctrl, bool) { world.dirty_controllers.push_back(ctrl); });

    auto drain_walk_stack = [&]() {
        while (!world.walk_stack.empty()) {
            WalkItem item = world.walk_stack.back();
            world.walk_stack.pop_back();
            for (;;) {
                Transform* node = item.node;
                if (!node || node->destroyed || node->destroying || !node->physics3d_watched) break;
                const uint32_t visit_flags =
                    kVisitSeen | (item.dirty_below_rb ? kVisitBelowRb : 0u) | (item.shear_risk ? kVisitShear : 0u);
                if (node_mark_visited(node, visit_flags)) break;
                ++g_sync_stats.dirty_visits;
                GameObject* go = node->game_object;
                if (!go || go->destroying || go->persistent_asset) break;
                const bool has_children = !node->children.empty();
                if (has_children) __builtin_prefetch(node->children[0], 0, 1);
                const bool has_p3d = go->has_activity_observer(GameObject::kObserverPhysics3D);
                const bool has_rb = has_p3d && go->has_activity_observer(GameObject::kObserverRigidbody);
                // Propagate world pose top-down along both uniform-scale chains and non-uniform-scale
                // (sheared) chains so animated skeleton bones never fall back to bottom-up ancestor walks.
                Pose node_pose{};
                uint64_t node_tver = 0;
                bool child_uniform_scale = false;
                int32_t child_affine_idx = -1;
                Vector3 child_scale{1.f, 1.f, 1.f};
                bool has_node_affine = false;
                Vector3 node_wx{1.f, 0.f, 0.f}, node_wy{0.f, 1.f, 0.f}, node_wz{0.f, 0.f, 1.f};
                const Vector3 lp =
                    (node->class_id == ClassID::Transform) ? node->local_position : node->effective_local_position();
                const Quaternion& lq = node->local_rotation;
                const Vector3& ls = node->local_scale;
                if (item.parent_uniform_scale) {
                    const Quaternion& pq = item.parent_pose.rotation;
                    const bool ident_parent = (pq.x == 0.f && pq.y == 0.f && pq.z == 0.f && pq.w == 1.f);
                    const Vector3& ps = item.parent_scale;
                    Vector3 wpos = item.parent_pose.position;
                    if (lp.x != 0.f || lp.y != 0.f || lp.z != 0.f) {
                        const bool unit_ps = (ps.x == 1.f && ps.y == 1.f && ps.z == 1.f);
                        const Vector3 slp = unit_ps ? lp : Vector3{lp.x * ps.x, lp.y * ps.y, lp.z * ps.z};
                        const Vector3 off = (pq.x == 0.f && pq.y == 0.f && pq.z == 0.f) ? slp : rotate(pq, slp);
                        wpos.x += off.x;
                        wpos.y += off.y;
                        wpos.z += off.z;
                    }
                    Quaternion wrot;
                    if (ident_parent) {
                        wrot = lq;
                    } else if (lq.x == 0.f && lq.y == 0.f && lq.z == 0.f && lq.w == 1.f) {
                        wrot = pq;
                    } else {
                        wrot = {pq.w * lq.x + pq.x * lq.w + pq.y * lq.z - pq.z * lq.y,
                                pq.w * lq.y - pq.x * lq.z + pq.y * lq.w + pq.z * lq.x,
                                pq.w * lq.z + pq.x * lq.y - pq.y * lq.x + pq.z * lq.w,
                                pq.w * lq.w - pq.x * lq.x - pq.y * lq.y - pq.z * lq.z};
                    }
                    node_pose = {wpos, wrot};
                    node_tver = node->transform_version > item.parent_tver ? node->transform_version : item.parent_tver;
                    if (has_children || (has_p3d && !has_rb)) {
                        child_scale = {ps.x * ls.x, ps.y * ls.y, ps.z * ls.z};
                    }
                    if (has_children) {
                        child_uniform_scale = (ls.x == ls.y && ls.y == ls.z) || is_uniform_scale_vec(ls);
                        if (!child_uniform_scale) {
                            quat_scaled_basis(wrot, child_scale, node_wx, node_wy, node_wz);
                            child_affine_idx = int32_t(world.walk_affine.size());
                            world.walk_affine.push_back({node_pose, node_wx, node_wy, node_wz, node_tver});
                        }
                    }
                } else if (item.parent_affine_idx >= 0) {
                    const AffineWalkState pa = world.walk_affine[item.parent_affine_idx];
                    Vector3 wpos = pa.pose.position;
                    if (lp.x != 0.f || lp.y != 0.f || lp.z != 0.f) {
                        wpos.x += pa.wx.x * lp.x + pa.wy.x * lp.y + pa.wz.x * lp.z;
                        wpos.y += pa.wx.y * lp.x + pa.wy.y * lp.y + pa.wz.y * lp.z;
                        wpos.z += pa.wx.z * lp.x + pa.wy.z * lp.y + pa.wz.z * lp.z;
                    }
                    const Quaternion& pq = pa.pose.rotation;
                    const bool ident_lq = (lq.x == 0.f && lq.y == 0.f && lq.z == 0.f && lq.w == 1.f);
                    Quaternion wrot;
                    if (ident_lq) {
                        wrot = pq;
                    } else {
                        wrot = {pq.w * lq.x + pq.x * lq.w + pq.y * lq.z - pq.z * lq.y,
                                pq.w * lq.y - pq.x * lq.z + pq.y * lq.w + pq.z * lq.x,
                                pq.w * lq.z + pq.x * lq.y - pq.y * lq.x + pq.z * lq.w,
                                pq.w * lq.w - pq.x * lq.x - pq.y * lq.y - pq.z * lq.z};
                    }
                    node_pose = {wpos, wrot};
                    node_tver = node->transform_version > pa.tver ? node->transform_version : pa.tver;
                    if (has_children || has_rb) {
                        if (ident_lq) {
                            node_wx = {pa.wx.x * ls.x, pa.wx.y * ls.x, pa.wx.z * ls.x};
                            node_wy = {pa.wy.x * ls.y, pa.wy.y * ls.y, pa.wy.z * ls.y};
                            node_wz = {pa.wz.x * ls.z, pa.wz.y * ls.z, pa.wz.z * ls.z};
                        } else {
                            Vector3 lx, ly, lz;
                            quat_scaled_basis(lq, ls, lx, ly, lz);
                            node_wx = {pa.wx.x * lx.x + pa.wy.x * lx.y + pa.wz.x * lx.z,
                                       pa.wx.y * lx.x + pa.wy.y * lx.y + pa.wz.y * lx.z,
                                       pa.wx.z * lx.x + pa.wy.z * lx.y + pa.wz.z * lx.z};
                            node_wy = {pa.wx.x * ly.x + pa.wy.x * ly.y + pa.wz.x * ly.z,
                                       pa.wx.y * ly.x + pa.wy.y * ly.y + pa.wz.y * ly.z,
                                       pa.wx.z * ly.x + pa.wy.z * ly.y + pa.wz.z * ly.z};
                            node_wz = {pa.wx.x * lz.x + pa.wy.x * lz.y + pa.wz.x * lz.z,
                                       pa.wx.y * lz.x + pa.wy.y * lz.y + pa.wz.y * lz.z,
                                       pa.wx.z * lz.x + pa.wy.z * lz.y + pa.wz.z * lz.z};
                        }
                        has_node_affine = true;
                        if (has_children) {
                            child_affine_idx = int32_t(world.walk_affine.size());
                            world.walk_affine.push_back({node_pose, node_wx, node_wy, node_wz, node_tver});
                        }
                    }
                }
                const Vector3 node_lossy_scale = child_scale;
                Rigidbody* cur_rb = item.ancestor_rb;
                bool cur_dirty_below = item.dirty_below_rb;
                if (has_p3d) {
                    if (has_rb) {
                        for (Component* comp : go->components) {
                            if (auto* rb = fast_object_cast<Rigidbody>(comp); rb && !rb->destroying) {
                                cur_rb = rb;
                                cur_dirty_below = false;
                                if (!rb->persistent_asset) {
                                    if (!filter_layers) {
                                        // Unfiltered flush (fixed_sync / full query_scene): sync pose directly
                                        // inline with O(1) body dedup, avoiding dirty_bodies buffering and sort.
                                        const uint32_t bflags =
                                            item.shear_risk ? (kBodySynced | kBodySyncedShear) : kBodySynced;
                                        if (!body_mark_synced(rb, bflags)) {
                                            Rigidbodies::KnownAffine ka;
                                            const Rigidbodies::KnownAffine* ka_ptr = nullptr;
                                            if (has_node_affine) {
                                                ka = {node_pose, node_wx, node_wy, node_wz, node_tver};
                                                ka_ptr = &ka;
                                            }
                                            if (!world.bodies.sync_pose(
                                                    *world.scene, rb, item.shear_risk,
                                                    item.parent_uniform_scale ? &node_pose : nullptr, node_tver,
                                                    item.parent_uniform_scale ? &item.parent_scale : nullptr,
                                                    ka_ptr, false)) {
                                                world.dirty_body_shapes.push_back(rb);
                                            }
                                        }
                                    } else {
                                        const uint64_t layers = body_dirty_layers(*rb);
                                        const bool eager_dyn = !rb->dynamics.kinematic && world.bodies.has_child_colliders(*rb);
                                        if (eager_dyn || (layers & query_layers)) {
                                            int32_t body_affine_idx = -1;
                                            if (has_node_affine) {
                                                body_affine_idx = int32_t(world.dirty_body_affines.size());
                                                world.dirty_body_affines.push_back(
                                                    {node_pose, node_wx, node_wy, node_wz, node_tver});
                                            }
                                            world.dirty_bodies.push_back(
                                                {rb, item.shear_risk, item.parent_uniform_scale, body_affine_idx,
                                                 node_pose, node_tver, item.parent_scale});
                                        } else {
                                            add_pending_body(rb, cur_flush, layers, item.shear_risk,
                                                             item.parent_uniform_scale, node_pose, node_tver,
                                                             item.parent_scale);
                                        }
                                    }
                                }
                                break;
                            }
                        }
                    }
                    // When this node is owned by a Rigidbody and is not dirty below an ancestor Rigidbody,
                    // none of the Mesh/Box/Sphere/Capsule collider cases do any work. Skip the component
                    // scan completely unless this GameObject could host a CharacterController.
                    const bool need_collider_scan =
                        !cur_rb || cur_dirty_below || ctrl_count > 1 || (ctrl_count == 1 && go == single_ctrl_go);
                    if (need_collider_scan) {
                        const uint64_t go_layer_bit = unsigned(go->layer) < 32 ? (uint64_t(1) << go->layer) : 0;
                        for (Component* comp : go->components) {
                            if (!comp || comp->destroyed || comp->destroying) continue;
                            switch (comp->class_id) {
                                case ClassID::MeshCollider: {
                                    auto* mc = static_cast<MeshCollider*>(comp);
                                    if (!mc->enabled || mc->persistent_asset) break;
                                    if (cur_rb) {
                                        if (cur_dirty_below && mc->convex && !cur_rb->persistent_asset) {
                                            const uint64_t layers = body_dirty_layers(*cur_rb) |
                                                                    (cur_rb->detect_collisions ? go_layer_bit : 0);
                                            const bool eager_dyn = !cur_rb->dynamics.kinematic && world.bodies.has_child_colliders(*cur_rb);
                                            if (!filter_layers || eager_dyn || (layers & query_layers)) world.dirty_body_shapes.push_back(cur_rb);
                                            else add_pending_comp(world.pending_body_shapes, cur_rb, cur_flush, layers);
                                        }
                                    } else {
                                        if (!filter_layers || (go_layer_bit & query_layers)) world.dirty_meshes.push_back(mc);
                                        else add_pending_comp(world.pending_meshes, mc, cur_flush, go_layer_bit);
                                    }
                                    break;
                                }
                                case ClassID::BoxCollider: {
                                    auto* bc = static_cast<BoxCollider*>(comp);
                                    if (!bc->enabled || bc->persistent_asset) break;
                                    if (cur_rb) {
                                        if (cur_dirty_below && !cur_rb->persistent_asset) {
                                            const uint64_t layers = body_dirty_layers(*cur_rb) |
                                                                    (cur_rb->detect_collisions ? go_layer_bit : 0);
                                            const bool eager_dyn = !cur_rb->dynamics.kinematic && world.bodies.has_child_colliders(*cur_rb);
                                            if (!filter_layers || eager_dyn || (layers & query_layers)) world.dirty_body_shapes.push_back(cur_rb);
                                            else add_pending_comp(world.pending_body_shapes, cur_rb, cur_flush, layers);
                                        }
                                    } else {
                                        if (!filter_layers || (go_layer_bit & query_layers)) {
                                            world.dirty_static_boxes.push_back(
                                                {bc, item.parent_uniform_scale, node_pose, node_lossy_scale, node_tver});
                                        } else {
                                            add_pending_comp(world.pending_boxes, bc, cur_flush, go_layer_bit);
                                        }
                                    }
                                    break;
                                }
                                case ClassID::SphereCollider: {
                                    auto* sc = static_cast<SphereCollider*>(comp);
                                    if (!sc->enabled || sc->persistent_asset) break;
                                    if (cur_rb) {
                                        if (cur_dirty_below && !cur_rb->persistent_asset) {
                                            const uint64_t layers = body_dirty_layers(*cur_rb) |
                                                                    (cur_rb->detect_collisions ? go_layer_bit : 0);
                                            const bool eager_dyn = !cur_rb->dynamics.kinematic && world.bodies.has_child_colliders(*cur_rb);
                                            if (!filter_layers || eager_dyn || (layers & query_layers)) world.dirty_body_shapes.push_back(cur_rb);
                                            else add_pending_comp(world.pending_body_shapes, cur_rb, cur_flush, layers);
                                        }
                                    } else {
                                        if (!filter_layers || (go_layer_bit & query_layers)) {
                                            world.dirty_static_spheres.push_back(
                                                {sc, item.parent_uniform_scale, node_pose, node_lossy_scale, node_tver});
                                        } else {
                                            add_pending_comp(world.pending_spheres, sc, cur_flush, go_layer_bit);
                                        }
                                    }
                                    break;
                                }
                                case ClassID::CapsuleCollider: {
                                    auto* cc = static_cast<CapsuleCollider*>(comp);
                                    if (!cc->enabled || cc->persistent_asset) break;
                                    if (cur_rb) {
                                        if (cur_dirty_below && !cur_rb->persistent_asset) {
                                            const uint64_t layers = body_dirty_layers(*cur_rb) |
                                                                    (cur_rb->detect_collisions ? go_layer_bit : 0);
                                            const bool eager_dyn = !cur_rb->dynamics.kinematic && world.bodies.has_child_colliders(*cur_rb);
                                            if (!filter_layers || eager_dyn || (layers & query_layers)) world.dirty_body_shapes.push_back(cur_rb);
                                            else add_pending_comp(world.pending_body_shapes, cur_rb, cur_flush, layers);
                                        }
                                    } else {
                                        if (!filter_layers || (go_layer_bit & query_layers)) {
                                            world.dirty_static_capsules.push_back(
                                                {cc, item.parent_uniform_scale, node_pose, node_lossy_scale, node_tver});
                                        } else {
                                            add_pending_comp(world.pending_capsules, cc, cur_flush, go_layer_bit);
                                        }
                                    }
                                    break;
                                }
                                case ClassID::CharacterController: {
                                    auto* ctrl = static_cast<CharacterController*>(comp);
                                    if (ctrl->enabled && !ctrl->persistent_asset) {
                                        if (!filter_layers || (go_layer_bit & query_layers)) world.dirty_controllers.push_back(ctrl);
                                        else add_pending_comp(world.pending_controllers, ctrl, cur_flush, go_layer_bit);
                                    }
                                    break;
                                }
                                default: break;
                            }
                        }
                    }
                }
                if (!has_children) break;
                // A Rigidbody with a valid SubtreeCache and no nested Rigidbodies or
                // CharacterControllers has no non-body descendants that need walking when
                // only its own Transform moved (any locally moved child was already routed
                // via direct_dirty_body_shapes or dirty_candidates).
                if (!filter_layers && has_rb && cur_rb && !cur_dirty_below &&
                    world.bodies.can_fast_dirty_child_shape(*cur_rb, flush_global_struct, flush_reparent,
                                                            cur_flush, flush_contact, flush_col_reset,
                                                            flush_box_cgen, flush_sphere_cgen, flush_capsule_cgen,
                                                            flush_mesh_cgen, flush_rb_cgen, flush_rb_act,
                                                            flush_cc_cgen, flush_cc_act)) {
                    break;
                }
                const bool ch_shear = item.shear_risk || !child_uniform_scale;
                const bool ch_uniform = child_uniform_scale && !ch_shear;
                Transform* next_inline = nullptr;
                for (Transform* ch : node->children) {
                    if (!ch || !ch->physics3d_watched || ch->destroyed || ch->destroying) continue;
                    GameObject* cgo = ch->game_object;
                    if (!cgo || cgo->destroying || !cgo->active_self() || cgo->persistent_asset) continue;
                    if (filter_layers) {
                        uint64_t ch_layers = 0;
                        if (world.subtree_layers.find(ch->creation, ch_layers)) {
                            if (ch_layers == 0) continue;
                            const bool eager_dyn_child =
                                cur_rb && cur_dirty_below && !cur_rb->dynamics.kinematic &&
                                world.bodies.has_child_colliders(*cur_rb);
                            if (!eager_dyn_child && (ch_layers & query_layers) == 0 &&
                                (cur_rb == nullptr || cur_dirty_below || own_rigidbody(cgo) != nullptr)) {
                                add_pending_root(ch, cur_flush, ch_layers, ch_shear, cur_dirty_below);
                                continue;
                            }
                        }
                    }
                    if (!next_inline) {
                        next_inline = ch;
                    } else {
                        world.walk_stack.push_back(
                            {ch, cur_rb, cur_dirty_below, ch_shear, ch_uniform, child_affine_idx,
                             child_scale, node_pose, node_tver});
                    }
                }
                if (!next_inline) break;
                item = {next_inline, cur_rb, cur_dirty_below, ch_shear, ch_uniform, child_affine_idx,
                        child_scale, node_pose, node_tver};
            }
        }
    };

    // Walk newly drained top-level dirty candidates first so any deeper deferred pending_roots
    // from earlier narrow-layer queries are already marked in walk_visited_nodes and skipped
    // without recomputing ancestor poses.
    if (consume_candidates && !world.direct_dirty_body_shapes.empty()) {
        world.dirty_body_shapes.insert(world.dirty_body_shapes.end(),
                                       world.direct_dirty_body_shapes.begin(),
                                       world.direct_dirty_body_shapes.end());
        world.direct_dirty_body_shapes.clear();
    }
    if (consume_candidates && !world.dirty_candidates.empty()) {
        for (const auto& cand : world.dirty_candidates)
            push_walk_root(cand.t, cand.shear_risk, cand.below_rb);
        world.dirty_candidates.clear();
        drain_walk_stack();
    }

    const bool had_pending_roots = !world.pending_roots.empty();
    const bool had_pending_bodies = !world.pending_bodies.empty();
    size_t keep_roots = 0;
    for (size_t i = 0; i < world.pending_roots.size(); ++i) {
        const auto& r = world.pending_roots[i];
        if ((r.layers & query_layers) == 0) {
            if (keep_roots != i) world.pending_roots[keep_roots] = r;
            ++keep_roots;
            continue;
        }
        Transform* root = resolve_deferred_obj(r.ptr, r.instance_id, r.creation, r.flush_epoch, cur_flush);
        if (root) {
            const uint32_t need =
                kVisitSeen | (r.below_rb ? kVisitBelowRb : 0u) | (r.shear_risk ? kVisitShear : 0u);
            if (!node_has_visited(root, need)) push_walk_root(root, r.shear_risk, r.below_rb);
        }
    }
    world.pending_roots.resize(keep_roots);
    world.pending_roots_idx.clear();
    for (size_t i = 0; i < keep_roots; ++i)
        world.pending_roots_idx.emplace(world.pending_roots[i].creation, uint32_t(i));
    if (!world.walk_stack.empty()) drain_walk_stack();

    // Drain pending_bodies after walking so bodies already synced by the walk are skipped in O(1).
    {
        auto& list = world.pending_bodies;
        const uint64_t cur_tf_ep = world.transform_epoch;
        size_t keep = 0;
        for (size_t i = 0; i < list.size(); ++i) {
            const auto& item = list[i];
            if ((item.layers & query_layers) == 0) {
                if (keep != i) list[keep] = item;
                ++keep;
                continue;
            }
            if (auto* obj = resolve_deferred_obj(item.ptr, item.instance_id, item.creation, item.flush_epoch, cur_flush)) {
                if (!filter_layers) {
                    const uint32_t bflags = item.shear_risk ? (kBodySynced | kBodySyncedShear) : kBodySynced;
                    if (body_has_synced(obj, bflags)) continue;
                }
                bool pose_fresh = false;
                if (item.has_pose && !item.shear_risk) {
                    if (item.saved_tf_epoch == cur_tf_ep) {
                        pose_fresh = true;
                    } else if (const Transform* bt = obj->transform()) {
                        pose_fresh = (chain_tver_fast(bt) == item.tver);
                    }
                }
                if (!filter_layers) {
                    const uint32_t bflags = item.shear_risk ? (kBodySynced | kBodySyncedShear) : kBodySynced;
                    if (!body_mark_synced(obj, bflags)) {
                        if (!world.bodies.sync_pose(*world.scene, obj, item.shear_risk,
                                                    pose_fresh ? &item.pose : nullptr, item.tver,
                                                    pose_fresh ? &item.anc_scale : nullptr, nullptr, false)) {
                            world.dirty_body_shapes.push_back(obj);
                        }
                    }
                } else {
                    world.dirty_bodies.push_back(
                        {obj, item.shear_risk, pose_fresh, -1, item.pose, item.tver, item.anc_scale});
                }
            }
        }
        list.resize(keep);
        world.pending_bodies_idx.clear();
        for (size_t i = 0; i < keep; ++i)
            world.pending_bodies_idx.emplace(list[i].creation, uint32_t(i));
    }

    auto by_creation = [](const auto* a, const auto* b) { return a->creation < b->creation; };
    auto sort_unique = [&](auto& vec) {
        if (vec.size() > 1) {
            std::sort(vec.begin(), vec.end(), by_creation);
            vec.erase(std::unique(vec.begin(), vec.end()), vec.end());
        }
    };
    auto sort_unique_static = [](auto& vec) {
        if (vec.size() > 1) {
            std::sort(vec.begin(), vec.end(),
                      [](const auto& a, const auto& b) { return a.c->creation < b.c->creation; });
            size_t out = 0;
            for (size_t i = 0; i < vec.size(); ++i) {
                if (out > 0 && vec[out - 1].c == vec[i].c) {
                    if (!vec[out - 1].has_pose && vec[i].has_pose) vec[out - 1] = vec[i];
                } else {
                    vec[out++] = vec[i];
                }
            }
            vec.resize(out);
        }
    };
    sort_unique(world.dirty_meshes);
    sort_unique_static(world.dirty_static_boxes);
    sort_unique_static(world.dirty_static_spheres);
    sort_unique_static(world.dirty_static_capsules);
    sort_unique(world.dirty_controllers);
    bool convex_rebuilt = false;
    bool tri_rebuilt = false;
    for (auto* mc : world.dirty_meshes) {
        const uint8_t flags = sync_mesh(mc, false);
        convex_rebuilt |= (flags & kSyncMeshConvexChanged) != 0;
        tri_rebuilt |= (flags & kSyncMeshTriChanged) != 0;
    }
    for (const auto& item : world.dirty_static_boxes)
        sync_collider<BoxCollider, BoxShape>(item.c, BoxShape{item.c->center, item.c->size}, world.boxes, false,
                                             nullptr, nullptr, item.has_pose ? &item.pose : nullptr,
                                             item.has_pose ? &item.scale : nullptr, item.tver, false);
    for (const auto& item : world.dirty_static_spheres)
        sync_collider<SphereCollider, SphereShape>(item.c, item.c->shape, world.spheres, false, nullptr, nullptr,
                                                   item.has_pose ? &item.pose : nullptr,
                                                   item.has_pose ? &item.scale : nullptr, item.tver, false);
    for (const auto& item : world.dirty_static_capsules)
        sync_collider<CapsuleCollider, CapsuleShape>(item.c, item.c->shape, world.capsules, false, nullptr, nullptr,
                                                     item.has_pose ? &item.pose : nullptr,
                                                     item.has_pose ? &item.scale : nullptr, item.tver, false);

    sort_unique(world.dirty_body_shapes);
    if (filter_layers && !world.dirty_bodies.empty()) {
        const bool bodies_may_dup = had_pending_roots || had_pending_bodies || world.drain_had_overlap_risk;
        if (bodies_may_dup && world.dirty_bodies.size() > 1) {
            std::sort(world.dirty_bodies.begin(), world.dirty_bodies.end(),
                      [](const DirtyBodyItem& a, const DirtyBodyItem& b) { return a.rb->creation < b.rb->creation; });
            size_t out = 0;
            for (size_t i = 0; i < world.dirty_bodies.size(); ++i) {
                if (out > 0 && world.dirty_bodies[out - 1].rb == world.dirty_bodies[i].rb) {
                    auto& dst = world.dirty_bodies[out - 1];
                    dst.shear_risk |= world.dirty_bodies[i].shear_risk;
                    if (dst.shear_risk) {
                        dst.has_pose = false;
                        if (dst.affine_idx < 0 && world.dirty_bodies[i].affine_idx >= 0)
                            dst.affine_idx = world.dirty_bodies[i].affine_idx;
                    } else if (!dst.has_pose && world.dirty_bodies[i].has_pose) {
                        dst.has_pose = true;
                        dst.pose = world.dirty_bodies[i].pose;
                        dst.tver = world.dirty_bodies[i].tver;
                        dst.anc_scale = world.dirty_bodies[i].anc_scale;
                    } else if (dst.affine_idx < 0 && world.dirty_bodies[i].affine_idx >= 0) {
                        dst.affine_idx = world.dirty_bodies[i].affine_idx;
                    }
                } else {
                    world.dirty_bodies[out++] = world.dirty_bodies[i];
                }
            }
            world.dirty_bodies.resize(out);
        }
        const size_t initial_shape_dirty = world.dirty_body_shapes.size();
        for (const auto& item : world.dirty_bodies) {
            if (initial_shape_dirty &&
                std::binary_search(world.dirty_body_shapes.begin(),
                                   world.dirty_body_shapes.begin() + ptrdiff_t(initial_shape_dirty), item.rb,
                                   by_creation))
                continue;
            const Rigidbodies::KnownAffine* ka =
                item.affine_idx >= 0 ? &world.dirty_body_affines[item.affine_idx] : nullptr;
            if (!world.bodies.sync_pose(*world.scene, item.rb, item.shear_risk,
                                        item.has_pose ? &item.pose : nullptr, item.tver,
                                        item.has_pose ? &item.anc_scale : nullptr, ka, true)) {
                world.dirty_body_shapes.push_back(item.rb);
            }
        }
    }
    if (!world.dirty_body_shapes.empty()) {
        sort_unique(world.dirty_body_shapes);
        world.changed_body_creations.clear();
        bool body_structural = false;
        bool replaced_jointed = false;
        for (auto* rb : world.dirty_body_shapes) {
            const BodyId prev_id = !world.joints.empty() ? world.bodies.id(rb) : no_body;
            const auto res = sync_body_subtree_and_actor(rb, prev_id, true);
            if (res.structural) {
                body_structural = true;
                world.changed_body_creations.push_back(rb->creation);
            }
            replaced_jointed |= res.replaced_jointed;
            convex_rebuilt |= res.convex_rebuilt;
        }
        finish_body_structural_sync(body_structural, replaced_jointed, world.changed_body_creations.data(),
                                    world.changed_body_creations.size());
    }
    if (convex_rebuilt) prune_unused_hulls();
    if (tri_rebuilt) prune_unused_tri_meshes();
    for (auto* ctrl : world.dirty_controllers) {
        if (auto* t = active_transform(ctrl)) sync_controller(ctrl, t, false);
    }
    recompute_pending_dirty_layers();
}

static bool sync_dirty_transforms(uint64_t query_layers) {
    bool did_work = false;
    const bool direct_all = (query_layers == kAllSyncLayers);
    if (world.transform_epoch != Transform::physics3d_change_generation.load(std::memory_order_relaxed)) {
        if (drain_dirty_transforms(query_layers)) return true;
        did_work = true;
    }
    const bool has_direct =
        direct_all && (!world.dirty_candidates.empty() || !world.direct_dirty_body_shapes.empty());
    if (!has_direct && (world.pending_dirty_layers & query_layers) == 0) return did_work;
    flush_pending_dirty(query_layers, has_direct);
    return true;
}

void sync_transforms() { sync_world(false, true); }

static bool pending_auto_sync(uint64_t query_layers = kAllSyncLayers) {
    return settings().auto_sync_transforms &&
           (world.transform_epoch != Transform::physics3d_change_generation.load(std::memory_order_relaxed) ||
            (world.pending_dirty_layers & query_layers) != 0);
}

static bool flush_dirty_state_bodies();

static bool try_sync_structural_incremental() {
    refresh_new_monobehaviour_listeners();
    const uint64_t cur_reparent = physics3d_reparent_generation();
    const uint64_t cur_global_structure = g_global_structure_epoch.load(std::memory_order_relaxed);
    const uint64_t cur_mesh_rev = render::Mesh::physics3d_revision();
    const uint64_t cur_controller_act = g_controller_activity_epoch.load(std::memory_order_relaxed);
    const uint64_t cur_instance = instance_id_change_epoch();
    const uint64_t cur_layer = physics3d_layer_generation();
    const bool controllers_dirty = world.controller_activity_epoch != cur_controller_act ||
                                   controllers.generation() != class_generation(ClassID::CharacterController);
    if (!world.scene || world.force_full_struct_sync ||
        world.reparent_epoch != cur_reparent ||
        world.global_structure_epoch != cur_global_structure ||
        world.mesh_rev_epoch != cur_mesh_rev ||
        world.instance_epoch != cur_instance ||
        world.layer_epoch != cur_layer ||
        world.synced_layers != settings().layers) {
        return false;
    }

    const uint64_t cur_flush = graveyard_flush_epoch();
    const uint64_t cur_structure = g_structure_epoch.load(std::memory_order_relaxed);
    const uint64_t cur_contact_listen = g_contact_listen_epoch.load(std::memory_order_relaxed);
    const bool joints_dirty = world.dirty_joints || world.joints.generation_changed();
    world.dirty_joints = false;

    auto items = std::move(world.dirty_struct);
    world.dirty_struct.clear();
    world.dirty_controller_layers = false;
    for (const auto& db : world.dirty_state_bodies) {
        items.push_back({db.ptr, db.instance_id, db.creation, db.flush_epoch, ClassID::Rigidbody});
    }
    world.dirty_state_bodies.clear();

    if (items.size() > 1) {
        std::sort(items.begin(), items.end(), [](const World::DirtyStructItem& a, const World::DirtyStructItem& b) {
            return a.creation < b.creation;
        });
        items.erase(std::unique(items.begin(), items.end(),
                                [](const World::DirtyStructItem& a, const World::DirtyStructItem& b) {
                                    return a.creation == b.creation;
                                }),
                    items.end());
    }

    struct BodyTask {
        Rigidbody* ptr = nullptr;
        int32_t instance_id = 0;
        uint32_t creation = 0;
        uint64_t flush_epoch = 0;
    };
    std::vector<BodyTask> body_tasks;
    auto push_body_ptr = [&](Rigidbody* rb) {
        if (!rb) return;
        body_tasks.push_back({rb, rb->instance_id, rb->creation, cur_flush});
    };

    bool convex_rebuilt = false;
    bool tri_rebuilt = false;
    for (const auto& item : items) {
        if (item.class_id == ClassID::Rigidbody) {
            body_tasks.push_back({static_cast<Rigidbody*>(item.ptr), item.instance_id, item.creation, item.flush_epoch});
            continue;
        }
        auto resolve_any = [&]() -> Object* {
            if (item.ptr && item.flush_epoch == cur_flush) {
                if (!item.ptr->destroyed && !item.ptr->destroying && item.ptr->creation == item.creation)
                    return item.ptr;
                return nullptr;
            }
            Object* obj = find_object(item.instance_id);
            return (obj && !obj->destroyed && !obj->destroying && obj->creation == item.creation) ? obj : nullptr;
        };
        Object* obj = resolve_any();
        auto handle_prim = [&](auto* c, const auto& shape, auto& static_map) {
            Transform* t = c ? active_transform(c) : nullptr;
            if (!t) {
                world.removals.collect_one_table(static_map, item.creation);
                if (c && c->game_object)
                    if (Transform* ct = c->game_object->transform()) push_body_ptr(attached_rigidbody(ct));
                return;
            }
            world.colliders.upsert(c, cur_flush);
            if (Rigidbody* rb = attached_rigidbody(t)) {
                world.removals.collect_one_table(static_map, item.creation);
                push_body_ptr(rb);
                return;
            }
            sync_collider(c, shape, static_map, false);
        };
        switch (item.class_id) {
            case ClassID::CharacterController: {
                // Lifecycle changes already refresh all controllers below.
                if (controllers_dirty) break;
                auto* ctrl = obj ? fast_object_cast<CharacterController>(obj) : nullptr;
                if (auto* t = ctrl ? active_transform(ctrl) : nullptr) {
                    world.colliders.upsert(ctrl, cur_flush);
                    sync_controller(ctrl, t, false);
                } else {
                    if (ctrl) ctrl->collision_flags = 0;
                    world.removals.collect_one(world.controllers, item.creation);
                }
                break;
            }
            case ClassID::BoxCollider: {
                auto* bc = obj ? fast_object_cast<BoxCollider>(obj) : nullptr;
                BoxShape s = bc ? BoxShape{bc->center, bc->size} : BoxShape{};
                handle_prim(bc, s, world.boxes);
                break;
            }
            case ClassID::SphereCollider: {
                auto* sc = obj ? fast_object_cast<SphereCollider>(obj) : nullptr;
                SphereShape s = sc ? sc->shape : SphereShape{};
                handle_prim(sc, s, world.spheres);
                break;
            }
            case ClassID::CapsuleCollider: {
                auto* cc = obj ? fast_object_cast<CapsuleCollider>(obj) : nullptr;
                CapsuleShape s = cc ? cc->shape : CapsuleShape{};
                handle_prim(cc, s, world.capsules);
                break;
            }
            case ClassID::MeshCollider: {
                auto* mc = obj ? fast_object_cast<MeshCollider>(obj) : nullptr;
                Transform* t = mc ? active_transform(mc) : nullptr;
                if (!t) {
                    tri_rebuilt |= world.removals.collect_one_table(world.meshes, item.creation);
                    convex_rebuilt |= world.removals.collect_one_table(world.convexes, item.creation);
                    if (mc && mc->game_object)
                        if (Transform* ct = mc->game_object->transform()) push_body_ptr(attached_rigidbody(ct));
                    break;
                }
                world.colliders.upsert(mc, cur_flush);
                if (Rigidbody* rb = attached_rigidbody(t)) {
                    tri_rebuilt |= world.removals.collect_one_table(world.meshes, item.creation);
                    convex_rebuilt |= world.removals.collect_one_table(world.convexes, item.creation);
                    push_body_ptr(rb);
                    break;
                }
                if (mc->convex) {
                    tri_rebuilt |= world.removals.collect_one_table(world.meshes, item.creation);
                    if (!mc->mesh_id) convex_rebuilt |= world.removals.collect_one_table(world.convexes, item.creation);
                } else {
                    convex_rebuilt |= world.removals.collect_one_table(world.convexes, item.creation);
                    if (mc->is_trigger || !mc->mesh_id)
                        tri_rebuilt |= world.removals.collect_one_table(world.meshes, item.creation);
                }
                const uint8_t flags = sync_mesh(mc, false, cur_flush);
                convex_rebuilt |= (flags & kSyncMeshConvexChanged) != 0;
                tri_rebuilt |= (flags & kSyncMeshTriChanged) != 0;
                break;
            }
            default:
                break;
        }
    }

    bool body_structural = false;
    world.changed_body_creations.clear();
    if (!body_tasks.empty()) {
        if (body_tasks.size() > 1) {
            std::sort(body_tasks.begin(), body_tasks.end(),
                      [](const BodyTask& a, const BodyTask& b) { return a.creation < b.creation; });
            body_tasks.erase(std::unique(body_tasks.begin(), body_tasks.end(),
                                         [](const BodyTask& a, const BodyTask& b) {
                                             return a.creation == b.creation;
                                         }),
                             body_tasks.end());
        }
        for (const auto& bt : body_tasks) {
            Rigidbody* rb = resolve_deferred_obj(bt.ptr, bt.instance_id, bt.creation, bt.flush_epoch, cur_flush);
            if (!rb || rb->persistent_asset || !rb->game_object ||
                !player::active_in_hierarchy_for_scripts(rb->game_object) || rb->game_object->destroying) {
                bool convex_dropped = false;
                if (world.bodies.remove_one(bt.creation, world.removals, &convex_dropped)) {
                    body_structural = true;
                    world.changed_body_creations.push_back(bt.creation);
                }
                convex_rebuilt |= convex_dropped;
                continue;
            }
            convex_rebuilt |= sync_body_subtree_shapes(rb);
            bool convex_dropped = false;
            if (world.bodies.sync_one(*world.scene, rb, false, false, &convex_dropped)) {
                body_structural = true;
                world.changed_body_creations.push_back(rb->creation);
            }
            convex_rebuilt |= convex_dropped;
        }
    }
    if (convex_rebuilt) prune_unused_hulls();
    if (tri_rebuilt) prune_unused_tri_meshes();
    if (joints_dirty) {
        world.joints.sync(*world.scene, world.bodies, world.removals);
    } else if (body_structural && !world.joints.empty()) {
        world.joints.sync_for_bodies(*world.scene, world.bodies, world.removals,
                                     world.changed_body_creations.data(), world.changed_body_creations.size());
    }
    if (controllers_dirty) {
        for (auto& [_, e] : world.controllers) e.seen = false;
        for (auto* c : controllers.view()) {
            if (auto* t = active_transform(c)) {
                world.colliders.upsert(c, cur_flush);
                sync_controller(c, t);
            } else {
                c->collision_flags = 0;
            }
        }
        world.removals.collect(world.controllers);
        world.controller_activity_epoch = cur_controller_act;
    }
    world.removals.flush(*world.scene);

    // Refresh class caches (O(delta)) so query_structural_sync_needed() clears.
    (void)meshes.view();
    (void)boxes.view();
    (void)spheres.view();
    (void)capsules.view();
    world.bodies.refresh_generation();
    world.subtree_layers.clear();
    world.structure_epoch = cur_structure;
    world.contact_listen_epoch = cur_contact_listen;
    forget_inactive_pairs();
    return true;
}

static void sync_incremental_or_full(uint64_t query_layers = kAllSyncLayers) {
    if (query_full_sync_needed()) {
        if (!try_sync_structural_incremental()) {
            sync_world(false);
            return;
        }
    }
    if (!world.dirty_state_bodies.empty() && !flush_dirty_state_bodies()) {
        sync_world(false);
        return;
    }
    if (world.transform_epoch != Transform::physics3d_change_generation.load(std::memory_order_relaxed) ||
        (world.pending_dirty_layers & query_layers) != 0) {
        sync_dirty_transforms(query_layers);
    }
}

void sync_transforms_if_needed() {
    if (pending_auto_sync(kAllSyncLayers)) sync_incremental_or_full(kAllSyncLayers);
    if (world.has_pending_dynamic_move && world.scene) {
        world.bodies.flush_dynamic_moves(*world.scene);
        world.has_pending_dynamic_move = false;
    }
}

static const Scene* query_scene_for_layers(uint64_t query_layers) {
    // Track writes while disabled. The first query after enabling publishes
    // earlier edits, even when no Transform has changed since the flag was set.
    // The auto-sync path already checks structural epochs before flushing edits.
    if (settings().auto_sync_transforms) {
        sync_incremental_or_full(query_layers);
    } else if (query_structural_sync_needed() && !try_sync_structural_incremental()) {
        sync_world(false);
    }
    if (world.has_pending_dynamic_move && world.scene) {
        world.bodies.flush_dynamic_moves(*world.scene);
        world.has_pending_dynamic_move = false;
    }
    return world.scene.get();
}

const Scene* query_scene() {
    return query_scene_for_layers(kAllSyncLayers);
}

const Scene* query_scene(uint32_t layer_mask) {
    return query_scene_for_layers(uint64_t(layer_mask));
}

void Rigidbody::set_constraints(int32_t flags) {
    if (dynamics.constraints == flags) return;
    dynamics.constraints = flags;
    note_body_dirty(this);
    const auto locked = flags & Dynamics::freeze_rotation;
    auto& spin = velocity.angular;
    if (dynamics.kinematic || !locked || (spin.x == 0 && spin.y == 0 && spin.z == 0)) return;
    if (locked == Dynamics::freeze_rotation) {
        spin = {};
        return;
    }
    // Changing constraints projects existing spin in the principal frame. An
    // impulse accumulated before this call already used the old inertia.
    // A body added to an existing collider can predate its first actor.
    if (!world.bodies.id(this)) {
        if (world.scene) {
            const bool convex_rebuilt = sync_body_subtree_shapes(this);
            const bool structural = world.bodies.sync_one(*world.scene, this, false, false);
            if (convex_rebuilt) prune_unused_hulls();
            if (structural) {
                world.subtree_layers.clear();
                if (!world.joints.empty()) world.dirty_joints = true;
            }
        }
        if (!world.bodies.id(this)) sync_transforms();
    }
    auto axes = pose().rotation;
    if (auto* scene = query_scene()) axes = axes * scene->inertia_rotation(world.bodies.id(this));
    spin = rotate(axes, dynamics.unlocked_rotation(rotate(unity_math::inverse(axes), spin)));
}

void Rigidbody::add_force(ForceMode mode, Vector3 force, Vector3 torque, const Vector3* position) {
    if (dynamics.kinematic || destroying || persistent_asset || !player::active_in_hierarchy_for_scripts(game_object) ||
        game_object->destroying || !transform()) return;
    // Scripts can run before the first physics step, after adding a body or after teleporting it.
    // Reuse the synchronized actor for repeated calls, and when only this body is unsynced, sync
    // its subtree alone rather than walking the entire scene's colliders on every AddForce call.
    if (!world.scene) sync_transforms();
    const auto* scene = world.scene.get();
    if (!scene) return;
    auto id = world.bodies.synced_dynamic(*this);
    // Pure linear forces (no application point, no torque) depend only on this body's mass, which
    // synced_dynamic() already verified; skip per-body subtree resync when the actor is valid.
    // Even for torque/point forces, accumulate() only reads this body's pose, CoM, and inertia, so
    // syncing this body's subtree avoids walking the entire scene on every AddForce / ConstantForce.
    const bool pure_linear = !position && torque.x == 0 && torque.y == 0 && torque.z == 0;
    if (!id || (!pure_linear && query_full_sync_needed())) {
        sync_single_body_structural(this);
        id = world.bodies.synced_dynamic(*this);
        if (!id) {
            sync_transforms();
            scene = world.scene.get();
            id = world.bodies.synced_dynamic(*this);
        }
    }
    if (scene && scene->accumulate(id, forces, mode, force, torque, position)) {
        set_sleeping(false);
    }
}

void Rigidbody::add_explosion_force(float explosion_force, Vector3 explosion_position, float explosion_radius,
                                    float upwards_modifier, ForceMode mode) {
    if (dynamics.kinematic || destroying || persistent_asset || !player::active_in_hierarchy_for_scripts(game_object) ||
        game_object->destroying || !transform()) return;
    if (!world.scene) sync_transforms();
    const auto* scene = world.scene.get();
    if (!scene) return;
    auto id = world.bodies.synced_dynamic(*this);
    if (!id || query_full_sync_needed()) {
        sync_single_body_structural(this);
        id = world.bodies.synced_dynamic(*this);
        if (!id) {
            sync_transforms();
            scene = world.scene.get();
            id = world.bodies.synced_dynamic(*this);
        }
    }
    if (scene && scene->accumulate_explosion(id, forces, explosion_force, explosion_position, explosion_radius,
                                             upwards_modifier, mode)) {
        set_sleeping(false);
    }
}

bool prepare_constant_forces() {
    // Components enabled by an early FixedUpdate join on the next pass. Keep no pointers
    // across script calls, which can also destroy or replace either component.
    bool pending = false;
    for (auto* c : constant_forces.view()) {
        if (active_transform(c)) {
            c->fixed_activation = c->game_object->activation_seq;
            pending = true;
        } else {
            c->fixed_activation.reset();
        }
    }
    return pending;
}

void apply_constant_forces() {
    for (auto* c : constant_forces.view()) {
        auto* t = active_transform(c);
        if (!t || c->fixed_activation != c->game_object->activation_seq) continue;
        c->fixed_activation.reset();
        auto* rb = attached_rigidbody(t);
        if (!rb || rb->game_object != c->game_object) continue;
        // Separate submissions also wake the body when opposing forces cancel.
        const auto& v = c->values;
        if (!same(v.force, {}) || !same(v.torque, {}))
            rb->add_force(ForceMode::Force, v.force, v.torque);
        if (!same(v.relative_force, {}) || !same(v.relative_torque, {})) {
            const auto q = t->rotation();
            rb->add_force(ForceMode::Force, rotate(q, v.relative_force), rotate(q, v.relative_torque));
        }
    }
}

int32_t collider_instance_id(const Hit& hit) {
    auto* ref = world.colliders.find(hit.collider);
    return ref ? ref->instance_id : 0;
}

Pose Rigidbody::pose() const { return world.bodies.pose(*this); }
Pose Rigidbody::query_pose() const {
    if (settings().auto_sync_transforms && world.scene && !destroying && !persistent_asset &&
        !move_position && !move_rotation &&
        !(!dynamics.kinematic && world.bodies.has_child_colliders(*this) && pending_auto_sync())) {
        if (!game_object || !player::active_in_hierarchy_for_scripts(game_object) || game_object->destroying)
            return world.bodies.pose(*this, false);
        if (!world.bodies.id(this) || !world.bodies.is_pose_current(*this)) {
            auto* self = const_cast<Rigidbody*>(this);
            if (!world.bodies.sync_pose(*world.scene, self, true)) {
                sync_single_body_structural(self);
            }
        }
        return world.bodies.pose(*this, true);
    }
    sync_transforms_if_needed();
    return world.bodies.pose(*this, true);
}

MassProperties Rigidbody::mass_properties() const {
    if (destroying || persistent_asset || !transform() ||
        !player::active_in_hierarchy_for_scripts(game_object) || game_object->destroying)
        return {};
    const auto* scene = query_scene();
    if (scene && !world.bodies.synced_mass_properties(*this)) {
        sync_single_body_structural(const_cast<Rigidbody*>(this));
        if (!world.bodies.synced_mass_properties(*this)) {
            sync_transforms();
            scene = world.scene.get();
        }
    }
    if (scene)
        if (const auto id = world.bodies.id(this))
            if (auto props = scene->mass_properties(id)) return *props;
    return {};
}

Vector3 Rigidbody::world_center_of_mass() const {
    const auto com = mass_properties().center_of_mass;
    const auto p = query_pose();
    const auto offset = rotate(p.rotation, com);
    return {p.position.x + offset.x, p.position.y + offset.y, p.position.z + offset.z};
}

void Rigidbody::set_detect_collisions(bool enabled) {
    if (detect_collisions == enabled) return;
    detect_collisions = enabled;
    // Queries see this immediately, without publishing unrelated pending Transform edits.
    if (world.scene) {
        world.bodies.sync_detection(*world.scene, *this);
        if (!world.subtree_layers.empty()) {
            if (Transform* root = transform()) {
                for (Transform* p = root; p; p = p->parent) world.subtree_layers.erase(p->creation);
                world.subtree_stack.clear();
                for (Transform* ch : root->children)
                    if (ch && ch->physics3d_watched) world.subtree_stack.push_back(ch);
                while (!world.subtree_stack.empty()) {
                    Transform* n = world.subtree_stack.back();
                    world.subtree_stack.pop_back();
                    if (!n || n->destroyed || n->destroying) continue;
                    if (own_rigidbody(n->game_object)) continue;
                    world.subtree_layers.erase(n->creation);
                    for (Transform* ch : n->children)
                        if (ch && ch->physics3d_watched) world.subtree_stack.push_back(ch);
                }
            } else {
                world.subtree_layers.clear();
            }
        }
        if (!enabled) {
            forget_inactive_pairs_for_body(creation);
        } else if (world.bodies.is_pose_dirty(*this)) {
            const uint64_t layers = body_dirty_layers(*this);
            add_pending_body(this, graveyard_flush_epoch(), layers, true, false, Pose{}, 0, {1.f, 1.f, 1.f});
            world.pending_dirty_layers |= layers;
        }
    }
}

void Rigidbody::prepare_teleport() {
    world.bodies.prepare_teleport(*this);
    mark_body_state_dirty(*this);
}

void reset_interpolation() { world.bodies.reset_interpolation(); }
void interpolate(float fraction) { world.bodies.interpolate(fraction); }

static bool flush_dirty_state_bodies() {
    if (world.dirty_state_bodies.empty()) return true;
    if (!world.scene) {
        world.dirty_state_bodies.clear();
        return false;
    }
    const uint64_t cur_flush = graveyard_flush_epoch();
    bool structural = false;
    bool replaced_jointed = false;
    bool convex_rebuilt = false;
    world.changed_body_creations.clear();
    auto items = std::move(world.dirty_state_bodies);
    world.dirty_state_bodies.clear();
    for (const auto& item : items) {
        Rigidbody* rb = resolve_deferred_obj(item.ptr, item.instance_id, item.creation, item.flush_epoch, cur_flush);
        if (!rb || rb->persistent_asset || !rb->game_object ||
            !player::active_in_hierarchy_for_scripts(rb->game_object) || rb->game_object->destroying)
            continue;
        const BodyId prev_id = world.bodies.id(rb);
        const auto res = sync_body_subtree_and_actor(rb, prev_id);
        if (res.structural) {
            structural = true;
            world.changed_body_creations.push_back(rb->creation);
        }
        replaced_jointed |= res.replaced_jointed;
        convex_rebuilt |= res.convex_rebuilt;
    }
    if (convex_rebuilt) prune_unused_hulls();
    finish_body_structural_sync(structural, replaced_jointed, world.changed_body_creations.data(),
                                world.changed_body_creations.size());
    return true;
}

static void sync_for_fixed_step(bool prof) {
    // Each emplace ends the preceding phase inside fixed_sync. Keep counter
    // registration and clock reads entirely off the unprofiled path.
    std::optional<profile::Scope> phase;
    if (prof) {
        static auto* const listeners = profile::counter("physics3d: sync_listeners");
        phase.emplace(listeners);
    }
    refresh_new_monobehaviour_listeners();
    auto sync_structure = [&] {
        if (prof) {
            static auto* const structural = profile::counter("physics3d: sync_structural");
            phase.emplace(structural);
        }
        if (!full_sync_needed() || try_sync_structural_incremental()) return true;
        sync_world(true);
        return false;
    };
    if (!sync_structure()) return;
    if (prof) {
        static auto* const transforms = profile::counter("physics3d: sync_transforms");
        phase.emplace(transforms);
    }
    if (sync_dirty_transforms(kAllSyncLayers) && !sync_structure()) return;
    if (!world.scene) {
        sync_world(true);
        return;
    }
    if (!world.dirty_state_bodies.empty()) {
        if (prof) {
            static auto* const state = profile::counter("physics3d: sync_dirty_state");
            phase.emplace(state);
        }
        if (!flush_dirty_state_bodies()) {
            sync_world(true);
            return;
        }
        if (!sync_structure()) return;
    }
    if (prof) {
        static auto* const step = profile::counter("physics3d: sync_step");
        phase.emplace(step);
    }
    if (!world.bodies.sync_step(*world.scene, g_sync_stats.step_body_visits)) {
        sync_world(true);
        return;
    }
    world.has_pending_dynamic_move = false;
}

static bool has_any_collision_listener_cached() {
    const uint64_t gen = class_generation(ClassID::MonoBehaviour);
    if (gen == world.col_listener_mb_gen) return world.has_any_col_listener;
    constexpr uint8_t kAnyCol = player::kPhysicsCollisionEnter3D | player::kPhysicsCollisionStay3D |
                                player::kPhysicsCollisionExit3D;
    bool found = false;
    for (Object* obj : objects_of_class_raw(ClassID::MonoBehaviour)) {
        auto* mb = fast_object_cast<MonoBehaviour>(obj);
        if (!mb || mb->destroying || mb->persistent_asset || !mb->game_object) continue;
        if (player::physics3d_message_mask(mb->game_object) & kAnyCol) {
            found = true;
            break;
        }
    }
    world.col_listener_mb_gen = gen;
    world.has_any_col_listener = found;
    return found;
}

static bool any_physics3d_coupled_with_rb2d() {
    // Disqualify overlapping 2D/3D simulation whenever any 3D Rigidbody, static/dynamic 3D
    // collider, or CharacterController shares a Transform hierarchy with a Rigidbody2D (or when
    // any Physics2D component sits under a 3D Rigidbody).
    // Every synced 3D component sets physics3d_watched on itself and all ancestors up to the root.
    for (Object* obj : objects_of_class_raw(ClassID::Rigidbody2D)) {
        if (!obj || obj->destroyed || obj->destroying || obj->persistent_asset) continue;
        auto* comp = static_cast<Component*>(obj);
        GameObject* go = comp->game_object;
        if (!go || go->destroyed || go->destroying) continue;
        Transform* t = go->transform();
        if (!t) continue;
        if (t->physics3d_watched) return true;
        for (Transform* p = t->parent; p; p = p->parent) {
            if (p->game_object && own_rigidbody(p->game_object)) return true;
        }
    }
    for (Object* obj : objects_of_class_raw(ClassID::Rigidbody)) {
        auto* rb = fast_object_cast<Rigidbody>(obj);
        if (!rb || rb->destroying || rb->persistent_asset || !rb->game_object) continue;
        if (Transform* t = rb->game_object->transform(); t && t->physics_subtree_count > 0) return true;
    }
    return false;
}

static void finish_fixed_step_tail(bool run_step, bool async_finish = false) {
    const bool prof = profile::enabled();
    static profile::Counter* const c_writeback = profile::counter("physics3d: write_back");
    static profile::Counter* const c_triggers = profile::counter("physics3d: trigger_pairs");
    static profile::Counter* const c_dispatch = profile::counter("physics3d: dispatch");
    if (run_step) {
        std::optional<profile::Scope> sc;
        if (prof) sc.emplace(c_writeback);
        world.bodies.write_back(*world.scene);
        if (!async_finish) {
            // The actors already have these poses. Later callback edits must remain visible.
            clear_physics3d_dirty_transforms();
            world.transform_epoch = Transform::physics3d_change_generation.load(std::memory_order_relaxed);
        }
    } else if (world.bodies.needs_write_back_without_step()) {
        std::optional<profile::Scope> sc;
        if (prof) sc.emplace(c_writeback);
        world.bodies.write_back(*world.scene, false);
    }

    // Trigger overlap sampling only needs two or more actors with at least one moving participant
    // (static/static pairs never generate trigger messages).
    const bool can_have_triggers = world.has_triggers && world.scene->actor_count() >= 2 &&
                                   world.scene->has_moving_actors();
    // Keep the snapshot independent of both the scene and the live overlap list. Callbacks
    // can resynchronize or destroy actors between collision and trigger dispatch.
    std::vector<TriggerPair> triggers;
    triggers.swap(world.trigger_scratch);
    triggers.clear();
    if (can_have_triggers) {
        std::optional<profile::Scope> sc;
        if (prof) sc.emplace(c_triggers);
        ++g_sync_stats.trigger_evals;
        triggers = world.scene->sample_trigger_pairs();
    }
    if (run_step || !triggers.empty() || !world.overlaps.empty()) {
        std::optional<profile::Scope> sc;
        if (prof) sc.emplace(c_dispatch);
        if (run_step) dispatch_collisions();
        if (!triggers.empty() || !world.overlaps.empty()) dispatch_triggers(triggers);
    }
    triggers.swap(world.trigger_scratch);
    ++world.fixed_step_count;
    world.bodies.note_fixed_step();
}

bool fixed_update_begin(float seconds, bool allow_overlap_2d) {
    // Reject reentry before mutating any state so an outstanding async step remains fetchable.
    if (world.async_fixed_in_flight || (world.scene && world.scene->step_in_flight())) {
        RWARN("physics3d", "fixed_update_begin called while an async step is already in flight");
        return false;
    }
    // Games using colliders only as data need no SDK until the first query or explicit sync.
    if (!world.scene && controllers.view().empty() && world.bodies.empty()) return false;
    const bool prof = profile::enabled();
    static profile::Counter* const c_sync = profile::counter("physics3d: fixed_sync");
    static profile::Counter* const c_step = profile::counter("physics3d: step");
    {
        std::optional<profile::Scope> sc;
        if (prof) sc.emplace(c_sync);
        sync_for_fixed_step(prof);
    }
    // An empty scene skips the simulation and fetch. PhysX returns released constraint IDs
    // to the pool at fetch, so even an otherwise idle step would reorder the next joint group.
    if (!world.scene || world.scene->empty()) return false;

    const bool run_step = world.scene->needs_simulation_step() || !world.touching.empty();
    if (run_step && allow_overlap_2d && world.scene->worker_count() > 0 &&
        !world.has_triggers && world.overlaps.empty() && world.touching.empty() &&
        !has_any_collision_listener_cached() && !any_physics3d_coupled_with_rb2d()) {
        std::optional<profile::Scope> sc;
        if (prof) sc.emplace(c_step);
        ++g_sync_stats.sim_steps;
        if (world.scene->step_begin(seconds)) {
            // Pre-step transforms were already synced above. Clear the dirty list now so any
            // Transform edits made while PhysX steps in the background (e.g. overlapping Physics2D
            // or callbacks) remain preserved when fixed_update_finish() runs.
            clear_physics3d_dirty_transforms();
            world.transform_epoch = Transform::physics3d_change_generation.load(std::memory_order_relaxed);
            ++g_sync_stats.overlapped_2d_steps;
            world.async_fixed_in_flight = true;
            return true;
        }
        // step_begin rejected invalid dt without advancing the scene.
        world.bodies.invalidate_step_slots();
        RWARN("physics3d", "PhysX async step_begin failed");
        return false;
    }
    if (run_step) {
        std::optional<profile::Scope> sc;
        if (prof) sc.emplace(c_step);
        ++g_sync_stats.sim_steps;
        if (!world.scene->step(seconds)) {
            // sync_step dequeued managed inputs, but write_back won't consume their move targets.
            world.bodies.invalidate_step_slots();
            RWARN("physics3d", "PhysX step failed");
            return false;
        }
    }
    finish_fixed_step_tail(run_step);
    return false;
}

void fixed_update_finish() {
    if (!world.async_fixed_in_flight) return;
    world.async_fixed_in_flight = false;
    if (!world.scene) return;
    const bool prof = profile::enabled();
    static profile::Counter* const c_step = profile::counter("physics3d: step");
    bool ok = false;
    {
        std::optional<profile::Scope> sc;
        if (prof) sc.emplace(c_step);
        ok = world.scene->step_finish();
    }
    if (!ok) {
        world.bodies.invalidate_step_slots();
        RWARN("physics3d", "PhysX async step_finish failed");
        return;
    }
    finish_fixed_step_tail(true, true);
}

void fixed_update(float seconds) {
    if (fixed_update_begin(seconds, false)) fixed_update_finish();
}

int32_t move(CharacterController* c, Vector3 displacement) {
    if (!c) return 0;
    uint64_t sync_mask = kAllSyncLayers;
    if (settings().auto_sync_transforms && c->game_object && unsigned(c->game_object->layer) < 32) {
        const unsigned cl = c->game_object->layer;
        const uint32_t cbit = 1u << cl;
        const uint32_t cmask = settings().layers[cl];
        uint32_t collide_mask = 0;
        for (unsigned l = 0; l < 32; ++l)
            if ((cmask & (1u << l)) && (settings().layers[l] & cbit)) collide_mask |= (1u << l);
        sync_mask = uint64_t(collide_mask);
    }
    sync_incremental_or_full(sync_mask);
    if (world.scene) {
        if (auto* ct = active_transform(c)) sync_controller(c, ct, false);
    }
    c->collision_flags = 0;
    auto it = world.controllers.find(c->creation);
    if (it == world.controllers.end()) return 0;
    auto& entry = it->second;
    const auto& time = player::state;
    const float dt = time.in_fixed_update ? time.fixed_step_delta_time : time.delta_time;

    // Exclude non-CharacterController solid colliders on the controller's own GameObject and
    // active descendants (matching Unity's CharacterController.Move hierarchy filtering).
    // Descendant CharacterControllers and ancestor colliders (e.g. moving parent platforms)
    // remain solid. Reuses scratch vectors so steady-state moves allocate nothing.
    world.controller_self_colliders.clear();
    if (Transform* root = c->game_object ? c->game_object->transform() : nullptr) {
        world.subtree_stack.clear();
        world.subtree_stack.push_back(root);
        while (!world.subtree_stack.empty()) {
            Transform* node = world.subtree_stack.back();
            world.subtree_stack.pop_back();
            if (!node || node->destroyed || node->destroying) continue;
            GameObject* go = node->game_object;
            if (!go || !go->active_self() || go->destroyed || go->destroying) continue;
            if (go->has_activity_observer(GameObject::kObserverPhysics3D)) {
                for (Component* comp : go->components) {
                    if (!comp || comp == c || comp->destroyed || comp->destroying) continue;
                    if (!is_physics3d_collider(comp->class_id) ||
                        comp->class_id == ClassID::CharacterController)
                        continue;
                    if (!static_cast<Behaviour*>(comp)->enabled) continue;
                    if (auto* trig = trigger_flag(comp); trig && *trig) continue;
                    if (comp->creation != 0) world.controller_self_colliders.push_back(comp->creation);
                }
            }
            for (Transform* ch : node->children)
                if (ch) world.subtree_stack.push_back(ch);
        }
    }

    // Move takes a displacement, even at timeScale zero. PhysX still needs a positive elapsed time.
    auto result = world.scene->move_controller(entry.id, displacement, dt > 0 ? dt : 1.f / 60,
                                                std::max(c->shape.min_move_distance, 0.f),
                                                world.controller_self_colliders.data(),
                                                world.controller_self_colliders.size());
    if (!result) return 0;

    auto* t = c->game_object->transform();
    const auto old = entry.capsule.position;
    const auto pos = t->position();
    const auto p = result->position;
    const Vector3 delta{p.x - old.x, p.y - old.y, p.z - old.z};
    // Unity returns the displacement itself when scaled time is paused.
    c->velocity = dt > 0 ? Vector3{delta.x / dt, delta.y / dt, delta.z / dt} : delta;
    if (!same(old, p)) {
        // Move updates the Transform immediately, but even SyncTransforms
        // leaves queries at the previous pose until the next simulation step.
        world.scene->move_kinematic(entry.query_body, {p});
        t->set_position({pos.x + delta.x, pos.y + delta.y, pos.z + delta.z});
        // Use the actual post-write transform for change detection (parent-space rounding).
        entry.capsule.position = t->transform_point(c->shape.center);
    }
    c->collision_flags = result->flags;
    return c->collision_flags;
}

void shutdown() {
    clear_physics3d_dirty_transforms();
    world = {};
    project.reset();
}

}  // namespace radical::physics3d
