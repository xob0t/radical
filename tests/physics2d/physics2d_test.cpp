// Physics2D against the whole engine with no managed runtime loaded: native GameObjects, Rigidbody2Ds and
// colliders, stepped as the player's FixedUpdate does, with the step's events read through a test sink.
// - a dynamic box falls under gravity and comes to rest on a static ground box;
// - a kinematic body moving through a static trigger gives TriggerEnter, Stay, then Exit;
// - raycasts hit and miss, honour layer masks, queriesHitTriggers, and start-in-collider;
// - the layer collision matrix stops a box falling through the ground only when the layers collide;
// - a one-way PlatformEffector2D lets a body rise through from below and then holds it from above;
// - MovePosition reaches its target in one step; overlaps, shape casts, polygon colliders, destroyed and disabled
//   colliders.
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "core/object.h"
#include "physics2d/physics2d.h"
#include "player/player.h"

using namespace radical;
using namespace radical::physics2d;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

std::vector<Event> g_seen;
void sink(const Event& e) { g_seen.push_back(e); }

int count(EventKind k, int32_t a, int32_t b) {
    int n = 0;
    for (const Event& e : g_seen)
        if (e.kind == k && ((e.collider_a == a && e.collider_b == b) || (e.collider_a == b && e.collider_b == a))) n++;
    return n;
}

GameObject* make_go(const char* name, Vector3 pos, int32_t layer = 0) {
    GameObject* go = player::create_game_object(name);
    go->transform()->local_position = pos;
    go->layer = layer;
    go->scene_handle = 1;
    return go;
}

Collider2D* add_box(GameObject* go, Vector2 size, bool trigger = false) {
    auto* c = new Collider2D(ClassID::BoxCollider2D);
    c->size = size;
    c->is_trigger = trigger;
    go->add_component(c);
    mark_dirty();
    return c;
}

Collider2D* add_circle(GameObject* go, float r) {
    auto* c = new Collider2D(ClassID::CircleCollider2D);
    c->radius = r;
    go->add_component(c);
    mark_dirty();
    return c;
}

Rigidbody2D* add_body(GameObject* go, int32_t type = 0) {
    auto* rb = new Rigidbody2D();
    rb->body_type = type;
    go->add_component(rb);
    mark_dirty();
    return rb;
}

void steps(int n, float dt = 0.02f) {
    for (int i = 0; i < n; i++) fixed_update(dt);
}

void destroy(GameObject* go) {
    for (Component* c : std::vector<Component*>(go->components)) retire_object(c);
    retire_object(go);
    flush_graveyard();
}

void begin() {
    reset_for_test();
    set_event_sink(sink);
    g_seen.clear();
}

}  // namespace

int main() {
    // 1. A box falls onto the ground and rests there; its Transform follows its body.
    {
        begin();
        GameObject* ground = make_go("ground", {0, 0, 0});
        add_box(ground, {20, 1});
        GameObject* box = make_go("box", {0, 5, 0});
        add_box(box, {1, 1});
        Rigidbody2D* rb = add_body(box);
        steps(1);
        expect(box->transform()->position().y < 5.0f, "the box starts falling");
        steps(200);
        const float y = box->transform()->position().y;
        expect(std::fabs(y - 1.0f) < 0.05f, ("the box rests on the ground (y " + std::to_string(y) + ")").c_str());
        expect(std::fabs(body_velocity(rb).y) < 0.05f, "and stops");
        Collider2D* gc = static_cast<Collider2D*>(ground->components[1]);
        Collider2D* bc = static_cast<Collider2D*>(box->components[1]);
        expect(count(EventKind::CollisionEnter, gc->instance_id, bc->instance_id) == 1, "one CollisionEnter");
        expect(count(EventKind::CollisionStay, gc->instance_id, bc->instance_id) > 10, "CollisionStay every step after");
        expect(touching(gc, bc), "IsTouching");
        // The contact's normal, from the ground (b or a) toward the box.
        bool normal_up = false;
        for (const Event& e : g_seen)
            if (e.kind == EventKind::CollisionEnter && !e.contacts.empty()) {
                const float ny = e.collider_a == bc->instance_id ? e.contacts[0].normal.y : -e.contacts[0].normal.y;
                normal_up = ny > 0.9f;
            }
        expect(normal_up, "the box's contact normal points up, away from the ground");
        // Teleport: moving the Transform moves the body at the next step.
        box->transform()->set_position({10, 10, 0});
        steps(1);
        expect(box->transform()->position().x == 10 && box->transform()->position().y < 10, "Transform teleports the body");
        g_seen.clear();
        steps(2);
        expect(count(EventKind::CollisionExit, gc->instance_id, bc->instance_id) == 0 &&
                   !touching(gc, bc),
               "no longer touching after the teleport");
        destroy(box);
        destroy(ground);
    }

    // 2. A kinematic body passes through a static trigger: Enter, Stay, Exit.
    {
        begin();
        GameObject* zone = make_go("zone", {0, 0, 0});
        Collider2D* trig = add_box(zone, {2, 2}, true);
        GameObject* mover = make_go("mover", {-5, 0, 0});
        Collider2D* mc = add_circle(mover, 0.25f);
        Rigidbody2D* rb = add_body(mover, 1);
        set_body_velocity(rb, {5, 0});
        int entered_at = -1, exited_at = -1;
        for (int i = 0; i < 150 && exited_at < 0; i++) {
            g_seen.clear();
            steps(1);
            if (count(EventKind::TriggerEnter, trig->instance_id, mc->instance_id)) entered_at = i;
            if (count(EventKind::TriggerExit, trig->instance_id, mc->instance_id)) exited_at = i;
        }
        expect(entered_at > 0 && exited_at > entered_at, "TriggerEnter, then TriggerExit");
        expect(entered_at >= 30 && entered_at <= 40, ("enter when the circle reaches the zone (step " +
                                                       std::to_string(entered_at) + ")").c_str());
        // No collision events for triggers, and the kinematic body isn't stopped.
        expect(mover->transform()->position().x > 1.2f, "the trigger doesn't stop the body");
        destroy(mover);
        destroy(zone);
    }

    // 3. Raycasts: hit, miss, layer masks, triggers, starting inside.
    {
        begin();
        GameObject* wall = make_go("wall", {5, 0, 0}, 8);
        Collider2D* wc = add_box(wall, {1, 4});
        GameObject* sensor = make_go("sensor", {2, 0, 0}, 9);
        Collider2D* sc = add_box(sensor, {1, 1}, true);
        steps(1);
        ContactFilter all;
        std::vector<Hit> hits = raycast({0, 0}, {1, 0}, 100, all);
        expect(hits.size() == 2 && hits[0].collider == sc && hits[1].collider == wc, "ray hits the trigger, then the wall");
        if (hits.size() == 2) {
            expect(std::fabs(hits[1].point.x - 4.5f) < 0.02f && std::fabs(hits[1].distance - 4.5f) < 0.02f,
                   "hit point and distance");
            expect(hits[1].normal.x < -0.99f, "hit normal faces the ray");
        }
        ContactFilter no_triggers;
        no_triggers.use_triggers = false;
        hits = raycast({0, 0}, {1, 0}, 100, no_triggers);
        expect(hits.size() == 1 && hits[0].collider == wc, "triggers filtered out");
        ContactFilter only9;
        only9.use_layer_mask = true;
        only9.layer_mask = 1 << 9;
        hits = raycast({0, 0}, {1, 0}, 100, only9);
        expect(hits.size() == 1 && hits[0].collider == sc, "layer mask keeps layer 9 only");
        expect(raycast({0, 0}, {-1, 0}, 100, all).empty(), "ray the other way misses");
        expect(raycast({0, 0}, {1, 0}, 1, all).empty(), "short ray misses");
        expect(raycast({0, 10}, {1, 0}, 100, all).empty(), "ray above misses");
        hits = raycast({5, 0}, {1, 0}, 100, no_triggers);
        expect(hits.size() == 1 && hits[0].distance == 0 && hits[0].fraction == 0, "ray from inside: hit at 0");
        settings().queries_start_in_colliders = false;
        expect(raycast({5, 0}, {1, 0}, 100, no_triggers).empty(), "queriesStartInColliders off: none");
        settings().queries_start_in_colliders = true;
        // Overlaps and casts.
        expect(overlap_point({5, 1.5f}, all).size() == 1, "OverlapPoint");
        expect(overlap_point({5, 2.5f}, all).empty(), "OverlapPoint outside");
        expect(overlap_shape(0, {3.5f, 0}, {1.1f, 1.1f}, 0, 0, all).size() == 2, "OverlapCircle touches both");
        std::vector<Hit> cast = shape_cast(0, {0, 0}, {0.5f, 0.5f}, 0, 0, {1, 0}, 100, no_triggers);
        expect(cast.size() == 1 && std::fabs(cast[0].distance - 4.0f) < 0.03f && cast[0].normal.x < -0.99f,
               ("CircleCast stops one radius short (" + (cast.empty() ? std::string("none") :
                std::to_string(cast[0].distance) + ", n " + std::to_string(cast[0].normal.x)) + ")").c_str());
        cast = shape_cast(1, {0, 0}, {1, 1}, 0, 0, {1, 0}, 100, no_triggers);
        expect(cast.size() == 1 && std::fabs(cast[0].distance - 4.0f) < 0.03f, "BoxCast");
        Vector2 lo, hi;
        expect(collider_bounds(wc, lo, hi) && std::fabs(lo.x - 4.5f) < 1e-3f && std::fabs(hi.y - 2) < 1e-3f, "bounds");
        // A disabled collider leaves queries at once.
        wc->enabled = false;
        mark_dirty();
        expect(raycast({0, 0}, {1, 0}, 100, no_triggers).empty(), "disabled collider not hit");
        wc->enabled = true;
        mark_dirty();
        expect(raycast({0, 0}, {1, 0}, 100, no_triggers).size() == 1, "enabled again");
        destroy(wall);
        expect(raycast({0, 0}, {1, 0}, 100, no_triggers).empty(), "destroyed collider gone");
        destroy(sensor);
    }

    // 4. The layer matrix: a box on layer 8 falls through ground on layer 9 when 8 and 9 don't collide.
    {
        begin();
        settings().layer_collision[8] &= ~(1u << 9);
        settings().layer_collision[9] &= ~(1u << 8);
        GameObject* ground = make_go("ground", {0, 0, 0}, 9);
        add_box(ground, {20, 1});
        GameObject* box = make_go("box", {0, 3, 0}, 8);
        add_box(box, {1, 1});
        add_body(box);
        GameObject* box2 = make_go("box0", {3, 3, 0}, 0);
        add_box(box2, {1, 1});
        add_body(box2);
        steps(100);
        expect(box->transform()->position().y < -5, "layer 8 falls through layer 9");
        expect(std::fabs(box2->transform()->position().y - 1) < 0.05f, "layer 0 lands on layer 9");
        destroy(box);
        destroy(box2);
        destroy(ground);
    }

    // 5. One-way platform: a body thrown up passes through, then lands on top.
    {
        begin();
        GameObject* plat = make_go("platform", {0, 2, 0});
        Collider2D* pc = add_box(plat, {6, 0.5f});
        pc->used_by_effector = true;
        auto* eff = new PlatformEffector2D();
        eff->surface_arc = 120;
        plat->add_component(eff);
        GameObject* ball = make_go("ball", {0, 0, 0});
        add_circle(ball, 0.25f);
        Rigidbody2D* rb = add_body(ball);
        steps(1);
        set_body_velocity(rb, {0, 10});
        float top = -100;
        for (int i = 0; i < 150; i++) {
            steps(1);
            top = std::max(top, ball->transform()->position().y);
        }
        const float y = ball->transform()->position().y;
        expect(top > 2.5f, "the ball rises through the platform from below");
        expect(std::fabs(y - 2.5f) < 0.05f, ("then rests on top (y " + std::to_string(y) + ")").c_str());
        // Without one-way, the ball can't come up from below.
        destroy(ball);
        eff->use_one_way = false;
        GameObject* ball2 = make_go("ball2", {0, 0, 0});
        add_circle(ball2, 0.25f);
        Rigidbody2D* rb2 = add_body(ball2);
        steps(1);
        set_body_velocity(rb2, {0, 10});
        float top2 = -100;
        for (int i = 0; i < 60; i++) {
            steps(1);
            top2 = std::max(top2, ball2->transform()->position().y);
        }
        expect(top2 < 1.8f, "a two-way platform blocks it");
        destroy(ball2);
        destroy(plat);
    }

    // 6. MovePosition on a kinematic body, a concave polygon, frozen rotation and position.
    {
        begin();
        GameObject* k = make_go("kinematic", {0, 0, 0});
        add_box(k, {1, 1});
        Rigidbody2D* rb = add_body(k, 1);
        steps(1);
        rb->move_position = true;
        // Within a step's maximum translation (maxTranslationSpeed 100 at 50 Hz: 2 units), as in Unity.
        rb->move_target = {0.6f, 0.8f};
        steps(1);
        const Vector3 p = k->transform()->position();
        expect(std::fabs(p.x - 0.6f) < 1e-3f && std::fabs(p.y - 0.8f) < 1e-3f,
               "MovePosition reaches the target in one step");
        steps(1);
        expect(std::fabs(k->transform()->position().x - 0.6f) < 1e-3f, "and stops there");

        // A U-shaped polygon: a small ball dropped into it rests on its floor, inside.
        GameObject* cup = make_go("cup", {10, 0, 0});
        auto* poly = new Collider2D(ClassID::PolygonCollider2D);
        poly->paths = {{{-2, 0}, {2, 0}, {2, 3}, {1.5f, 3}, {1.5f, 0.5f}, {-1.5f, 0.5f}, {-1.5f, 3}, {-2, 3}}};
        cup->add_component(poly);
        GameObject* ball = make_go("ball", {10, 2, 0});
        add_circle(ball, 0.25f);
        add_body(ball);
        steps(150);
        const float by = ball->transform()->position().y;
        expect(std::fabs(by - 0.75f) < 0.05f, ("the ball rests inside the concave cup (y " + std::to_string(by) + ")").c_str());
        destroy(ball);
        destroy(cup);

        // Frozen X: gravity still moves Y; a push in X does nothing.
        GameObject* f = make_go("frozen", {20, 5, 0});
        add_box(f, {1, 1});
        Rigidbody2D* frb = add_body(f);
        frb->constraints = 1 | 4;
        body_changed(frb);
        steps(1);
        set_body_velocity(frb, {5, 0});
        steps(10);
        expect(std::fabs(f->transform()->position().x - 20) < 1e-4f && f->transform()->position().y < 5,
               "FreezePositionX holds x, y falls");
        destroy(f);
        destroy(k);
    }

    // 7. A collider under a Rigidbody2D's child moves with the body; removing the body makes it static.
    {
        begin();
        GameObject* parent = make_go("parent", {0, 5, 0});
        Rigidbody2D* rb = add_body(parent, 1);
        GameObject* child = make_go("child", {0, 0, 0});
        child->transform()->set_parent(parent->transform(), false);
        child->transform()->local_position = {2, 0, 0};
        Collider2D* cc = add_box(child, {1, 1});
        steps(1);
        expect(rigidbody_of(cc) == rb, "the child's collider is attached to the parent's body");
        set_body_velocity(rb, {0, -1});
        steps(50);
        ContactFilter all;
        std::vector<Collider2D*> hit = overlap_point({2, 4}, all);
        expect(hit.size() == 1 && hit[0] == cc, "the child collider moved down with the body");
        retire_object(rb);
        flush_graveyard();
        steps(1);
        expect(rigidbody_of(cc) == nullptr && overlap_point({2, 4}, all).size() == 1,
               "without the body the collider stays, static");
        destroy(child);
        destroy(parent);
    }

    if (g_failures) {
        std::printf("%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("physics2d: all passed\n");
    return 0;
}
