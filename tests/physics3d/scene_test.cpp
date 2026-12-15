#include "physics3d/scene.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>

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

}  // namespace

int main() {
    dynamics();
    queries();
    lifetime_and_validation();
    many_bodies();
    std::puts("Physics3D scene tests passed");
}
