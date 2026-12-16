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
namespace {

struct StaticBox {
    BodyId id = no_body;
    int32_t instance_id = 0;
    uint64_t version = 0;
    Vector3 center{}, size{};
    unsigned layer = 0;
    uint32_t mask = 0;
    bool seen = false;
};

struct CapsuleEntry {
    ControllerId id = no_controller;
    CapsuleController capsule;
    bool seen = false;
};

// Key components by creation serial. A retired component can be freed between
// two syncs, and both its address and its Unity instance ID can be reused.
struct World {
    std::unique_ptr<Scene> scene;
    Rigidbodies bodies;
    std::unordered_map<uint32_t, StaticBox> boxes;
    std::unordered_map<uint32_t, CapsuleEntry> controllers;
    std::unordered_map<BodyId, int32_t> colliders;
    uint64_t instance_epoch = 0;
    uint64_t layer_epoch = 0;
};
World world;
std::optional<Settings> project;
ClassCache<BoxCollider> boxes(ClassID::BoxCollider);
ClassCache<CharacterController> controllers(ClassID::CharacterController);

// Only sort on a class-generation change. Compound shapes carry a creation
// serial because all of the colliders on a Rigidbody share the same BodyId.
const auto& live_boxes() {
    return boxes.view([](const BoxCollider* a, const BoxCollider* b) { return a->creation < b->creation; });
}

Transform* active_transform(const Behaviour* c) {
    auto* go = c->game_object;
    if (!c->enabled || c->destroying || c->persistent_asset || !player::active_in_hierarchy_for_scripts(go) ||
        go->destroying || unsigned(go->layer) >= 32)
        return nullptr;
    return go->transform();
}

bool same(Vector3 a, Vector3 b) { return a.x == b.x && a.y == b.y && a.z == b.z; }

void remove_box(BodyId id) {
    if (id == no_body) return;
    world.colliders.erase(id);
    world.scene->remove(id);
}

void sync_box(BoxCollider* box, Transform* t) {
    auto& entry = world.boxes[box->creation];
    entry.seen = true;
    const unsigned layer = box->game_object->layer;
    const auto mask = settings().layers[layer];
    // Transform versions use one monotonic counter, including reparenting. Don't recompute
    // world-space geometry or replace a PhysX actor for the usual unchanged box.
    uint64_t version = 0;
    for (auto* p = t; p; p = p->parent) version = std::max(version, p->transform_version);
    if (version == entry.version && same(box->center, entry.center) && same(box->size, entry.size) &&
        layer == entry.layer && mask == entry.mask && box->instance_id == entry.instance_id)
        return;

    remove_box(entry.id);
    const auto scale = t->lossy_scale();
    Body body;
    body.shape = Box{{std::abs(box->size.x * scale.x) * 0.5f, std::abs(box->size.y * scale.y) * 0.5f,
                      std::abs(box->size.z * scale.z) * 0.5f}};
    body.pose = {t->transform_point(box->center), t->rotation()};
    body.layer = layer;
    body.collision_mask = mask;
    entry = {world.scene->add(body), box->instance_id, version, box->center, box->size, layer, mask, true};
    if (entry.id != no_body) world.colliders.emplace(entry.id, box->instance_id);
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

void sync_transforms() {
    const auto& live = controllers.view();
    const auto& geometry = live_boxes();
    if (live.empty() && geometry.empty() && world.bodies.empty()) {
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
    for (auto* box : geometry) {
        if (box->is_trigger) continue;
        if (auto* t = active_transform(box)) {
            if (!world.bodies.attach(box, t, settings().layers[box->game_object->layer])) sync_box(box, t);
        }
    }
    remove_missing(world.boxes, remove_box);
    world.bodies.sync(*world.scene);
    world.instance_epoch = instance_id_change_epoch();
    world.layer_epoch = layer_generation();
    for (auto* c : live) {
        if (auto* t = active_transform(c)) sync_controller(c, t);
        else c->collision_flags = 0;
    }
    remove_missing(world.controllers, [](ControllerId id) { world.scene->remove_controller(id); });
}

const Scene* query_scene() {
    // First use can precede the first fixed step. Keep casts on the synchronized
    // poses, but never return a retired or reassigned collider between steps.
    if (!world.scene || boxes.generation() != class_generation(ClassID::BoxCollider) ||
        controllers.generation() != class_generation(ClassID::CharacterController) ||
        world.instance_epoch != instance_id_change_epoch() || world.layer_epoch != layer_generation())
        sync_transforms();
    return world.scene.get();
}

int32_t collider_instance_id(const Hit& hit) {
    auto it = world.colliders.find(hit.body);
    if (it != world.colliders.end()) return it->second;
    const auto& geometry = live_boxes();
    auto shape = std::lower_bound(geometry.begin(), geometry.end(), hit.collider,
        [](const BoxCollider* box, uint32_t serial) { return box->creation < serial; });
    return shape != geometry.end() && (*shape)->creation == hit.collider ? (*shape)->instance_id : 0;
}

void fixed_update(float seconds) {
    // Games using boxes only as data need no SDK until the first query or explicit sync.
    if (!world.scene && controllers.view().empty() && world.bodies.empty()) return;
    sync_transforms();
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
