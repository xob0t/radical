#include "physics3d/world.h"

#include <algorithm>
#include <cmath>
#include <unordered_map>

#include "bindings/box_collider.h"
#include "core/class_cache.h"
#include "core/log.h"
#include "physics3d/rigidbody.h"
#include "physics3d/scene.h"
#include "player/active.h"
#include "player/player.h"

namespace radical::physics3d {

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

template<class T>
struct StaticCollider {
    BodyId id = no_body;
    uint64_t version = ~uint64_t(0);
    T shape{};
    unsigned layer = 0;
    uint32_t mask = 0;
    bool seen = false;
};

struct ControllerEntry {
    ControllerId id = no_controller;
    CapsuleController capsule;
    bool seen = false;
};

// Key components by creation serial. A retired component can be freed between
// two syncs, and both its address and its Unity instance ID can be reused.
struct World {
    std::unique_ptr<Scene> scene;
    Rigidbodies bodies;
    std::unordered_map<uint32_t, StaticCollider<BoxShape>> boxes;
    std::unordered_map<uint32_t, StaticCollider<CapsuleShape>> capsules;
    std::unordered_map<uint32_t, ControllerEntry> controllers;
    std::unordered_map<uint32_t, int32_t> colliders;
    uint64_t instance_epoch = 0;
    uint64_t layer_epoch = 0;
};
World world;
std::optional<Settings> project;
ClassCache<BoxCollider> boxes(ClassID::BoxCollider);
ClassCache<CapsuleCollider> capsules(ClassID::CapsuleCollider);
ClassCache<CharacterController> controllers(ClassID::CharacterController);

Transform* active_transform(const Behaviour* c) {
    auto* go = c->game_object;
    if (!c->enabled || c->destroying || c->persistent_asset || !player::active_in_hierarchy_for_scripts(go) ||
        go->destroying || unsigned(go->layer) >= 32)
        return nullptr;
    return go->transform();
}

bool same(Vector3 a, Vector3 b) { return a.x == b.x && a.y == b.y && a.z == b.z; }

bool same(const BoxShape& a, const BoxShape& b) { return same(a.center, b.center) && same(a.size, b.size); }
bool same(const CapsuleShape& a, const CapsuleShape& b) {
    return same(a.center, b.center) && a.radius == b.radius && a.height == b.height && a.direction == b.direction;
}

bool geometry(const BoxShape& box, Vector3 scale, Attachment& part) {
    Vector3 half{std::abs(box.size.x * scale.x) * 0.5f, std::abs(box.size.y * scale.y) * 0.5f,
                 std::abs(box.size.z * scale.z) * 0.5f};
    part.shape = Box{half};
    return half.x > 0 && half.y > 0 && half.z > 0;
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

template<class T>
void sync_collider(Behaviour* c, const T& shape, std::unordered_map<uint32_t, StaticCollider<T>>& statics) {
    auto* t = active_transform(c);
    if (!t) return;
    Attachment part;
    part.layer = c->game_object->layer;
    part.collision_mask = settings().layers[part.layer];
    part.collider = c->creation;
    part.local.position = shape.center;
    if (auto* rb = attached_rigidbody(t)) {
        // Disabling collision response must not turn attached geometry into a static obstacle.
        if (rb->detect_collisions && !rb->persistent_asset && geometry(shape, t->lossy_scale(), part))
            world.bodies.attach(rb, t, part);
        return;
    }

    auto& entry = statics[c->creation];
    entry.seen = true;
    // Transform versions use one monotonic counter, including reparenting. Avoid rebuilding unchanged statics.
    uint64_t version = 0;
    for (auto* p = t; p; p = p->parent) version = std::max(version, p->transform_version);
    if (version == entry.version && same(shape, entry.shape) && part.layer == entry.layer &&
        part.collision_mask == entry.mask)
        return;

    if (entry.id) world.scene->remove(entry.id);
    entry = {no_body, version, shape, part.layer, part.collision_mask, true};
    if (!geometry(shape, t->lossy_scale(), part)) return;
    Body body;
    body.shape = part.shape;
    body.pose = {t->transform_point(shape.center), t->rotation() * part.local.rotation};
    body.layer = part.layer;
    body.collision_mask = part.collision_mask;
    body.collider = part.collider;
    entry.id = world.scene->add(body);
}

void sync_controller(CharacterController* c, Transform* t) {
    auto& entry = world.controllers[c->creation];
    entry.seen = true;
    const auto& shape = c->shape;
    const auto scale = t->lossy_scale();
    CapsuleController next;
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
    if (entry.id != no_controller) world.scene->remove_controller(entry.id);
    entry = {world.scene->add_controller(next), next, true};
}

template <class Map, class Remove>
void remove_missing(Map& entries, Remove remove) {
    for (auto it = entries.begin(); it != entries.end();) {
        if (!it->second.seen) {
            remove(it->second.id);
            it = entries.erase(it);
        } else {
            it->second.seen = false;
            ++it;
        }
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

static void sync_world(bool simulate) {
    const auto& live = controllers.view();
    bool boxes_changed, capsules_changed;
    auto by_creation = [](const auto* a, const auto* b) { return a->creation < b->creation; };
    const auto& live_boxes = boxes.view(by_creation, &boxes_changed);
    const auto& live_capsules = capsules.view(by_creation, &capsules_changed);
    if (live.empty() && live_boxes.empty() && live_capsules.empty() && world.bodies.empty()) {
        if (world.scene) world = {};
        return;
    }
    if (!world.scene) {
        world.scene = Scene::create(settings().gravity);
        if (!world.scene) {
            RERROR("physics3d", "Could not create PhysX scene");
            return;
        }
    }
    // Every PhysX shape carries its own creation serial, even when multiple shapes share an actor.
    if (boxes_changed || capsules_changed || world.instance_epoch != instance_id_change_epoch() ||
        world.colliders.size() != live_boxes.size() + live_capsules.size()) {
        world.colliders.clear();
        for (auto* c : live_boxes) world.colliders.emplace(c->creation, c->instance_id);
        for (auto* c : live_capsules) world.colliders.emplace(c->creation, c->instance_id);
    }
    for (auto* box : live_boxes)
        if (!box->is_trigger) sync_collider(box, BoxShape{box->center, box->size}, world.boxes);
    for (auto* capsule : live_capsules)
        if (!capsule->is_trigger) sync_collider(capsule, capsule->shape, world.capsules);
    auto remove = [](BodyId id) { if (id) world.scene->remove(id); };
    remove_missing(world.boxes, remove);
    remove_missing(world.capsules, remove);
    world.bodies.sync(*world.scene, simulate);
    world.instance_epoch = instance_id_change_epoch();
    world.layer_epoch = layer_generation();
    for (auto* c : live) {
        if (auto* t = active_transform(c)) sync_controller(c, t);
        else c->collision_flags = 0;
    }
    remove_missing(world.controllers, [](ControllerId id) { world.scene->remove_controller(id); });
}

void sync_transforms() { sync_world(false); }

const Scene* query_scene() {
    // First use can precede the first fixed step. Keep casts on the synchronized
    // poses, but never return a retired or reassigned collider between steps.
    if (!world.scene || boxes.generation() != class_generation(ClassID::BoxCollider) ||
        capsules.generation() != class_generation(ClassID::CapsuleCollider) ||
        controllers.generation() != class_generation(ClassID::CharacterController) ||
        world.instance_epoch != instance_id_change_epoch() || world.layer_epoch != layer_generation())
        sync_transforms();
    return world.scene.get();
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
    if (scene && scene->accumulate(id, forces, mode, force, torque, position)) set_sleeping(false);
}

int32_t collider_instance_id(const Hit& hit) {
    auto it = world.colliders.find(hit.collider);
    return it == world.colliders.end() ? 0 : it->second;
}

void fixed_update(float seconds) {
    // Games using colliders only as data need no SDK until the first query or explicit sync.
    if (!world.scene && controllers.view().empty() && world.bodies.empty()) return;
    sync_world(true);
    if (!world.scene) return;
    if (world.scene->step(seconds)) world.bodies.write_back(*world.scene);
    else RWARN("physics3d", "PhysX step failed");
}

int32_t move(CharacterController* c, Vector3 displacement) {
    if (!c) return 0;
    sync_transforms();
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
    if (!same(old, p)) {
        t->set_position({pos.x + (p.x - old.x), pos.y + (p.y - old.y), pos.z + (p.z - old.z)});
        // Use the actual post-write transform for change detection (parent-space rounding).
        entry.capsule.position = t->transform_point(c->shape.center);
    }
    c->collision_flags = result->flags;
    return c->collision_flags;
}

void shutdown() {
    world = {};
    project.reset();
}

}  // namespace radical::physics3d
