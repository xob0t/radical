#include "physics3d/world.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <unordered_map>

#include "bindings/box_collider.h"
#include "core/class_cache.h"
#include "core/log.h"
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

template<class T>
struct StaticCollider {
    BodyId id = no_body;
    uint64_t version = ~uint64_t(0);
    T shape{};
    unsigned layer = 0;
    uint32_t mask = 0;
    bool trigger = false;
    bool seen = false;
    Surface surface{};
    int32_t mesh_id = 0;
    render::Mesh* mesh_ptr = nullptr;
    uint64_t mesh_flush_epoch = 0;
};

struct ControllerEntry {
    ControllerId id = no_controller;
    BodyId query_body = no_body;
    CapsuleController capsule;
    bool seen = false;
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

struct WalkItem {
    Transform* node;
    Rigidbody* ancestor_rb;
    bool dirty_below_rb;
};

// Key components by creation serial. A retired component can be freed between
// two syncs, and both its address and its Unity instance ID can be reused.
struct World {
    std::unique_ptr<Scene> scene;
    Rigidbodies bodies;
    CharacterJoints joints;
    RemovalBatch removals;
    std::unordered_map<uint32_t, StaticCollider<uint64_t>> meshes;  // geometry revision
    std::unordered_map<uint32_t, StaticCollider<ConvexShape>> convexes;
    std::unordered_multimap<uint64_t, HullEntry> hulls;  // shared across instances of one mesh revision
    std::unordered_map<uint32_t, StaticCollider<BoxShape>> boxes;
    std::unordered_map<uint32_t, StaticCollider<SphereShape>> spheres;
    std::unordered_map<uint32_t, StaticCollider<CapsuleShape>> capsules;
    std::unordered_map<uint32_t, ControllerEntry> controllers;
    std::unordered_map<uint32_t, int32_t> colliders;
    std::vector<TriggerPair> overlaps;
    std::map<ColliderPair, Touch> touching;
    ActiveList<MeshCollider> active_meshes;
    ActiveList<BoxCollider> active_boxes;
    ActiveList<SphereCollider> active_spheres;
    ActiveList<CapsuleCollider> active_capsules;
    // Reusable scratch buffers for incremental dirty-transform sync (zero steady-state allocations).
    std::vector<Transform*> dirty_buf, dirty_roots, subtree_stack;
    std::vector<WalkItem> walk_stack;
    std::vector<MeshCollider*> dirty_meshes;
    std::vector<BoxCollider*> dirty_boxes;
    std::vector<SphereCollider*> dirty_spheres;
    std::vector<CapsuleCollider*> dirty_capsules;
    std::vector<Rigidbody*> dirty_bodies, dirty_body_shapes;
    std::vector<CharacterController*> dirty_controllers;
    bool has_triggers = false;
    uint64_t instance_epoch = 0;
    uint64_t layer_epoch = 0;
    uint64_t transform_epoch = 0;
    uint64_t reparent_epoch = 0;
    uint64_t structure_epoch = 0;
    uint64_t mesh_rev_epoch = 0;
    uint64_t controller_activity_epoch = 0;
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
std::atomic<uint64_t> g_structure_epoch{1};
std::atomic<uint64_t> g_controller_activity_epoch{1};
SyncStats g_sync_stats{};

bool is_physics3d_component(ClassID id) {
    switch (id) {
        case ClassID::Rigidbody:
        case ClassID::CharacterJoint:
        case ClassID::MeshCollider:
        case ClassID::BoxCollider:
        case ClassID::SphereCollider:
        case ClassID::CapsuleCollider:
        case ClassID::CharacterController:
            return true;
        default: return false;
    }
}

void on_game_object_activity(GameObject* go) {
    if (!go || !go->has_activity_observer(GameObject::kObserverPhysics3D)) return;
    g_activity_epoch.fetch_add(1, std::memory_order_relaxed);
    g_structure_epoch.fetch_add(1, std::memory_order_relaxed);
    if (!go->active_in_hierarchy() && go->has_activity_observer(GameObject::kObserverRigidbody)) {
        for (auto* c : go->components)
            if (auto* rb = fast_object_cast<Rigidbody>(c)) rb->forces = {};
    }
    for (auto* c : go->components) {
        if (c && c->class_id == ClassID::CharacterController) {
            g_controller_activity_epoch.fetch_add(1, std::memory_order_relaxed);
            break;
        }
    }
}

void on_component_attach(Component* c) {
    if (!c || !is_physics3d_component(c->class_id)) return;
    g_activity_epoch.fetch_add(1, std::memory_order_relaxed);
    g_structure_epoch.fetch_add(1, std::memory_order_relaxed);
    if (c->class_id == ClassID::CharacterController)
        g_controller_activity_epoch.fetch_add(1, std::memory_order_relaxed);
}

const bool hooks_registered = [] {
    add_game_object_activity_hook(on_game_object_activity);
    add_component_attach_hook(on_component_attach);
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

void sync_convex(MeshCollider* c, Transform* t, const render::Mesh& mesh, Rigidbody* rb, uint64_t version,
                 bool mark_seen = true) {
    if (rb && rb->persistent_asset) return;
    auto& entry = world.convexes[c->creation];
    if (mark_seen) entry.seen = true;
    const unsigned layer = c->game_object->layer;
    const auto mask = settings().layers[layer];
    const bool changed = version != entry.version || entry.shape.revision != mesh.revision();
    const auto surface = c->material.value_or(settings().default_material);
    world.has_triggers |= c->is_trigger;
    if (!rb && entry.id && !changed && layer == entry.layer && mask == entry.mask &&
        entry.trigger == c->is_trigger && entry.surface == surface) return;
    if (entry.id) world.scene->remove(entry.id);
    if (changed) entry.shape = {mesh.revision(), convex_geometry(mesh, *t)};
    entry.version = version;
    entry.layer = layer;
    entry.mask = mask;
    entry.trigger = c->is_trigger;
    entry.surface = surface;
    entry.id = no_body;
    const auto& shape = entry.shape.geometry;
    if (!shape.valid()) return;
    if (rb) {
        world.bodies.attach(rb, t, {shape, {}, layer, mask, c->creation, c->is_trigger, surface});
    } else {
        entry.id = world.scene->add({shape, {t->position(), t->rotation()}, Motion::Static,
                                     1, layer, mask, c->creation, c->is_trigger, surface});
    }
}

// Bake the full linear transform once, including shear from a rotated child of a
// scaled parent. Keep translation on the actor to preserve local precision.
void sync_mesh(MeshCollider* c, bool mark_seen = true, uint64_t cur_flush = 0) {
    auto* t = active_transform(c);
    if (!t) return;
    if (!t->physics3d_watched) t->watch_physics3d();
    uint64_t version = 0;
    auto* rb = attached_body_and_version(t, version);
    if (c->convex) {
        auto& centry = world.convexes[c->creation];
        const uint64_t flush = cur_flush ? cur_flush : graveyard_flush_epoch();
        auto* mesh = resolve_mesh_fast(c->mesh_id, centry.mesh_id, centry.mesh_ptr, centry.mesh_flush_epoch, flush);
        if (!mesh) return;
        mesh->watch_physics3d();
        return sync_convex(c, t, *mesh, rb, version, mark_seen);
    }
    if (c->is_trigger || rb) return;
    auto& entry = world.meshes[c->creation];
    const uint64_t flush = cur_flush ? cur_flush : graveyard_flush_epoch();
    auto* mesh = resolve_mesh_fast(c->mesh_id, entry.mesh_id, entry.mesh_ptr, entry.mesh_flush_epoch, flush);
    if (!mesh) return;
    mesh->watch_physics3d();
    if (mark_seen) entry.seen = true;
    const unsigned layer = c->game_object->layer;
    const auto mask = settings().layers[layer];
    const auto surface = c->material.value_or(settings().default_material);
    if (entry.version == version && entry.shape == mesh->revision() && entry.layer == layer && entry.mask == mask &&
        entry.surface == surface)
        return;
    if (entry.id) world.scene->remove(entry.id);
    const int32_t cached_mesh_id = entry.mesh_id;
    render::Mesh* cached_mesh_ptr = entry.mesh_ptr;
    const uint64_t cached_flush = entry.mesh_flush_epoch;
    entry = {no_body, version, mesh->revision(), layer, mask, false, mark_seen, surface,
             cached_mesh_id, cached_mesh_ptr, cached_flush};

    const auto* positions = mesh->channel(0);
    if (!positions || !mesh->has_cpu_data() || positions->count() < 3) return;
    const auto matrix = render::transform_local_to_world(t);
    const float det = unity_math::dot(matrix.vector({1, 0, 0}),
        unity_math::cross(matrix.vector({0, 1, 0}), matrix.vector({0, 0, 1})));
    if (!std::isfinite(det) || det == 0) return;
    TriangleMesh data;
    data.vertices.reserve(positions->count());
    for (uint32_t i = 0; i < positions->count(); ++i) {
        float p[4];
        positions->read_floats(i, p);
        data.vertices.push_back(matrix.vector({p[0], p[1], p[2]}));
    }
    std::vector<uint32_t> indices;
    for (int s = 0; s < mesh->submesh_count(); ++s) {
        if (mesh->topology(s) != 0) continue;  // MeshTopology.Triangles
        if (!mesh->read_indices(s, true, indices) || indices.size() % 3) return;
        data.indices.insert(data.indices.end(), indices.begin(), indices.end());
    }
    if (data.indices.empty()) return;
    if (det < 0) {
        for (size_t i = 0; i < data.indices.size(); i += 3) std::swap(data.indices[i + 1], data.indices[i + 2]);
    }
    entry.id = world.scene->add_static_mesh(data, {t->position()}, layer, mask, c->creation, surface);
}

template<class C, class T>
void sync_collider(C* c, const T& shape, std::unordered_map<uint32_t, StaticCollider<T>>& statics,
                   bool mark_seen = true) {
    auto* t = active_transform(c);
    if (!t) return;
    if (!t->physics3d_watched) t->watch_physics3d();
    Attachment part;
    part.layer = c->game_object->layer;
    part.collision_mask = settings().layers[part.layer];
    part.collider = c->creation;
    part.trigger = c->is_trigger;
    part.surface = c->material.value_or(settings().default_material);
    world.has_triggers |= part.trigger;
    part.local.position = shape.center;
    uint64_t version = 0;
    if (auto* rb = attached_body_and_version(t, version)) {
        if (!rb->persistent_asset) {
            Vector3 ls;
            const bool same_root = (t == rb->transform());
            if (!(same_root && world.bodies.cached_lossy_scale(*rb, version, ls))) ls = t->lossy_scale();
            if (geometry(shape, ls, part)) world.bodies.attach(rb, t, part, same_root ? &ls : nullptr);
        }
        return;
    }

    auto& entry = statics[c->creation];
    if (mark_seen) entry.seen = true;
    // Transform versions use one monotonic counter, including reparenting. Avoid rebuilding unchanged statics.
    if (version == entry.version && same(shape, entry.shape) && part.layer == entry.layer &&
        part.collision_mask == entry.mask && part.trigger == entry.trigger && part.surface == entry.surface)
        return;

    if (entry.id) world.scene->remove(entry.id);
    entry = {no_body, version, shape, part.layer, part.collision_mask, part.trigger, mark_seen, part.surface};
    if (!geometry(shape, t->lossy_scale(), part)) return;
    Body body;
    body.shape = part.shape;
    body.pose = {t->transform_point(shape.center), t->rotation() * part.local.rotation};
    body.layer = part.layer;
    body.collision_mask = part.collision_mask;
    body.collider = part.collider;
    body.trigger = part.trigger;
    body.surface = part.surface;
    entry.id = world.scene->add(body);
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

    const auto& old = entry.capsule;
    if (entry.id != no_controller && same(old.position, next.position) && old.radius == next.radius &&
        old.height == next.height && old.skin_width == next.skin_width && old.step_offset == next.step_offset &&
        old.slope_limit_degrees == next.slope_limit_degrees && old.layer == next.layer &&
        old.collision_mask == next.collision_mask)
        return;
    remove_controller(entry);
    entry = {world.scene->add_controller(next), no_body, next, mark_seen};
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
    auto it = world.colliders.find(serial);
    if (it == world.colliders.end()) return {};
    auto* obj = find_object(it->second);
    if (!obj || obj->creation != serial) return {};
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
void send_trigger(uint32_t self, uint32_t other, const char* message) {
    auto send = [message](GameObject* go, Behaviour* collider) {
        if (!player::has_physics_message(go, message)) return;
        if (auto* arg = managed::wrapper_of(collider)) player::send_physics_message(go, message, arg);
    };
    auto a = participant(self);
    auto b = participant(other);
    if (!a.collider || !b.collider) return;
    if (a.trigger || !a.body) {
        const bool compound = a.body && a.body->game_object != a.collider->game_object;
        send(a.collider->game_object, b.collider);
        if (!compound) return;
        a = participant(self);
        b = participant(other);
        if (!a.body || !b.collider || a.body->game_object == a.collider->game_object) return;
    }
    send(a.body->game_object, b.collider);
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
    auto& pairs = world.overlaps;
    pairs.erase(std::remove_if(pairs.begin(), pairs.end(), [](TriggerPair pair) {
        return !participant(pair.first).collider || !participant(pair.second).collider;
    }), pairs.end());
    for (auto it = world.touching.begin(); it != world.touching.end();) {
        auto a = participant(it->first.first), b = participant(it->first.second);
        if (!solid_pair(a, b) || a.body_id() != it->second.body_a || b.body_id() != it->second.body_b)
            it = world.touching.erase(it);
        else ++it;
    }
}

void dispatch_collisions() {
    struct Event {
        ContactReport report;
        const char* message;
        uint32_t body_a, body_b;
    };
    std::vector<Event> events;
    // A changed shape, mass or static pose replaces a PhysX actor. Keep the
    // logical contact across replacements if the same colliders still touch.
    for (auto& r : world.scene->take_contacts()) {
        const ColliderPair key = std::minmax(r.first, r.second);
        auto a = participant(r.first), b = participant(r.second);
        if (!solid_pair(a, b)) continue;
        const char* message;
        if (r.lost) {
            if (!world.touching.erase(key)) continue;
            message = "OnCollisionExit";
        } else {
            Touch touch{r.actor_a, r.actor_b, a.body_id(), b.body_id()};
            if (r.first != key.first) std::swap(touch.body_a, touch.body_b);
            bool entered = world.touching.insert_or_assign(key, touch).second;
            message = entered ? "OnCollisionEnter" : "OnCollisionStay";
        }
        events.push_back({std::move(r), message, a.body_id(), b.body_id()});
    }
    // A removed actor cannot report a usable lost pair. A sleeping pair also
    // has no report, but both its actors are still present and must stay paired.
    for (auto it = world.touching.begin(); it != world.touching.end();) {
        const auto& t = it->second;
        if (world.scene->has_body(t.actor_a) && world.scene->has_body(t.actor_b)) {
            ++it;
            continue;
        }
        const auto [a, b] = it->first;
        events.push_back({{a, b, 0, 0, true, {}, {}, {}}, "OnCollisionExit", t.body_a, t.body_b});
        it = world.touching.erase(it);
    }
    for (const auto& e : events) {
        for (bool flip : {false, true}) {
            // A previous recipient can destroy or reparent either collider, or resynchronize the scene.
            auto a = participant(e.report.first), b = participant(e.report.second);
            if (!solid_pair(a, b) || a.body_id() != e.body_a || b.body_id() != e.body_b) break;
            if (flip) std::swap(a, b);
            auto* go = a.body ? a.body->game_object : a.collider->game_object;
            if (!player::has_physics_message(go, e.message)) continue;
            auto* arg = collision_argument(e.report, flip, a.collider, b.collider, b.body);
            player::send_physics_message(go, e.message, arg);
        }
    }
}

void dispatch_triggers(const std::vector<TriggerPair>& current) {
    std::vector<TriggerPair> previous;
    previous.swap(world.overlaps);
    world.overlaps = current;
    // No iterators into the world or PhysX objects survive a callback. A handler
    // can destroy either collider, move a controller or call SyncTransforms.
    auto send = [](TriggerPair pair, const char* message) {
        send_trigger(pair.first, pair.second, message);
        send_trigger(pair.second, pair.first, message);
    };
    for (auto pair : previous)
        if (!std::binary_search(current.begin(), current.end(), pair)) send(pair, "OnTriggerExit");
    for (auto pair : current)
        if (!std::binary_search(previous.begin(), previous.end(), pair)) send(pair, "OnTriggerEnter");
    // Unity also sends Stay on the entering step (physics3d-trigger probe).
    for (auto pair : current) send(pair, "OnTriggerStay");
    forget_inactive_pairs();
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

void note_disabled(const Component* c) {
    if (!c || !is_physics3d_component(c->class_id)) return;
    g_structure_epoch.fetch_add(1, std::memory_order_relaxed);
    if (c->class_id == ClassID::CharacterController)
        g_controller_activity_epoch.fetch_add(1, std::memory_order_relaxed);
    if (c->class_id == ClassID::Rigidbody)
        const_cast<Rigidbody*>(static_cast<const Rigidbody*>(c))->forces = {};
    if (world.scene) world.removals.disabled(c->creation);
}

void note_state_changed(const Component* c) {
    if (!c || !is_physics3d_component(c->class_id)) return;
    g_structure_epoch.fetch_add(1, std::memory_order_relaxed);
    if (c->class_id == ClassID::CharacterController)
        g_controller_activity_epoch.fetch_add(1, std::memory_order_relaxed);
}

void mark_dirty() {
    g_structure_epoch.fetch_add(1, std::memory_order_relaxed);
}

uint64_t activity_epoch() {
    return g_activity_epoch.load(std::memory_order_relaxed);
}

SyncStats sync_stats_for_test() { return g_sync_stats; }
void reset_sync_stats_for_test() { g_sync_stats = {}; }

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
    for (auto it = world.hulls.begin(); it != world.hulls.end();) {
        if (it->second.hull.use_count() == 1) it = world.hulls.erase(it);
        else ++it;
    }
}

static void sync_world(bool simulate) {
    ++g_sync_stats.full_syncs;
    clear_physics3d_dirty_transforms();
    world.transform_epoch = Transform::physics3d_change_generation.load(std::memory_order_relaxed);
    world.reparent_epoch = transform_reparent_generation();
    world.structure_epoch = g_structure_epoch.load(std::memory_order_relaxed);
    world.mesh_rev_epoch = render::Mesh::physics3d_revision();
    world.controller_activity_epoch = g_controller_activity_epoch.load(std::memory_order_relaxed);
    const uint64_t aep = g_activity_epoch.load(std::memory_order_relaxed);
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
        world.scene = Scene::create(settings().gravity, settings().contact_offset, settings().bounce_threshold);
        if (!world.scene) {
            RERROR("physics3d", "Could not create PhysX scene");
            return;
        }
    }
    // Every PhysX shape carries its own creation serial, even when multiple shapes share an actor.
    if (meshes_changed || boxes_changed || spheres_changed || capsules_changed || controllers_changed ||
        world.instance_epoch != instance_id_change_epoch() ||
        world.colliders.size() != live_meshes.size() + live_boxes.size() + live_spheres.size() +
                                  live_capsules.size() + live.size()) {
        world.colliders.clear();
        for (auto* c : live_meshes) world.colliders.emplace(c->creation, c->instance_id);
        for (auto* c : live_boxes) world.colliders.emplace(c->creation, c->instance_id);
        for (auto* c : live_spheres) world.colliders.emplace(c->creation, c->instance_id);
        for (auto* c : live_capsules) world.colliders.emplace(c->creation, c->instance_id);
        for (auto* c : live) world.colliders.emplace(c->creation, c->instance_id);
    }
    world.has_triggers = false;
    const auto& act_meshes = world.active_meshes.get(live_meshes, meshes.generation(), aep);
    const auto& act_boxes = world.active_boxes.get(live_boxes, boxes.generation(), aep);
    const auto& act_spheres = world.active_spheres.get(live_spheres, spheres.generation(), aep);
    const auto& act_capsules = world.active_capsules.get(live_capsules, capsules.generation(), aep);
    const uint64_t cur_flush = graveyard_flush_epoch();
    for (auto* mesh : act_meshes) sync_mesh(mesh, true, cur_flush);
    for (auto* box : act_boxes)
        sync_collider(box, BoxShape{box->center, box->size}, world.boxes);
    for (auto* sphere : act_spheres)
        sync_collider(sphere, sphere->shape, world.spheres);
    for (auto* capsule : act_capsules)
        sync_collider(capsule, capsule->shape, world.capsules);
    world.removals.collect(world.meshes);
    world.removals.collect(world.convexes);
    world.removals.collect(world.boxes);
    world.removals.collect(world.spheres);
    world.removals.collect(world.capsules);
    world.bodies.sync(*world.scene, simulate, world.removals);
    prune_unused_hulls();
    world.joints.sync(*world.scene, world.bodies, world.removals);
    world.instance_epoch = instance_id_change_epoch();
    world.layer_epoch = layer_generation();
    for (auto* c : live) {
        if (auto* t = active_transform(c)) sync_controller(c, t);
        else c->collision_flags = 0;
    }
    world.removals.collect(world.controllers);
    world.removals.flush(*world.scene);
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
           world.layer_epoch != layer_generation() ||
           world.controller_activity_epoch != g_controller_activity_epoch.load(std::memory_order_relaxed);
}

static bool full_sync_needed() {
    return query_structural_sync_needed() ||
           world.bodies.generation_changed() ||
           world.joints.generation_changed() ||
           world.reparent_epoch != transform_reparent_generation() ||
           world.structure_epoch != g_structure_epoch.load(std::memory_order_relaxed) ||
           world.mesh_rev_epoch != render::Mesh::physics3d_revision() ||
           !world.removals.empty();
}

static Rigidbody* own_rigidbody(GameObject* go) {
    if (!go || !go->has_activity_observer(GameObject::kObserverRigidbody)) return nullptr;
    for (auto* c : go->components)
        if (auto* rb = fast_object_cast<Rigidbody>(c); rb && !rb->destroying) return rb;
    return nullptr;
}

static void sync_body_subtree_shapes(Rigidbody* rb) {
    Transform* root = rb->transform();
    if (!root) return;
    world.dirty_meshes.clear();
    world.dirty_boxes.clear();
    world.dirty_spheres.clear();
    world.dirty_capsules.clear();
    world.subtree_stack.clear();
    world.subtree_stack.push_back(root);
    while (!world.subtree_stack.empty()) {
        Transform* node = world.subtree_stack.back();
        world.subtree_stack.pop_back();
        if (!node || node->destroyed || node->destroying) continue;
        GameObject* go = node->game_object;
        if (!go || !player::active_in_hierarchy_for_scripts(go) || go->destroying) continue;
        if (node != root && own_rigidbody(go)) continue;
        if (go->has_activity_observer(GameObject::kObserverPhysics3D)) {
            for (Component* comp : go->components) {
                if (!comp || comp->destroyed || comp->destroying) continue;
                switch (comp->class_id) {
                    case ClassID::MeshCollider: {
                        auto* mc = static_cast<MeshCollider*>(comp);
                        if (mc->enabled && !mc->persistent_asset && mc->convex) world.dirty_meshes.push_back(mc);
                        break;
                    }
                    case ClassID::BoxCollider: {
                        auto* bc = static_cast<BoxCollider*>(comp);
                        if (bc->enabled && !bc->persistent_asset) world.dirty_boxes.push_back(bc);
                        break;
                    }
                    case ClassID::SphereCollider: {
                        auto* sc = static_cast<SphereCollider*>(comp);
                        if (sc->enabled && !sc->persistent_asset) world.dirty_spheres.push_back(sc);
                        break;
                    }
                    case ClassID::CapsuleCollider: {
                        auto* cc = static_cast<CapsuleCollider*>(comp);
                        if (cc->enabled && !cc->persistent_asset) world.dirty_capsules.push_back(cc);
                        break;
                    }
                    default: break;
                }
            }
        }
        for (Transform* ch : node->children)
            if (ch && ch->physics3d_watched) world.subtree_stack.push_back(ch);
    }
    auto by_creation = [](const auto* a, const auto* b) { return a->creation < b->creation; };
    if (world.dirty_meshes.size() > 1) std::sort(world.dirty_meshes.begin(), world.dirty_meshes.end(), by_creation);
    if (world.dirty_boxes.size() > 1) std::sort(world.dirty_boxes.begin(), world.dirty_boxes.end(), by_creation);
    if (world.dirty_spheres.size() > 1) std::sort(world.dirty_spheres.begin(), world.dirty_spheres.end(), by_creation);
    if (world.dirty_capsules.size() > 1) std::sort(world.dirty_capsules.begin(), world.dirty_capsules.end(), by_creation);
    for (auto* mc : world.dirty_meshes) sync_mesh(mc, false);
    for (auto* bc : world.dirty_boxes) sync_collider(bc, BoxShape{bc->center, bc->size}, world.boxes, false);
    for (auto* sc : world.dirty_spheres) sync_collider(sc, sc->shape, world.spheres, false);
    for (auto* cc : world.dirty_capsules) sync_collider(cc, cc->shape, world.capsules, false);
}

static void sync_dirty_transforms() {
    const uint64_t gen = Transform::physics3d_change_generation.load(std::memory_order_relaxed);
    if (take_physics3d_dirty_transforms(world.dirty_buf)) {
        clear_physics3d_dirty_flags(world.dirty_buf);
        sync_world(false);
        return;
    }
    if (world.dirty_buf.empty()) {
        world.transform_epoch = gen;
        return;
    }
    ++g_sync_stats.dirty_syncs;

    // Keep only dirty Transforms with no dirty ancestor (dirty flags are still set on dirty_buf).
    world.dirty_roots.clear();
    for (Transform* t : world.dirty_buf) {
        if (!t || t->destroyed || t->destroying || !t->physics3d_watched) continue;
        bool covered = false;
        for (Transform* p = t->parent; p; p = p->parent) {
            if (p->physics3d_dirty() && !p->destroyed && !p->destroying) {
                covered = true;
                break;
            }
        }
        if (!covered) world.dirty_roots.push_back(t);
    }

    world.dirty_meshes.clear();
    world.dirty_boxes.clear();
    world.dirty_spheres.clear();
    world.dirty_capsules.clear();
    world.dirty_bodies.clear();
    world.dirty_body_shapes.clear();
    world.dirty_controllers.clear();
    world.walk_stack.clear();
    for (Transform* root : world.dirty_roots) {
        Rigidbody* anc = root->parent ? attached_rigidbody(root->parent) : nullptr;
        world.walk_stack.push_back({root, anc, anc != nullptr});
    }

    while (!world.walk_stack.empty()) {
        const WalkItem item = world.walk_stack.back();
        world.walk_stack.pop_back();
        Transform* node = item.node;
        if (!node || node->destroyed || node->destroying || !node->physics3d_watched) continue;
        ++g_sync_stats.dirty_visits;
        GameObject* go = node->game_object;
        if (!go || go->destroying || !player::active_in_hierarchy_for_scripts(go)) continue;
        Rigidbody* cur_rb = item.ancestor_rb;
        bool cur_dirty_below = item.dirty_below_rb;
        if (go->has_activity_observer(GameObject::kObserverPhysics3D)) {
            if (go->has_activity_observer(GameObject::kObserverRigidbody)) {
                for (Component* comp : go->components) {
                    if (auto* rb = fast_object_cast<Rigidbody>(comp); rb && !rb->destroying) {
                        cur_rb = rb;
                        cur_dirty_below = false;
                        if (!rb->persistent_asset) world.dirty_bodies.push_back(rb);
                        break;
                    }
                }
            }
            if (cur_rb == item.ancestor_rb && cur_rb && node->physics3d_dirty()) {
                cur_dirty_below = true;
            }
            for (Component* comp : go->components) {
                if (!comp || comp->destroyed || comp->destroying) continue;
                switch (comp->class_id) {
                    case ClassID::MeshCollider: {
                        auto* mc = static_cast<MeshCollider*>(comp);
                        if (!mc->enabled || mc->persistent_asset) break;
                        if (cur_rb) {
                            if (cur_dirty_below && mc->convex && !cur_rb->persistent_asset)
                                world.dirty_body_shapes.push_back(cur_rb);
                        } else {
                            world.dirty_meshes.push_back(mc);
                        }
                        break;
                    }
                    case ClassID::BoxCollider: {
                        auto* bc = static_cast<BoxCollider*>(comp);
                        if (!bc->enabled || bc->persistent_asset) break;
                        if (cur_rb) {
                            if (cur_dirty_below && !cur_rb->persistent_asset)
                                world.dirty_body_shapes.push_back(cur_rb);
                        } else {
                            world.dirty_boxes.push_back(bc);
                        }
                        break;
                    }
                    case ClassID::SphereCollider: {
                        auto* sc = static_cast<SphereCollider*>(comp);
                        if (!sc->enabled || sc->persistent_asset) break;
                        if (cur_rb) {
                            if (cur_dirty_below && !cur_rb->persistent_asset)
                                world.dirty_body_shapes.push_back(cur_rb);
                        } else {
                            world.dirty_spheres.push_back(sc);
                        }
                        break;
                    }
                    case ClassID::CapsuleCollider: {
                        auto* cc = static_cast<CapsuleCollider*>(comp);
                        if (!cc->enabled || cc->persistent_asset) break;
                        if (cur_rb) {
                            if (cur_dirty_below && !cur_rb->persistent_asset)
                                world.dirty_body_shapes.push_back(cur_rb);
                        } else {
                            world.dirty_capsules.push_back(cc);
                        }
                        break;
                    }
                    case ClassID::CharacterController: {
                        auto* ctrl = static_cast<CharacterController*>(comp);
                        if (ctrl->enabled && !ctrl->persistent_asset) world.dirty_controllers.push_back(ctrl);
                        break;
                    }
                    default: break;
                }
            }
        } else if (cur_rb && node->physics3d_dirty()) {
            cur_dirty_below = true;
        }
        for (Transform* ch : node->children)
            if (ch && ch->physics3d_watched) world.walk_stack.push_back({ch, cur_rb, cur_dirty_below});
    }
    auto by_creation = [](const auto* a, const auto* b) { return a->creation < b->creation; };
    if (world.dirty_meshes.size() > 1) std::sort(world.dirty_meshes.begin(), world.dirty_meshes.end(), by_creation);
    if (world.dirty_boxes.size() > 1) std::sort(world.dirty_boxes.begin(), world.dirty_boxes.end(), by_creation);
    if (world.dirty_spheres.size() > 1) std::sort(world.dirty_spheres.begin(), world.dirty_spheres.end(), by_creation);
    if (world.dirty_capsules.size() > 1) std::sort(world.dirty_capsules.begin(), world.dirty_capsules.end(), by_creation);
    const bool touched_convex = !world.dirty_meshes.empty();
    for (auto* mc : world.dirty_meshes) sync_mesh(mc, false);
    for (auto* bc : world.dirty_boxes) sync_collider(bc, BoxShape{bc->center, bc->size}, world.boxes, false);
    for (auto* sc : world.dirty_spheres) sync_collider(sc, sc->shape, world.spheres, false);
    for (auto* cc : world.dirty_capsules) sync_collider(cc, cc->shape, world.capsules, false);

    if (world.dirty_body_shapes.size() > 1) {
        std::sort(world.dirty_body_shapes.begin(), world.dirty_body_shapes.end(), by_creation);
        world.dirty_body_shapes.erase(std::unique(world.dirty_body_shapes.begin(), world.dirty_body_shapes.end()),
                                      world.dirty_body_shapes.end());
    }
    // Run sync_pose BEFORE clearing physics3d_dirty flags so it can detect whether any transform
    // strictly below a non-uniformly scaled ancestor was directly modified.
    const size_t initial_shape_dirty = world.dirty_body_shapes.size();
    for (auto* rb : world.dirty_bodies) {
        if (initial_shape_dirty &&
            std::binary_search(world.dirty_body_shapes.begin(),
                               world.dirty_body_shapes.begin() + ptrdiff_t(initial_shape_dirty), rb, by_creation))
            continue;
        if (!world.bodies.sync_pose(*world.scene, rb)) world.dirty_body_shapes.push_back(rb);
    }
    clear_physics3d_dirty_flags(world.dirty_buf);
    bool convex_rebuilt = touched_convex;
    if (!world.dirty_body_shapes.empty()) {
        if (world.dirty_body_shapes.size() > 1) {
            std::sort(world.dirty_body_shapes.begin(), world.dirty_body_shapes.end(), by_creation);
            world.dirty_body_shapes.erase(std::unique(world.dirty_body_shapes.begin(), world.dirty_body_shapes.end()),
                                          world.dirty_body_shapes.end());
        }
        bool body_structural = false;
        for (auto* rb : world.dirty_body_shapes) {
            sync_body_subtree_shapes(rb);
            convex_rebuilt |= !world.dirty_meshes.empty();
            body_structural |= world.bodies.sync_one(*world.scene, rb, false, false);
        }
        if (body_structural && !world.joints.empty()) {
            world.joints.sync(*world.scene, world.bodies, world.removals);
            world.removals.flush(*world.scene);
        }
    }
    if (convex_rebuilt) prune_unused_hulls();
    for (auto* ctrl : world.dirty_controllers) {
        if (auto* t = active_transform(ctrl)) sync_controller(ctrl, t, false);
    }
    world.transform_epoch = gen;
}

void sync_transforms() { sync_world(false); }

static bool pending_auto_sync() {
    return settings().auto_sync_transforms &&
           world.transform_epoch != Transform::physics3d_change_generation.load(std::memory_order_relaxed);
}

static void sync_incremental_or_full() {
    if (full_sync_needed()) sync_world(false);
    else if (world.transform_epoch != Transform::physics3d_change_generation.load(std::memory_order_relaxed))
        sync_dirty_transforms();
}

void sync_transforms_if_needed() {
    if (pending_auto_sync()) sync_incremental_or_full();
}

const Scene* query_scene() {
    // Track writes while disabled. The first query after enabling publishes
    // earlier edits, even when no Transform has changed since the flag was set.
    if (query_structural_sync_needed()) {
        sync_world(false);
    } else if (pending_auto_sync()) {
        sync_incremental_or_full();
    }
    return world.scene.get();
}

void Rigidbody::set_constraints(int32_t flags) {
    if (dynamics.constraints == flags) return;
    dynamics.constraints = flags;
    mark_dirty();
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
    if (!world.bodies.id(this)) sync_transforms();
    auto axes = pose().rotation;
    if (auto* scene = query_scene()) axes = axes * scene->inertia_rotation(world.bodies.id(this));
    spin = rotate(axes, dynamics.unlocked_rotation(rotate(unity_math::inverse(axes), spin)));
}

void Rigidbody::add_force(ForceMode mode, Vector3 force, Vector3 torque, const Vector3* position) {
    if (dynamics.kinematic || destroying || persistent_asset || !player::active_in_hierarchy_for_scripts(game_object) ||
        game_object->destroying || !transform()) return;
    // Scripts can run before the first physics step, after adding a body or after teleporting it.
    // Reuse the synchronized actor for repeated calls, but keep the result on the component so
    // another sync (even one that replaces the actor) cannot lose or reapply an impulse.
    const auto* scene = query_scene();
    auto id = world.bodies.synced_dynamic(*this);
    if (!id) {
        sync_transforms();
        scene = world.scene.get();
        id = world.bodies.synced_dynamic(*this);
    }
    if (scene && scene->accumulate(id, forces, mode, force, torque, position)) {
        set_sleeping(false);
        mark_dirty();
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
    auto it = world.colliders.find(hit.collider);
    return it == world.colliders.end() ? 0 : it->second;
}

Pose Rigidbody::pose() const { return world.bodies.pose(*this); }
Pose Rigidbody::query_pose() const {
    sync_transforms_if_needed();
    return world.bodies.pose(*this, true);
}

MassProperties Rigidbody::mass_properties() const {
    if (destroying || persistent_asset || !transform() ||
        !player::active_in_hierarchy_for_scripts(game_object) || game_object->destroying)
        return {};
    const auto* scene = query_scene();
    if (!world.bodies.synced_mass_properties(*this)) {
        sync_transforms();
        scene = world.scene.get();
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
        if (!enabled) forget_inactive_pairs();
    }
}

void Rigidbody::prepare_teleport() {
    world.bodies.prepare_teleport(*this);
    mark_dirty();
}

void reset_interpolation() { world.bodies.reset_interpolation(); }
void interpolate(float fraction) { world.bodies.interpolate(fraction); }

void fixed_update(float seconds) {
    // Games using colliders only as data need no SDK until the first query or explicit sync.
    if (!world.scene && controllers.view().empty() && world.bodies.empty()) return;
    sync_world(true);
    // An empty scene skips the simulation and fetch. PhysX returns released constraint IDs
    // to the pool at fetch, so even an otherwise idle step would reorder the next joint group.
    if (!world.scene || world.scene->empty()) return;
    if (!world.scene->step(seconds)) {
        RWARN("physics3d", "PhysX step failed");
        return;
    }
    world.bodies.write_back(*world.scene);
    // The actors already have these poses. Later callback edits must remain visible.
    clear_physics3d_dirty_transforms();
    world.transform_epoch = Transform::physics3d_change_generation.load(std::memory_order_relaxed);
    auto triggers = world.has_triggers ? world.scene->trigger_pairs() : std::vector<TriggerPair>{};
    dispatch_collisions();
    dispatch_triggers(triggers);
}

int32_t move(CharacterController* c, Vector3 displacement) {
    if (!c) return 0;
    sync_incremental_or_full();
    if (world.scene) {
        if (auto* ct = active_transform(c)) sync_controller(c, ct, false);
    }
    c->collision_flags = 0;
    auto it = world.controllers.find(c->creation);
    if (it == world.controllers.end()) return 0;
    auto& entry = it->second;
    const auto& time = player::state;
    const float dt = time.in_fixed_update ? time.fixed_step_delta_time : time.delta_time;
    // Move takes a displacement, even at timeScale zero. PhysX still needs a positive elapsed time.
    auto result = world.scene->move_controller(entry.id, displacement, dt > 0 ? dt : 1.f / 60,
                                                std::max(c->shape.min_move_distance, 0.f));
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
