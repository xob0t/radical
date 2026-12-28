#include "physics3d/scene.h"
#include "physics3d/worker_pool.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

using namespace radical;
using namespace radical::physics3d;

namespace {

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #expr); std::exit(1); \
} } while (false)

constexpr float dt = 1.0f / 60;
constexpr Vector3 down{0, -3, 0};
constexpr uint32_t high_bit = 1u << 31;
constexpr float inf = std::numeric_limits<float>::infinity();
constexpr Box unit{{0.5f, 0.5f, 0.5f}};

bool near(float a, float b, float tolerance = 0.001f) { return std::abs(a - b) < tolerance; }

// Upward-facing ring with a two-metre opening in the middle.
TriangleMesh walkway() {
    return {{{-4, 0, -3}, {-4, 0, 3}, {4, 0, 3}, {4, 0, -3},
             {-1, 0, -1}, {-1, 0, 1}, {1, 0, 1}, {1, 0, -1}},
            {0, 1, 5, 0, 5, 4, 1, 2, 6, 1, 6, 5, 2, 3, 7, 2, 7, 6, 3, 0, 4, 3, 4, 7}};
}

void repeated_rays() {
    auto scene = Scene::create({});
    auto ray = [&](QueryMask mask = {1, 0}, InitialOverlap overlap = InitialOverlap::Exclude) {
        auto h = scene->raycast({}, {1, 0, 0}, 10, mask, overlap);
        return h ? h->body : no_body;
    };
    CHECK(!ray() && !ray());
    auto far = scene->add({unit, {{8, 0, 0}}, Motion::Static, 1, 0, ~0u, 1});
    CHECK(far && ray() == far && ray() == far);
    auto trigger = scene->add({unit, {{2, 0, 0}}, Motion::Static, 1, 0, ~0u, 2, true});
    CHECK(trigger && ray({1, 1}) == trigger && ray() == far);
    CHECK(!scene->raycast({}, {1, 0, 0}, 7, {1, 0}));
    CHECK(ray() == far && !scene->raycast({}, {-1, 0, 0}, 10, {1, 0}));
    CHECK(ray() == far && !scene->raycast({0, 0.501f, 0}, {1, 0, 0}, 10, {1, 0}));
    CHECK(scene->raycast({0, 0.499f, 0}, {1, 0, 0}, 10, {1, 0}));
    CHECK(ray() == far && scene->set_static_pose(far, {{8, 3, 0}}) && !ray());
    Dynamics d;
    d.kinematic = true;
    Attachment shape{unit, {}, 0, ~0u, 3};
    auto id = scene->add_moving({}, d, {shape});
    CHECK(id && !ray() && ray({1, 0}, InitialOverlap::Include) == id && !ray());
    CHECK(scene->move_kinematic(id, {{4, 0, 0}}) && !ray() && scene->step(dt) && ray() == id);
    shape.layer = 31;
    CHECK(scene->set_layers(id, {shape}, true) && !ray() && ray({high_bit, 0}) == id);
    scene->set_detect_collisions(id, false);
    CHECK(!ray({high_bit, 0}));
    scene->set_detect_collisions(id, true);
    CHECK(ray({high_bit, 0}) == id);
    shape.local.position.y = 3;
    CHECK(scene->set_shape_local_poses(id, {shape}, d) && !ray({high_bit, 0}));
    CHECK(scene->set_pose(id, {{4, -3, 0}}) && ray({high_bit, 0}) == id);
    CHECK(scene->remove(id) && !ray({high_bit, 0}));
}

void mixed_trigger_pruners() {
    auto scene = Scene::create({});
    const auto trigger = scene->add({unit, {}, Motion::Kinematic, 1, 0, ~0u, 1, true});
    std::vector<TriggerPair> expected;
    std::vector<BodyId> actors;
    // More than one callback buffer, with hits in both pruners.
    for (unsigned i = 0; i < 38; ++i) {
        actors.push_back(scene->add({unit, {}, i % 2 ? Motion::Kinematic : Motion::Static, 1, 0, ~0u, 2 + i}));
        expected.emplace_back(1, 2 + i);
    }
    CHECK(scene->trigger_pairs() == expected);
    CHECK(scene->set_static_pose(actors[0], {{5, 0, 0}}));
    expected.erase(expected.begin());
    CHECK(scene->trigger_pairs() == expected);
    CHECK(scene->set_pose(actors[1], {{5, 0, 0}}));
    expected.erase(expected.begin());
    CHECK(scene->trigger_pairs() == expected);
    CHECK(scene->set_pose(trigger, {{5, 0, 0}}));
    CHECK(scene->trigger_pairs() == (std::vector<TriggerPair>{{1, 2}, {1, 3}}));
    scene->set_ignore_collision(1, 3, true);
    CHECK(scene->trigger_pairs() == (std::vector<TriggerPair>{{1, 2}}));
    CHECK(scene->remove(actors[0]) && scene->trigger_pairs().empty());
}

void moving_trigger_filters() {
    auto scene = Scene::create({});
    Dynamics kin;
    kin.kinematic = true;
    Attachment trigger{unit, {}, 0, ~0u, 1, true};
    trigger.trigger_listen = false;
    const auto rig = scene->add_moving({}, kin, {trigger, {unit, {}, 0, ~0u, 2}});
    Body silent{unit, {}, Motion::Static, 1, 0, ~0u, 3};
    silent.trigger_listen = false;
    const auto target = scene->add(silent);
    CHECK(rig && target);
    CHECK(scene->add({unit, {}, Motion::Kinematic, 1, 1, 2, 4})); // reverse mask excludes layer 0
    CHECK(scene->add({unit, {}, Motion::Kinematic, 1, 0, ~0u, 5}));
    CHECK(scene->add({unit, {}, Motion::Static, 1, 0, ~0u, 6}));
    scene->set_ignore_collision(1, 5, true);
    CHECK(scene->trigger_pairs() == (std::vector<TriggerPair>{{1, 6}}));
    scene->set_trigger_listen(target, true);
    scene->set_ignore_collision(1, 5, false);
    CHECK(scene->set_pose(rig, {{0.1f, 0, 0}}));
    CHECK(scene->trigger_pairs() == (std::vector<TriggerPair>{{1, 3}, {1, 5}, {1, 6}}));
}

void moving_trigger_compound() {
    auto scene = Scene::create({});
    Dynamics kin;
    kin.kinematic = true;
    std::vector<Attachment> parts{{unit, {}, 0, ~0u, 1},
                                  {Sphere{0.25f}, {{2, 0, 0}}, 0, high_bit, 2, true},
                                  {unit, {{-2, 0, 0}}, 0, high_bit, 3, true}};
    const auto rig = scene->add_moving({}, kin, parts);
    CHECK(rig && scene->add({unit, {{2, 0, 0}}, Motion::Static, 1, 31, 1, 4}));
    CHECK(scene->add({unit, {{-2, 0, 0}}, Motion::Kinematic, 1, 31, 1, 5}));
    CHECK(scene->trigger_pairs() == (std::vector<TriggerPair>{{2, 4}, {3, 5}}));
    const Pose rotated{{}, {0, 1, 0, 0}};
    CHECK(scene->set_pose(rig, rotated));
    CHECK(scene->trigger_pairs() == (std::vector<TriggerPair>{{2, 5}, {3, 4}}));
    // Overflow the incremental static change list. Keep the dynamic pair
    // while refreshing just the static overlaps of the stationary compound.
    for (unsigned i = 0; i < 260; ++i) {
        const Pose pose{{i == 0 ? 2.f : float(10 + i), 0, 0}};
        CHECK(scene->add({unit, pose, Motion::Static, 1, 31, 1, 6 + i}));
    }
    CHECK(scene->trigger_pairs() == (std::vector<TriggerPair>{{2, 5}, {3, 4}, {3, 6}}));
    parts[1].local.position.x = 6;
    CHECK(scene->set_shape_local_poses(rig, parts, kin));
    CHECK(scene->trigger_pairs() == (std::vector<TriggerPair>{{3, 4}, {3, 6}}));
    CHECK(scene->set_pose(rig, {}));
    CHECK(scene->trigger_pairs() == (std::vector<TriggerPair>{{3, 5}}));
    parts[2].collision_mask = 0;
    CHECK(scene->set_layers(rig, parts, true));
    CHECK(scene->set_pose(rig, rotated) && scene->trigger_pairs().empty());
    parts[2].collision_mask = high_bit;
    CHECK(scene->set_layers(rig, parts, true));
    CHECK(scene->trigger_pairs() == (std::vector<TriggerPair>{{3, 4}, {3, 6}}));
    scene->set_ignore_collision(3, 5, true);
    CHECK(scene->set_pose(rig, {}) && scene->trigger_pairs().empty());
    scene->set_ignore_collision(3, 5, false);
    CHECK(scene->trigger_pairs() == (std::vector<TriggerPair>{{3, 5}}));
}

// Time sampling only. Pose writes happen outside the timer, pruner updates inside.
void benchmark_moving_triggers(unsigned siblings) {
    auto scene = Scene::create({});
    Dynamics kin;
    kin.kinematic = true;
    std::vector<BodyId> movers;
    constexpr unsigned count = 32;
    for (unsigned i = 0; i < count; ++i) {
        const Pose start{{float(i * 4), 0, 0}};
        const unsigned base = i * 100 + 1;
        std::vector<Attachment> parts{{unit, {}, 0, 2, base, true}};
        for (unsigned j = 0; j < siblings; ++j)
            parts.push_back({unit, {{0, float(j + 1), 0}}, 0, 2, base + j + 1});
        movers.push_back(scene->add_moving(start, kin, parts));
        CHECK(movers.back() && scene->add({unit, start, Motion::Static, 1, 1, 1, base + 99}));
    }
    using Clock = std::chrono::steady_clock;
    Clock::duration elapsed{};
    constexpr int samples = 10000;
    for (int i = -100; i < samples; ++i) {
        for (unsigned j = 0; j < count; ++j)
            CHECK(scene->set_pose(movers[j], {{float(j * 4), 0, (i & 1) * 0.125f}}));
        const auto start = Clock::now();
        const auto& pairs = scene->sample_trigger_pairs();
        if (i >= 0) elapsed += Clock::now() - start;
        CHECK(pairs.size() == count);
    }
    std::printf("%u moving triggers, %u solid siblings each: %.3f us/sample\n", count, siblings,
                std::chrono::duration<double, std::micro>(elapsed).count() / samples);
}

void sparse_static_triggers() {
    auto scene = Scene::create({});
    std::vector<BodyId> zones(67);
    // Interleave opposite ends of the map so consecutive IDs have broad bounds.
    for (unsigned j = 0; j < zones.size(); ++j) {
        const unsigned i = (j * 29) % zones.size();
        Body b{unit, {{float(i * 5), 0, 0}}, Motion::Static, 1, 0, ~0u, i + 100, true};
        b.trigger_listen = i % 2 == 0;
        zones[i] = scene->add(b);
        CHECK(zones[i]);
    }
    CapsuleController cc;
    cc.collider = 1;
    cc.trigger_listen = false;
    cc.position = {160, 0, 0};
    const auto middle = scene->add_controller(cc);
    CHECK(middle != no_controller);
    Body solid{unit, {{5, 0, 0}}, Motion::Kinematic, 1, 0, ~0u, 2};
    auto id = scene->add(solid);
    CHECK(id && scene->trigger_pairs() == (std::vector<TriggerPair>{{1, 132}, {2, 101}}));
    CHECK(scene->controller_static_trigger_tests_for_test() <= 8);
    CHECK(scene->remove_controller(middle));
    cc.position = {330, 0, 0};
    CHECK(scene->add_controller(cc) != no_controller);
    CHECK(scene->trigger_pairs() == (std::vector<TriggerPair>{{1, 166}, {2, 101}}));
    CHECK(scene->remove(zones[0]) && scene->set_pose(id, {{330, 0, 0}}));
    CHECK(scene->trigger_pairs() == (std::vector<TriggerPair>{{1, 166}, {2, 166}}));
    CHECK(scene->set_static_pose(zones.back(), {{10, 0, 0}}));
    CHECK(scene->trigger_pairs().empty());
    CHECK(scene->set_pose(id, {{10, 0, 0}}));
    CHECK(scene->trigger_pairs() == (std::vector<TriggerPair>{{2, 102}, {2, 166}}));
    scene->set_trigger_listen(id, false);
    CHECK(scene->set_pose(id, {{15, 0, 0}}) && scene->trigger_pairs().empty());
    scene->set_trigger_listen(zones[3], true);
    CHECK(scene->trigger_pairs() == (std::vector<TriggerPair>{{2, 103}}));
}

void repeated_spatial_queries() {
    auto s = Scene::create({});
    const Vector3 dir{1, 0, 0};
    auto cast = [&](QueryMask mask = {1, 0}, InitialOverlap overlap = InitialOverlap::Exclude) {
        return s->sweep(unit, {}, dir, 12, mask, overlap);
    };
    auto body = [&](QueryMask mask = {1, 0}, InitialOverlap overlap = InitialOverlap::Exclude) {
        const auto hit = cast(mask, overlap);
        return hit ? hit->body : no_body;
    };
    const auto zone = s->add({unit, {{4, 0, 0}}, Motion::Static, 1, 0, ~0u, 1, true});
    const auto far = s->add({unit, {{9, 0, 0}}, Motion::Static, 1, 0, ~0u, 2});
    CHECK(zone && far && body() == far && body() == far);
    CHECK(body({0, 1}) == zone);
    CHECK(body() == far);
    CHECK(s->set_static_pose_fast(s->static_handle(far), far, {{9, 4, 0}}, false));
    CHECK(!cast() && !cast());
    CHECK(s->set_static_pose(far, {{9, 0, 0}}));
    CHECK(body() == far);

    Dynamics kin;
    kin.kinematic = true;
    Attachment solid{unit, {}, 0, ~0u, 3};
    const auto actor = s->add_moving({{4, 0, 0}}, kin, {solid});
    const std::vector<TriggerPair> expected{{1, 3}};
    const auto first_hit = cast();
    CHECK(actor && first_hit && first_hit->body == actor && near(first_hit->distance, 3, 0.005f));
    CHECK(s->sample_trigger_pairs() == expected);
    CHECK(s->sample_trigger_pairs() == expected);
    s->set_ignore_collision(1, 3, true);
    CHECK(s->sample_trigger_pairs().empty());
    s->clear_ignored_collisions(3);
    CHECK(s->sample_trigger_pairs() == expected);
    s->set_detect_collisions(actor, false);
    CHECK(body() == far && s->sample_trigger_pairs().empty());
    s->set_detect_collisions(actor, true);
    CHECK(body() == actor && s->sample_trigger_pairs() == expected);
    solid.layer = 2;
    CHECK(s->set_layers(actor, {solid}, true));
    CHECK(body() == far);
    solid.layer = 0;
    CHECK(s->set_layers(actor, {solid}, true));
    CHECK(body() == actor);
    solid.local.position = {2, 0, 0};
    CHECK(s->set_shape_local_poses(actor, {solid}, kin));
    CHECK(cast() && near(cast()->distance, 5, 0.005f) && s->sample_trigger_pairs().empty());
    CHECK(s->set_pose_fast(s->dynamic_handle(actor), {{-2, 0, 0}}, false));
    CHECK(body() == far && body({1, 0}, InitialOverlap::Include) == actor);
    CHECK(body() == far);
    CHECK(s->move_kinematic(actor, {{2, 0, 0}}));
    CHECK(body() == far && s->sample_trigger_pairs().empty());
    CHECK(s->step(dt));
    CHECK(body() == actor && s->sample_trigger_pairs() == expected);
    CHECK(s->remove(actor));
    CHECK(body() == far && s->sample_trigger_pairs().empty());
    CHECK(s->remove(far) && !cast());

    // Remove the first paired actor. The last actor moves into its slot, then
    // only the middle actor moves, so the fast collection path must find both.
    const auto first = s->add_moving({{4, 0, 0}}, kin, {{unit, {}, 0, ~0u, 4}});
    const auto middle = s->add_moving({{4, 0, 0}}, kin, {{unit, {}, 0, ~0u, 5}});
    const auto last = s->add_moving({{4, 0, 0}}, kin, {{unit, {}, 0, ~0u, 6}});
    CHECK(first && middle && last && s->sample_trigger_pairs().size() == 3);
    CHECK(s->remove(first));
    CHECK(s->set_pose(middle, {{4.1f, 0, 0}}));
    CHECK(s->sample_trigger_pairs() == (std::vector<TriggerPair>{{1, 5}, {1, 6}}));
    CHECK(s->set_pose(last, {{8, 0, 0}}));
    CHECK(s->sample_trigger_pairs() == (std::vector<TriggerPair>{{1, 5}}));
    CHECK(s->remove(middle) && s->sample_trigger_pairs().empty());
}

void material_contacts() {
    auto s = Scene::create({});
    // The mesh takes maximum restitution and minimum friction against a moving sphere.
    Surface floor{0.9f, 0.4f, 0.8f, Combine::Minimum, Combine::Maximum};
    CHECK(s->add_static_mesh(walkway(), {}, 0, ~0u, 1, floor));
    Attachment sphere{Sphere{0.5f}};
    sphere.surface = {0, 0, 0.2f};
    auto id = s->add_moving({{2, 0.5f, 0}}, {}, {sphere});
    CHECK(id && s->set_velocity(id, {2, -4, 0}));
    CHECK(s->step(0.02f));
    auto v = s->velocity(id);
    CHECK(v && near(v->linear.y, 3.2f) && near(v->linear.x, 2));

    // A different combine pair on otherwise identical materials must retain independent values.
    floor.bounce_combine = Combine::Multiply;
    floor.friction_combine = Combine::Maximum;
    CHECK(s->add_static_mesh(walkway(), {{10, 0, 0}}, 0, ~0u, 2, floor));
    auto other = s->add_moving({{12, 0.5f, 0}}, {}, {sphere});
    CHECK(other && s->set_velocity(other, {2, -4, 0}));
    CHECK(s->step(0.02f));
    v = s->velocity(other);
    CHECK(v && near(v->linear.y, 0.64f) && v->linear.x < 1.9f);

    // Within the sticking limit static friction acts even with zero sliding friction.
    floor.dynamic_friction = 0;
    CHECK(s->add_static_mesh(walkway(), {{20, 0, 0}}, 0, ~0u, 3, floor));
    auto slow = s->add_moving({{22, 0.5f, 0}}, {}, {sphere});
    CHECK(slow && s->set_velocity(slow, {1, -4, 0}));
    CHECK(s->step(0.02f));
    v = s->velocity(slow);
    CHECK(v && v->linear.x > 0 && v->linear.x < 0.9f);

    Body invalid{unit};
    invalid.surface.static_friction = inf;
    CHECK(!s->add(invalid));
}

void mesh_queries() {
    auto s = Scene::create();
    constexpr float h = 0.70710678f;
    const Pose pose{{10, 2, 0}, {0, h, 0, h}};
    const auto id = s->add_static_mesh(walkway(), pose, 31, 0, 72);
    CHECK(id && !s->set_pose(id, {}) && !s->velocity(id));
    // Queries see the rotated surface even though its simulation mask is empty.
    const Vector3 origin{10, 5, 3.5f};
    auto hit = s->raycast(origin, down, 5, high_bit);
    CHECK(hit && hit->body == id && hit->collider == 72 && near(hit->distance, 3));
    CHECK(near(hit->normal.y, 1) && near(hit->point.y, 2));
    CHECK(!s->raycast(origin, down, 5, QueryMask(0, high_bit)));
    CHECK(!s->raycast(origin, down, 5, ~high_bit));
    CHECK(!s->raycast({10, 0, 3.5f}, {0, 1, 0}, 5));  // back face
    hit = s->sweep(Sphere{0.25f}, {origin}, down, 5, high_bit);
    CHECK(hit && hit->body == id && hit->collider == 72 && near(hit->distance, 2.75f));
    CHECK(s->overlap(unit, {{10, 2, 3.5f}}, high_bit) == std::vector<BodyId>{id});
    CHECK(!s->raycast({10, 5, 0}, down, 5));
    CHECK(!s->sweep(Sphere{0.25f}, {{10, 5, 0}}, down, 5));
    CHECK(s->overlap(unit, {{10, 2, 0}}).empty());
    CHECK(s->remove(id) && !s->remove(id) && s->empty() && !s->raycast(origin, down, 5));
}

void mesh_collision() {
    auto s = Scene::create();
    const auto floor = s->add_static_mesh(walkway(), {}, 31, 1, 42);
    const auto ball = s->add({Sphere{0.25f}, {{2, 2, 0}}, Motion::Dynamic, 1, 0, high_bit, 55});
    const auto hole = s->add({Sphere{0.25f}, {{0, 2, 0}}, Motion::Dynamic, 1, 0, high_bit});
    const auto ignored = s->add({Sphere{0.25f}, {{-2, 2, 0}}, Motion::Dynamic, 1, 1, high_bit});
    CHECK(floor && ball && hole && ignored);
    bool touched = false;
    for (int i = 0; i < 90; ++i) {
        CHECK(s->step(dt));
        for (const auto& report : s->take_contacts()) {
            CHECK((report.actor_a == floor && report.first == 42 && report.actor_b == ball && report.second == 55) ||
                  (report.actor_b == floor && report.second == 42 && report.actor_a == ball && report.first == 55));
            if (!report.contacts.empty()) touched = true;
        }
    }
    CHECK(touched && near(s->pose(ball)->position.y, 0.25f, 0.02f));
    CHECK(s->pose(hole)->position.y < -5 && s->pose(ignored)->position.y < -5);

    CapsuleController c{{-1.5f, 2, 2}};
    c.collision_mask = high_bit;
    c.layer = 1;
    const auto ghost = s->add_controller(c);
    CHECK(ghost != no_controller && !s->move_controller(ghost, down, dt)->grounded());
    CHECK(s->remove_controller(ghost));
    c.layer = 0;
    const auto id = s->add_controller(c);
    CHECK(id != no_controller && s->move_controller(id, down, dt)->grounded());
    for (int i = 0; i < 30; ++i) {
        auto move = s->move_controller(id, {0.1f, -0.05f, 0}, dt);
        CHECK(move && move->grounded() && near(move->position.y, 1.05f));
    }
    CHECK(near(s->controller_position(id)->x, 1.5f));
    CHECK(s->remove(floor));
    auto move = s->move_controller(id, down, dt);
    CHECK(move && !move->grounded() && move->position.y < 0);
}

void mesh_validation() {
    auto s = Scene::create();
    auto mesh = walkway();
    CHECK(!s->add_static_mesh({}, {}, 0, ~0u, 0));
    CHECK(!s->add_static_mesh(mesh, {}, 32, ~0u, 0));
    CHECK(!s->add_static_mesh(mesh, {{0, inf, 0}}, 0, ~0u, 0));
    mesh.indices.clear();
    CHECK(!s->add_static_mesh(mesh, {}, 0, ~0u, 0));
    mesh.indices = {0, 1, 2, 3};
    CHECK(!s->add_static_mesh(mesh, {}, 0, ~0u, 0));
    mesh.indices = {0, 1, 2, 3, 4, 8};
    CHECK(!s->add_static_mesh(mesh, {}, 0, ~0u, 0));
    mesh.indices = {1, 1, 1};
    CHECK(!s->add_static_mesh(mesh, {}, 0, ~0u, 0));
    mesh.indices = {1, 1, 1, 0, 1, 2};
    mesh.vertices[0].z = inf;
    CHECK(!s->add_static_mesh(mesh, {}, 0, ~0u, 0));
    mesh.vertices[0].z = -3;
    CHECK(s->empty() && s->add_static_mesh(mesh, {}, 0, ~0u, 0));
}

void convex_mesh() {
    auto s = Scene::create();
    CHECK(!s->cook_convex({}) && !s->cook_convex({{}, {0, 1, 0}, {1, 0, inf}}));
    CHECK(!s->add({Convex{}}));
    auto hull = s->cook_convex({{-1, -1, -1}, {-1, -1, 1}, {-1, 1, -1}, {-1, 1, 1},
                                {1, -1, -1}, {1, -1, 1}, {1, 1, -1}, {1, 1, 1}});
    CHECK(hull);
    s.reset();  // The cooked mesh keeps the SDK alive independently of its original scene.
    s = Scene::create();
    CHECK(!s->add({Convex{hull, {1, -1, 1}}}));
    auto floor = s->add({Convex{hull, {4, 0.5f, 4}}, {{0, -0.5f, 0}}, Motion::Static, 1, 31, 1, 13});
    auto block = s->add({Convex{hull, {0.5f, 0.5f, 0.5f}}, {{0, 2, 0}}, Motion::Dynamic, 1, 0, high_bit, 14});
    CHECK(floor && block);
    hull.reset();
    auto hit = s->sweep(Sphere{0.25f}, {{2, 3, 0}}, down, 5, high_bit);
    CHECK(hit && hit->collider == 13 && near(hit->distance, 2.75f));
    CHECK(s->overlap(unit, {{2, 0, 0}}, high_bit) == std::vector<BodyId>{floor});
    bool contact = false;
    for (int i = 0; i < 90; ++i) {
        CHECK(s->step(dt));
        for (auto& report : s->take_contacts()) {
            CHECK((report.first == 13 && report.second == 14) || (report.first == 14 && report.second == 13));
            contact |= !report.contacts.empty();
        }
    }
    CHECK(contact && near(s->pose(block)->position.y, 0.5f, 0.02f));
    const auto walker = s->add_controller({{2, 2, 0}});
    CHECK(walker != no_controller && s->move_controller(walker, down, dt)->grounded());
}

void project_defaults() {
    CHECK(!Scene::create({}, 0) && !Scene::create({}, inf));
    auto check = [](std::unique_ptr<Scene> s, float y, float cap, bool contact, float expected_y) {
        CHECK(s && s->add({unit, {}, Motion::Static, 1, 0, ~0u, 1}));
        Dynamics d;
        d.use_gravity = false;
        d.max_depenetration_velocity = cap;
        auto ball = s->add_moving({{0, y, 0}}, d, {{Sphere{0.5f}, {}, 0, ~0u, 2}});
        CHECK(ball && s->step(0.02f));
        CHECK(!s->take_contacts().empty() == contact);
        CHECK(near(s->pose(ball)->position.y, expected_y));
    };
    // Solid pairs report contact within the sum of their offsets.
    check(Scene::create(), 1.025f, 10, true, 1.025f);
    check(Scene::create({}, 0.01f), 1.015f, 10, true, 1.015f);
    check(Scene::create({}, 0.01f), 1.025f, 10, false, 1.025f);
    check(Scene::create({}, 0.01f), 0.6f, 10, true, 0.8f);
    check(Scene::create({}, 0.0125f), 0.6f, 3.5f, true, 0.67f);
    CHECK(!Scene::create({}, 0.02f, -1) && !Scene::create({}, 0.02f, inf));
    auto bounce = [](float threshold) {
        auto s = Scene::create({0, 0, 0}, 0.01f, threshold);
        CHECK(s);
        Body floor{Box{{4, 0.5f, 4}}, {{0, -0.5f, 0}}};
        floor.surface = {0, 0, 0.8f};
        CHECK(s->add(floor));
        Attachment ball{Sphere{0.5f}};
        ball.surface = {0, 0, 0.8f};
        Dynamics d;
        d.use_gravity = false;
        auto id = s->add_moving({{0, 0.51f, 0}}, d, {ball});
        CHECK(id && s->set_velocity(id, {0, -1.5f, 0}) && s->step(0.02f));
        return s->velocity(id)->linear.y;
    };
    CHECK(bounce(2.0f) <= 0.01f && bounce(1.0f) > 0.5f);
}

void dynamics() {
    auto s = Scene::create();
    CHECK(s);
    const BodyId floor = s->add({Box{{10, 0.5f, 10}}, {{0, -0.5f, 0}}, Motion::Static, 1, 31, 1});
    const BodyId ball = s->add({Sphere{0.5f}, {{0, 3, 0}}, Motion::Dynamic, 2, 0, high_bit});
    // One pair rejected by the floor, the other by the falling body.
    const BodyId a = s->add({unit, {{3, 3, 0}}, Motion::Dynamic, 1, 1});
    const BodyId b = s->add({unit, {{-3, 3, 0}}, Motion::Dynamic, 1, 0, ~high_bit});
    CHECK(floor && ball && a && b);
    CHECK(s->step(dt));
    CHECK(near(s->pose(ball)->position.y, 3 - 9.81f * dt * dt, 0.0001f));
    for (int i = 1; i < 120; ++i) CHECK(s->step(dt));
    CHECK(near(s->pose(floor)->position.y, -0.5f));
    CHECK(near(s->pose(ball)->position.y, 0.5f, 0.02f));
    CHECK(s->pose(a)->position.y < -10 && s->pose(b)->position.y < -10);
    CHECK(s->set_velocity(ball, {0, 6, 0}));
    CHECK(s->step(dt) && s->pose(ball)->position.y > 0.57f);
}

void locked_contacts() {
    // Unity 2020 material fixture at 2 m/s across, with equal static and dynamic friction.
    // At low speed only the higher friction pairs stick when the sphere cannot roll.
    struct Impact { Combine ball, ground; float x, y; };
    constexpr Impact cases[] = {
        {Combine::Average, Combine::Average, .0403f, .5400f},
        {Combine::Minimum, Combine::Average, .0608f, .5160f},
        {Combine::Average, Combine::Multiply, .0652f, .5128f},
        {Combine::Maximum, Combine::Multiply, .0403f, .5640f},
        {Combine::Multiply, Combine::Minimum, .0652f, .5128f},
    };
    for (auto c : cases) {
        auto s = Scene::create({100, -200, 0});
        Body floor{Box{{4, .5f, 1}}, {{0, -.5f, 0}}};
        floor.surface = {.8f, .8f, .8f, c.ground, c.ground};
        CHECK(s->add(floor));
        Attachment sphere{Sphere{.5f}};
        sphere.surface = {.2f, .2f, .2f, c.ball, c.ball};
        Dynamics d;
        d.constraints = Dynamics::freeze_rotation;
        auto id = s->add_moving({{0, .58f, 0}}, d, {sphere});
        CHECK(id && s->step(.02f) && s->set_gravity({}) && s->step(.02f));
        auto p = s->pose(id)->position;
        CHECK(near(p.x, c.x, .00005f) && near(p.y, c.y, .00005f));
    }
}

void rotation_locks() {
    auto s = Scene::create({});
    Dynamics d;
    d.mass = 3;
    d.angular_drag = 0;
    d.constraints = 2 | 16; // world translation X, principal rotation X
    Attachment child{Box{{0.5f, 1, 1.5f}}};
    child.local.rotation = {0, 0, 0.25881905f, 0.96592583f}; // 30 degrees about Z
    auto id = s->add_moving({}, d, {child});
    Forces forces;
    CHECK(id && s->accumulate(id, forces, ForceMode::Impulse, {3, 6, 0}, {1, 2, 3}));
    s->apply(id, forces);
    CHECK(s->step(dt));
    auto v = s->velocity(id);
    CHECK(v && near(v->linear.x, 0) && near(v->linear.y, 2));
    // Unity 2020 keeps the Y and Z moments (2.5 and 1.25) of the rotated box.
    CHECK(near(v->angular.x, -0.24641f) && near(v->angular.y, 0.42679f) && near(v->angular.z, 2.4f));
    CHECK(s->remove(id));

    d.constraints = Dynamics::freeze_rotation;
    id = s->add_moving({}, d, {child});
    const Vector3 point{1, 0, 0};
    forces = {};
    CHECK(id && s->accumulate(id, forces, ForceMode::VelocityChange, {0, 2, 0}, {}, &point));
    s->apply(id, forces);
    CHECK(s->step(dt));
    v = s->velocity(id);
    CHECK(v && near(v->linear.y, 2) && near(v->angular.z, 0));
    CHECK(s->add_character_joint(id, no_body, {0, 0, 0, 1}, {}) != no_joint);
    for (int i = 0; i < 20; ++i) CHECK(s->step(dt));
    CHECK(near(s->pose(id)->rotation.w, 1) && near(s->velocity(id)->angular.z, 0));
}

void compound() {
    auto s = Scene::create();
    Dynamics d;
    d.use_gravity = false;
    d.mass = 2;
    const auto id = s->add_moving({}, d, {{unit, {{-2, 0, 0}}, 1, ~0u, 41}, {unit, {{2, 0, 0}}, 0, ~0u, 42}});
    CHECK(id);
    const auto mp = s->mass_properties(id);
    CHECK(mp && near(mp->center_of_mass.x, 0) && mp->inertia_tensor.y > mp->inertia_tensor.x);
    auto left = s->raycast({-2, 2, 0}, down, 5, 2);
    auto right = s->sweep(Sphere{0.1f}, {{2, 2, 0}}, down, 5, 1);
    CHECK(left && left->body == id && left->collider == 41);
    CHECK(right && right->body == id && right->collider == 42);
    CHECK(!s->raycast({-2, 2, 0}, down, 5, 1));
    CHECK(s->set_angular_velocity(id, {0, 0, 2}) && s->step(dt));
    CHECK(near(s->pose(id)->position.y, 0) && s->pose(id)->rotation.z > 0);
    CHECK(s->velocity(id)->angular.z > 1.9f);
    CHECK(s->set_pose(id, {{1, 1, 1}}));
    CHECK(!s->set_gravity({inf, 0, 0}) && s->set_gravity({0, -5, 0}));
    d.use_gravity = true;
    auto free = s->add_moving({}, d, {});
    CHECK(free && s->step(dt) && near(s->velocity(free)->linear.y, -5 * dt));
    CHECK(s->remove(free) && !s->velocity(free));
}

void trigger_pairs() {
    auto s = Scene::create({});
    CHECK(s);
    // Two shapes on the same actor do not notify each other. Two different moving
    // triggers overlap only once even though each can see the other.
    Dynamics d;
    auto actor = s->add_moving({}, d, {{unit, {}, 0, ~0u, 0}, {unit, {}, 0, ~0u, 2, true}});
    auto moving = s->add({Capsule{0.3f, 0.5f}, {}, Motion::Dynamic, 1, 0, ~0u, 3, true});
    CHECK(actor && moving && s->step(dt));
    std::vector<TriggerPair> expected{{0, 3}, {2, 3}};
    CHECK(s->trigger_pairs() == expected);
    // Refilter one member of a compound while queries are disabled. A bad
    // second shape must leave the first layer unchanged.
    std::vector<Attachment> edits{{unit, {}, 3, 0, 0}, {unit, {}, 4, ~0u, 99, true}};
    CHECK(!s->set_layers(actor, edits, true));
    CHECK(s->trigger_pairs() == expected && !s->raycast({0, 2, 0}, down, 5, {8, 0}));
    edits[1].collider = 2;
    s->set_detect_collisions(actor, false);
    CHECK(s->set_layers(actor, edits, false));
    CHECK(!s->raycast({0, 2, 0}, down, 5, {8, 16}) && s->trigger_pairs().empty());
    s->set_detect_collisions(actor, true);
    const auto solid = s->raycast({0, 2, 0}, down, 5, {8, 0});
    const auto trigger = s->raycast({0, 2, 0}, down, 5, {0, 16});
    CHECK(solid && solid->collider == 0 && trigger && trigger->collider == 2);
    expected = {{2, 3}};
    CHECK(s->trigger_pairs() == expected);
    CHECK(s->remove(actor));
    // More than one callback buffer of overlapping static solids. A trigger-only
    // dynamic body still moves freely through them.
    expected.clear();
    for (uint32_t i = 4; i < 45; ++i) {
        CHECK(s->add({unit, {}, Motion::Static, 1, 0, ~0u, i}));
        expected.emplace_back(3, i);
    }
    CHECK(s->set_velocity(moving, {6, 0, 0}) && s->step(dt));
    CHECK(s->trigger_pairs() == expected);
    for (int i = 1; i < 20; ++i) CHECK(s->step(dt));
    CHECK(near(s->pose(moving)->position.x, 2) && s->trigger_pairs().empty());

    // Static trigger moved via set_static_pose invalidates cached dynamic-body overlaps.
    auto st_trig = s->add({unit, {{10, 0, 0}}, Motion::Static, 1, 0, ~0u, 100, true});
    auto dyn_solid = s->add({unit, {{10, 0, 0}}, Motion::Dynamic, 1, 0, ~0u, 101, false});
    CHECK(st_trig && dyn_solid && s->step(dt));
    CHECK(s->trigger_pairs() == (std::vector<TriggerPair>{{100, 101}}));
    // Cached result remains valid when nothing moves.
    CHECK(s->step(dt) && s->trigger_pairs() == (std::vector<TriggerPair>{{100, 101}}));
    // Moving the static trigger away in place clears the pair; set_static_pose rejects dynamics.
    CHECK(!s->set_static_pose(dyn_solid, {{20, 0, 0}}));
    CHECK(s->set_static_pose(st_trig, {{20, 0, 0}}));
    CHECK(s->trigger_pairs().empty());
    CHECK(s->set_static_pose(st_trig, {{10, 0, 0}}));
    CHECK(s->trigger_pairs() == (std::vector<TriggerPair>{{100, 101}}));
}

void static_pose_and_contact_listen() {
    auto s = Scene::create({0, -10, 0});
    CHECK(s);
    // Static mesh moved via set_static_pose updates raycasts in place without actor recreation.
    TriangleMesh tri;
    tri.vertices = {{-1, 0, -1}, {1, 0, -1}, {1, 0, 1}, {-1, 0, 1}};
    tri.indices = {0, 2, 1, 0, 3, 2};
    auto floor = s->add_static_mesh(tri, {{0, 0, 0}}, 0, ~0u, 1);
    CHECK(floor);
    CHECK(s->raycast({0, 2, 0}, down, 5, 1));
    CHECK(!s->raycast({5, 2, 0}, down, 5, 1));
    CHECK(s->set_static_pose(floor, {{5, 0, 0}}));
    CHECK(!s->raycast({0, 2, 0}, down, 5, 1));
    CHECK(s->raycast({5, 2, 0}, down, 5, 1));

    // Contact listener bits: without kContactListenStay, Enter fires (with contact points) while Stay is skipped.
    auto ground = s->add({Box{{5, 0.5f, 5}}, {{0, -0.5f, 0}}, Motion::Static, 1, 0, ~0u, 10, false, {},
                          kContactListenNone});
    auto block = s->add({Box{{0.5f, 0.5f, 0.5f}}, {{0, 0.52f, 0}}, Motion::Dynamic, 1, 0, ~0u, 11, false, {},
                         kContactListenEnterExit});
    CHECK(ground && block);
    int touch_reports = 0;
    for (int i = 0; i < 6; ++i) {
        CHECK(s->step(dt));
        for (const auto& c : s->take_contacts()) {
            if (!c.lost) {
                ++touch_reports;
                CHECK(!c.contacts.empty());
            }
        }
    }
    CHECK(touch_reports == 1);
    // Dynamically enabling stay listener starts delivering subsequent persistent contact reports.
    s->set_contact_listen(block, kContactListenAll);
    int stay_reports = 0;
    for (int i = 0; i < 4; ++i) {
        CHECK(s->step(dt));
        for (const auto& c : s->take_contacts())
            if (!c.lost) ++stay_reports;
    }
    CHECK(stay_reports > 0);
}

void character_joint() {
    const Quaternion identity{0, 0, 0, 1};
    for (bool collide : {false, true}) {
        auto s = Scene::create({0, 0, 0});
        auto parent = s->add({Sphere{0.5f}, {}, Motion::Kinematic});
        auto child = s->add({Sphere{0.5f}, {{0.8f, 0, 0}}, Motion::Dynamic});
        CharacterConstraint c;
        c.anchor = {0, 1, 0};
        c.connected_anchor = {0.8f, 1, 0};
        c.collision = collide;
        CHECK(s->add_character_joint(child, child, identity, c) == no_joint);
        auto id = s->add_character_joint(child, parent, identity, c);
        CHECK(id != no_joint);
        for (int i = 0; i < 30; ++i) CHECK(s->step(dt));
        // Off-centre pivot lets contact rotate the overlapping spheres apart.
        CHECK(collide ? s->pose(child)->position.x > 0.96f : near(s->pose(child)->position.x, 0.8f));
        CHECK(s->remove(parent) && !s->remove_joint(id));
        CHECK(s->add_character_joint(child, parent, identity, c) == no_joint);
        CHECK(s->remove(child) && s->empty());
    }

    // A non-default twist axis, one locked swing and one limited swing against the world.
    auto spin = [&](Vector3 velocity) {
        auto s = Scene::create();
        auto child = s->add({unit, {}, Motion::Dynamic});
        CharacterConstraint c;
        c.axis = {0, 0, 1};
        c.swing_axis = {1, 0, 0};
        c.low.limit = -10;
        c.high.limit = 60;
        c.swing1.limit = 35;
        c.swing2.limit = 0;
        auto id = s->add_character_joint(child, no_body, identity, c);
        CHECK(id != no_joint);
        for (int i = 0; i < 45; ++i) {
            CHECK(s->set_angular_velocity(child, velocity));
            CHECK(s->step(dt));
        }
        auto pose = s->pose(child).value();
        CHECK(near(pose.position.y, 0));
        CHECK(s->remove_joint(id) && !s->remove_joint(id));
        CHECK(s->step(dt) && s->pose(child)->position.y < 0);
        return 2 * std::acos(std::min(1.f, pose.rotation.w)) * 57.29578f;
    };
    CHECK(near(spin({0, 0, 3}), 10, 3));
    CHECK(near(spin({0, 0, -3}), 60, 3));
    CHECK(near(spin({3, 0, 0}), 35, 3));
    CHECK(near(spin({0, 3, 0}), 0, 1));
}

void continuous_collision() {
    auto s = Scene::create();
    CHECK(s->add({Box{{0.05f, 5, 5}}, {{2, 0, 0}}}));
    Dynamics d;
    d.collision_mode = 1;
    auto id = s->add_moving({}, d, {{unit}});
    CHECK(id && s->set_velocity(id, {300, 0, 0}) && s->step(dt));
    CHECK(s->pose(id)->position.x < 1.6f);  // a discrete step would end beyond the wall
}

// Unity 2020.3 ContactVelocityProbe. The relative velocity is from the start
// of the step, even when a pending impulse or target changes the collision.
void continuous_reports() {
    auto check = [](Motion target, bool kick, float relative, float impulse, float speed) {
        auto s = Scene::create({});
        Dynamics d;
        d.collision_mode = target == Motion::Static ? 1 : 2;
        d.mass = 2;
        Attachment sphere{Sphere{0.25f}};
        sphere.collider = 1;
        const auto a = s->add_moving({{-1.05f, 0, 0}}, d, {sphere});
        Attachment wall{Box{{0.05f, 5, 5}}};
        wall.collider = 2;
        Dynamics box;
        box.mass = 4;
        box.kinematic = target == Motion::Kinematic;
        box.collision_mode = box.kinematic ? 3 : 1;
        const auto b = target == Motion::Static ? s->add({wall.shape, {}, target, 1, 0, ~0u, wall.collider})
                                                : s->add_moving({}, box, {wall});
        CHECK(a && b && s->set_velocity(a, {100, 0, 0}));
        if (target == Motion::Dynamic) CHECK(s->set_velocity(b, {-10, 0, 0}));
        if (target == Motion::Kinematic) CHECK(s->move_kinematic(b, {{-0.2f, 0, 0}}));
        if (kick) {
            Forces forces;
            CHECK(s->accumulate(a, forces, ForceMode::Impulse, {20, 0, 0}, {}, nullptr));
            s->apply(a, forces);
        }
        CHECK(s->step(0.02f));
        const auto reports = s->take_contacts();
        CHECK(reports.size() == 1 && !reports.front().lost);
        const auto& r = reports.front();
        const float sign = r.actor_a == a ? -1.f : 1.f;
        CHECK(near(r.relative_velocity.x, sign * relative));
        CHECK(near(r.impulse.x, sign * impulse));
        CHECK(near(s->velocity(a)->linear.x, speed));
        if (target == Motion::Dynamic) CHECK(near(s->velocity(b)->linear.x, speed));
    };
    check(Motion::Static, false, 100, 200, 0);
    check(Motion::Static, true, 100, 220, 0);
    check(Motion::Dynamic, false, 110, 440.f / 3, 80.f / 3);
    check(Motion::Kinematic, false, 100, 220, -10);
}

void continuous_pairs() {
    // At 100 m/s the sphere clears the box in one 20 ms step. The sweep must
    // produce a contact now, even if the box is a discrete Rigidbody.
    auto check = [](int mode, int target_mode, Motion motion, float expected_x, float expected_vx,
                    float target_x = 0, bool switch_modes = false, int previous_mode = -1) {
        auto s = Scene::create({0, 0, 0});
        Dynamics sphere, box;
        sphere.collision_mode = previous_mode < 0 ? mode : previous_mode;
        box.collision_mode = target_mode;
        box.kinematic = motion == Motion::Kinematic;
        Attachment ball{Sphere{0.1f}}, wall{Box{{0.05f, 1, 1}}};
        ball.collider = 1;
        wall.collider = 2;
        if (switch_modes) {
            sphere.kinematic = true;
            box.kinematic = !box.kinematic;
        }
        const auto a = s->add_moving({{-1, 0, 0}}, sphere, {ball});
        const auto b = s->add_moving({}, box, {wall});
        if (switch_modes) {
            sphere.kinematic = false;
            box.kinematic = !box.kinematic;
            CHECK(s->set_motion(a, sphere) && s->set_motion(b, box));
        }
        if (previous_mode >= 0) {
            sphere.collision_mode = mode;
            CHECK(s->set_motion(a, sphere));
        }
        CHECK(a && b && s->set_velocity(a, {100, 0, 0}));
        if (target_x != 0) CHECK(s->move_kinematic(b, {{target_x, 0, 0}}));
        CHECK(s->step(0.02f));
        const auto reports = s->take_contacts();
        if (expected_x < 0) {
            CHECK(reports.size() == 1 && !reports.front().lost && !reports.front().contacts.empty());
        } else {
            CHECK(reports.empty());
        }
        CHECK(near(s->pose(a)->position.x, expected_x));
        CHECK(near(s->velocity(a)->linear.x, expected_vx));
    };
    constexpr int discrete = 0, continuous = 1, dynamic = 2, speculative = 3;
    check(dynamic, discrete, Motion::Dynamic, -0.15f, 50);
    check(dynamic, discrete, Motion::Kinematic, -0.15f, 0);
    check(dynamic, speculative, Motion::Kinematic, -0.15f, 0);
    check(dynamic, speculative, Motion::Kinematic, -0.32f, -25, -0.5f);
    check(continuous, speculative, Motion::Dynamic, -0.15f, 50);
    check(continuous, speculative, Motion::Kinematic, -0.15f, 0);
    check(continuous, continuous, Motion::Kinematic, -0.15f, 0);  // falls back to speculative
    check(continuous, discrete, Motion::Kinematic, 1, 100);
    check(continuous, continuous, Motion::Dynamic, 1, 100);
    check(discrete, speculative, Motion::Kinematic, 1, 100);
    // The shape pair filter follows both directions of a CCD-only edit.
    check(dynamic, discrete, Motion::Dynamic, -0.15f, 50, 0, false, discrete);
    check(discrete, discrete, Motion::Dynamic, 1, 100, 0, false, dynamic);
    // Release restores sweep CCD on the sphere. The target filter must follow its own change.
    check(dynamic, discrete, Motion::Dynamic, -0.15f, 50, 0, true);
    check(continuous, continuous, Motion::Kinematic, -0.15f, 0, 0, true);
    check(continuous, continuous, Motion::Dynamic, 1, 100, 0, true);
}

void queries() {
    auto s = Scene::create();
    CHECK(s);
    const BodyId box = s->add({unit, {{0, 0, 0}}, Motion::Static, 1, 31, 0});
    const BodyId capsule = s->add({Capsule{0.25f, 0.75f}, {{0, 2, 0}}, Motion::Kinematic});
    CHECK(box && capsule);
    const Vector3 origin{0, 5, 0};
    auto hit = s->raycast(origin, down, 10);
    CHECK(hit && hit->body == capsule && near(hit->distance, 2));
    CHECK(near(hit->point.y, 3) && near(hit->normal.y, 1));
    CHECK(!s->raycast(origin, down, 1.9f));
    CHECK(!s->raycast(origin, down, 10, 0));
    hit = s->raycast(origin, down, 10, high_bit);
    CHECK(hit && hit->body == box && near(hit->distance, 4.5f));
    hit = s->sweep(Capsule{0.25f, 0.75f}, {origin}, down, 5, high_bit);
    CHECK(hit && hit->body == box && near(hit->distance, 3.5f));
    CHECK(!s->sweep(Sphere{1}, {origin}, down, 10, 0));
    hit = s->sweep(Sphere{0.25f}, {}, down, 1);
    CHECK(hit && hit->body == box && hit->distance == 0);
    CHECK(s->overlap(Sphere{1}, {}, 0).empty());
    CHECK(s->overlap(Sphere{2}, {}, high_bit) == std::vector<BodyId>{box});
    CHECK(s->overlap(Sphere{0.2f}, {{0, 3, 0}}) == std::vector<BodyId>{capsule});

    // Turn the capsule horizontal, and move it before the next simulation tick.
    constexpr float h = 0.70710678f;
    CHECK(s->move_kinematic(capsule, {{4, 2, 0}, {0, 0, h, h}}));
    CHECK(near(s->pose(capsule)->position.x, 0));
    CHECK(s->step(dt));
    CHECK(near(s->pose(capsule)->position.x, 4));
    CHECK(near(std::abs(s->pose(capsule)->rotation.z), h));
    CHECK(s->overlap(Sphere{0.1f}, {{4.9f, 2, 0}}) == std::vector<BodyId>{capsule});
    CHECK(s->overlap(Sphere{0.1f}, {{4, 2.9f, 0}}).empty());
    CHECK(!s->raycast(origin, down, 10, 1));
    CHECK(s->remove(box));
    CHECK(!s->pose(box) && !s->remove(box) && !s->raycast(origin, down, 10));
    const auto replacement = s->add({unit});
    CHECK(replacement && replacement != box && !s->pose(box));
}

void lifetime_and_validation() {
    CHECK(!Scene::create({0, inf, 0}));
    auto first = Scene::create();
    auto second = Scene::create({0, 0, 0});
    CHECK(first && second);
    CHECK(first->add({unit}));
    CHECK(second->overlap(unit, {}).empty());
    first.reset();
    CHECK(!second->add({Box{{1, -1, 1}}}));
    CHECK(!second->add({Sphere{0}}));
    CHECK(!second->add({Capsule{1, inf}}));
    CHECK(!second->add({unit, {{0, 0, 0}, {0, 0, 0, 0}}}));
    CHECK(!second->add({unit, {}, Motion::Dynamic, 0}));
    CHECK(!second->add({unit, {}, Motion::Static, 1, 32}));
    CHECK(!second->step(0) && !second->step(-1) && !second->step(inf));
    const auto id = second->add({unit, {}, Motion::Dynamic});
    CHECK(id && !second->move_kinematic(id, {}));
    CHECK(!second->set_velocity(no_body, {}) && !second->set_velocity(id, {inf, 0, 0}));
    CHECK(second->set_velocity(id, {3, 0, 0}));
    CHECK(second->step(dt) && near(second->pose(id)->position.x, 3 * dt));
    CHECK(second->set_gravity({0, -12, 0}) && !second->set_gravity({0, inf, 0}));
    CHECK(second->step(dt) && near(second->pose(id)->position.y, -12 * dt * dt, 0.0001f));
    CHECK(!second->raycast({0, 1, 0}, {}, 2));
    CHECK(!second->raycast({0, 1, 0}, down, -1));
    CHECK(!second->sweep(unit, {{0, 2, 0}}, {0, -inf, 0}, 10));
}

void many_bodies() {
    auto s = Scene::create();
    CHECK(s && s->add({Box{{20, 1, 20}}, {{0, -1, 0}}, Motion::Static, 1, 1}));
    std::vector<BodyId> bodies;
    for (int i = 0; i < 128; ++i) {
        const auto id = s->add({unit, {{float(i % 16) * 2 - 15, 3, float(i / 16) * 2 - 7}}, Motion::Dynamic});
        CHECK(id);
        bodies.push_back(id);
    }
    for (int i = 0; i < 120; ++i) CHECK(s->step(dt));
    for (auto id : bodies) CHECK(near(s->pose(id)->position.y, 0.5f, 0.02f));
    // More than one query callback buffer. Order is unspecified, membership must be exact.
    auto ids = s->overlap(Box{{18, 1, 9}}, {}, 1);
    std::sort(ids.begin(), ids.end());
    CHECK(ids == bodies);
}

void multi_queries() {
    auto scene = Scene::create();
    CHECK(scene);
    std::vector<BodyId> expected;
    // One containing shape and more than two full batches of subsequent hits.
    for (int i = 0; i <= 37; ++i) {
        auto id = scene->add({unit, {{float(i * 2), 0, 0}}});
        CHECK(id);
        if (i) expected.push_back(id);
    }
    CHECK(scene->add({unit, {{1, 0, 0}}, Motion::Static, 1, 1}));
    std::vector<BodyId> found;
    auto collect = [](void* ctx, const Hit& hit) {
        static_cast<std::vector<BodyId>*>(ctx)->push_back(hit.body);
        return true;
    };
    scene->raycast_all({}, {2,0,0}, 80, 1, InitialOverlap::Exclude, collect, &found);
    std::sort(found.begin(), found.end());
    CHECK(found == expected);
    found.clear();
    scene->sweep_all(Sphere{0.25f}, {}, {2,0,0}, 80, 1, InitialOverlap::Exclude, collect, &found);
    std::sort(found.begin(), found.end());
    CHECK(found == expected);
    int count = 0;
    scene->sweep_all(Sphere{0.25f}, {}, {1,0,0}, 80, 1, InitialOverlap::Exclude,
                     [](void* ctx, const Hit&) { return ++*static_cast<int*>(ctx) < 3; }, &count);
    CHECK(count == 3);
    found.clear();
    scene->overlap_all(Sphere{100}, {}, 0, collect, &found);
    CHECK(found.empty());
}

void controller_motion() {
    auto s = Scene::create();
    CHECK(s);
    const auto floor = s->add({Box{{10, 0.5f, 10}}, {{0, -0.5f, 0}}});
    CHECK(floor && s->add({Box{{0.05f, 5, 10}}, {{2.05f, 2, 0}}}));
    CHECK(s->add({Box{{10, 0.5f, 10}}, {{0, 5.5f, 0}}}));
    CapsuleController c{{0, 3, 0}, 0.3f, 1.8f, 0.08f};
    const auto id = s->add_controller(c);
    CHECK(id != no_controller && near(s->controller_position(id)->y, 3));

    // Proxies are not bodies, even before the first simulation step.
    CHECK(!s->raycast({-1, 3, 0}, {1, 0, 0}, 2));
    CHECK(!s->sweep(Sphere{0.1f}, {{-1, 3, 0}}, {1, 0, 0}, 2));
    CHECK(s->overlap(unit, {c.position}).empty());

    auto m = s->move_controller(id, {0, -10, 0}, dt);
    CHECK(m && m->flags == ControllerMove::Below && m->grounded());
    CHECK(near(m->position.y, 0.98f) && near(s->controller_position(id)->y, 0.98f));
    // Sweep past a thin wall in one move, preserving the tangential component.
    m = s->move_controller(id, {8, -0.1f, 2}, dt);
    CHECK(m && m->flags == (ControllerMove::Sides | ControllerMove::Below));
    CHECK(near(m->position.x, 1.62f, 0.01f) && near(m->position.z, 2, 0.01f));
    CHECK(s->step(dt) && near(s->controller_position(id)->y, 0.98f));
    CHECK(s->overlap(Sphere{0.1f}, {m->position}).empty());
    m = s->move_controller(id, {0, 10, 0}, dt);
    CHECK(m && m->flags == ControllerMove::Above && !m->grounded() && near(m->position.y, 4.02f));
    CHECK(s->move_controller(id, {0, -10, 0}, dt)->grounded());
    CHECK(s->remove(floor));
    m = s->move_controller(id, down, dt);
    CHECK(m && !m->grounded() && m->position.y < 0);
}

void controller_masks() {
    auto s = Scene::create();
    CHECK(s);
    CapsuleController c;
    c.layer = 31;
    c.collision_mask = 1;
    const auto id = s->add_controller(c);
    CHECK(id != no_controller);
    // Rejected first by the body, then by the moving controller.
    CHECK(s->add({unit, {{2, 0, 0}}, Motion::Static, 1, 0, ~high_bit}));
    CHECK(s->add({unit, {{4, 0, 0}}, Motion::Kinematic, 1, 1, high_bit}));
    CHECK(s->add({unit, {{6, 0, 0}}, Motion::Dynamic, 1, 0, high_bit}));
    auto m = s->move_controller(id, {10, 0, 0}, dt);
    CHECK(m && m->flags == ControllerMove::Sides && near(m->position.x, 4.95f));

    // Other controllers take a separate filtering path and move immediately too.
    CapsuleController other{{4.95f, 0, 2}};
    other.collision_mask = 0;
    CHECK(s->add_controller(other) != no_controller);
    other.position.z = 3.5f;
    other.layer = 1;
    other.collision_mask = high_bit;
    CHECK(s->add_controller(other) != no_controller);
    other.position = {0, 0, 5};
    other.layer = 0;
    const auto blocker = s->add_controller(other);
    CHECK(blocker != no_controller);
    CHECK(s->move_controller(blocker, {4.95f, 0, 0}, dt)->flags == 0);
    m = s->move_controller(id, {0, 0, 10}, dt);
    CHECK(m && m->flags == ControllerMove::Sides && near(m->position.z, 3.95f));
    CHECK(s->remove_controller(blocker));
    m = s->move_controller(id, {0, 0, 3}, dt);
    CHECK(m && !m->flags && near(m->position.z, 6.95f));
}

void controller_proxy_masks() {
    auto s = Scene::create();
    CHECK(s);
    CapsuleController c;
    c.layer = 31;
    c.collision_mask = 1;
    CHECK(s->add_controller(c) != no_controller);
    c.position.x = 3;
    c.collision_mask = 0;
    const auto ghost = s->add_controller(c);
    CHECK(ghost != no_controller);
    const auto a = s->add({unit, {{0, 2, 0}}, Motion::Dynamic, 1, 0, high_bit});
    const auto b = s->add({unit, {{3, 2, 0}}, Motion::Dynamic, 1, 0, high_bit});
    CHECK(a && b);
    for (int i = 0; i < 50; ++i) CHECK(s->step(dt));
    CHECK(s->pose(a)->position.y > 1 && s->pose(b)->position.y < -1);
    CHECK(s->move_controller(ghost, down, dt)->flags == 0);
}

Vector3 climb_step(float step_offset) {
    auto s = Scene::create();
    CHECK(s && s->add({Box{{10, 0.5f, 10}}, {{0, -0.5f, 0}}}));
    CHECK(s->add({Box{{2, 0.2f, 2}}, {{3, 0.2f, 0}}}));
    CapsuleController c{{0, 2, 0}, 0.25f};
    c.step_offset = step_offset;
    const auto id = s->add_controller(c);
    CHECK(id != no_controller && s->move_controller(id, down, dt)->grounded());
    for (int i = 0; i < 15; ++i) CHECK(s->move_controller(id, {0.1f, -0.05f, 0}, dt));
    return *s->controller_position(id);
}

Vector3 climb_ramp(float limit) {
    auto s = Scene::create();
    // A 30 degree incline whose top face passes through the origin.
    CHECK(s && s->add({Box{{5, 0.5f, 2}}, {{0.25f, -0.433013f, 0}, {0, 0, 0.258819f, 0.965926f}}}));
    CapsuleController c{{0, 2, 0}};
    c.slope_limit_degrees = limit;
    const auto id = s->add_controller(c);
    CHECK(id != no_controller && s->move_controller(id, down, dt));
    for (int i = 0; i < 15; ++i) CHECK(s->move_controller(id, {0.1f, -0.05f, 0}, dt));
    return *s->controller_position(id);
}

void controller_climbing() {
    auto climbed = climb_step(0.5f);
    auto blocked = climb_step(0);
    CHECK(climbed.x > 1.4f && near(climbed.y, 1.45f));
    CHECK(blocked.x < 1 && near(blocked.y, 1.05f));
    climbed = climb_ramp(45);
    blocked = climb_ramp(20);
    CHECK(climbed.x > 1 && climbed.y > 1.6f);
    CHECK(blocked.x < 0.2f && blocked.y < 1.3f);

    // Tight boundary around the 30-degree ramp verifies detmath::cos(slope_limit_degrees * pi / 180).
    auto just_above = climb_ramp(31);
    auto just_below = climb_ramp(29);
    CHECK(just_above.x > 1 && just_above.y > 1.6f);
    CHECK(just_below.x < 0.2f && just_below.y < 1.3f);

    // 0 degrees blocks the 30-degree ramp (cos(0) == 1) while still walking across a flat floor.
    auto zero_ramp = climb_ramp(0);
    CHECK(zero_ramp.x < 0.2f && zero_ramp.y < 1.3f);
    {
        auto s = Scene::create();
        CHECK(s && s->add({Box{{10, 0.5f, 10}}, {{0, -0.5f, 0}}}));
        CapsuleController c{{0, 2, 0}};
        c.slope_limit_degrees = 0;
        const auto id = s->add_controller(c);
        CHECK(id != no_controller && s->move_controller(id, down, dt)->grounded());
        for (int i = 0; i < 10; ++i) CHECK(s->move_controller(id, {0.1f, -0.05f, 0}, dt));
        CHECK(near(s->controller_position(id)->x, 1.0f, 0.02f));
    }

    // 90 degrees sets PhysX slopeLimit = 0 (slope checks disabled), climbing a 60-degree ramp
    // that blocks a 45-degree slope limit.
    auto climb_steep = [](float limit) {
        auto s = Scene::create();
        // A 60-degree incline (half-angle 30 deg: sin=0.5, cos=0.8660254) whose top face passes through origin.
        CHECK(s && s->add({Box{{5, 0.5f, 2}}, {{0.4330127f, -0.25f, 0}, {0, 0, 0.5f, 0.8660254f}}}));
        CapsuleController c{{0, 2, 0}};
        c.slope_limit_degrees = limit;
        const auto id = s->add_controller(c);
        CHECK(id != no_controller && s->move_controller(id, down, dt));
        for (int i = 0; i < 15; ++i) CHECK(s->move_controller(id, {0.1f, -0.05f, 0}, dt));
        return *s->controller_position(id);
    };
    auto steep_blocked = climb_steep(45);
    auto steep_90 = climb_steep(90);
    CHECK(steep_blocked.x < 0.2f);
    CHECK(steep_90.x > 0.8f && steep_90.y > 2.0f);
}

void controller_lifetime() {
    auto a = Scene::create();
    auto b = Scene::create();
    CHECK(a && b);
    const auto first = a->add_controller({});
    const auto id = b->add_controller({});
    CHECK(first != no_controller && id != no_controller);
    CHECK(a->move_controller(first, {1, 0, 0}, dt)->flags == 0);
    a.reset();
    CHECK(near(b->controller_position(id)->x, 0));
    CHECK(!b->move_controller(id, {inf, 0, 0}, dt));
    CHECK(!b->move_controller(id, down, 0) && !b->move_controller(id, down, inf));
    CHECK(!b->move_controller(id, down, dt, -1));
    CHECK(near(b->move_controller(id, {0, 0.01f, 0}, dt, 0.02f)->position.y, 0));
    CHECK(near(b->move_controller(id, down, dt)->position.y, -3));
    CHECK(b->remove_controller(id) && !b->remove_controller(id));
    CHECK(!b->controller_position(id) && !b->move_controller(id, down, dt));
    const auto replacement = b->add_controller({});
    CHECK(replacement != no_controller && replacement != id);
    CHECK(b->add_controller({{}, 0}) == no_controller);
    CHECK(b->add_controller({{}, 1, 2}) == no_controller);
    CHECK(b->add_controller({{}, 1, inf}) == no_controller);
    CHECK(b->add_controller({{}, 0.5f, 2, 0}) == no_controller);
    CHECK(b->add_controller({{}, 0.5f, 2, 0.1f, 3}) == no_controller);
    CHECK(b->add_controller({{}, 0.5f, 2, 0.1f, 0, 91}) == no_controller);
    CHECK(b->add_controller({{}, 0.5f, 2, 0.1f, 0, 90, 32}) == no_controller);
}

void ignore_collision() {
    auto s = Scene::create({0, 0, 0});
    CHECK(s);
    // Symmetric pair ignore registered before actors exist (coincident dynamic spheres).
    s->set_ignore_collision(10, 11, true);
    s->set_ignore_collision(10, 10, true);
    s->set_ignore_collision(0, 10, true);
    CHECK(s->is_collision_ignored(10, 11) && s->is_collision_ignored(11, 10));
    CHECK(!s->is_collision_ignored(10, 10) && !s->is_collision_ignored(0, 10));

    const auto a = s->add({Sphere{0.5f}, {{0, 0, 0}}, Motion::Dynamic, 1, 0, ~0u, 10});
    const auto b = s->add({Sphere{0.5f}, {{0, 0, 0}}, Motion::Dynamic, 1, 0, ~0u, 11});
    const auto c = s->add({Sphere{0.5f}, {{0.2f, 0, 0}}, Motion::Dynamic, 1, 0, ~0u, 12});
    CHECK(a && b && c);
    // Ignore (10, 12) and (11, 12) too so all three overlap cleanly.
    s->set_ignore_collision(10, 12, true);
    s->set_ignore_collision(11, 12, true);
    for (int i = 0; i < 5; ++i) {
        CHECK(s->step(dt));
        CHECK(s->take_contacts().empty());
    }
    CHECK(near(s->pose(a)->position.x, 0) && near(s->pose(b)->position.x, 0) && near(s->pose(c)->position.x, 0.2f));

    // Re-enabling (10, 12) while (10, 11) remains ignored separates a and c while b stays unaffected.
    s->set_ignore_collision(10, 12, false);
    CHECK(!s->is_collision_ignored(10, 12) && s->is_collision_ignored(10, 11));
    bool saw_ac = false;
    for (int i = 0; i < 5; ++i) {
        CHECK(s->step(dt));
        for (const auto& r : s->take_contacts()) {
            const bool is_ac = (r.first == 10 && r.second == 12) || (r.first == 12 && r.second == 10);
            CHECK(is_ac);
            if (!r.lost) saw_ac = true;
        }
    }
    CHECK(saw_ac && s->pose(c)->position.x > 0.3f && near(s->pose(b)->position.x, 0));

    // Trigger pair ignore and restore.
    const auto trig = s->add({unit, {{20, 0, 0}}, Motion::Static, 1, 0, ~0u, 20, true});
    const auto vis = s->add({unit, {{20, 0, 0}}, Motion::Dynamic, 1, 0, ~0u, 21, false});
    CHECK(trig && vis);
    s->set_ignore_collision(20, 21, true);
    CHECK(s->step(dt) && s->trigger_pairs().empty());
    s->set_ignore_collision(20, 21, false);
    CHECK(s->step(dt) && s->trigger_pairs() == (std::vector<TriggerPair>{{20, 21}}));
    s->set_ignore_collision(20, 21, true);
    CHECK(s->step(dt) && s->trigger_pairs().empty());

    // CharacterController vs static box and vs CharacterController.
    const auto wall = s->add({Box{{0.5f, 2, 2}}, {{42, 0, 0}}, Motion::Static, 1, 0, ~0u, 30});
    CapsuleController cc_desc{{40, 0, 0}};
    cc_desc.collider = 31;
    const auto cc1 = s->add_controller(cc_desc);
    cc_desc.position = {40, 0, 2};
    cc_desc.collider = 32;
    const auto cc2 = s->add_controller(cc_desc);
    CHECK(wall && cc1 != no_controller && cc2 != no_controller);
    s->set_ignore_collision(31, 30, true);
    auto m = s->move_controller(cc1, {4, 0, 0}, dt);
    CHECK(m && m->flags == 0 && near(m->position.x, 44));
    s->set_ignore_collision(31, 30, false);
    m = s->move_controller(cc1, {-4, 0, 0}, dt);
    CHECK(m && (m->flags & ControllerMove::Sides) && m->position.x > 42.5f);
    s->set_ignore_collision(31, 32, true);
    s->clear_ignored_collisions(32);
    CHECK(!s->is_collision_ignored(31, 32));
}

void trigger_listen_and_fast_overlap() {
    auto s = Scene::create({0, 0, 0});
    CHECK(s);
    // 1. Both trigger_listen == false -> skipped by trigger_pairs().
    Body st_trig{Box{{1, 1, 1}}, {{0, 0, 0}, {0, 0.3826834f, 0, 0.9238795f}}, Motion::Static, 1, 0, ~0u, 100, true};
    st_trig.trigger_listen = false;
    const auto st_id = s->add(st_trig);
    CHECK(st_id != no_body);

    // Kinematic actor with an offset-local-center box (tests scenter == dpose.p interior fast-accept on rotated box).
    Dynamics kd;
    kd.kinematic = true;
    Attachment att{Box{{0.25f, 0.25f, 0.25f}}, {{0.5f, 0, 0}}, 0, ~0u, 101, false};
    att.trigger_listen = false;
    const auto dy_id = s->add_moving({{-0.4f, 0, 0}, {0, 0, 0.258819f, 0.9659258f}}, kd, {att});
    CHECK(dy_id != no_body);

    CHECK(s->trigger_pairs().empty());
    // trigger_pairs_for_actor still discovers the physical overlap for mid-overlap seeding.
    CHECK(s->trigger_pairs_for_actor(st_id) == (std::vector<TriggerPair>{{100, 101}}));
    CHECK(s->trigger_pairs_for_actor(dy_id) == (std::vector<TriggerPair>{{100, 101}}));

    // Enabling trigger_listen on the shape immediately exposes the pair in trigger_pairs().
    s->set_trigger_listen_shape(dy_id, 101, true);
    CHECK(s->trigger_pairs() == (std::vector<TriggerPair>{{100, 101}}));

    // Move dynamic box cleanly outside rotated box (conservative OBB face-axis reject path).
    CHECK(s->set_pose(dy_id, {{1.8f, 0, 0}, {0, 0, 0.258819f, 0.9659258f}}));
    CHECK(s->trigger_pairs().empty());

    // Disable dynamic listener and enable static trigger listener -> still reports when overlapping.
    s->set_trigger_listen_shape(dy_id, 101, false);
    s->set_trigger_listen(st_id, true);
    CHECK(s->set_pose(dy_id, {{-0.4f, 0, 0}, {0, 0, 0.258819f, 0.9659258f}}));
    CHECK(s->trigger_pairs() == (std::vector<TriggerPair>{{100, 101}}));

    // 2. Capsule static trigger fast path (inside & outside).
    Body cap_trig{Capsule{0.5f, 1.0f}, {{10, 0, 0}}, Motion::Static, 1, 0, ~0u, 102, true};
    cap_trig.trigger_listen = true;
    const auto cap_id = s->add(cap_trig);
    CHECK(cap_id != no_body);
    CHECK(s->set_pose(dy_id, {{9.5f, 0, 0}}));  // world shape center = (10, 0, 0), inside capsule
    CHECK(s->trigger_pairs() == (std::vector<TriggerPair>{{101, 102}}));
    CHECK(s->set_pose(dy_id, {{12.5f, 0, 0}}));  // world shape center = (13, 0, 0), outside capsule
    CHECK(s->trigger_pairs().empty());

    // 3. CharacterController listener toggle + direct cached trigger query.
    Body silent_box{Box{{1, 1, 1}}, {{20, 0, 0}}, Motion::Static, 1, 0, ~0u, 103, true};
    silent_box.trigger_listen = false;
    CHECK(s->add(silent_box) != no_body);
    CapsuleController cc{{20, 0, 0}};
    cc.collider = 104;
    cc.trigger_listen = false;
    const auto cid = s->add_controller(cc);
    CHECK(cid != no_controller);
    CHECK(s->trigger_pairs().empty());
    CHECK(s->trigger_pairs_for_controller(cid) == (std::vector<TriggerPair>{{103, 104}}));
    s->set_controller_trigger_listen(cid, true);
    CHECK(s->trigger_pairs() == (std::vector<TriggerPair>{{103, 104}}));
}

void worker_pool_fanout_and_nested() {
    // Verify 0-worker inline execution, multi-worker fan-out, deeply nested sub-task submission,
    // main-thread cooperative draining, and clean repeated start/shutdown cycles.
    for (uint32_t workers : {0u, 1u, 2u, 4u}) {
        WorkerPool pool;
        CHECK(pool.start(workers) == workers);
        CHECK(pool.worker_count() == workers);

        // Repeat multiple steps to catch any stale step_done_ / ring-buffer wrap issues.
        for (int round = 0; round < 8; ++round) {
            constexpr int kRoots = 16;
            constexpr int kMid = 8;
            constexpr int kLeaves = 4;
            constexpr int kExpectedTotal = kRoots + kRoots * kMid + kRoots * kMid * kLeaves;

            struct LeafTask {
                WorkerPool* pool;
                std::atomic<int>* remaining;
                std::atomic<int>* executed;
            };
            struct MidTask {
                WorkerPool* pool;
                std::atomic<int>* remaining;
                std::atomic<int>* executed;
                LeafTask* leaves;
            };
            struct RootTask {
                WorkerPool* pool;
                std::atomic<int>* remaining;
                std::atomic<int>* executed;
                MidTask* mids;
            };

            std::atomic<int> remaining{kExpectedTotal};
            std::atomic<int> executed{0};
            std::vector<LeafTask> leaves(kRoots * kMid * kLeaves);
            std::vector<MidTask> mids(kRoots * kMid);
            std::vector<RootTask> roots(kRoots);

            for (int r = 0; r < kRoots; ++r) {
                roots[r] = {&pool, &remaining, &executed, &mids[r * kMid]};
                for (int m = 0; m < kMid; ++m) {
                    const int mid_idx = r * kMid + m;
                    mids[mid_idx] = {&pool, &remaining, &executed, &leaves[mid_idx * kLeaves]};
                    for (int l = 0; l < kLeaves; ++l) {
                        leaves[mid_idx * kLeaves + l] = {&pool, &remaining, &executed};
                    }
                }
            }

            pool.begin_step();
            for (int r = 0; r < kRoots; ++r) {
                pool.submit(&roots[r], [](void* rp) {
                    auto* rt = static_cast<RootTask*>(rp);
                    rt->executed->fetch_add(1, std::memory_order_relaxed);
                    for (int m = 0; m < kMid; ++m) {
                        rt->pool->submit(&rt->mids[m], [](void* mp) {
                            auto* mt = static_cast<MidTask*>(mp);
                            mt->executed->fetch_add(1, std::memory_order_relaxed);
                            for (int l = 0; l < kLeaves; ++l) {
                                mt->pool->submit(&mt->leaves[l], [](void* lp) {
                                    auto* lt = static_cast<LeafTask*>(lp);
                                    lt->executed->fetch_add(1, std::memory_order_relaxed);
                                    if (lt->remaining->fetch_sub(1, std::memory_order_acq_rel) == 1)
                                        lt->pool->signal_step_done();
                                });
                            }
                            if (mt->remaining->fetch_sub(1, std::memory_order_acq_rel) == 1)
                                mt->pool->signal_step_done();
                        });
                    }
                    if (rt->remaining->fetch_sub(1, std::memory_order_acq_rel) == 1) rt->pool->signal_step_done();
                });
            }
            pool.help_until_step_done();
            CHECK(remaining.load(std::memory_order_acquire) == 0);
            CHECK(executed.load(std::memory_order_acquire) == kExpectedTotal);
        }
        pool.shutdown();
        CHECK(pool.worker_count() == 0);
    }
}

void multithreaded_scene_simulation() {
#ifndef __vita__
    // Default on PC is single-threaded (0 workers) unless RADICAL_PHYSICS_WORKERS overrides it.
    if (!std::getenv("RADICAL_PHYSICS_WORKERS")) {
        auto default_scene = Scene::create();
        CHECK(default_scene && default_scene->worker_count() == 0);
    }
#endif
    auto s = Scene::create({0, -9.81f, 0}, kDefaultContactOffset, kDefaultBounceThreshold, 2);
    CHECK(s && s->worker_count() == 2);

    const BodyId floor = s->add({Box{{30, 0.5f, 30}}, {{0, -0.5f, 0}}, Motion::Static, 1, 0, ~0u, 1});
    const BodyId trigger = s->add({Box{{30, 1.0f, 30}}, {{0, 1.0f, 0}}, Motion::Static, 1, 0, ~0u, 2, true});
    CHECK(floor && trigger);

    std::vector<BodyId> balls;
    balls.reserve(32);
    for (int i = 0; i < 32; ++i) {
        const float x = float(i % 8) * 1.5f - 5.25f;
        const float z = float(i / 8) * 1.5f - 2.25f;
        const float y = 2.0f + float(i % 3) * 1.2f;
        const BodyId id = s->add({Sphere{0.4f}, {{x, y, z}}, Motion::Dynamic, 1.0f, 0, ~0u, uint32_t(10 + i)});
        CHECK(id != no_body);
        balls.push_back(id);
    }

    // Also attach a small joint pair to exercise multi-threaded solver constraints.
    const BodyId anchor = s->add({Sphere{0.25f}, {{15, 4, 0}}, Motion::Kinematic, 1, 0, ~0u, 90});
    const BodyId bob = s->add({Sphere{0.25f}, {{15, 2, 0}}, Motion::Dynamic, 1, 0, ~0u, 91});
    CHECK(anchor && bob);
    CharacterConstraint jc;
    jc.anchor = {0, 1, 0};
    jc.connected_anchor = {0, -1, 0};
    CHECK(s->add_character_joint(bob, anchor, {0, 0, 0, 1}, jc) != no_joint);

    bool saw_contact = false;
    bool saw_active = false;
    for (int step = 0; step < 90; ++step) {
        CHECK(s->step(dt));
        if (!s->step_active_bodies().empty()) saw_active = true;
        for (const auto& r : s->take_contacts()) {
            if (!r.contacts.empty()) saw_contact = true;
        }
    }
    CHECK(saw_contact && saw_active);
    for (BodyId id : balls) {
        auto p = s->pose(id);
        CHECK(p && p->position.y > 0.25f && p->position.y < 1.5f);
    }
    auto bob_p = s->pose(bob);
    CHECK(bob_p && bob_p->position.y > 1.0f);
    auto pairs = s->trigger_pairs();
    CHECK(pairs.size() >= 32);
    // Clean teardown joins all worker threads cleanly.
    s.reset();
}

void cooked_triangle_mesh_sharing_and_negative_scale() {
    auto s = Scene::create({0, -10, 0});
    CHECK(s && s->triangle_mesh_cook_count_for_test() == 0);

    // Tilted ramp: v0=(0,0,0), v1=(0,0,2), v2=(2,2,0) -> local normal (-1, +1, 0) / sqrt(2),
    // plus flat deck: v3=(2,2,0), v4=(2,2,2), v5=(4,2,0) -> local normal (0, +1, 0).
    TriangleMesh ramp;
    ramp.vertices = {{0, 0, 0}, {0, 0, 2}, {2, 2, 0}, {2, 2, 2}, {4, 2, 0}, {4, 2, 2}};
    ramp.indices = {0, 1, 2, 1, 3, 2, 2, 3, 4, 3, 5, 4};

    auto cooked = s->cook_triangle_mesh(ramp);
    CHECK(cooked && s->triangle_mesh_cook_count_for_test() == 1);

    // Cooked mesh keeps the SDK alive independently of its original scene.
    s.reset();
    s = Scene::create({0, -10, 0});
    CHECK(s && s->triangle_mesh_cook_count_for_test() == 0);

    // Invalid scales are rejected cleanly.
    CHECK(!s->add_static_mesh(cooked, {0, 1, 1}, {}, 0, ~0u, 1));
    CHECK(!s->add_static_mesh(cooked, {1e-7f, 1, 1}, {}, 0, ~0u, 1));
    CHECK(!s->add_static_mesh(cooked, {2e6f, 1, 1}, {}, 0, ~0u, 1));
    CHECK(!s->add_static_mesh(cooked, {inf, 1, 1}, {}, 0, ~0u, 1));

    // Attach 5 static instances with different scales (positive, non-uniform, 1/2/3 negative axes)
    // without any additional cooking.
    const auto unit_id = s->add_static_mesh(cooked, {1, 1, 1}, {{0, 0, 0}}, 0, ~0u, 10);
    const auto scaled_id = s->add_static_mesh(cooked, {2, 1.5f, 3}, {{20, 0, 0}}, 0, ~0u, 11);
    const auto neg_x_id = s->add_static_mesh(cooked, {-2, 1, 1}, {{50, 0, 0}}, 0, ~0u, 12);
    const auto neg_xy_id = s->add_static_mesh(cooked, {-1, -1, 1}, {{80, 0, 0}}, 0, ~0u, 13);
    const auto neg_xyz_id = s->add_static_mesh(cooked, {-1, -1, -1}, {{110, 0, 0}}, 0, ~0u, 14);
    CHECK(unit_id && scaled_id && neg_x_id && neg_xy_id && neg_xyz_id);
    CHECK(s->triangle_mesh_cook_count_for_test() == 0);

    // 1. Unit scale ramp at x=1 -> y=1, normal=(-0.7071, +0.7071, 0); back face culled.
    auto hit = s->raycast({1, 5, 1}, {0, -1, 0}, 10);
    CHECK(hit && hit->body == unit_id && near(hit->point.y, 1.0f) &&
          near(hit->normal.x, -0.70710678f, 0.01f) && near(hit->normal.y, 0.70710678f, 0.01f));
    CHECK(!s->raycast({1, -2, 1}, {0, 1, 0}, 10));

    // 2. Non-uniform (2, 1.5, 3) at x=20+2 -> local x=1, y=1.5, z=3 -> deck at x=20+6, z=3 has y=3.
    hit = s->raycast({26, 8, 3}, {0, -1, 0}, 10);
    CHECK(hit && hit->body == scaled_id && near(hit->point.y, 3.0f) && near(hit->normal.y, 1.0f));
    hit = s->raycast({22, 8, 3}, {0, -1, 0}, 10);
    CHECK(hit && hit->body == scaled_id && near(hit->point.y, 1.5f) && hit->normal.x < -0.5f && hit->normal.y > 0.7f);

    // 3. Mirrored (-2, 1, 1) at x=50: ramp spans x in [46, 50], normal flips X to (+X, +Y).
    //    Local normal (-1, 1, 0) transformed by diag(-0.5, 1, 1)^T = (+0.5, 1, 0) normalized -> (+0.4472, +0.8944, 0).
    hit = s->raycast({48, 5, 1}, {0, -1, 0}, 10);
    CHECK(hit && hit->body == neg_x_id && near(hit->point.y, 1.0f) &&
          near(hit->normal.x, 0.4472136f, 0.01f) && near(hit->normal.y, 0.8944272f, 0.01f));
    CHECK(!s->raycast({48, -2, 1}, {0, 1, 0}, 10));  // back face still culled after mirror
    // Mirrored flat deck at x=44 has y=2, normal=+Y.
    hit = s->raycast({44, 5, 1}, {0, -1, 0}, 10);
    CHECK(hit && hit->body == neg_x_id && near(hit->point.y, 2.0f) && near(hit->normal.y, 1.0f));

    // 4. Double-negative (-1, -1, 1) at x=80 (det > 0): deck at x=77, y=-2 faces DOWN (-Y).
    CHECK(!s->raycast({77, 2, 1}, {0, -1, 0}, 10));  // top is back face
    hit = s->raycast({77, -6, 1}, {0, 1, 0}, 10);
    CHECK(hit && hit->body == neg_xy_id && near(hit->point.y, -2.0f) && near(hit->normal.y, -1.0f));

    // 5. Triple-negative (-1, -1, -1) at x=110 (det < 0): deck at x=107, z=-1, y=-2 faces DOWN (-Y).
    CHECK(!s->raycast({107, 2, -1}, {0, -1, 0}, 10));
    hit = s->raycast({107, -6, -1}, {0, 1, 0}, 10);
    CHECK(hit && hit->body == neg_xyz_id && near(hit->point.y, -2.0f) && near(hit->normal.y, -1.0f));

    // 6. Sweeps (sphere/capsule/box) and overlaps (sphere/box) against mirrored cached mesh (neg_x_id).
    auto sw = s->sweep(Sphere{0.25f}, {{48, 5, 1}}, {0, -1, 0}, 10);
    CHECK(sw && sw->body == neg_x_id && sw->collider == 12 && sw->normal.x > 0.4f && sw->normal.y > 0.8f);
    sw = s->sweep(Capsule{0.25f, 0.5f}, {{44, 5, 1}}, {0, -1, 0}, 10);
    CHECK(sw && sw->body == neg_x_id && near(sw->distance, 2.25f, 0.02f) && near(sw->normal.y, 1.0f));
    sw = s->sweep(Box{{0.5f, 0.5f, 0.5f}}, {{44, 5, 1}}, {0, -1, 0}, 10);
    CHECK(sw && sw->body == neg_x_id && near(sw->distance, 2.5f, 0.02f) && near(sw->normal.y, 1.0f));
    CHECK(s->overlap(Sphere{0.4f}, {{44, 2.2f, 1}}) == std::vector<BodyId>{neg_x_id});
    CHECK(s->overlap(Sphere{0.4f}, {{44, 3.0f, 1}}).empty());
    CHECK(s->overlap(Box{{0.5f, 0.5f, 0.5f}}, {{48, 1.0f, 1}}) == std::vector<BodyId>{neg_x_id});
    CHECK(s->overlap(Box{{0.5f, 0.5f, 0.5f}}, {{48, 3.5f, 1}}).empty());

    // 7. Dynamic sphere + CharacterController collide with mirrored deck (neg_x_id at x=44, y=2).
    const auto ball = s->add({Sphere{0.25f}, {{44, 3.5f, 1}}, Motion::Dynamic, 1, 0, ~0u, 20});
    CHECK(ball);
    for (int i = 0; i < 90; ++i) CHECK(s->step(dt));
    CHECK(near(s->pose(ball)->position.y, 2.25f, 0.03f));

    CapsuleController cc{{45, 4, 1}};
    const auto cid = s->add_controller(cc);
    CHECK(cid != no_controller && s->move_controller(cid, {0, -5, 0}, dt)->grounded());
    CHECK(near(s->controller_position(cid)->y, 3.05f, 0.02f));
}

void worker_pool_vita_affinity_and_inline_bypass() {
    // Vita worker affinity puts worker 0 on Core 2 (keeping Core 1 isolated for Realtime audio)
    // and only spills an explicitly requested second worker onto Core 1.
    CHECK(WorkerPool::vita_worker_affinity(0) == WorkerPool::kVitaCpuMaskUser2);
    CHECK(WorkerPool::vita_worker_affinity(1) == WorkerPool::kVitaCpuMaskUser1);
    // Vita worker priority matches NativeThread::Priority::Low (current + 8, clamped to [64, 191]).
    CHECK(WorkerPool::vita_worker_priority(160) == 168);
    CHECK(WorkerPool::vita_worker_priority(188) == 191);
    CHECK(WorkerPool::vita_worker_priority(64) == 72);
    CHECK(WorkerPool::vita_worker_priority(0) == WorkerPool::kVitaDefaultPriority);

    // Light or mostly-sleeping scenes (<12 awake non-kinematic dynamic bodies) bypass mutex/condvar
    // worker submission and run inline even when background workers exist, then transition seamlessly
    // to parallel execution once >=12 dynamic bodies are awake (including via set_motion kinematic
    // toggles or set_sleeping wakeups), and return to inline when bodies sleep, turn kinematic, or
    // are removed.
    for (int workers : {1, 2}) {
        auto s = Scene::create({0, -9.81f, 0}, kDefaultContactOffset, kDefaultBounceThreshold, workers);
        CHECK(s && s->worker_count() == uint32_t(workers));
        CHECK(s->add({Box{{40, 0.5f, 40}}, {{0, -0.5f, 0}}, Motion::Static, 1, 0, ~0u, 1}));

        // Kinematic bodies alone plus 11 awake dynamic bodies stay on the inline fast path.
        for (int k = 0; k < 6; ++k) {
            CHECK(s->add({unit, {{float(k) * 3.f - 7.5f, 10, 0}}, Motion::Kinematic, 1, 0, ~0u, uint32_t(10 + k)}));
        }
        std::vector<BodyId> dyn;
        for (int i = 0; i < 11; ++i) {
            const float x = float(i % 6) * 2.f - 5.f;
            const float z = float(i / 6) * 2.f;
            auto id = s->add({Sphere{0.4f}, {{x, 4.f, z}}, Motion::Dynamic, 1, 0, ~0u, uint32_t(20 + i)});
            CHECK(id);
            dyn.push_back(id);
        }
        for (int step = 0; step < 5; ++step) CHECK(s->step(dt));
        CHECK(s->inline_step_count_for_test() == 5 && s->parallel_step_count_for_test() == 0);
        for (BodyId id : dyn) CHECK(s->pose(id)->position.y < 4.0f);

        // Toggling a kinematic body to dynamic via set_motion() raises non_kinematic_dynamic_count
        // from 11 -> 12, but PhysX leaves a formerly-kinematic actor asleep until woken, so the
        // step stays inline until set_sleeping(false) brings awake dynamics to 12.
        Dynamics toggle_d;
        toggle_d.kinematic = true;
        const BodyId toggle_id = s->add_moving({{-8.f, 4.f, 0}}, toggle_d, {{Sphere{0.4f}, {}, 0, ~0u, 60}});
        CHECK(toggle_id);
        CHECK(s->step(dt));
        CHECK(s->inline_step_count_for_test() == 6 && s->parallel_step_count_for_test() == 0);
        toggle_d.kinematic = false;
        CHECK(s->set_motion(toggle_id, toggle_d));
        CHECK(s->sleeping(toggle_id));
        CHECK(s->step(dt));
        CHECK(s->inline_step_count_for_test() == 7 && s->parallel_step_count_for_test() == 0);
        s->set_sleeping(toggle_id, false);
        CHECK(!s->sleeping(toggle_id));
        CHECK(s->step(dt));
        CHECK(s->inline_step_count_for_test() == 7 && s->parallel_step_count_for_test() == 1);

        // Putting one dynamic body to sleep drops awake dynamics from 12 -> 11 (inline again),
        // even though total non_kinematic_dynamic_count is still 12.
        s->set_sleeping(toggle_id, true);
        CHECK(s->sleeping(toggle_id));
        CHECK(s->step(dt));
        CHECK(s->inline_step_count_for_test() == 8 && s->parallel_step_count_for_test() == 1);

        // Waking it back up returns immediately to parallel execution.
        s->set_sleeping(toggle_id, false);
        CHECK(!s->sleeping(toggle_id));
        CHECK(s->step(dt));
        CHECK(s->inline_step_count_for_test() == 8 && s->parallel_step_count_for_test() == 2);

        // Toggling back to kinematic drops awake dynamics from 12 -> 11 (inline again).
        toggle_d.kinematic = true;
        CHECK(s->set_motion(toggle_id, toggle_d));
        CHECK(s->step(dt));
        CHECK(s->inline_step_count_for_test() == 9 && s->parallel_step_count_for_test() == 2);
        CHECK(s->remove(toggle_id));

        // Adding dynamic bodies across two separated islands exercises multi-island parallel solving
        // (including workers == 1 where Dispatcher::getWorkerCount() reports 2 participating threads).
        for (int i = 11; i < 18; ++i) {
            const float x = (i < 15) ? float(i - 11) * 1.1f : (12.f + float(i - 15) * 1.1f);
            const float y = 2.0f + float(i % 2) * 0.9f;
            auto id = s->add({Sphere{0.4f}, {{x, y, 5.f}}, Motion::Dynamic, 1, 0, ~0u, uint32_t(20 + i)});
            CHECK(id);
            dyn.push_back(id);
        }
        bool saw_contact = false;
        const uint64_t par_before = s->parallel_step_count_for_test();
        for (int step = 0; step < 60; ++step) {
            CHECK(s->step(dt));
            for (const auto& r : s->take_contacts()) saw_contact |= !r.contacts.empty();
        }
        CHECK(saw_contact);
        CHECK(s->parallel_step_count_for_test() > par_before);
        for (BodyId id : dyn) CHECK(near(s->pose(id)->position.y, 0.4f, 0.05f));

        // Putting all 18 dynamic bodies to sleep returns to the inline path even with 18 dynamics present.
        for (BodyId id : dyn) s->set_sleeping(id, true);
        const uint64_t inl_sleep = s->inline_step_count_for_test();
        const uint64_t par_sleep = s->parallel_step_count_for_test();
        for (int step = 0; step < 3; ++step) CHECK(s->step(dt));
        CHECK(s->inline_step_count_for_test() == inl_sleep + 3 && s->parallel_step_count_for_test() == par_sleep);

        // Removing back below 12 dynamic bodies stays cleanly on inline bypass even when awake.
        for (size_t i = 2; i < dyn.size(); ++i) CHECK(s->remove(dyn[i]));
        CHECK(s->set_velocity(dyn[0], {0, 4, 0}));
        const uint64_t inl_after = s->inline_step_count_for_test();
        for (int step = 0; step < 4; ++step) CHECK(s->step(dt));
        CHECK(s->inline_step_count_for_test() == inl_after + 4 && s->parallel_step_count_for_test() == par_sleep);
        CHECK(s->pose(dyn[0])->position.y > 0.5f);
    }
}

void worker_pool_stress_waiter_gated_notify() {
    // Stress waiter-gated worker_cv_ / main_cv_ notifications across repeated single-task,
    // delayed-completion (main parked), fast-completion (main not parked), and fan-out bursts.
    for (uint32_t workers : {1u, 2u, 4u}) {
        WorkerPool pool;
        CHECK(pool.start(workers) == workers);
        for (int iter = 0; iter < 64; ++iter) {
            struct Task {
                WorkerPool* pool;
                std::atomic<int>* remaining;
                std::atomic<int>* ran;
                bool spin;
            };
            const int count = (iter % 4 == 0) ? 1 : ((iter % 4 == 1) ? 3 : 24);
            std::atomic<int> remaining{count};
            std::atomic<int> ran{0};
            std::vector<Task> tasks(static_cast<size_t>(count));
            pool.begin_step();
            for (int i = 0; i < count; ++i) {
                tasks[size_t(i)] = {&pool, &remaining, &ran, (iter % 4 == 0)};
                pool.submit(&tasks[size_t(i)], [](void* p) {
                    auto* t = static_cast<Task*>(p);
                    if (t->spin) {
                        // Brief work so the main thread frequently parks on main_cv_ before signal_step_done().
                        std::this_thread::yield();
                    }
                    t->ran->fetch_add(1, std::memory_order_relaxed);
                    if (t->remaining->fetch_sub(1, std::memory_order_acq_rel) == 1)
                        t->pool->signal_step_done();
                });
            }
            pool.help_until_step_done();
            CHECK(remaining.load(std::memory_order_acquire) == 0);
            CHECK(ran.load(std::memory_order_acquire) == count);
        }
        pool.shutdown();
        CHECK(pool.worker_count() == 0);
    }
}

void in_place_shape_local_poses_and_granular_triggers() {
    auto s = Scene::create({0, 0, 0});
    CHECK(s);

    // 1. Dynamic compound actor with rotation lock on Y: Box + Capsule + Sphere.
    Dynamics dyn;
    dyn.mass = 4.f;
    dyn.use_gravity = false;
    dyn.constraints = 32;  // freeze Y rotation
    std::vector<Attachment> shapes{
        {Box{{0.5f, 0.5f, 0.5f}}, {{0, 0, 0}}, 0, ~0u, 10, false},
        {Capsule{0.25f, 0.75f}, {{2, 0, 0}}, 0, ~0u, 11, false},  // upright along Y at x=2
        {Sphere{0.5f}, {{0, 0, 4}}, 0, ~0u, 12, true},            // trigger at z=4
    };
    const BodyId actor = s->add_moving({{0, 0, 0}}, dyn, shapes);
    CHECK(actor != no_body);

    // Static solid overlapping actor's trigger shape (12) at z=4.
    const BodyId st_solid = s->add({Box{{0.5f, 0.5f, 0.5f}}, {{0, 0, 4}}, Motion::Static, 1, 0, ~0u, 1, false});
    // Static trigger at x=6 (not initially overlapped).
    const BodyId st_trig = s->add({Box{{0.5f, 0.5f, 0.5f}}, {{6, 0, 0}}, Motion::Static, 1, 0, ~0u, 30, true});
    // Separate stationary dynamic trigger actor B at x=8 (not initially overlapped).
    Dynamics kin;
    kin.kinematic = true;
    const BodyId actor_b = s->add_moving({{8, 0, 0}}, kin, {{Box{{0.5f, 0.5f, 0.5f}}, {}, 0, ~0u, 20, true}});
    CHECK(st_solid && st_trig && actor_b);

    // Baseline trigger_pairs initializes both dynamic trigger caches (actor + actor_b).
    auto p0 = s->trigger_pairs();
    CHECK(p0.size() == 1 && p0[0] == TriggerPair(1, 12));
    const uint64_t full_evals_base = s->dynamic_trigger_full_evals_for_test();

    // Put dynamic actor to sleep, then move ONLY solid shapes (box to x=6, capsule to x=8 rotated 90 deg around Z -> along X).
    s->set_sleeping(actor, true);
    CHECK(s->sleeping(actor));
    const auto com_before = s->mass_properties(actor);
    CHECK(com_before && near(com_before->inertia_tensor.y, 0.f));

    constexpr float pi = 3.14159265358979323846f;
    shapes[0].local.position = {6, 0, 0};
    shapes[1].local.position = {8, 0, 0};
    shapes[1].local.rotation = Quaternion{0, 0, std::sin(pi * 0.25f), std::cos(pi * 0.25f)};  // 90 deg around Z -> capsule along X
    bool solid_changed = false;
    CHECK(s->set_shape_local_poses(actor, shapes, dyn, &solid_changed));
    CHECK(solid_changed);
    // Moving a solid shape wakes the sleeping dynamic actor and recomputes COM while preserving Y rotation lock.
    CHECK(!s->sleeping(actor));
    const auto com_after = s->mass_properties(actor);
    CHECK(com_after && com_after->center_of_mass.x > 6.f && near(com_after->inertia_tensor.y, 0.f));

    // Raycasts see box at x=6 and horizontal capsule spanning x in [7, 9], y in [-0.25, 0.25].
    auto hit_box = s->raycast({6, 3, 0}, {0, -1, 0}, 6);
    CHECK(hit_box && hit_box->body == actor && hit_box->collider == 10 && near(hit_box->point.y, 0.5f));
    auto hit_cap_x = s->raycast({8.7f, 3, 0}, {0, -1, 0}, 6);
    CHECK(hit_cap_x && hit_cap_x->body == actor && hit_cap_x->collider == 11);
    CHECK(!s->raycast({8, 3, 0}, {0, -1, 0}, 2.4f));  // top of horizontal capsule is y=0.25, not y=1.0!

    // Granular trigger check: moving ONLY solid shapes must NOT force a full DynamicTriggerCache rebuild on actor,
    // yet BOTH static trigger (30) AND Actor B's dynamic trigger (20) must detect the moved solid shapes!
    auto p1 = s->trigger_pairs();
    CHECK(s->dynamic_trigger_full_evals_for_test() == full_evals_base);
    CHECK(p1.size() == 3 && p1[0] == TriggerPair(1, 12) && p1[1] == TriggerPair(10, 30) &&
          p1[2] == TriggerPair(11, 20));

    // Move solid shapes back out -> static and dynamic trigger overlaps drop, actor's own trigger stays cached.
    shapes[0].local.position = {0, 0, 0};
    shapes[1].local.position = {2, 0, 0};
    shapes[1].local.rotation = {0, 0, 0, 1};
    CHECK(s->set_shape_local_poses(actor, shapes, dyn, &solid_changed));
    CHECK(solid_changed);
    auto p2 = s->trigger_pairs();
    CHECK(s->dynamic_trigger_full_evals_for_test() == full_evals_base);
    CHECK(p2.size() == 1 && p2[0] == TriggerPair(1, 12));

    // Move ONLY actor's trigger shape (12) away from st_solid while actor is sleeping ->
    // stays asleep, DOES bump dynamic trigger full eval, and drops (1, 12).
    s->set_sleeping(actor, true);
    shapes[2].local.position = {0, 0, 20};
    CHECK(s->set_shape_local_poses(actor, shapes, dyn, &solid_changed));
    CHECK(!solid_changed);
    CHECK(s->sleeping(actor));
    auto p3 = s->trigger_pairs();
    CHECK(s->dynamic_trigger_full_evals_for_test() == full_evals_base + 1);
    CHECK(p3.empty());

    // 2. Kinematic compound actor: lazy mass_properties() refresh and kinematic -> dynamic set_motion() refresh.
    std::vector<Attachment> kin_shapes{{Box{{0.5f, 0.5f, 0.5f}}, {{0, 0, 0}}, 0, ~0u, 50, false}};
    const BodyId kin_actor = s->add_moving({{0, 20, 0}}, kin, kin_shapes);
    CHECK(kin_actor != no_body);
    kin_shapes[0].local.position = {3, 0, 0};
    CHECK(s->set_shape_local_poses(kin_actor, kin_shapes, kin, &solid_changed));
    CHECK(solid_changed);
    const auto kmp = s->mass_properties(kin_actor);
    CHECK(kmp && near(kmp->center_of_mass.x, 3.f));
    kin_shapes[0].local.position = {-2, 0, 0};
    CHECK(s->set_shape_local_poses(kin_actor, kin_shapes, kin, &solid_changed));
    Dynamics now_dyn = kin;
    now_dyn.kinematic = false;
    CHECK(s->set_motion(kin_actor, now_dyn));
    const auto dmp = s->mass_properties(kin_actor);
    CHECK(dmp && near(dmp->center_of_mass.x, -2.f));

    // 3. Validation failures return false without mutating existing poses.
    auto bad_shapes = kin_shapes;
    bad_shapes[0].local.rotation = {0, 0, 0, 0};  // invalid zero quaternion
    CHECK(!s->set_shape_local_poses(kin_actor, bad_shapes, now_dyn));
    bad_shapes = kin_shapes;
    bad_shapes[0].collider = 999;  // mismatched collider ID
    CHECK(!s->set_shape_local_poses(kin_actor, bad_shapes, now_dyn));
    CHECK(s->raycast({-2, 23, 0}, {0, -1, 0}, 6)->collider == 50);
}

void pruner_rebuild_throttle_and_accuracy() {
    auto s = Scene::create({0, 0, 0});
    CHECK(s);
    // Commit initial query so subsequent adds enter PhysX's bucket pruner.
    const BodyId base = s->add({unit, {{-50, 0, 0}}, Motion::Static, 1, 0, ~0u, 1});
    CHECK(base && s->raycast({-50, 5, 0}, {0, -1, 0}, 10));
    const uint64_t rebuilds_init = s->pruner_rebuild_count_for_test();

    // 1. Spawn 20 dynamic bodies (>8 old threshold, <48 new mid-query threshold):
    //    queries must hit all 20 accurately WITHOUT forcing a mid-frame full tree rebuild.
    std::vector<BodyId> wave1;
    for (int i = 0; i < 20; ++i) {
        const float x = float(i) * 3.0f;
        const BodyId id = s->add({unit, {{x, 0, 0}}, Motion::Kinematic, 1, 0, ~0u, uint32_t(100 + i)});
        CHECK(id != no_body);
        wave1.push_back(id);
    }
    for (int i = 0; i < 20; ++i) {
        const float x = float(i) * 3.0f;
        auto hit = s->raycast({x, 5, 0}, {0, -1, 0}, 10);
        CHECK(hit && hit->body == wave1[i] && hit->collider == uint32_t(100 + i));
    }
    CHECK(s->pruner_rebuild_count_for_test() == rebuilds_init);

    // Stepping flushes accumulated (>=16) unindexed dynamic adds cleanly at step boundary.
    CHECK(s->step(dt));
    CHECK(s->pruner_rebuild_count_for_test() == rebuilds_init + 1);
    for (int i = 0; i < 20; ++i) {
        const float x = float(i) * 3.0f;
        auto hit = s->raycast({x, 5, 0}, {0, -1, 0}, 10);
        CHECK(hit && hit->body == wave1[i]);
    }

    // 2. Bulk spawn 52 dynamic bodies without stepping (>48 threshold):
    //    triggers exactly 1 mid-query rebuild and every body is raycastable & overlappable.
    const uint64_t rebuilds_before_bulk = s->pruner_rebuild_count_for_test();
    std::vector<BodyId> wave2;
    for (int i = 0; i < 52; ++i) {
        const float x = float(i) * 3.0f;
        const BodyId id = s->add({unit, {{x, 0, 10}}, Motion::Kinematic, 1, 0, ~0u, uint32_t(200 + i)});
        CHECK(id != no_body);
        wave2.push_back(id);
    }
    for (int i = 0; i < 52; ++i) {
        const float x = float(i) * 3.0f;
        auto hit = s->raycast({x, 5, 10}, {0, -1, 0}, 10);
        CHECK(hit && hit->body == wave2[i] && hit->collider == uint32_t(200 + i));
        auto ov = s->overlap(Sphere{0.25f}, {{x, 0, 10}});
        CHECK(ov.size() == 1 && ov[0] == wave2[i]);
    }
    CHECK(s->pruner_rebuild_count_for_test() == rebuilds_before_bulk + 1);

    // 3. Bulk spawn 36 static bodies without stepping (>32 static threshold):
    //    triggers 1 static rebuild and all 36 static bodies are hit.
    const uint64_t rebuilds_before_static = s->pruner_rebuild_count_for_test();
    std::vector<BodyId> statics;
    for (int i = 0; i < 36; ++i) {
        const float x = float(i) * 3.0f;
        const BodyId id = s->add({unit, {{x, 0, 20}}, Motion::Static, 1, 0, ~0u, uint32_t(300 + i)});
        CHECK(id != no_body);
        statics.push_back(id);
    }
    for (int i = 0; i < 36; ++i) {
        const float x = float(i) * 3.0f;
        auto hit = s->raycast({x, 5, 20}, {0, -1, 0}, 10);
        CHECK(hit && hit->body == statics[i] && hit->collider == uint32_t(300 + i));
    }
    CHECK(s->pruner_rebuild_count_for_test() == rebuilds_before_static + 1);
}

void stationary_controller_trigger_cache() {
    auto s = Scene::create({0, 0, 0});
    CHECK(s);

    // Spawn 20 static triggers: trigger 100 overlaps the controller at origin, 101..119 are spread far away.
    BodyId trig0 = s->add({Box{{1, 1, 1}}, {{0, 0, 0}}, Motion::Static, 1, 0, ~0u, 100, true});
    CHECK(trig0 != no_body);
    std::vector<BodyId> far_trigs;
    for (int i = 1; i < 20; ++i) {
        BodyId id = s->add({Box{{1, 1, 1}}, {{float(i) * 10.f, 0, 0}}, Motion::Static, 1, 0, ~0u, uint32_t(100 + i),
                            true});
        CHECK(id != no_body);
        far_trigs.push_back(id);
    }

    CapsuleController cc;
    cc.position = {0, 0, 0};
    cc.radius = 0.5f;
    cc.height = 2.0f;
    cc.collider = 1;
    cc.trigger_listen = true;
    ControllerId cid = s->add_controller(cc);
    CHECK(cid != no_controller);

    // Step 1: initial full scan finds {1, 100}.
    auto p1 = s->trigger_pairs();
    CHECK(p1.size() == 1 && p1[0] == TriggerPair(1, 100));
    const uint64_t tests_after_init = s->controller_static_trigger_tests_for_test();
    CHECK(tests_after_init == 20);

    // Steps 2..4: stationary controller with no static-trigger changes -> 0 static-trigger tests, pair stays!
    for (int i = 0; i < 3; ++i) {
        auto p = s->trigger_pairs();
        CHECK(p.size() == 1 && p[0] == TriggerPair(1, 100));
    }
    CHECK(s->controller_static_trigger_tests_for_test() == tests_after_init);

    // Step 5: move ONE far static trigger onto the stationary controller -> incrementally tests ONLY 1 trigger!
    CHECK(s->set_static_pose(far_trigs[0], {{0.2f, 0, 0}}));
    auto p5 = s->trigger_pairs();
    CHECK(p5.size() == 2 && p5[0] == TriggerPair(1, 100) && p5[1] == TriggerPair(1, 101));
    CHECK(s->controller_static_trigger_tests_for_test() == tests_after_init + 1);

    // Step 6: move far_trigs[0] back away -> pair 101 exits cleanly, pair 100 stays.
    CHECK(s->set_static_pose(far_trigs[0], {{10.f, 0, 0}}));
    auto p6 = s->trigger_pairs();
    CHECK(p6.size() == 1 && p6[0] == TriggerPair(1, 100));

    // Step 7: add a brand-new static trigger overlapping the stationary controller -> incrementally detected (1 test).
    const uint64_t tests_before_add = s->controller_static_trigger_tests_for_test();
    BodyId trig_new = s->add({Box{{1, 1, 1}}, {{0, 0.5f, 0}}, Motion::Static, 1, 0, ~0u, 200, true});
    CHECK(trig_new != no_body);
    auto p7 = s->trigger_pairs();
    CHECK(p7.size() == 2 && p7[0] == TriggerPair(1, 100) && p7[1] == TriggerPair(1, 200));
    CHECK(s->controller_static_trigger_tests_for_test() == tests_before_add + 1);

    // Step 8: set_ignore_collision / clear_ignored_collisions invalidates controller cache accurately.
    s->set_ignore_collision(1, 200, true);
    auto p8 = s->trigger_pairs();
    CHECK(p8.size() == 1 && p8[0] == TriggerPair(1, 100));
    s->clear_ignored_collisions(1);
    auto p8b = s->trigger_pairs();
    CHECK(p8b.size() == 2 && p8b[0] == TriggerPair(1, 100) && p8b[1] == TriggerPair(1, 200));

    // Step 9: set_controller_trigger_listen(false) drops non-listening static trigger overlap.
    s->set_trigger_listen(trig_new, false);
    s->set_controller_trigger_listen(cid, false);
    auto p9 = s->trigger_pairs();
    CHECK(p9.size() == 1 && p9[0] == TriggerPair(1, 100));
    s->set_controller_trigger_listen(cid, true);
    auto p9b = s->trigger_pairs();
    CHECK(p9b.size() == 2 && p9b[0] == TriggerPair(1, 100) && p9b[1] == TriggerPair(1, 200));

    // Step 10: remove overlapping triggers and all remaining static triggers while controller is stationary,
    // then add a fresh overlapping static trigger -> must clear and re-enter cleanly.
    CHECK(s->remove(trig0));
    CHECK(s->remove(trig_new));
    for (BodyId id : far_trigs) CHECK(s->remove(id));
    CHECK(s->trigger_pairs().empty());
    BodyId trig_reborn = s->add({Box{{1, 1, 1}}, {{0, 0, 0}}, Motion::Static, 1, 0, ~0u, 300, true});
    CHECK(trig_reborn != no_body);
    auto p10 = s->trigger_pairs();
    CHECK(p10.size() == 1 && p10[0] == TriggerPair(1, 300));

    // Step 11: elongated dynamic box vs static trigger (verifies tight world AABB rejection in update_dyn_full_st).
    BodyId slim = s->add({Box{{10.f, 0.25f, 0.25f}}, {{0, 3.0f, 0}}, Motion::Kinematic, 1, 0, ~0u, 400, false});
    CHECK(slim != no_body);
    // Bounding sphere radius (~10) overlaps trig_reborn at origin, but world AABB y=[2.75, 3.25] does NOT overlap [-1, 1].
    auto p11a = s->trigger_pairs();
    CHECK(p11a.size() == 1 && p11a[0] == TriggerPair(1, 300));
    // Move slim down to y=1.1 (AABB y=[0.85, 1.35] overlaps [-1, 1]) -> must detect {300, 400}.
    CHECK(s->set_pose(slim, {{0, 1.1f, 0}}));
    auto p11b = s->trigger_pairs();
    CHECK(p11b.size() == 2 && p11b[0] == TriggerPair(1, 300) && p11b[1] == TriggerPair(300, 400));
}

void in_place_kinematic_wakeup_mass_and_layer_cache() {
    // 1a. Moving a kinematic child solid platform sideways via set_shape_local_poses()
    //     must wake a sleeping dynamic box resting on it so the box falls.
    {
        auto s = Scene::create({0, -9.81f, 0});
        CHECK(s);
        Dynamics kin;
        kin.kinematic = true;
        std::vector<Attachment> plat_shapes{
            {Box{{2.f, 0.5f, 2.f}}, {{0, -0.5f, 0}}, 0, ~0u, 10, false},
        };
        const BodyId plat = s->add_moving({{0, 0, 0}}, kin, plat_shapes);
        const BodyId box = s->add({Box{{0.5f, 0.5f, 0.5f}}, {{0, 0.55f, 0}}, Motion::Dynamic, 1.f, 0, ~0u, 11});
        CHECK(plat && box);
        for (int i = 0; i < 180 && !s->sleeping(box); ++i) CHECK(s->step(dt));
        CHECK(s->sleeping(box));
        CHECK(near(s->pose(box)->position.y, 0.5f, 0.03f));

        plat_shapes[0].local.position = {10.f, -0.5f, 0.f};
        bool solid_changed = false;
        CHECK(s->set_shape_local_poses(plat, plat_shapes, kin, &solid_changed));
        CHECK(solid_changed);
        CHECK(!s->sleeping(box));
        for (int i = 0; i < 30; ++i) CHECK(s->step(dt));
        CHECK(!s->sleeping(box));
        CHECK(s->pose(box)->position.y < -0.5f);
    }

    // 1b. Moving a kinematic child solid platform INTO a sleeping dynamic box via
    //     set_shape_local_poses() must wake the box and resolve penetration.
    {
        auto s = Scene::create({0, -9.81f, 0});
        CHECK(s);
        CHECK(s->add({Box{{20.f, 0.5f, 20.f}}, {{0, -0.5f, 0}}, Motion::Static, 1.f, 0, ~0u, 1}));
        const BodyId box = s->add({Box{{0.5f, 0.5f, 0.5f}}, {{0, 0.55f, 0}}, Motion::Dynamic, 1.f, 0, ~0u, 2});
        Dynamics kin;
        kin.kinematic = true;
        std::vector<Attachment> pusher_shapes{
            {Box{{0.5f, 0.5f, 0.5f}}, {{5.f, 0.5f, 0.f}}, 0, ~0u, 3, false},
        };
        const BodyId pusher = s->add_moving({{0, 0, 0}}, kin, pusher_shapes);
        CHECK(box && pusher);
        for (int i = 0; i < 180 && !s->sleeping(box); ++i) CHECK(s->step(dt));
        CHECK(s->sleeping(box));

        pusher_shapes[0].local.position = {0.25f, 0.5f, 0.f};
        bool solid_changed = false;
        CHECK(s->set_shape_local_poses(pusher, pusher_shapes, kin, &solid_changed));
        CHECK(solid_changed);
        CHECK(!s->sleeping(box));
        for (int i = 0; i < 10; ++i) CHECK(s->step(dt));
        // Box pushed out to the left of the pusher (x <= -0.5) so penetration resolves.
        const auto bp = s->pose(box)->position;
        CHECK(bp.x < -0.4f || bp.y > 1.0f);
    }

    // 1c. Simultaneous parent + child movement: both orders (set_pose before set_shape_local_poses
    //     and set_shape_local_poses with next_actor_pose before set_pose) must use true pre-sync
    //     and post-sync world bounds.
    {
        auto s = Scene::create({0, -9.81f, 0});
        CHECK(s);
        Dynamics kin;
        kin.kinematic = true;
        std::vector<Attachment> plat_shapes{
            {Box{{2.f, 0.5f, 2.f}}, {{0, -0.5f, 0}}, 0, ~0u, 10, false},
        };
        const BodyId plat = s->add_moving({{0, 0, 0}}, kin, plat_shapes);
        const BodyId box = s->add({Box{{0.5f, 0.5f, 0.5f}}, {{0, 0.55f, 0}}, Motion::Dynamic, 1.f, 0, ~0u, 11});
        CHECK(plat && box);
        for (int i = 0; i < 180 && !s->sleeping(box); ++i) CHECK(s->step(dt));
        CHECK(s->sleeping(box));
        CHECK(near(s->pose(box)->position.y, 0.5f, 0.03f));

        // Incremental order: parent actor pose updates first with autowake=false, then child local pose updates.
        const DynamicHandle plat_h = s->dynamic_handle(plat);
        CHECK(s->set_pose_fast(plat_h, {{-10.f, 0.f, 0.f}}, false));
        plat_shapes[0].local.position = {20.25f, -0.5f, 0.f};
        bool solid_changed = false;
        CHECK(s->set_shape_local_poses(plat, plat_shapes, kin, &solid_changed));
        CHECK(solid_changed);
        CHECK(!s->sleeping(box));
        for (int i = 0; i < 10; ++i) CHECK(s->step(0.02f));
        CHECK(!s->sleeping(box));
        CHECK(s->pose(box)->position.y < 0.35f);
    }
    {
        // Explicit order: child local pose updates first (passing next_actor_pose), then parent actor pose updates.
        auto s = Scene::create({0, -9.81f, 0});
        CHECK(s);
        CHECK(s->add({Box{{30.f, 0.5f, 30.f}}, {{0, -0.5f, 0}}, Motion::Static, 1.f, 0, ~0u, 1}));
        const BodyId box = s->add({Box{{0.5f, 0.5f, 0.5f}}, {{10.25f, 0.55f, 0}}, Motion::Dynamic, 1.f, 0, ~0u, 2});
        Dynamics kin;
        kin.kinematic = true;
        std::vector<Attachment> pusher_shapes{
            {Box{{0.5f, 0.5f, 0.5f}}, {{0.f, 0.5f, 0.f}}, 0, ~0u, 3, false},
        };
        const BodyId pusher = s->add_moving({{0, 0, 0}}, kin, pusher_shapes);
        CHECK(box && pusher);
        for (int i = 0; i < 180 && !s->sleeping(box); ++i) CHECK(s->step(dt));
        CHECK(s->sleeping(box));

        const Pose next_pose{{-10.f, 0.f, 0.f}};
        pusher_shapes[0].local.position = {20.25f, 0.5f, 0.f};
        bool solid_changed = false;
        CHECK(s->set_shape_local_poses(pusher, pusher_shapes, kin, &solid_changed, nullptr, &next_pose));
        CHECK(solid_changed);
        CHECK(s->set_pose_fast(s->dynamic_handle(pusher), next_pose, false));
        CHECK(!s->sleeping(box));
        for (int i = 0; i < 10; ++i) CHECK(s->step(dt));
        const auto bp = s->pose(box)->position;
        CHECK(std::abs(bp.x - 10.25f) > 0.25f || bp.y > 0.9f);
    }

    // 1d. Wake-up collision eligibility: excluded layer, ignored collider pair, detectCollisions=false,
    //     trigger-only body, and mixed compound overlapping only on its trigger must ALL stay asleep
    //     while an eligible overlapping sleeping body wakes (both entering and leaving overlap).
    {
        auto s = Scene::create({0, 0, 0});
        CHECK(s);
        const uint32_t mask_no_l2 = ~(1u << 2);
        const uint32_t mask_no_l0 = ~(1u << 0);
        Dynamics dyn;
        dyn.use_gravity = false;

        // 1. Excluded layer (layer 2 vs moved shape on layer 0).
        const BodyId excl_layer =
            s->add_moving({{0, 0, -5.f}}, dyn, {{Box{{0.5f, 0.5f, 0.5f}}, {}, 2, mask_no_l0, 101, false}});
        // 2. Ignored collider pair (100 vs 102).
        const BodyId ignored_body =
            s->add_moving({{0, 0, -3.f}}, dyn, {{Box{{0.5f, 0.5f, 0.5f}}, {}, 0, ~0u, 102, false}});
        // 3. detectCollisions = false.
        const BodyId no_detect =
            s->add_moving({{0, 0, -1.f}}, dyn, {{Box{{0.5f, 0.5f, 0.5f}}, {}, 0, ~0u, 103, false}});
        // 4. Trigger-only sleeping body (no solid eSIMULATION_SHAPE).
        const BodyId trig_only =
            s->add_moving({{0, 0, 1.f}}, dyn, {{Box{{0.5f, 0.5f, 0.5f}}, {}, 0, ~0u, 104, true}});
        // 5. Compound sleeping body whose trigger overlaps the mover while its solid shape is far away.
        const BodyId compound_trig = s->add_moving(
            {{0, 0, 3.f}}, dyn,
            {{Box{{0.5f, 0.5f, 0.5f}}, {{0, 0, 0}}, 0, ~0u, 105, true},
             {Box{{0.5f, 0.5f, 0.5f}}, {{0, 0, 20.f}}, 0, ~0u, 106, false}});
        // 6. Eligible overlapping sleeping body (control).
        const BodyId eligible =
            s->add_moving({{0, 0, 5.f}}, dyn, {{Box{{0.5f, 0.5f, 0.5f}}, {}, 0, ~0u, 107, false}});

        Dynamics kin;
        kin.kinematic = true;
        std::vector<Attachment> mover_shapes{
            {Box{{0.5f, 0.5f, 6.f}}, {{10.f, 0, 0}}, 0, mask_no_l2, 100, false},
        };
        const BodyId mover = s->add_moving({{0, 0, 0}}, kin, mover_shapes);
        CHECK(excl_layer && ignored_body && no_detect && trig_only && compound_trig && eligible && mover);

        s->set_ignore_collision(100, 102, true);
        s->set_detect_collisions(no_detect, false);
        for (BodyId b : {excl_layer, ignored_body, no_detect, trig_only, compound_trig, eligible}) {
            s->set_sleeping(b, true);
            CHECK(s->sleeping(b));
        }

        // Move solid shape into overlap with all 6 bodies at origin.
        mover_shapes[0].local.position = {0.f, 0.f, 0.f};
        bool solid_changed = false;
        CHECK(s->set_shape_local_poses(mover, mover_shapes, kin, &solid_changed));
        CHECK(solid_changed);
        CHECK(s->sleeping(excl_layer));
        CHECK(s->sleeping(ignored_body));
        CHECK(s->sleeping(no_detect));
        CHECK(s->sleeping(trig_only));
        CHECK(s->sleeping(compound_trig));
        CHECK(!s->sleeping(eligible));

        // Put eligible back to sleep and move solid shape away -> same eligibility rules apply on old bounds.
        s->set_sleeping(eligible, true);
        CHECK(s->sleeping(eligible));
        mover_shapes[0].local.position = {10.f, 0.f, 0.f};
        CHECK(s->set_shape_local_poses(mover, mover_shapes, kin, &solid_changed));
        CHECK(solid_changed);
        CHECK(s->sleeping(excl_layer));
        CHECK(s->sleeping(ignored_body));
        CHECK(s->sleeping(no_detect));
        CHECK(s->sleeping(trig_only));
        CHECK(s->sleeping(compound_trig));
        CHECK(!s->sleeping(eligible));

        // Refresh membership even if the number of simulated bodies stays the same.
        const BodyId replacement = s->add_moving({{0, 0, 5}}, kin, {{unit, {}, 0, ~0u, 108}});
        CHECK(s->remove(eligible) && s->set_motion(replacement, dyn));
        s->set_sleeping(replacement, true);
        CHECK(s->sleeping(replacement));
        mover_shapes[0].local.position = {};
        CHECK(s->set_shape_local_poses(mover, mover_shapes, kin));
        CHECK(!s->sleeping(replacement));
    }

    // 2. Stale kinematic mass properties must be refreshed before move_kinematic()
    //    so simulation velocity does not depend on whether mass_properties() was queried.
    {
        auto s = Scene::create({0, 0, 0});
        CHECK(s);
        Dynamics kin;
        kin.kinematic = true;
        std::vector<Attachment> shapes_a{{Box{{0.5f, 0.5f, 0.5f}}, {{0, 0, 0}}, 0, ~0u, 20, false}};
        std::vector<Attachment> shapes_b{{Box{{0.5f, 0.5f, 0.5f}}, {{0, 0, 0}}, 0, ~0u, 21, false}};
        const BodyId kin_a = s->add_moving({{0, 0, 0}}, kin, shapes_a);
        const BodyId kin_b = s->add_moving({{0, 10, 0}}, kin, shapes_b);
        CHECK(kin_a && kin_b);

        shapes_a[0].local.position = {2.f, 0.f, 0.f};
        shapes_b[0].local.position = {2.f, 0.f, 0.f};
        CHECK(s->set_shape_local_poses(kin_a, shapes_a, kin));
        CHECK(s->set_shape_local_poses(kin_b, shapes_b, kin));
        // Query mass_properties ONLY on kin_b; kin_a must produce the exact same velocity.
        const auto mp_b = s->mass_properties(kin_b);
        CHECK(mp_b && near(mp_b->center_of_mass.x, 2.f));

        constexpr float pi = 3.14159265358979323846f;
        const Quaternion rot90z{0.f, 0.f, std::sin(pi * 0.25f), std::cos(pi * 0.25f)};
        CHECK(s->move_kinematic(kin_a, {{0, 0, 0}, rot90z}));
        CHECK(s->move_kinematic(kin_b, {{0, 10, 0}, rot90z}));
        CHECK(s->step(0.02f));

        const auto va = s->velocity(kin_a);
        const auto vb = s->velocity(kin_b);
        CHECK(va && vb);
        CHECK(near(va->linear.x, -100.f, 1e-2f) && near(va->linear.y, 100.f, 1e-2f) && near(va->linear.z, 0.f, 1e-2f));
        CHECK(near(vb->linear.x, va->linear.x, 1e-3f) && near(vb->linear.y, va->linear.y, 1e-3f) &&
              near(vb->linear.z, va->linear.z, 1e-3f));
    }

    // 5. Solid-only layer changes on a compound actor with a cached trigger must NOT rebuild
    //    the actor's DynamicTriggerCache (dynamic_trigger_full_evals stays unchanged).
    {
        auto s = Scene::create({0, 0, 0});
        CHECK(s);
        Dynamics kin;
        kin.kinematic = true;
        std::vector<Attachment> shapes{
            {Box{{0.5f, 0.5f, 0.5f}}, {{0, 0, 0}}, 0, ~0u, 30, false},  // solid on layer 0
            {Box{{0.5f, 0.5f, 0.5f}}, {{0, 0, 5}}, 0, ~0u, 31, true},   // trigger on layer 0
        };
        const BodyId actor = s->add_moving({{0, 0, 0}}, kin, shapes);
        const BodyId st_solid = s->add({Box{{0.5f, 0.5f, 0.5f}}, {{0, 0, 5}}, Motion::Static, 1, 0, ~0u, 32, false});
        // Static trigger accepting only layer 2 at origin.
        const BodyId st_trig_l2 =
            s->add({Box{{0.5f, 0.5f, 0.5f}}, {{0, 0, 0}}, Motion::Static, 1, 2, 1u << 2, 33, true});
        CHECK(actor && st_solid && st_trig_l2);

        auto p0 = s->trigger_pairs();
        CHECK(p0.size() == 1 && p0[0] == TriggerPair(31, 32));
        const uint64_t evals_before = s->dynamic_trigger_full_evals_for_test();

        // Change ONLY the solid shape's layer (0 -> 2).
        shapes[0].layer = 2;
        CHECK(s->set_layers(actor, shapes, true));
        auto p1 = s->trigger_pairs();
        CHECK(s->dynamic_trigger_full_evals_for_test() == evals_before);
        CHECK(p1.size() == 2 && p1[0] == TriggerPair(30, 33) && p1[1] == TriggerPair(31, 32));
        CHECK(!s->raycast({0, 3, 0}, {0, -1, 0}, 6, QueryMask{1u << 0, 0u}));
        auto hit_l2 = s->raycast({0, 3, 0}, {0, -1, 0}, 6, QueryMask{1u << 2, 0u});
        CHECK(hit_l2 && hit_l2->collider == 30);
    }
}

// Repeated local collider edits on a constrained compound preserve Unity 2020's per-shape
// mass-frame edit order when batched compound mass is disabled.
void compound_mass_frame_edit_order() {
    auto batch = Scene::create({});
    auto split = Scene::create({});
    batch->set_batch_compound_mass_for_test(false);
    split->set_batch_compound_mass_for_test(false);
    Dynamics dyn;
    dyn.use_gravity = false;
    dyn.constraints = Dynamics::freeze_rotation;
    const Pose pose{{-105, -27, -0.1f}, {0, 0.70710683f, -0.70710683f, 0}};
    std::vector<Attachment> parts{{Capsule{1.8f, 3.2f}, {{0, 5, 0.5f}}}};
    for (int i = 0; i < 8; ++i)
        parts.push_back({Box{{0.375f, 0.625f, 0.5f}}, {{i % 2 ? 0.5f : -0.5f, i + 1.f, 0.5f}}});
    parts.push_back({unit, {}, 0, ~0u, 42, true});
    bool trigger_pose_changed = false;
    const auto a = batch->add_moving(pose, dyn, parts);
    const auto b = split->add_moving(pose, dyn, parts);
    CHECK(a && b);
    for (int step = 1; step <= 32; ++step) {
        for (int i = 0; i < 8; ++i) {
            parts[i + 1].local.position.z = 0.5f + (((i + 3) * step) % 17 - 8) / 128.f;
            CHECK(split->set_shape_local_poses(b, parts, dyn));
        }
        // Moving the trigger refreshes the mass frame without adding mass
        // or waking the body. Repeating the same edit does nothing.
        const auto before = split->pose(b);
        parts.back().local.position.x = step * 0.125f;
        bool solid_changed = true;
        CHECK(split->set_shape_local_poses(b, parts, dyn, &solid_changed));
        CHECK(!solid_changed);
        const auto after = split->pose(b);
        CHECK(before && after);
        trigger_pose_changed |= before->position.z != after->position.z;
        CHECK(split->set_shape_local_poses(b, parts, dyn));
        CHECK(split->pose(b)->position.z == after->position.z);
        CHECK(batch->set_shape_local_poses(a, parts, dyn));
        const auto pa = batch->pose(a), pb = split->pose(b);
        const auto ma = batch->mass_properties(a), mb = split->mass_properties(b);
        CHECK(pa && pb && ma && mb);
        CHECK(pa->position.x == pb->position.x && pa->position.y == pb->position.y &&
              pa->position.z == pb->position.z);
        const auto& q = pa->rotation;
        CHECK(q.x == pb->rotation.x && q.y == pb->rotation.y && q.z == pb->rotation.z && q.w == pb->rotation.w);
        // Unity keeps the actor orientation normalized even across hundreds
        // of local collider edits without a simulation step.
        CHECK(near(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w, 1.f, 2e-6f));
        CHECK(ma->center_of_mass.x == mb->center_of_mass.x && ma->center_of_mass.y == mb->center_of_mass.y &&
              ma->center_of_mass.z == mb->center_of_mass.z);
        CHECK(ma->inertia_tensor.x == 0 && ma->inertia_tensor.y == 0 && ma->inertia_tensor.z == 0);
    }
    CHECK(trigger_pose_changed);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--benchmark") == 0) {
        benchmark_moving_triggers(0);
        benchmark_moving_triggers(8);
        return 0;
    }
    repeated_rays();
    sparse_static_triggers();
    mixed_trigger_pruners();
    moving_trigger_filters();
    moving_trigger_compound();
    repeated_spatial_queries();
    mesh_validation();
    material_contacts();
    mesh_queries();
    mesh_collision();
    convex_mesh();
    project_defaults();
    dynamics();
    locked_contacts();
    rotation_locks();
    compound();
    trigger_pairs();
    static_pose_and_contact_listen();
    character_joint();
    continuous_collision();
    continuous_pairs();
    continuous_reports();
    queries();
    lifetime_and_validation();
    many_bodies();
    multi_queries();
    controller_motion();
    controller_masks();
    controller_proxy_masks();
    controller_climbing();
    controller_lifetime();
    ignore_collision();
    trigger_listen_and_fast_overlap();
    worker_pool_fanout_and_nested();
    multithreaded_scene_simulation();
    cooked_triangle_mesh_sharing_and_negative_scale();
    worker_pool_vita_affinity_and_inline_bypass();
    worker_pool_stress_waiter_gated_notify();
    in_place_shape_local_poses_and_granular_triggers();
    in_place_kinematic_wakeup_mass_and_layer_cache();
    pruner_rebuild_throttle_and_accuracy();
    stationary_controller_trigger_cache();
    compound_mass_frame_edit_order();

    // Batched compound mass/inertia, cached ShapeMassTerms, trigger-only skip, and dirty_shape_mask:
    {
        auto approx_vec = [](Vector3 a, Vector3 b, float tol = 1e-4f) {
            return std::abs(a.x - b.x) <= tol && std::abs(a.y - b.y) <= tol && std::abs(a.z - b.z) <= tol;
        };
        auto approx_quat = [](Quaternion a, Quaternion b, float tol = 1e-4f) {
            const float d = std::abs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w);
            return std::abs(1.f - d) <= tol;
        };

        auto run_case = [&](int constraints, bool batch_mode, uint64_t expected_multi_solves,
                            bool expect_pose_exact_ref) {
            auto s = Scene::create({0, 0, 0});
            auto ref = Scene::create({0, 0, 0});
            CHECK(s && ref);
            s->set_batch_compound_mass_for_test(batch_mode);

            Dynamics dyn;
            dyn.use_gravity = false;
            dyn.mass = 5.f;
            dyn.constraints = constraints;
            const Pose start{{2.f, 3.f, -1.f}, {0.f, 0.38268343f, 0.f, 0.92387953f}};
            std::vector<Attachment> shapes = {
                {Box{{0.5f, 0.4f, 0.3f}}, {{0.f, 0.f, 0.f}}, 0, ~0u, 801, false},
                {Box{{0.3f, 0.6f, 0.25f}}, {{1.2f, 0.5f, -0.3f}}, 0, ~0u, 802, false},
                {Sphere{0.35f}, {{-0.9f, 0.8f, 0.4f}}, 0, ~0u, 803, false},
                {Box{{0.4f, 0.4f, 0.4f}}, {{0.f, 2.f, 0.f}}, 0, ~0u, 804, true},
            };
            const BodyId id = s->add_moving(start, dyn, shapes);
            CHECK(id);

            // 1. Trigger-only move: 0 mass solves, 1 shape update, mass properties unchanged.
            const auto mp0 = s->mass_properties(id);
            const auto ir0 = s->inertia_rotation(id);
            const auto p0 = s->pose(id);
            CHECK(mp0 && p0);
            shapes[3].local.position = {1.5f, 2.5f, -0.5f};
            const uint64_t ms0 = s->mass_solves_for_test();
            const uint64_t su0 = s->shape_pose_updates_for_test();
            bool solid_changed = true;
            CHECK(s->set_shape_local_poses(id, shapes, dyn, &solid_changed, nullptr, nullptr, false, {}, 1ull << 3));
            CHECK(!solid_changed);
            CHECK(s->mass_solves_for_test() == ms0);
            CHECK(s->shape_pose_updates_for_test() == su0 + 1u);
            const auto mp1 = s->mass_properties(id);
            CHECK(mp1 && approx_vec(mp1->center_of_mass, mp0->center_of_mass, 1e-6f));
            CHECK(approx_vec(mp1->inertia_tensor, mp0->inertia_tensor, 1e-6f));
            CHECK(approx_quat(s->inertia_rotation(id), ir0, 1e-6f));

            // 2. Multi-shape solid move (shapes 0, 1, 2 move together).
            shapes[0].local.position = {0.25f, -0.1f, 0.15f};
            shapes[1].local.position = {1.6f, 0.9f, 0.2f};
            shapes[2].local.position = {-1.1f, 0.3f, -0.6f};
            const uint64_t ms1 = s->mass_solves_for_test();
            const uint64_t su1 = s->shape_pose_updates_for_test();
            solid_changed = false;
            CHECK(s->set_shape_local_poses(id, shapes, dyn, &solid_changed, nullptr, nullptr, false, {}, 0x7ull));
            CHECK(solid_changed);
            CHECK(s->mass_solves_for_test() == ms1 + expected_multi_solves);
            CHECK(s->shape_pose_updates_for_test() == su1 + 3u);

            // Compare against a fresh reference actor built with the exact final shapes.
            const BodyId ref_id = ref->add_moving(start, dyn, shapes);
            CHECK(ref_id);
            const auto mp2 = s->mass_properties(id);
            const auto mpr = ref->mass_properties(ref_id);
            CHECK(mp2 && mpr);
            CHECK(approx_vec(mp2->center_of_mass, mpr->center_of_mass, 1e-5f));
            CHECK(approx_vec(mp2->inertia_tensor, mpr->inertia_tensor, 1e-4f));
            CHECK(approx_quat(s->inertia_rotation(id), ref->inertia_rotation(ref_id), 1e-4f));
            if (expect_pose_exact_ref) {
                const auto p2 = s->pose(id);
                CHECK(p2 && approx_vec(p2->position, start.position, 1e-6f));
                CHECK(approx_quat(p2->rotation, start.rotation, 1e-6f));
            }

            // 3. Partial single-solid move via dirty_shape_mask reuses cached ShapeMassTerms.
            shapes[1].local.position = {0.8f, 1.4f, -0.9f};
            const uint64_t ms2 = s->mass_solves_for_test();
            const uint64_t su2 = s->shape_pose_updates_for_test();
            solid_changed = false;
            CHECK(s->set_shape_local_poses(id, shapes, dyn, &solid_changed, nullptr, nullptr, false, {}, 1ull << 1));
            CHECK(solid_changed);
            CHECK(s->mass_solves_for_test() == ms2 + 1u);
            CHECK(s->shape_pose_updates_for_test() == su2 + 1u);

            const BodyId ref2_id = ref->add_moving(start, dyn, shapes);
            CHECK(ref2_id);
            const auto mp3 = s->mass_properties(id);
            const auto mpr2 = ref->mass_properties(ref2_id);
            CHECK(mp3 && mpr2);
            CHECK(approx_vec(mp3->center_of_mass, mpr2->center_of_mass, 1e-5f));
            CHECK(approx_vec(mp3->inertia_tensor, mpr2->inertia_tensor, 1e-4f));
        };

        // Unconstrained dynamic: always 1 batched solve regardless of batch_mode.
        run_case(0, false, 1u, true);
        run_case(0, true, 1u, true);
        // FreezeRotation-only (full and partial rotation locks): 1 batched solve when
        // batch_mode=true, 3 per-shape solves when false.
        run_case(Dynamics::freeze_rotation, true, 1u, true);
        run_case(Dynamics::freeze_rotation, false, 3u, false);
        run_case(16, true, 1u, true);
        run_case(16, false, 3u, false);
        run_case(32 | 64, true, 1u, true);
        run_case(32 | 64, false, 3u, false);
        // FreezePosition and combined position + rotation locks: always preserve per-shape
        // CoM pinning (3 solves) and 0 on trigger-only.
        run_case(2, true, 3u, false);
        run_case(2, false, 3u, false);
        run_case(2 | Dynamics::freeze_rotation, true, 3u, false);
        run_case(2 | Dynamics::freeze_rotation, false, 3u, false);
        run_case(2 | 4 | 16, true, 3u, false);
        run_case(2 | 4 | 16, false, 3u, false);

        // Verify partial rotation locks zero only locked inertia axes while preserving unlocked axes.
        {
            auto s = Scene::create({0, 0, 0});
            CHECK(s);
            s->set_batch_compound_mass_for_test(true);
            Dynamics dyn;
            dyn.use_gravity = false;
            dyn.mass = 4.f;
            dyn.constraints = 16;  // FreezeRotationX only
            std::vector<Attachment> shapes = {
                {Box{{0.5f, 0.4f, 0.3f}}, {{0.f, 0.f, 0.f}}, 0, ~0u, 821, false},
                {Box{{0.3f, 0.6f, 0.25f}}, {{1.2f, 0.5f, -0.3f}}, 0, ~0u, 822, false},
            };
            const BodyId id = s->add_moving({{1.f, 2.f, 3.f}}, dyn, shapes);
            CHECK(id);
            shapes[1].local.position = {1.8f, -0.4f, 0.7f};
            CHECK(s->set_shape_local_poses(id, shapes, dyn, nullptr, nullptr, nullptr, false, {}, 1ull << 1));
            const auto mp = s->mass_properties(id);
            CHECK(mp && mp->inertia_tensor.x == 0.f && mp->inertia_tensor.y > 0.f && mp->inertia_tensor.z > 0.f);
        }

        // 256-iteration repeated batched mass-frame normalization regression:
        // actor quaternion squared magnitude must stay within 2e-6 of 1.0 without simulation steps.
        for (int constraints : {0, Dynamics::freeze_rotation, 16}) {
            auto s = Scene::create({0, 0, 0});
            auto ref = Scene::create({0, 0, 0});
            CHECK(s && ref);
            s->set_batch_compound_mass_for_test(true);
            Dynamics dyn;
            dyn.use_gravity = false;
            dyn.mass = 3.5f;
            dyn.constraints = constraints;
            const Pose start{{-105.f, -27.f, -0.1f}, {0.20019138f, -0.3503349f, 0.41039234f, 0.81778175f}};
            std::vector<Attachment> parts{{Capsule{1.8f, 3.2f}, {{0.f, 5.f, 0.5f}}, 0, ~0u, 850, false}};
            for (int i = 0; i < 8; ++i) {
                parts.push_back(
                    {Box{{0.375f, 0.625f, 0.5f}}, {{i % 2 ? 0.5f : -0.5f, i + 1.f, 0.5f}}, 0, ~0u, 851u + i, false});
            }
            parts.push_back({unit, {}, 0, ~0u, 899, true});
            const BodyId id = s->add_moving(start, dyn, parts);
            CHECK(id);
            for (int iter = 1; iter <= 256; ++iter) {
                for (int i = 0; i < 8; ++i) {
                    parts[i + 1].local.position.z = 0.5f + (((i + 3) * iter) % 19 - 9) / 64.f;
                }
                parts.back().local.position.x = iter * 0.125f;
                CHECK(s->set_shape_local_poses(id, parts, dyn));
                const auto p = s->pose(id);
                CHECK(p);
                const auto& q = p->rotation;
                const float qlen2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
                CHECK(near(qlen2, 1.f, 2e-6f));
                CHECK(approx_vec(p->position, start.position, 2e-3f));
                CHECK(approx_quat(q, start.rotation, 1e-4f));
            }
            const BodyId ref_id = ref->add_moving(start, dyn, parts);
            CHECK(ref_id);
            const auto mp = s->mass_properties(id);
            const auto mpr = ref->mass_properties(ref_id);
            CHECK(mp && mpr);
            CHECK(approx_vec(mp->center_of_mass, mpr->center_of_mass, 1e-5f));
            CHECK(approx_vec(mp->inertia_tensor, mpr->inertia_tensor, 1e-4f));
        }

        // Explicit 32-, 64-, and 65-shape compound boundary tests (mask bits 31, 63, and > 64 fallback).
        for (uint32_t shape_count : {32u, 64u, 65u}) {
            for (bool batch_mode : {false, true}) {
                auto s = Scene::create({0, 0, 0});
                auto ref = Scene::create({0, 0, 0});
                CHECK(s && ref);
                s->set_batch_compound_mass_for_test(batch_mode);
                Dynamics dyn;
                dyn.use_gravity = false;
                dyn.mass = 10.f;
                dyn.constraints = Dynamics::freeze_rotation;
                std::vector<Attachment> shapes;
                shapes.reserve(shape_count);
                for (uint32_t i = 0; i < shape_count; ++i) {
                    shapes.push_back({Box{{0.25f, 0.25f, 0.25f}}, {{float(i) * 2.f, 0.f, 0.f}}, 0, ~0u, 900u + i, false});
                }
                const BodyId id = s->add_moving({{0.f, 10.f, 0.f}}, dyn, shapes);
                CHECK(id);
                const uint32_t last = shape_count - 1u;
                shapes[last].local.position = {float(last) * 2.f, 0.f, 5.f};
                const uint64_t mask = (shape_count <= 64u) ? (uint64_t(1) << last) : ~uint64_t(0);
                const uint64_t ms_before = s->mass_solves_for_test();
                const uint64_t su_before = s->shape_pose_updates_for_test();
                bool solid_changed = false;
                CHECK(s->set_shape_local_poses(id, shapes, dyn, &solid_changed, nullptr, nullptr, false, {}, mask));
                CHECK(solid_changed);
                CHECK(s->mass_solves_for_test() == ms_before + 1u);
                CHECK(s->shape_pose_updates_for_test() == su_before + 1u);
                const auto hit_new = s->raycast({float(last) * 2.f, 12.f, 5.f}, {0.f, -1.f, 0.f}, 4.f);
                const auto hit_old = s->raycast({float(last) * 2.f, 12.f, 0.f}, {0.f, -1.f, 0.f}, 4.f);
                CHECK(hit_new.has_value() && hit_new->collider == 900u + last);
                CHECK(!hit_old.has_value());
                const BodyId ref_id = ref->add_moving({{0.f, 10.f, 0.f}}, dyn, shapes);
                CHECK(ref_id);
                const auto mp = s->mass_properties(id);
                const auto mpr = ref->mass_properties(ref_id);
                CHECK(mp && mpr && approx_vec(mp->center_of_mass, mpr->center_of_mass, 1e-4f));
            }
        }
    }
    std::puts("Physics3D scene tests passed");
}
