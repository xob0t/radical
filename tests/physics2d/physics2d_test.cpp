// Physics2D against the whole engine with no managed runtime loaded: native GameObjects, Rigidbody2Ds and
// colliders, stepped as the player's FixedUpdate does, with the step's events read through a test sink.
// - a dynamic box falls under gravity and comes to rest on a static ground box;
// - a kinematic body moving through a static trigger gives TriggerEnter, Stay, then Exit;
// - raycasts hit and miss, honour layer masks, queriesHitTriggers, and start-in-collider;
// - the layer collision matrix stops a box falling through the ground only when the layers collide;
// - a one-way PlatformEffector2D lets a body rise through from below and then holds it from above;
// - MovePosition reaches its target in one step; overlaps, shape casts, polygon colliders, destroyed and disabled
//   colliders;
// - MovePosition ignores gravity and damping; a body without colliders has its mass; a body frozen on X and Y is
//   immovable; a child body keeps its pose under a moving parent body;
// - a solid made a trigger and a collider disabled and enabled between steps give Exit then Enter; no Exit with
//   callbacksOnDisable off; a handler destroying a collider drops the later Enter about it;
// - Collision2D's relative velocity is the impact's; no collision Stay while asleep;
// - layerOverridePriority settles conflicting include/exclude; simulationLayers hold bodies still;
// - overlaps by increasing z, the distance normal from B to A, a capsule's mass, SetActive leaving queries at once;
// - Box2D's no-pair sensor proxies (physics2d.cmake): no sensor contacts, queries still find sensors.
// - layer-pruned query walks (physics2d.cmake): overlaps, raycasts and points on a crowd of colliders on every layer,
//   solid and trigger, find what a brute-force test finds while colliders move, change layer, turn trigger, leave and
//   come back.
// - joints: enableCollision off keeps the joined bodies (or, with no connected body, the body and every collider
//   without a Rigidbody2D) apart, solid and trigger; auto-configured connected anchor and distance; anchors under a
//   mirrored, scaled Transform; the spring from each step's effective mass; in-place changes; breaking.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "assets/assets.h"
#include "box2d/b2_distance_joint.h"
#include "box2d/box2d.h"
#include "core/object.h"
#include "particles/particles.h"
#include "physics2d/physics2d.h"
#include "player/director.h"
#include "player/player.h"
#include "render/camera.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "serialize/asset_db.h"
#include "test_assert.h"
#include "test_runner.h"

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
    go->transform()->set_local_position(pos);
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

Joint2D* add_spring(GameObject* go, Rigidbody2D* connected, Vector2 anchor, Vector2 connected_anchor, float distance,
                    float frequency, bool enable_collision) {
    auto* j = new Joint2D(ClassID::SpringJoint2D);
    j->connected_body_id = connected ? connected->instance_id : 0;
    j->anchor = anchor;
    j->connected_anchor = connected_anchor;
    j->auto_configure_connected_anchor = false;
    j->auto_configure_distance = false;
    j->distance = distance;
    j->frequency = frequency;
    j->enable_collision = enable_collision;
    go->add_component(j);
    return j;
}

void set_scale(GameObject* go, Vector3 s) {
    go->transform()->local_scale = s;
    go->transform()->mark_transform_changed();
}

std::vector<int32_t> g_broke;
void break_sink(Joint2D* j) { g_broke.push_back(j->instance_id); }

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

RADICAL_TEST_MAIN() {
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
        // A layer change shows in the next query, before any step (queries filter fixtures by a copy of the layer).
        wall->layer = 9;
        bump_layer_generation();
        expect(raycast({0, 0}, {1, 0}, 100, only9).size() == 2, "the wall moved to layer 9");
        std::vector<Collider2D*> on9;
        overlap_shape(1, {5, 0}, {0.5f, 0.5f}, 0, 0, only9, on9);
        expect(on9.size() == 1 && on9[0] == wc, "overlap sees the wall on layer 9");
        wall->layer = 8;
        bump_layer_generation();
        expect(raycast({0, 0}, {1, 0}, 100, only9).size() == 1, "and back on layer 8");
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
        // The first hit (Physics2D.Raycast's), the ray clipped as it goes, is raycast()'s first.
        Hit first;
        expect(raycast_first({0, 0}, {1, 0}, 100, all, first) && first.collider == sc &&
                   std::fabs(first.distance - 1.5f) < 0.02f && std::fabs(first.fraction - 0.015f) < 1e-3f,
               "first hit: the trigger");
        expect(raycast_first({0, 0}, {1, 0}, 100, no_triggers, first) && first.collider == wc, "first hit: the wall");
        expect(raycast_first({5, 0}, {1, 0}, 100, no_triggers, first) && first.collider == wc && first.fraction == 0,
               "first hit from inside");
        expect(!raycast_first({0, 10}, {1, 0}, 100, all, first), "first hit: none above");
        // The legacy queries' depth range -inf..inf keeps every z; a finite range still filters by z.
        ContactFilter legacy = all;
        legacy.use_depth = true;
        expect(raycast({0, 0}, {1, 0}, 100, legacy).size() == 2, "depth -inf..inf keeps all");
        legacy.use_outside_depth = true;
        expect(raycast({0, 0}, {1, 0}, 100, legacy).empty(), "nothing is outside -inf..inf");
        legacy.use_outside_depth = false;
        legacy.min_depth = 1;
        legacy.max_depth = 2;
        expect(raycast({0, 0}, {1, 0}, 100, legacy).empty(), "depth 1..2 leaves out z 0");
        // A query's output vector is reused: cleared, then filled.
        std::vector<Collider2D*> found{wc, wc, wc};
        overlap_shape(0, {3.5f, 0}, {1.1f, 1.1f}, 0, 0, all, found);
        expect(found.size() == 2, "overlap into a used vector");
        overlap_collider(sc, all, found);
        expect(found.empty(), "the sensor overlaps nothing");
        overlap_shape(1, {5, 0}, {0.5f, 0.5f}, 0, 0, all, found);
        expect(found.size() == 1 && found[0] == wc, "a box inside the wall");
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

    // 3b. The one-hit raycast is raycast()'s first hit, ties included: two identical colliders in the same place, the
    // lower instance id first whichever the tree visits first (each pair is checked again after the first collider's
    // fixture is made again), along rays whose hit fraction rounds (Box2D's circle test checks a <= maxFraction * rr,
    // then returns a / rr).
    {
        auto check = [](const char* what, Collider2D* a, Collider2D* b, float x0, float y0) {
            Collider2D* lo = a->instance_id < b->instance_id ? a : b;
            ContactFilter all;
            int bad = 0, both = 0;
            for (int i = 0; i < 400; i++) {
                const float dist = 2.0f + 0.0371f * float(i);
                const Vector2 origin{x0 - dist * 0.61f, y0 + 0.013f * float(i % 7)};
                std::vector<Hit> hits = raycast(origin, {1, 0}, dist, all);
                Hit first;
                const bool any = raycast_first(origin, {1, 0}, dist, all, first);
                if (hits.empty() != !any) {
                    bad++;
                    continue;
                }
                if (hits.empty()) continue;
                if (hits.size() >= 2) both++;
                if (first.collider != hits.front().collider || first.fraction != hits.front().fraction ||
                    first.collider != lo)
                    bad++;
            }
            expect(bad == 0 && both > 0, (std::string(what) + ": one-hit raycast = raycast().front(), the lower id (" +
                                          std::to_string(bad) + " off, " + std::to_string(both) + " ties)").c_str());
        };
        begin();
        GameObject* ga = make_go("circle a", {3.7f, 1.3f, 0});
        Collider2D* ca = add_circle(ga, 0.75f);
        GameObject* gb = make_go("circle b", {3.7f, 1.3f, 0});
        Collider2D* cb = add_circle(gb, 0.75f);
        steps(1);
        check("coincident circles", ca, cb, 3.7f, 1.3f);
        // The first collider's fixture made again: now it is the newer proxy in the tree.
        ca->radius = 0.75f;
        collider_changed(ca);
        steps(1);
        check("coincident circles, rebuilt", ca, cb, 3.7f, 1.3f);
        destroy(ga);
        destroy(gb);
        GameObject* gc = make_go("box c", {-2.3f, 0.7f, 0});
        Collider2D* cc = add_box(gc, {1.3f, 0.9f});
        GameObject* gd = make_go("box d", {-2.3f, 0.7f, 0});
        Collider2D* cd = add_box(gd, {1.3f, 0.9f});
        steps(1);
        check("coincident boxes", cc, cd, -2.3f, 0.7f);
        cc->size = {1.3f, 0.9f};
        collider_changed(cc);
        steps(1);
        check("coincident boxes, rebuilt", cc, cd, -2.3f, 0.7f);
        destroy(gc);
        destroy(gd);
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
        int disabled_enters = 0, enabled_enters = 0, exits = 0;
        for (int i = 0; i < 150; i++) {
            steps(1);
            for (const Event& e : last_events()) {
                if (e.kind == EventKind::CollisionEnter) {
                    if (e.enabled) enabled_enters++;
                    else disabled_enters++;
                } else if (e.kind == EventKind::CollisionExit) {
                    exits++;
                }
            }
            top = std::max(top, ball->transform()->position().y);
        }
        const float y = ball->transform()->position().y;
        expect(top > 2.5f, "the ball rises through the platform from below");
        expect(std::fabs(y - 2.5f) < 0.05f, ("then rests on top (y " + std::to_string(y) + ")").c_str());
        expect(disabled_enters == 1 && exits >= 1 && enabled_enters == 1,
               "one-way pass-through reports disabled CollisionEnter/Exit, then enabled CollisionEnter on landing");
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
        note_move(rb, true, false);  // as Rigidbody2D.MovePosition does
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
        child->transform()->set_local_position({2, 0, 0});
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

    // 8. MovePosition ignores gravity and damping for its step; a body with no colliders has Rigidbody2D.mass.
    {
        begin();
        GameObject* m = make_go("mover", {0, 0, 0});
        add_box(m, {1, 1});
        Rigidbody2D* rb = add_body(m);
        rb->linear_damping = 10;
        body_changed(rb);
        steps(1);
        const Vector3 start = m->transform()->position();
        rb->move_position = true;
        rb->move_target = {start.x + 1, start.y};
        note_move(rb, true, false);
        steps(1);
        const Vector3 p = m->transform()->position();
        expect(std::fabs(p.x - (start.x + 1)) < 1e-4f && std::fabs(p.y - start.y) < 1e-4f,
               ("MovePosition lands on its target under gravity and damping (" + std::to_string(p.x) + ", " +
                std::to_string(p.y) + ")").c_str());
        destroy(m);

        // A MovePosition asked while the body is out of the world is dropped by the step it misses, not applied when
        // the body comes back (the per-step passes walk only the bodies in the world).
        GameObject* away = make_go("away", {5, 5, 0});
        add_box(away, {1, 1});
        Rigidbody2D* arb = add_body(away, 1);
        steps(1);
        player::set_active(away, false);
        steps(1);
        expect(!arb->body, "a deactivated body leaves the world");
        arb->move_position = true;
        arb->move_target = {9, 9};
        note_move(arb, true, false);
        steps(1);
        player::set_active(away, true);
        steps(1);
        const Vector3 ap = away->transform()->position();
        expect(arb->body && std::fabs(ap.x - 5) < 1e-4f && std::fabs(ap.y - 5) < 1e-4f,
               "a MovePosition asked out of the world is dropped by the step it missed");
        destroy(away);

        GameObject* bare = make_go("bare", {0, 3, 0});
        Rigidbody2D* brb = add_body(bare);
        brb->mass = 2;
        steps(1);
        expect(brb->body && std::fabs(brb->body->GetMass() - 2) < 1e-5f, "a body without colliders has its mass");
        expect(bare->transform()->position().y < 3, "and falls");
        destroy(bare);
    }

    // 9. Frozen on X and Y: immovable to what hits it. Nested bodies: a child body keeps its own pose.
    {
        begin();
        settings().gravity = {0, 0};
        GameObject* wall = make_go("wall", {0, 0, 0});
        add_box(wall, {1, 1});
        Rigidbody2D* anchor = add_body(wall);
        anchor->constraints = 7;
        body_changed(anchor);
        GameObject* shot = make_go("shot", {-1.2f, 0, 0});
        add_box(shot, {1, 1});
        Rigidbody2D* srb = add_body(shot);
        srb->constraints = 4;
        body_changed(srb);
        steps(1);
        set_body_velocity(srb, {8, 0});
        steps(10);
        expect(wall->transform()->position().x == 0, "a body frozen on X and Y isn't pushed");
        expect(body_velocity(srb).x < 0.5f && shot->transform()->position().x < -0.98f, "and stops what hits it");
        destroy(shot);
        destroy(wall);

        // Nested bodies: a Dynamic child keeps its own world pose while a Kinematic child rides with its awake parent.
        GameObject* parent = make_go("parent", {0, 0, 0});
        Rigidbody2D* mover = add_body(parent, 1);
        GameObject* rider = make_go("rider", {0, 3, 0});
        Rigidbody2D* own = add_body(rider, 0);
        own->gravity_scale = 0;
        GameObject* kin_rider = make_go("kin_rider", {0, 5, 0});
        Rigidbody2D* kin_own = add_body(kin_rider, 1);
        player::set_parent(rider->transform(), parent->transform(), true);
        player::set_parent(kin_rider->transform(), parent->transform(), true);
        steps(1);
        set_body_velocity(mover, {1, 0});
        steps(1);
        expect(std::fabs(parent->transform()->position().x - 0.02f) < 1e-5f, "the parent body moved");
        expect(std::fabs(rider->transform()->position().x) < 1e-5f && std::fabs(body_pose(own).x) < 1e-5f,
               "the Dynamic child body's Transform stays where its body is");
        expect(std::fabs(kin_rider->transform()->position().x - 0.02f) < 1e-5f &&
                   std::fabs(kin_rider->transform()->local_position.x) < 1e-5f &&
                   std::fabs(body_pose(kin_own).x - 0.02f) < 1e-5f,
               "the Kinematic child body rides with its awake moving parent");
        destroy(kin_rider);
        destroy(rider);
        destroy(parent);
    }

    // 10. Pair changes between steps: solid to trigger, disabled and enabled again, a body that stops simulating.
    {
        begin();
        settings().gravity = {0, 0};
        GameObject* src = make_go("source", {0, 0, 0});
        Collider2D* sc = add_box(src, {4, 4});
        GameObject* dyn = make_go("dynamic", {0, 0, 0});
        Collider2D* dc = add_box(dyn, {1, 1});
        add_body(dyn);
        steps(1);
        expect(count(EventKind::CollisionEnter, sc->instance_id, dc->instance_id) == 1, "overlapping solids collide");
        g_seen.clear();
        sc->is_trigger = true;
        collider_changed(sc, true);
        steps(1);
        int exit_at = -1, enter_at = -1;
        for (size_t i = 0; i < g_seen.size(); i++) {
            if (g_seen[i].kind == EventKind::CollisionExit) exit_at = int(i);
            if (g_seen[i].kind == EventKind::TriggerEnter) enter_at = int(i);
        }
        expect(exit_at >= 0 && enter_at > exit_at, "made a trigger: CollisionExit, then TriggerEnter");
        destroy(dyn);
        destroy(src);

        GameObject* zone = make_go("zone", {0, 0, 0});
        Collider2D* trig = add_box(zone, {4, 4}, true);
        GameObject* visitor = make_go("visitor", {0, 0, 0});
        Collider2D* vc = add_box(visitor, {1, 1});
        Rigidbody2D* vrb = add_body(visitor, 1);
        steps(1);
        g_seen.clear();
        player::set_behaviour_enabled(trig, false);
        prepare_query();
        player::set_behaviour_enabled(trig, true);
        prepare_query();
        steps(1);
        expect(count(EventKind::TriggerExit, trig->instance_id, vc->instance_id) == 1 &&
                   count(EventKind::TriggerEnter, trig->instance_id, vc->instance_id) == 1 &&
                   count(EventKind::TriggerStay, trig->instance_id, vc->instance_id) == 0,
               "disabled and enabled between steps: Exit, then Enter");
        g_seen.clear();
        settings().callbacks_on_disable = false;
        vrb->simulated = false;
        body_changed(vrb);
        expect(!touching(trig, vc), "a body that stops simulating isn't touching");
        steps(1);
        // Unity (conformance probe physics2d-exit, unsimulate-update-off): simulated = false isn't a disable, so its
        // contacts end with an Exit at the next step whatever callbacksOnDisable says.
        expect(count(EventKind::TriggerExit, trig->instance_id, vc->instance_id) == 1,
               "a body that stops simulating: Exit at the next step, even with callbacksOnDisable off");
        vrb->simulated = true;
        body_changed(vrb);
        steps(1);
        expect(count(EventKind::TriggerEnter, trig->instance_id, vc->instance_id) == 1, "simulated again: Enter");
        g_seen.clear();
        player::set_behaviour_enabled(vc, false);
        expect(!touching(trig, vc), "a disabled collider isn't touching");
        steps(1);
        expect(count(EventKind::TriggerExit, trig->instance_id, vc->instance_id) == 0,
               "a disabled collider: no Exit with callbacksOnDisable off");
        settings().callbacks_on_disable = true;
        destroy(visitor);
        destroy(zone);
    }

    // Unity rejects these mutations inside an Exit. Native sinks can do both, even flushing the graveyard
    // before the activity transition resumes. A surviving system still has to finish its own deactivation.
    for (int mode = 0; mode < 4; ++mode) {
        begin();
        settings().gravity = {0, 0};
        static GameObject *root, *pool, *later, *removed;
        static bool destroy_root;
        destroy_root = (mode & 1) != 0;
        root = new GameObject();
        root->add_component(new RectTransform());
        root->scene_handle = 1;
        const int32_t root_id = root->instance_id;
        pool = make_go("pool", {});
        player::set_active(pool, false);
        auto* zone = make_go("zone", {});
        zone->transform()->set_parent(root->transform(), false);
        add_box(zone, {1, 1}, true);
        auto* visitor = make_go("visitor", {});
        add_body(visitor);
        add_box(visitor, {1, 1});
        later = make_go("later", {});
        later->transform()->set_parent(root->transform(), false);
        auto* ps = new particles::ParticleSystem();
        later->add_component(ps);
        particles::reconcile(ps);
        particles::emit(ps, 7);
        removed = make_go("removed", {});
        removed->transform()->set_parent(root->transform(), false);
        auto* mb = new MonoBehaviour();
        mb->enabled_active = true;
        removed->add_component(mb);
        removed->add_component(new PlayableDirector());
        removed->add_component(new particles::ParticleSystem());
        steps(1);
        const uint64_t epoch = graveyard_flush_epoch();
        set_event_sink([](const Event& e) {
            if (e.kind != EventKind::TriggerExit) return;
            player::set_parent(later->transform(), pool->transform(), false);
            player::destroy_immediate(destroy_root ? root : removed);
            flush_graveyard();
        });
        if (mode & 2) player::set_parent(root->transform(), pool->transform(), false);
        else player::set_active(root, false);
        set_event_sink(sink);
        expect(graveyard_flush_epoch() != epoch && (find_object(root_id) == nullptr) == destroy_root,
               "native Exit flushed the original hierarchy during deactivation");
        expect(later->transform()->parent == pool->transform() && !ps->playing && !ps->particle_count() &&
                   !ps->deactivation_depth && !ps->was_active,
               "surviving particle system completes deactivation after a native Exit flush");
        if (!destroy_root) player::destroy_immediate(root);
        player::destroy_immediate(pool);
        player::destroy_immediate(visitor);
        flush_graveyard();
    }

    // Unity rejects reactivation inside Exit. A native sink can still reactivate the object and call
    // the same Emit binding that an OnEnable would use, before the outer transition unwinds.
    {
        begin();
        settings().gravity = {0, 0};
        auto* zone = make_go("zone", {});
        static particles::ParticleSystem* ps;
        ps = new particles::ParticleSystem();
        zone->add_component(ps);
        particles::reconcile(ps);
        add_box(zone, {1, 1}, true);
        auto* visitor = make_go("visitor", {});
        add_body(visitor);
        add_box(visitor, {1, 1});
        steps(1);
        set_event_sink([](const Event& e) {
            if (e.kind != EventKind::TriggerExit) return;
            const auto emit = test::test_icall<void (*)(intptr_t, int32_t)>(
                "UnityEngine.ParticleSystem::Emit_Internal_Injected(System.IntPtr,System.Int32)");
            if (!emit) return;
            emit(reinterpret_cast<intptr_t>(ps), 1);
            expect(!ps->particle_count(), "Emit during deactivation ignores the inactive object");
            player::set_active(ps->game_object, true);
            emit(reinterpret_cast<intptr_t>(ps), 1);
        });
        player::set_active(zone, false);
        set_event_sink(sink);
        expect(zone->active_in_hierarchy() && !ps->deactivation_depth && ps->particle_count() == 1,
               "Emit on the reactivated object survives the outer deactivation");
        player::destroy_immediate(zone);
        player::destroy_immediate(visitor);
        flush_graveyard();
    }

    // 11. A handler that destroys a collider: the later Enter about it in the same batch is dropped.
    {
        begin();
        settings().gravity = {0, 0};
        GameObject* body = make_go("body", {0, 0, 0});
        add_box(body, {1, 1});
        add_body(body, 1);
        GameObject* s1 = make_go("sensor1", {0, 0, 0});
        static Collider2D* t1;
        static Collider2D* t2;
        static int enters;
        t1 = add_box(s1, {4, 4}, true);
        GameObject* s2 = make_go("sensor2", {0, 0, 0});
        t2 = add_box(s2, {4, 4}, true);
        enters = 0;
        set_event_sink([](const Event& e) {
            if (e.kind != EventKind::TriggerEnter) return;
            if (enters++ == 0) {  // the first handler destroys the other sensor
                const bool about_t1 = e.collider_a == t1->instance_id || e.collider_b == t1->instance_id;
                retire_object(about_t1 ? t2 : t1);
            }
        });
        steps(1);
        set_event_sink(sink);
        expect(enters == 1, "the Enter of a sensor a handler destroyed isn't delivered");
        flush_graveyard();
        destroy(s1);
        destroy(s2);
        destroy(body);
    }

    // 11b. A pooled object deactivated and re-spawned inside a handler of its first Enter, and put back in the world by
    // a query: its other Enter of that step is from a contact that ended, and isn't delivered (a new one comes at the
    // next step, once).
    {
        begin();
        settings().gravity = {0, 0};
        static GameObject* pooled;
        static int32_t first_zone, second_zone;
        static int handled;
        pooled = make_go("pooled", {0, 0, 0});
        Collider2D* pc = add_box(pooled, {1, 1});
        add_body(pooled, 1);
        GameObject* z1 = make_go("zone1", {0, 0, 0});
        Collider2D* t1 = add_box(z1, {4, 4}, true);
        GameObject* z2 = make_go("zone2", {0, 0, 0});
        Collider2D* t2 = add_box(z2, {4, 4}, true);
        first_zone = second_zone = 0;
        handled = 0;
        g_seen.clear();
        set_event_sink([](const Event& e) {
            sink(e);
            if (e.kind != EventKind::TriggerEnter || handled++ != 0) return;
            for (Component* c : pooled->components)
                if (c && is_collider(c->class_id)) {
                    const int32_t cid = c->instance_id;
                    first_zone = e.collider_a == cid ? e.collider_b : e.collider_a;
                }
            player::set_active(pooled, false);
            player::set_active(pooled, true);
            prepare_query();
        });
        steps(1);
        set_event_sink(sink);
        second_zone = first_zone == t1->instance_id ? t2->instance_id : t1->instance_id;
        expect(count(EventKind::TriggerEnter, second_zone, pc->instance_id) == 0,
               "re-spawned in a handler: the other zone's Enter of that step (an ended contact) isn't delivered");
        steps(1);
        expect(count(EventKind::TriggerEnter, second_zone, pc->instance_id) == 1,
               "re-spawned in a handler: the other zone's contact enters once, at the next step");
        expect(count(EventKind::TriggerEnter, first_zone, pc->instance_id) == 2,
               "re-spawned in a handler: its first zone's Exit, then a new Enter at the next step");
        destroy(pooled);
        destroy(z1);
        destroy(z2);
    }

    // 11c. Both Stays keep the contacts from the step even when a handler removes a fixture, queries the
    // world and tries to step again. Disabling the other collider from the deferred Exit queues another Exit.
    {
        begin();
        settings().auto_sync_transforms = true;
        settings().callbacks_on_disable = true;
        GameObject* floor = make_go("floor", {0, 0, 0});
        add_box(floor, {12, 1});
        GameObject* left = make_go("left", {-2, 1, 0});
        GameObject* right = make_go("right", {2, 1, 0});
        static Collider2D* a;
        static Collider2D* b;
        a = add_box(left, {1, 1});
        b = add_box(right, {1, 1});
        add_body(left);
        add_body(right);
        steps(1);
        g_seen.clear();
        set_event_sink([](const Event& e) {
            if (g_seen.empty()) {
                if (e.collider_a == b->instance_id || e.collider_b == b->instance_id) std::swap(a, b);
                player::set_behaviour_enabled(a, false);
                const float x = a->game_object->transform()->position().x;
                expect(overlap_point({x, 1}, {}).empty(), "a query in CollisionStay sees the disabled collider leave");
                expect(!simulate(0.02f), "no nested step from CollisionStay");
            } else if (g_seen.size() == 2 && e.kind == EventKind::CollisionExit) {
                player::set_behaviour_enabled(b, false);
            }
            sink(e);
        });
        steps(1);
        set_event_sink(sink);
        const auto& events = last_events();
        expect(g_seen.size() == 4 &&
                   g_seen[0].kind == EventKind::CollisionStay && g_seen[1].kind == EventKind::CollisionStay &&
                   g_seen[2].kind == EventKind::CollisionExit && g_seen[3].kind == EventKind::CollisionExit &&
                   g_seen[2].collider_a == g_seen[0].collider_a && g_seen[2].collider_b == g_seen[0].collider_b &&
                   g_seen[3].collider_a == g_seen[1].collider_a && g_seen[3].collider_b == g_seen[1].collider_b,
               "both Stays before their deferred Exits, including an Exit queued by the first Exit");
        expect(events.size() == 2 && g_seen.size() >= 2 && events[0].contacts.size() == 2 &&
                   events[1].contacts.size() == 2 && g_seen[0].contacts.size() == 2 && g_seen[1].contacts.size() == 2 &&
                   events[0].contacts[0].point.x * events[1].contacts[0].point.x < 0 &&
                   events[0].contacts[0].point.x == g_seen[0].contacts[0].point.x &&
                   events[1].contacts[0].point.x == g_seen[1].contacts[0].point.x,
               "the step and its handlers keep each box's contact points after fixture removal");
        destroy(left);
        destroy(right);
        destroy(floor);
    }

    // 12. Collision2D.relativeVelocity is the impact's; no collision Stay while both bodies sleep.
    {
        begin();
        GameObject* floor = make_go("floor", {0, -0.5f, 0});
        Collider2D* fc = add_box(floor, {6, 1});
        GameObject* falling = make_go("falling", {0, 0.7f, 0});
        Collider2D* fall_c = add_box(falling, {1, 1});
        Rigidbody2D* frb = add_body(falling);
        steps(1);
        set_body_velocity(frb, {0, -8});
        g_seen.clear();
        float impact = 0;
        for (int i = 0; i < 3 && impact == 0; i++) {
            steps(1);
            for (const Event& e : g_seen)
                if (e.kind == EventKind::CollisionEnter) impact = std::fabs(e.velocity_a.y - e.velocity_b.y);
        }
        expect(impact > 7, ("the Enter's relative velocity is the impact speed (" + std::to_string(impact) + ")").c_str());
        steps(60);
        frb->body->SetAwake(false);
        g_seen.clear();
        steps(1);
        expect(count(EventKind::CollisionStay, fc->instance_id, fall_c->instance_id) == 0, "no Stay while asleep");
        destroy(falling);
        destroy(floor);
    }

    // 13. Layer overrides and their priority; Physics2D.simulationLayers.
    {
        begin();
        GameObject* ground = make_go("ground", {0, 0, 0}, 9);
        Collider2D* gc = add_box(ground, {20, 1});
        GameObject* box = make_go("box", {0, 2, 0}, 8);
        Collider2D* bc = add_box(box, {1, 1});
        add_body(box);
        bc->exclude_layers = 1u << 9;  // the box excludes the ground...
        gc->include_layers = 1u << 8;  // ...the ground includes the box
        bc->layer_override_priority = 1;
        gc->layer_override_priority = 0;
        steps(60);
        expect(box->transform()->position().y < -1, "the higher priority's exclude wins: the box falls through");
        destroy(box);
        GameObject* box2 = make_go("box2", {0, 2, 0}, 8);
        Collider2D* bc2 = add_box(box2, {1, 1});
        add_body(box2);
        bc2->exclude_layers = 1u << 9;
        bc2->layer_override_priority = 0;
        gc->layer_override_priority = 1;
        steps(120);
        expect(std::fabs(box2->transform()->position().y - 1) < 0.05f, "the higher priority's include wins: it lands");
        destroy(box2);
        destroy(ground);

        settings().gravity = {0, 0};
        GameObject* m = make_go("masked", {0, 0, 0}, 3);
        add_box(m, {1, 1});
        Rigidbody2D* mrb = add_body(m);
        steps(1);
        set_body_velocity(mrb, {1, 0});
        simulate(0.02f, 0);
        expect(m->transform()->position().x == 0, "a body outside the simulated layers doesn't move");
        simulate(0.02f, 1u << 3);
        expect(std::fabs(m->transform()->position().x - 0.02f) < 1e-5f, "inside them it does");
        destroy(m);
        // A MovePosition/MoveRotation asked while the body is held by the layer mask waits for a step that runs it.
        GameObject* km = make_go("masked kinematic", {0, 0, 0}, 3);
        add_box(km, {1, 1});
        Rigidbody2D* krb = add_body(km, 1);
        steps(1);
        krb->move_position = true;
        krb->move_target = {0.5f, 0};
        krb->move_rotation = true;
        krb->move_angle = 0.25f;
        note_move(krb, true, true);
        simulate(0.02f, 0);
        simulate(0.02f, 0);
        expect(km->transform()->position().x == 0, "a held body's MovePosition waits");
        simulate(0.02f, 1u << 3);
        expect(std::fabs(km->transform()->position().x - 0.5f) < 1e-3f, "and lands when a step runs the body");
        expect(std::fabs(krb->body->GetAngle() - 0.25f) < 1e-3f, "MoveRotation too");
        destroy(km);
    }

    // 14. Overlaps by increasing z; distance normal from B to A; capsule mass; SetActive leaves queries at once.
    {
        begin();
        GameObject* high = make_go("high", {0, 0, 2});
        add_box(high, {1, 1});
        GameObject* low = make_go("low", {0, 0, -2});
        Collider2D* lc = add_box(low, {1, 1});
        GameObject* right = make_go("right", {3, 0, -2});
        Collider2D* rc = add_box(right, {1, 1});
        ContactFilter all;
        std::vector<Collider2D*> hits = overlap_shape(0, {0, 0}, {0.5f, 0.5f}, 0, 0, all);
        expect(hits.size() == 2 && hits[0] == lc, "overlaps start with the lowest z");
        const Distance d = collider_distance(lc, rc);
        expect(d.valid && d.normal.x < -0.99f && std::fabs(d.distance - 2) < 0.05f, "ColliderDistance2D normal points from B to A");
        player::set_active(low, false);
        hits = overlap_shape(0, {0, 0}, {0.5f, 0.5f}, 0, 0, all);
        expect(hits.size() == 1 && hits[0] != lc, "SetActive(false) leaves queries at once");
        player::set_active(low, true);
        expect(overlap_shape(0, {0, 0}, {0.5f, 0.5f}, 0, 0, all).size() == 2, "and comes back");
        destroy(right);
        destroy(low);
        destroy(high);

        GameObject* cap = make_go("capsule", {0, 0, 0});
        Rigidbody2D* crb = add_body(cap);
        crb->use_auto_mass = true;
        auto* capsule = new Collider2D(ClassID::CapsuleCollider2D);
        capsule->size = {1, 2};
        cap->add_component(capsule);
        mark_dirty();
        steps(1);
        const float expected = 1.0f + 3.14159265f * 0.25f;
        expect(crb->body && std::fabs(crb->body->GetMass() - expected) < 0.01f,
               ("capsule auto mass is its area (" + std::to_string(crb->body ? crb->body->GetMass() : 0) + ")").c_str());
        destroy(cap);
    }

    // Animated shape changes (collider_changed(c, false), as an Animator's Collider2D write does): a trigger made solid
    // wakes the sleeping body it overlaps; a hitbox shrunk to nothing still ends its contacts with an Exit (also with
    // callbacksOnDisable off); a query and an auto-mass read in the same frame see the new shape.
    {
        begin();
        GameObject* floor = make_go("floor", {0, -0.5f, 0});
        add_box(floor, {6, 1});
        GameObject* crate = make_go("crate", {0, 0.5f, 0});
        Collider2D* cc = add_box(crate, {1, 1});
        Rigidbody2D* crb = add_body(crate);
        GameObject* blade = make_go("blade", {0, 0.5f, 0});
        Collider2D* bc = add_box(blade, {0.5f, 0.5f}, true);
        steps(60);
        crb->body->SetAwake(false);
        g_seen.clear();
        bc->is_trigger = false;
        collider_changed(bc, false);
        steps(1);
        expect(crb->body->IsAwake(), "a trigger animated solid wakes the sleeping body it overlaps");
        expect(count(EventKind::CollisionEnter, bc->instance_id, cc->instance_id) == 1,
               "and its CollisionEnter comes at once");
        destroy(blade);
        destroy(crate);
        destroy(floor);

        begin();
        settings().callbacks_on_disable = false;
        GameObject* zone = make_go("zone", {0, 0, 0});
        Collider2D* hit = add_box(zone, {2, 2}, true);
        GameObject* target = make_go("target", {0, 0, 0});
        Collider2D* tc = add_box(target, {0.5f, 0.5f});
        add_body(target, 1);
        steps(2);
        expect(count(EventKind::TriggerEnter, hit->instance_id, tc->instance_id) == 1, "the hitbox's TriggerEnter");
        g_seen.clear();
        hit->size = {0, 0};
        collider_changed(hit, false);
        steps(1);
        expect(count(EventKind::TriggerExit, hit->instance_id, tc->instance_id) == 1,
               "a hitbox shrunk to nothing (enabled, no fixtures) ends with a TriggerExit, callbacksOnDisable off");
        settings().callbacks_on_disable = true;
        destroy(target);
        destroy(zone);

        begin();
        settings().auto_sync_transforms = false;
        GameObject* wall = make_go("wall", {5, 0, 0});
        Collider2D* wc = add_box(wall, {1, 4});
        GameObject* heavy = make_go("heavy", {0, 10, 0});
        Collider2D* hc = add_box(heavy, {1, 1});
        Rigidbody2D* hrb = add_body(heavy);
        hrb->use_auto_mass = true;
        body_changed(hrb);
        steps(1);
        ContactFilter all;
        wc->size = {3, 4};
        collider_changed(wc, false);
        std::vector<Hit> hits = raycast({0, 0}, {1, 0}, 100, all);
        expect(hits.size() == 1 && std::fabs(hits[0].point.x - 3.5f) < 0.02f,
               "a raycast in the same frame sees the grown wall (autoSyncTransforms off)");
        const float m1 = hrb->body->GetMass();
        hc->size = {2, 2};
        collider_changed(hc, false);
        apply_pending_shapes();  // what the mass getters do first
        expect(std::fabs(hrb->body->GetMass() - 4 * m1) < 0.01f, "an auto-mass read in the same frame sees the new size");
        settings().auto_sync_transforms = true;
        destroy(heavy);
        destroy(wall);
    }

    // 15. Pending runtime-created bodies and colliders enter Box2D in creation order (Object::creation), not
    //     instance_id order (runtime instance ids are negative and decreasing).
    {
        begin();
        GameObject* anchor = make_go("anchor", {0, -50, 0});
        add_box(anchor, {1, 1});
        steps(1);  // creates g_world and clears g_dirty_all so the next creations go through g_pending
        GameObject* g1 = make_go("first", {0, 0, 0});
        GameObject* g2 = make_go("second", {5, 0, 0});
        auto* rb1 = new Rigidbody2D();
        g1->add_component(rb1);
        auto* rb2 = new Rigidbody2D();
        g2->add_component(rb2);
        auto* c1 = new Collider2D(ClassID::BoxCollider2D);
        c1->size = {1, 1};
        g1->add_component(c1);
        auto* c2 = new Collider2D(ClassID::BoxCollider2D);
        c2->size = {2, 2};
        g1->add_component(c2);
        body_changed(rb1);
        body_changed(rb2);
        collider_changed(c1);
        collider_changed(c2);
        expect(rb1->creation < rb2->creation && rb1->instance_id > rb2->instance_id,
               "runtime bodies have increasing creation and decreasing negative instance_id");
        expect(c1->creation < c2->creation && c1->instance_id > c2->instance_id,
               "runtime colliders have increasing creation and decreasing negative instance_id");
        steps(1);
        // Box2D prepends each new body to the world's list and each new fixture to the body's list, so the second
        // created links -> next to the first created when inserted in creation order.
        expect(rb1->body && rb2->body && rb2->body->GetNext() == rb1->body,
               "pending runtime bodies enter Box2D in creation order (rb1 before rb2)");
        expect(!c1->fixtures.empty() && !c2->fixtures.empty() && c2->fixtures[0]->GetNext() == c1->fixtures[0],
               "pending runtime colliders enter Box2D in creation order (c1 before c2)");
        destroy(g2);
        destroy(g1);
        destroy(anchor);
    }

    // 16. Event ordering: Exit before Enter before Stay, triggers before collisions in each phase,
    //     deduplicated kinematic-kinematic trigger pairs, and exact touching() state.
    {
        begin();
        // Static trigger zone A (at x=0), static trigger zone B (at x=10), and static solid floor (at y=-1).
        GameObject* zone_a = make_go("zone_a", {0, 0, 0});
        Collider2D* ta = add_box(zone_a, {2, 2}, true);
        GameObject* zone_b = make_go("zone_b", {10, 0, 0});
        Collider2D* tb = add_box(zone_b, {2, 2}, true);
        GameObject* floor = make_go("floor", {0, -1, 0});
        Collider2D* fc = add_box(floor, {20, 1}, false);

        // Two kinematic triggers overlapping at x=0 (kinematic-kinematic trigger pair, deduplicated).
        GameObject* kin1 = make_go("kin1", {0, 0, 0});
        Collider2D* k1c = add_box(kin1, {1, 1}, true);
        add_body(kin1, 1);
        GameObject* kin2 = make_go("kin2", {0, 0, 0});
        Collider2D* k2c = add_box(kin2, {1, 1}, true);
        add_body(kin2, 1);

        // Dynamic solid box resting on floor (collision contact).
        GameObject* dyn = make_go("dyn", {5, -0.05f, 0});
        Collider2D* dc = add_box(dyn, {1, 1}, false);
        add_body(dyn, 0);

        // Step 1: all initial Enters happen; triggers before collisions.
        g_seen.clear();
        steps(1);
        expect(touching(ta, k1c) && touching(ta, k2c) && touching(k1c, k2c),
               "all overlapping static-kinematic and kinematic-kinematic trigger pairs are touching");
        expect(count(EventKind::TriggerEnter, k1c->instance_id, k2c->instance_id) == 1,
               "kinematic-kinematic trigger pair emits exactly one TriggerEnter (deduplicated)");
        expect(count(EventKind::CollisionEnter, fc->instance_id, dc->instance_id) == 1,
               "solid floor-box pair emits CollisionEnter");
        {
            int last_trig_enter = -1, first_coll_enter = 9999;
            for (int i = 0; i < int(g_seen.size()); i++) {
                if (g_seen[i].kind == EventKind::TriggerEnter) last_trig_enter = i;
                if (g_seen[i].kind == EventKind::CollisionEnter) first_coll_enter = std::min(first_coll_enter, i);
            }
            expect(last_trig_enter >= 0 && first_coll_enter < 9999 && last_trig_enter < first_coll_enter,
                   "TriggerEnter events precede CollisionEnter events");
        }

        // Step 2: move kin2 out of zone_a/kin1 and into zone_b -> simultaneously triggers Exit (ta,k2c), (k1c,k2c),
        //         Enter (tb,k2c), and Stay (ta,k1c) + CollisionStay (fc,dc).
        kin2->transform()->set_position({10, 0, 0});
        g_seen.clear();
        steps(1);
        expect(!touching(ta, k2c) && !touching(k1c, k2c) && touching(tb, k2c) && touching(ta, k1c),
               "touching() reflects exits, enters, and continuing stays");
        {
            int last_exit = -1, first_enter = 9999, last_enter = -1;
            int first_trig_stay = 9999, last_trig_stay = -1, first_coll_stay = 9999;
            for (int i = 0; i < int(g_seen.size()); i++) {
                switch (g_seen[i].kind) {
                    case EventKind::TriggerExit:
                    case EventKind::CollisionExit:
                        last_exit = i;
                        break;
                    case EventKind::TriggerEnter:
                    case EventKind::CollisionEnter:
                        first_enter = std::min(first_enter, i);
                        last_enter = i;
                        break;
                    case EventKind::TriggerStay:
                        first_trig_stay = std::min(first_trig_stay, i);
                        last_trig_stay = i;
                        break;
                    case EventKind::CollisionStay:
                        first_coll_stay = std::min(first_coll_stay, i);
                        break;
                }
            }
            expect(last_exit >= 0 && first_enter < 9999 && first_trig_stay < 9999,
                   "step 2 emits Exit, Enter, and Stay together");
            expect(last_exit < first_enter && last_enter < first_trig_stay,
                   "strict ordering: all Exits before all Enters before all Stays");
            if (first_coll_stay < 9999) {
                expect(last_trig_stay < first_coll_stay,
                       "TriggerStay events precede CollisionStay events");
            }
        }
        destroy(dyn);
        destroy(kin2);
        destroy(kin1);
        destroy(floor);
        destroy(zone_b);
        destroy(zone_a);
    }

    // Review repro: Box2D's overlap threshold can depend on the argument order.
    {
        begin();
        GameObject* a = make_go("large trigger", {0, 0, 0});
        GameObject* b = make_go("small trigger", {11.061141014099121f, 0, 0});
        Collider2D* ca = add_circle(a, 9.051568984985352f);
        Collider2D* cb = add_circle(b, 2.009570837020874f);
        ca->is_trigger = cb->is_trigger = true;
        add_body(b, 1);
        expect(set_instance_id(ca, 1000001) && set_instance_id(cb, 1000002),
               "review: large trigger sorts before small trigger");
        steps(1);
        const auto* fa = ca->fixtures[0], *fb = cb->fixtures[0];
        const auto& xa = fa->GetBody()->GetTransform();
        const auto& xb = fb->GetBody()->GetTransform();
        expect(!b2TestOverlap(fa->GetShape(), 0, fb->GetShape(), 0, xa, xb) &&
                   b2TestOverlap(fb->GetShape(), 0, fa->GetShape(), 0, xb, xa),
               "review: Box2D only reports overlap in the reverse direction");
        expect(touching(ca, cb) && count(EventKind::TriggerEnter, ca->instance_id, cb->instance_id) == 1,
               "review: a reverse-only overlap records contact and emits TriggerEnter");
        destroy(b);
        destroy(a);
    }

    // Review repro: the settings loader accepts matrix rows as supplied.
    {
        begin();
        GameObject* a = make_go("layer 1", {0, 0, 0}, 1);
        GameObject* b = make_go("layer 2", {0, 0, 0}, 2);
        Collider2D* ca = add_box(a, {1, 1}, true);
        Collider2D* cb = add_box(b, {1, 1}, true);
        add_body(b, 1);
        expect(set_instance_id(ca, 1000001) && set_instance_id(cb, 1000002),
               "review: blocked matrix row sorts first");
        settings().layer_collision[1] &= ~(1u << 2);
        steps(1);
        expect(touching(ca, cb) && count(EventKind::TriggerEnter, ca->instance_id, cb->instance_id) == 1,
               "review: either matrix direction can allow two triggers to meet");
        destroy(b);
        destroy(a);
    }

    // Review repro: skipping identity rotations changes the sign bit of basis entries.
    {
        GameObject* parent = make_go("mirrored parent", {0, 0, 0});
        GameObject* child = make_go("child", {0, 0, 0});
        child->transform()->set_parent(parent->transform(), false);
        parent->transform()->local_scale.y = -1.0f;
        parent->transform()->mark_transform_changed();
        const Transform* t = child->transform();
        const auto original_x = t->transform_vector({1, 0, 0});
        const auto actual = world_affine(t);
        expect(!std::signbit(original_x.y), "review: Transform::transform_vector returns positive zero");
        expect(std::signbit(actual.a) == std::signbit(original_x.x) &&
                   std::signbit(actual.b) == std::signbit(original_x.y),
               "review: world_affine preserves basis sign bits");
        destroy(child);
        destroy(parent);
    }

    // 17. Thin polygons and boxes above Unity/Box2D 2.3's 0.5*b2_linearSlop (0.0025) weld and b2_linearSlop^2
    //     area thresholds are accepted via b2PolygonShape::Set(const b2Hull&), while truly sub-threshold slivers
    //     and boxes are dropped cleanly without attaching invalid m_count == 0 fixtures.
    {
        begin();
        settings().gravity = {0, 0};
        ContactFilter all;

        // Valid thin shapes that Box2D 2.4.2's b2ComputeHull (4*b2_linearSlop weld) used to wrongly drop:
        // a 0.005-high triangle, a 0.01x1 box, and a 0.006x1 box.
        GameObject* valid_thin_poly_go = make_go("valid_thin_poly", {0, 0, 0});
        auto* vtp = new Collider2D(ClassID::PolygonCollider2D);
        vtp->paths = {{{-10.0f, 10.0f}, {-9.0f, 10.0f}, {-9.5f, 10.005f}}};
        valid_thin_poly_go->add_component(vtp);
        mark_dirty();

        GameObject* valid_thin_box_go = make_go("valid_thin_box", {-20.0f, 0.0f, 0.0f});
        Collider2D* vtb = add_box(valid_thin_box_go, {0.01f, 1.0f});

        GameObject* valid_thinner_box_go = make_go("valid_thinner_box", {-25.0f, 0.0f, 0.0f});
        Collider2D* vtb2 = add_box(valid_thinner_box_go, {0.006f, 1.0f});

        GameObject* wall = make_go("sliver_wall", {0, 0, 0});
        auto* pc = new Collider2D(ClassID::PolygonCollider2D);
        // Sub-threshold sliver triangle at (10, 10): area 5e-6 < b2_linearSlop^2 (2.5e-5), dropped cleanly.
        // Second path is a valid 2x2 square at (20, 20).
        pc->paths = {
            {{10.0f, 10.0f}, {11.0f, 10.0f}, {10.5f, 10.00001f}},
            {{20.0f, 20.0f}, {22.0f, 20.0f}, {22.0f, 22.0f}, {20.0f, 22.0f}},
        };
        wall->add_component(pc);
        mark_dirty();

        // A sub-threshold BoxCollider2D whose width < 0.5*b2_linearSlop (0.0025) welds to < 3 vertices.
        GameObject* tiny = make_go("tiny_box", {0, 0, 0});
        Collider2D* tc = add_box(tiny, {0.002f, 1.0f});

        // A dynamic circle moving straight through the origin, where uninitialized m_count == 0 fixtures used to
        // land with garbage AABBs and normals.
        GameObject* mover = make_go("mover", {-1.0f, 0.0f, 0.0f});
        Collider2D* mc = add_circle(mover, 0.25f);
        Rigidbody2D* mrb = add_body(mover);
        mrb->gravity_scale = 0.0f;
        steps(1);

        expect(vtp->fixtures.size() == 1 && vtp->error_state == ColliderErrorState::None,
               "0.005-high PolygonCollider2D is accepted via b2Hull");
        expect(overlap_point({-9.5f, 10.002f}, all).size() == 1, "OverlapPoint hits valid 0.005-high thin polygon");
        expect(vtb->fixtures.size() == 1 && vtb->error_state == ColliderErrorState::None &&
                   overlap_point({-20.0f, 0.0f}, all).size() == 1,
               "0.01x1 BoxCollider2D is accepted via b2Hull");
        expect(vtb2->fixtures.size() == 1 && vtb2->error_state == ColliderErrorState::None &&
                   overlap_point({-25.0f, 0.0f}, all).size() == 1,
               "0.006x1 BoxCollider2D is accepted via b2Hull");

        expect(pc->fixtures.size() == 1, "PolygonCollider2D drops the sub-threshold sliver and keeps the valid path");
        bool all_valid = !pc->fixtures.empty();
        for (b2Fixture* f : pc->fixtures) {
            const auto* poly = static_cast<const b2PolygonShape*>(f->GetShape());
            if (!poly || poly->m_count < 3) all_valid = false;
        }
        expect(all_valid, "every PolygonCollider2D fixture has m_count >= 3");
        expect(tc->fixtures.empty(), "sub-threshold BoxCollider2D attaches no invalid fixture");
        expect(pc->error_state == ColliderErrorState::RemovedShapes,
               "PolygonCollider2D with dropped sliver and surviving path reports RemovedShapes");
        expect(tc->error_state == ColliderErrorState::NoShapes,
               "sub-threshold BoxCollider2D reports NoShapes");

        // Bounds, OverlapPoint, and Raycast see only the surviving square at [20, 22] x [20, 22], never the dropped
        // sliver at (10, 10) or a phantom shape at the origin.
        Vector2 lo{}, hi{};
        expect(collider_bounds(pc, lo, hi) && std::fabs(lo.x - 20.0f) < 1e-3f && std::fabs(lo.y - 20.0f) < 1e-3f &&
                   std::fabs(hi.x - 22.0f) < 1e-3f && std::fabs(hi.y - 22.0f) < 1e-3f,
               "bounds of sliver+square PolygonCollider2D match only the surviving square");
        expect(!collider_bounds(tc, lo, hi), "sub-threshold BoxCollider2D with NoShapes has empty bounds");

        std::vector<Collider2D*> ov_square = overlap_point({21.0f, 21.0f}, all);
        expect(ov_square.size() == 1 && ov_square[0] == pc, "OverlapPoint hits the surviving polygon path");
        expect(overlap_point({10.5f, 10.000005f}, all).empty(), "OverlapPoint misses the dropped sliver");
        expect(overlap_point({0.0f, 0.0f}, all).empty(), "OverlapPoint at origin finds no phantom fixture");

        std::vector<Hit> r_square = raycast({18.0f, 21.0f}, {1.0f, 0.0f}, 10.0f, all);
        expect(r_square.size() == 1 && r_square[0].collider == pc && std::fabs(r_square[0].point.x - 20.0f) < 0.02f,
               "Raycast hits the surviving polygon path");
        expect(raycast({9.0f, 10.000005f}, {1.0f, 0.0f}, 5.0f, all).empty(), "Raycast misses the dropped sliver");

        set_body_velocity(mrb, {5.0f, 0.0f});
        steps(20);
        const Vector3 p = mover->transform()->position();
        const Vector2 v = body_velocity(mrb);
        expect(std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(v.x) && std::isfinite(v.y),
               "mover crossing origin keeps finite position and velocity");
        expect(std::fabs(p.x - 1.0f) < 0.05f && std::fabs(p.y) < 0.05f,
               "mover passes cleanly through the origin without hitting a phantom fixture");
        expect(count(EventKind::CollisionEnter, mc->instance_id, pc->instance_id) == 0,
               "no phantom CollisionEnter with the sliver PolygonCollider2D");

        // Error state updates on rebuild and clears on disable.
        tc->size = {1.0f, 1.0f};
        collider_changed(tc);
        prepare_query();
        expect(tc->error_state == ColliderErrorState::None && tc->fixtures.size() == 1,
               "growing tiny BoxCollider2D back to valid size clears NoShapes");
        pc->paths = {{{10.0f, 10.0f}, {11.0f, 10.0f}, {10.5f, 10.00001f}}};
        collider_changed(pc);
        prepare_query();
        expect(pc->error_state == ColliderErrorState::NoShapes && pc->fixtures.empty(),
               "PolygonCollider2D reduced to only the sub-threshold sliver reports NoShapes");
        pc->enabled = false;
        behaviour_enabled_changed(pc);
        prepare_query();
        expect(pc->error_state == ColliderErrorState::None, "disabling a collider clears errorState to None");

        settings().gravity = {0, -9.81f};
        destroy(mover);
        destroy(tiny);
        destroy(wall);
        destroy(valid_thinner_box_go);
        destroy(valid_thin_box_go);
        destroy(valid_thin_poly_go);
    }

    // 18. Valid 0.01x2 thin CapsuleCollider2D keeps its center rectangle (3 fixtures, errorState None, matching Unity);
    //     sub-threshold 0.002x2 thin CapsuleCollider2D drops its center rectangle (keeping end caps) and reports
    //     RemovedShapes; zero-radius capsules reject all shapes and report NoShapes; a self-crossing bow-tie whose
    //     smaller lobe collapses inside split_crossings() reports RemovedShapes.
    {
        begin();
        settings().gravity = {0, 0};
        ContactFilter all;

        GameObject* thin_go = make_go("thin_capsule", {5.0f, 0.0f, 0.0f});
        auto* thin = new Collider2D(ClassID::CapsuleCollider2D);
        thin->size = {0.01f, 2.0f};
        thin->direction = 0;  // Vertical
        thin_go->add_component(thin);
        Rigidbody2D* thin_rb = add_body(thin_go, 0);
        thin_rb->gravity_scale = 0.0f;
        thin_rb->use_auto_mass = true;
        mark_dirty();

        GameObject* micro_cap_go = make_go("micro_capsule", {15.0f, 0.0f, 0.0f});
        auto* micro_cap = new Collider2D(ClassID::CapsuleCollider2D);
        micro_cap->size = {0.002f, 2.0f};
        micro_cap->direction = 0;  // Vertical
        micro_cap_go->add_component(micro_cap);
        Rigidbody2D* micro_rb = add_body(micro_cap_go, 0);
        micro_rb->gravity_scale = 0.0f;
        micro_rb->use_auto_mass = true;
        mark_dirty();

        GameObject* degen_go = make_go("degenerate_capsule", {-5.0f, 0.0f, 0.0f});
        auto* degen = new Collider2D(ClassID::CapsuleCollider2D);
        degen->size = {0.0f, 2.0f};
        degen->direction = 0;
        degen_go->add_component(degen);
        mark_dirty();

        GameObject* bowtie_go = make_go("bowtie", {0.0f, -10.0f, 0.0f});
        auto* bowtie = new Collider2D(ClassID::PolygonCollider2D);
        // Self-crossing at (0, 0): lobe [(-0.001,-0.001), (0,0), (-0.01,0.0025)] welds (0,0) into (-0.001,-0.001)
        // inside split_crossings() and collapses to < 3 points; the other lobe [(0,0), (2,2), (2,-0.5)] survives.
        bowtie->paths = {{{-0.001f, -0.001f}, {2.0f, 2.0f}, {2.0f, -0.5f}, {-0.01f, 0.0025f}}};
        bowtie_go->add_component(bowtie);
        mark_dirty();

        steps(1);
        expect(thin->fixtures.size() == 3, "0.01x2 thin capsule keeps its center box and both end caps");
        expect(thin->error_state == ColliderErrorState::None, "0.01x2 thin capsule reports errorState None");
        expect(thin_rb->body && std::isfinite(thin_rb->body->GetMass()) && thin_rb->body->GetMass() > 0.01f,
               "0.01x2 dynamic thin capsule computes valid positive auto mass including center box");
        std::vector<Collider2D*> mid_ov = overlap_point({5.0f, 0.0f}, all);
        expect(mid_ov.size() == 1 && mid_ov[0] == thin, "OverlapPoint hits center of 0.01x2 thin capsule");
        expect(raycast({3.0f, 0.0f}, {1.0f, 0.0f}, 5.0f, all).size() == 1,
               "Raycast hits center of 0.01x2 thin capsule");

        expect(micro_cap->fixtures.size() == 2,
               "0.002x2 sub-threshold capsule drops center box and keeps both end caps");
        expect(micro_cap->error_state == ColliderErrorState::RemovedShapes,
               "0.002x2 sub-threshold capsule reports RemovedShapes");
        expect(micro_rb->body && std::isfinite(micro_rb->body->GetMass()) && micro_rb->body->GetMass() > 0.0f,
               "0.002x2 dynamic sub-threshold capsule computes valid positive auto mass from caps");
        std::vector<Collider2D*> top_ov = overlap_point({15.0f, 0.999f}, all);
        expect(top_ov.size() == 1 && top_ov[0] == micro_cap, "OverlapPoint hits top cap of 0.002x2 capsule");
        std::vector<Collider2D*> bot_ov = overlap_point({15.0f, -0.999f}, all);
        expect(bot_ov.size() == 1 && bot_ov[0] == micro_cap, "OverlapPoint hits bottom cap of 0.002x2 capsule");
        expect(overlap_point({15.0f, 0.0f}, all).empty(), "OverlapPoint misses dropped center of 0.002x2 capsule");
        expect(raycast({13.0f, 0.0f}, {1.0f, 0.0f}, 5.0f, all).empty(),
               "Raycast misses dropped center of 0.002x2 capsule");

        expect(degen->fixtures.empty(), "zero-radius capsule produces no fixtures");
        expect(degen->error_state == ColliderErrorState::NoShapes, "zero-radius capsule reports NoShapes");

        expect(bowtie->fixtures.size() == 1, "bow-tie keeps its valid lobe");
        expect(bowtie->error_state == ColliderErrorState::RemovedShapes,
               "bow-tie with a lobe collapsed in split_crossings reports RemovedShapes");

        settings().gravity = {0, -9.81f};
        destroy(bowtie_go);
        destroy(degen_go);
        destroy(micro_cap_go);
        destroy(thin_go);
    }

    // 19. Sub-step pose_sync + incremental trigger_pairs cache matches the uncached full scan event-for-event across
    //     stationary multi-step bursts, moving solids vs clean triggers, static solids entering clean moving triggers,
    //     parent transform moves/scales, shape rebuilds, simulated toggle, disable/re-enable, layer changes,
    //     IgnoreCollision, and asymmetric layer matrices.
    {
        struct StepRecord {
            int step;
            EventKind kind;
            int32_t a, b;
        };
        auto run_scenario = [&](bool cache_enabled) -> std::vector<StepRecord> {
            begin();
            set_substep_cache_enabled_for_test(cache_enabled);
            settings().gravity = {0, 0};
            // Asymmetric matrix row: layer 1 blocks layer 2, layer 2 allows layer 1.
            settings().layer_collision[1] &= ~(1u << 2);
            layer_matrix_changed();

            // Clean stationary trigger (small id) overlapping a moving kinematic trigger (larger id) later.
            GameObject* t_clean_go = make_go("t_clean", {0.0f, 0.0f, 0.0f}, 1);
            Collider2D* t_clean = add_box(t_clean_go, {2.0f, 2.0f}, true);
            Rigidbody2D* t_clean_rb = add_body(t_clean_go, 1);  // kinematic so static solids can overlap it
            (void)t_clean_rb;

            // Static trigger that stays stationary throughout.
            GameObject* t_static_go = make_go("t_static", {5.0f, 0.0f, 0.0f}, 0);
            Collider2D* t_static = add_box(t_static_go, {2.0f, 2.0f}, true);

            // Dynamic/kinematic trigger that moves across t_clean and t_static.
            GameObject* t_mover_go = make_go("t_mover", {-4.0f, 0.0f, 0.0f}, 2);
            Collider2D* t_mover = add_box(t_mover_go, {1.5f, 1.5f}, true);
            Rigidbody2D* t_mover_rb = add_body(t_mover_go, 1);

            // Static solid (own_body) moved via Transform into clean moving trigger t_clean (Case 2b).
            GameObject* s_own_go = make_go("s_own", {0.0f, 5.0f, 0.0f}, 0);
            Collider2D* s_own = add_box(s_own_go, {1.0f, 1.0f}, false);

            // Parent + child solid under a kinematic Rigidbody2D, testing parent transform & scale invalidation.
            GameObject* p_go = make_go("p_go", {5.0f, 4.0f, 0.0f}, 0);
            Rigidbody2D* p_rb = add_body(p_go, 1);
            GameObject* ch_go = make_go("ch_go", {0.0f, 0.0f, 0.0f}, 0);
            ch_go->transform()->set_parent(p_go->transform(), false);
            Collider2D* ch_col = add_box(ch_go, {1.0f, 1.0f}, false);

            // Fix deterministic IDs so both runs have identical pair ordering (t_clean < t_mover for asymmetric test).
            set_instance_id(t_clean, 2000001);
            set_instance_id(t_static, 2000002);
            set_instance_id(t_mover, 2000003);
            set_instance_id(s_own, 2000004);
            set_instance_id(ch_col, 2000005);

            std::vector<StepRecord> log;
            auto do_step = [&](int s) {
                g_seen.clear();
                fixed_update(0.02f);
                for (const Event& e : g_seen) log.push_back({s, e.kind, e.collider_a, e.collider_b});
            };

            // 1. Initial settle + 4 stationary hit-stop substeps (nothing moves: O(1) pose_sync + zero-query triggers).
            do_step(1);
            do_step(2);
            do_step(3);
            do_step(4);
            do_step(5);

            // 2. Move t_mover (id > t_clean) onto t_clean -> asymmetric trigger-trigger overlap.
            t_mover_go->transform()->set_position({0.0f, 0.0f, 0.0f});
            do_step(6);
            // Stationary substeps while overlapping -> clean carry-forward TriggerStay.
            do_step(7);
            do_step(8);

            // 3. Static own-body solid moves via Transform into clean kinematic trigger t_clean (Case 2b).
            s_own_go->transform()->set_position({0.0f, 0.0f, 0.0f});
            do_step(9);
            do_step(10);

            // 4. Parent moves child solid into clean static trigger t_static, then scales parent to grow child.
            p_go->transform()->set_position({5.0f, 0.0f, 0.0f});
            do_step(11);
            p_go->transform()->local_scale = {2.0f, 2.0f, 1.0f};
            p_go->transform()->mark_transform_changed();
            do_step(12);

            // 5. Toggle Rigidbody2D.simulated false -> true while overlapping.
            p_rb->simulated = false;
            body_changed(p_rb);
            do_step(13);
            p_rb->simulated = true;
            body_changed(p_rb);
            do_step(14);

            // 6. Toggle IgnoreCollision true -> false between s_own and t_clean.
            set_ignore_collision(s_own, t_clean, true);
            do_step(15);
            set_ignore_collision(s_own, t_clean, false);
            do_step(16);

            // 7. Resize collider shape out of overlap and back in.
            t_static->size = {0.05f, 0.05f};
            collider_changed(t_static);
            p_go->transform()->set_position({5.0f, 2.5f, 0.0f});
            do_step(17);
            t_static->size = {6.0f, 6.0f};
            collider_changed(t_static);
            do_step(18);

            // 8. Flip is_trigger false -> true on t_mover while overlapping t_clean.
            t_mover->is_trigger = false;
            collider_changed(t_mover);
            do_step(19);
            t_mover->is_trigger = true;
            collider_changed(t_mover);
            do_step(20);

            // 9. Disable/re-enable collider + change layer so layer matrix blocks it.
            ch_col->enabled = false;
            behaviour_enabled_changed(ch_col);
            do_step(21);
            ch_col->enabled = true;
            behaviour_enabled_changed(ch_col);
            do_step(22);
            s_own_go->layer = 2;
            bump_layer_generation();
            do_step(23);

            // 10. Move t_mover away using velocity and step 5 times.
            set_body_velocity(t_mover_rb, {150.0f, 0.0f});
            for (int s = 24; s <= 28; s++) do_step(s);

            destroy(ch_go);
            destroy(p_go);
            destroy(s_own_go);
            destroy(t_mover_go);
            destroy(t_static_go);
            destroy(t_clean_go);
            return log;
        };

        const std::vector<StepRecord> ref = run_scenario(false);
        const std::vector<StepRecord> opt = run_scenario(true);
        bool identical = ref.size() == opt.size();
        for (size_t i = 0; identical && i < ref.size(); i++) {
            if (ref[i].step != opt[i].step || ref[i].kind != opt[i].kind || ref[i].a != opt[i].a ||
                ref[i].b != opt[i].b) {
                identical = false;
            }
        }
        expect(!ref.empty() && identical,
               "substep pose_sync + incremental trigger_pairs cache matches full scan event-for-event");
    }

    // 20. Cross-frame incremental trigger pairs: stationary carry-forward, moving, parent-moved (own-body child,
    //     grandparent, intermediate parent), enable/disable, layer change, targeted IgnoreCollision, layer overrides,
    //     shape resize, isTrigger flip, destroy mid-contact (between steps and inside callback), zero-candidate layer
    //     early-out, fast narrowphase shapes (circle, AA/rotated box, capsule, grazing), and >128 tree-query fallback
    //     all match the uncached full scan event-for-event.
    {
        struct StepRecord {
            int step;
            EventKind kind;
            int32_t a, b;
        };
        auto run_cross_frame = [&](bool cache_enabled) -> std::vector<StepRecord> {
            begin();
            set_substep_cache_enabled_for_test(cache_enabled);
            settings().gravity = {0, 0};
            // Layer 31 has no compatible layers initially (tests zero-candidate early-out like pusher circles).
            settings().layer_collision[31] = 0;
            for (int i = 0; i < 32; i++) settings().layer_collision[i] &= ~(1u << 31);
            // Layer 10 vs 11 blocked in matrix (tested with include_layers override).
            settings().layer_collision[10] &= ~(1u << 11);
            settings().layer_collision[11] &= ~(1u << 10);
            layer_matrix_changed();

            std::vector<GameObject*> cleanup;
            auto track = [&](GameObject* go) {
                cleanup.push_back(go);
                return go;
            };

            // A. Stationary clean-clean trigger pair (must persist uninterrupted across targeted IgnoreCollision).
            GameObject* st_a_go = track(make_go("st_a", {-20.0f, 0.0f, 0.0f}, 0));
            Collider2D* st_a = add_box(st_a_go, {2.0f, 2.0f}, true);
            GameObject* st_b_go = track(make_go("st_b", {-20.0f, 0.0f, 0.0f}, 0));
            Collider2D* st_b = add_circle(st_b_go, 0.5f);
            add_body(st_b_go, 1);

            // B. Own-body child trigger moved by its parent Transform into a moving solid.
            GameObject* own_parent = track(make_go("own_parent", {0.0f, 10.0f, 0.0f}, 0));
            GameObject* own_child = track(make_go("own_child", {0.0f, 0.0f, 0.0f}, 0));
            own_child->transform()->set_parent(own_parent->transform(), false);
            Collider2D* own_trig = add_box(own_child, {2.0f, 2.0f}, true);
            GameObject* mov_solid_go = track(make_go("mov_solid", {0.0f, 0.0f, 0.0f}, 0));
            auto* mov_cap = new Collider2D(ClassID::CapsuleCollider2D);
            mov_cap->size = {0.8f, 1.8f};
            mov_solid_go->add_component(mov_cap);
            mark_dirty();
            add_body(mov_solid_go, 1);

            // C. Grandparent -> Rigidbody2D -> intermediate parent -> child trigger.
            GameObject* gp = track(make_go("gp", {20.0f, 10.0f, 0.0f}, 0));
            GameObject* rb_go = track(make_go("rb_go", {0.0f, 0.0f, 0.0f}, 0));
            rb_go->transform()->set_parent(gp->transform(), false);
            add_body(rb_go, 1);
            GameObject* mid = track(make_go("mid", {0.0f, 0.0f, 0.0f}, 0));
            mid->transform()->set_parent(rb_go->transform(), false);
            GameObject* leaf = track(make_go("leaf", {0.0f, 0.0f, 0.0f}, 0));
            leaf->transform()->set_parent(mid->transform(), false);
            Collider2D* leaf_col = add_circle(leaf, 0.6f);
            leaf_col->is_trigger = true;
            GameObject* gp_target_go = track(make_go("gp_target", {20.0f, 0.0f, 0.0f}, 0));
            Collider2D* gp_target = add_box(gp_target_go, {2.0f, 2.0f}, false);
            // Rotate gp_target by 45 deg to exercise circle-vs-rotated-polygon & rotated-box paths.
            gp_target_go->transform()->set_rotation({0.0f, 0.0f, std::sin(0.392699f), std::cos(0.392699f)});

            // D. Layer override pair: layer 10 trigger with include_layers=(1<<11) vs layer 11 moving solid.
            GameObject* ovr_t_go = track(make_go("ovr_t", {40.0f, 0.0f, 0.0f}, 10));
            Collider2D* ovr_t = add_box(ovr_t_go, {2.0f, 2.0f}, true);
            ovr_t->include_layers = 1u << 11;
            GameObject* ovr_s_go = track(make_go("ovr_s", {40.0f, 5.0f, 0.0f}, 11));
            Collider2D* ovr_s = add_box(ovr_s_go, {1.0f, 1.0f}, false);
            add_body(ovr_s_go, 1);

            // E. Destroy-mid-contact colliders (one destroyed between steps, one destroyed inside a callback).
            GameObject* d_zone_go = track(make_go("d_zone", {60.0f, 0.0f, 0.0f}, 0));
            Collider2D* d_zone = add_box(d_zone_go, {4.0f, 4.0f}, true);
            GameObject* d_victim1_go = make_go("d_victim1", {60.0f, 0.0f, 0.0f}, 0);
            Collider2D* d_victim1 = add_circle(d_victim1_go, 0.5f);
            add_body(d_victim1_go, 1);
            GameObject* d_victim2_go = make_go("d_victim2", {60.0f, 0.0f, 0.0f}, 0);
            Collider2D* d_victim2 = add_circle(d_victim2_go, 0.5f);
            add_body(d_victim2_go, 1);

            // F. Zero-candidate moving layer-31 triggers (pusher-style circles) + target on layer 31.
            std::vector<GameObject*> pushers;
            for (int i = 0; i < 16; i++) {
                GameObject* pg = track(make_go("pusher", {80.0f + i * 0.2f, 0.0f, 0.0f}, 31));
                Collider2D* pc = add_circle(pg, 0.5f);
                pc->is_trigger = true;
                add_body(pg, 1);
                set_instance_id(pc, 3001000 + i);
                pushers.push_back(pg);
            }

            // Deterministic IDs.
            set_instance_id(st_a, 3000001);
            set_instance_id(st_b, 3000002);
            set_instance_id(own_trig, 3000003);
            set_instance_id(mov_cap, 3000004);
            set_instance_id(leaf_col, 3000005);
            set_instance_id(gp_target, 3000006);
            set_instance_id(ovr_t, 3000007);
            set_instance_id(ovr_s, 3000008);
            set_instance_id(d_zone, 3000009);
            set_instance_id(d_victim1, 3000010);
            set_instance_id(d_victim2, 3000011);

            std::vector<StepRecord> log;
            auto do_step = [&](int s) {
                g_seen.clear();
                fixed_update(0.02f);
                for (const Event& e : g_seen) log.push_back({s, e.kind, e.collider_a, e.collider_b});
            };

            // 1. Initial settle + stationary frames.
            do_step(1);
            do_step(2);

            // 2. Move layer-31 pushers while layer 31 has 0 compatible layers (early-out path).
            for (int i = 0; i < int(pushers.size()); i++)
                pushers[i]->transform()->set_position({80.0f + i * 0.2f + 0.05f, 0.0f, 0.0f});
            do_step(3);

            // 3. Move own_parent -> own_trig enters mov_cap; then rotate & scale own_parent.
            own_parent->transform()->set_position({0.0f, 0.0f, 0.0f});
            do_step(4);
            own_parent->transform()->set_rotation({0.0f, 0.0f, std::sin(0.392699f), std::cos(0.392699f)});
            do_step(5);

            // 4. Grandparent moves rb_go -> leaf_col enters rotated gp_target; intermediate parent shifts it out.
            gp->transform()->set_position({20.0f, 0.0f, 0.0f});
            do_step(6);
            mid->transform()->set_local_position({10.0f, 0.0f, 0.0f});
            do_step(7);
            mid->transform()->set_local_position({0.0f, 0.0f, 0.0f});
            do_step(8);

            // 5. Move override solid into clean override trigger; then toggle exclude_layers.
            ovr_s_go->transform()->set_position({40.0f, 0.0f, 0.0f});
            do_step(9);
            ovr_s->exclude_layers = 1u << 10;
            ovr_s->layer_override_priority = 5;
            do_step(10);
            ovr_s->exclude_layers = 0;
            do_step(11);

            // 6. Targeted IgnoreCollision on (own_trig, mov_cap) while (st_a, st_b) stays untouched.
            set_ignore_collision(own_trig, mov_cap, true);
            do_step(12);
            set_ignore_collision(own_trig, mov_cap, false);
            do_step(13);

            // 7. Enable/disable, shape resize, isTrigger flip, layer change.
            own_trig->enabled = false;
            behaviour_enabled_changed(own_trig);
            do_step(14);
            own_trig->enabled = true;
            behaviour_enabled_changed(own_trig);
            do_step(15);
            own_trig->size = {0.01f, 0.01f};
            collider_changed(own_trig);
            do_step(16);
            own_trig->size = {3.0f, 3.0f};
            collider_changed(own_trig);
            do_step(17);
            own_trig->is_trigger = false;
            collider_changed(own_trig);
            do_step(18);
            own_trig->is_trigger = true;
            collider_changed(own_trig);
            do_step(19);
            st_b_go->layer = 31;
            bump_layer_generation();
            do_step(20);
            st_b_go->layer = 0;
            bump_layer_generation();
            do_step(21);

            // 8. Destroy d_victim1 mid-contact between steps (retires collider -> triggers g_collider_retire_gen path).
            destroy(d_victim1_go);
            d_victim1_go = nullptr;
            do_step(22);

            // 9. Destroy d_victim2 INSIDE the TriggerStay callback during dispatch().
            static GameObject* s_kill_go = nullptr;
            static int32_t s_kill_id = 0;
            s_kill_go = d_victim2_go;
            s_kill_id = d_victim2->instance_id;
            set_event_sink([](const Event& e) {
                g_seen.push_back(e);
                if (s_kill_go && (e.collider_a == s_kill_id || e.collider_b == s_kill_id)) {
                    for (Component* c : std::vector<Component*>(s_kill_go->components)) retire_object(c);
                    retire_object(s_kill_go);
                    s_kill_go = nullptr;
                }
            });
            do_step(23);
            set_event_sink(sink);
            flush_graveyard();
            d_victim2_go = nullptr;
            do_step(24);
            do_step(25);

            // 10. Enable layer 31 self-collision mid-run -> pushers immediately start reporting overlaps.
            settings().layer_collision[31] |= (1u << 31);
            layer_matrix_changed();
            do_step(26);
            do_step(27);

            // 11. Large scene (>128 colliders on layer 0) to exercise the Box2D tree-query fallback path + dedup.
            for (int i = 0; i < 135; i++) {
                GameObject* bg = track(make_go("bulk", {200.0f + (i % 15) * 2.0f, (i / 15) * 2.0f, 0.0f}, 0));
                Collider2D* bc = add_box(bg, {0.8f, 0.8f}, (i % 3) == 0);
                set_instance_id(bc, 3002000 + i);
            }
            GameObject* bulk_mover_go = track(make_go("bulk_mover", {200.0f, 0.0f, 0.0f}, 0));
            auto* bulk_cap = new Collider2D(ClassID::CapsuleCollider2D);
            bulk_cap->size = {0.8f, 1.8f};
            bulk_cap->is_trigger = true;
            bulk_mover_go->add_component(bulk_cap);
            mark_dirty();
            add_body(bulk_mover_go, 1);
            set_instance_id(bulk_cap, 3003000);
            do_step(28);
            bulk_mover_go->transform()->set_position({202.0f, 0.0f, 0.0f});
            do_step(29);
            // Also move a solid capsule across the >128 clean triggers (DirtySolidTriggerQuery fallback).
            GameObject* bulk_solid_go = track(make_go("bulk_solid", {206.0f, 0.0f, 0.0f}, 0));
            auto* bulk_solid = new Collider2D(ClassID::CapsuleCollider2D);
            bulk_solid->size = {0.8f, 1.8f};
            bulk_solid_go->add_component(bulk_solid);
            mark_dirty();
            add_body(bulk_solid_go, 1);
            set_instance_id(bulk_solid, 3003001);
            do_step(30);
            bulk_solid_go->transform()->set_position({200.0f, 0.0f, 0.0f});
            do_step(31);

            // 12. Translated-origin grazing cases far from the origin (x=16384, y=-16384 and x=65536, y=32768):
            // world-space vertex rounding in Box2D GJK is |coord|*2^-23 (~0.00195 at 16384), so fine boundary sweeps
            // must agree event-for-event with full b2TestOverlap.
            constexpr float kFarX = 16384.0f;
            constexpr float kFarY = -16384.0f;
            GameObject* far_box_go = track(make_go("far_box", {kFarX, kFarY, 0.0f}, 0));
            Collider2D* far_box = add_box(far_box_go, {1.0f, 1.0f}, true);
            GameObject* far_cir_go = track(make_go("far_cir", {kFarX + 1.05f, kFarY, 0.0f}, 0));
            Collider2D* far_cir = add_circle(far_cir_go, 0.5f);
            add_body(far_cir_go, 1);

            GameObject* far_rbox_go = track(make_go("far_rbox", {kFarX, kFarY + 20.0f, 0.0f}, 0));
            far_rbox_go->transform()->set_rotation({0.0f, 0.0f, std::sin(0.261799f), std::cos(0.261799f)});
            Collider2D* far_rbox = add_box(far_rbox_go, {1.0f, 1.0f}, true);
            GameObject* far_rcir_go = track(make_go("far_rcir", {kFarX + 1.2f, kFarY + 20.0f, 0.0f}, 0));
            Collider2D* far_rcir = add_circle(far_rcir_go, 0.5f);
            add_body(far_rcir_go, 1);

            GameObject* far_cc_a_go = track(make_go("far_cc_a", {kFarX, kFarY + 40.0f, 0.0f}, 0));
            Collider2D* far_cc_a = add_circle(far_cc_a_go, 0.5f);
            far_cc_a->is_trigger = true;
            GameObject* far_cc_b_go = track(make_go("far_cc_b", {kFarX + 1.05f, kFarY + 40.0f, 0.0f}, 0));
            Collider2D* far_cc_b = add_circle(far_cc_b_go, 0.5f);
            add_body(far_cc_b_go, 1);

            GameObject* far_aa_a_go = track(make_go("far_aa_a", {65536.0f, 32768.0f, 0.0f}, 0));
            Collider2D* far_aa_a = add_box(far_aa_a_go, {1.0f, 1.0f}, true);
            GameObject* far_aa_b_go = track(make_go("far_aa_b", {65536.0f + 1.05f, 32768.0f, 0.0f}, 0));
            Collider2D* far_aa_b = add_box(far_aa_b_go, {1.0f, 1.0f}, false);
            add_body(far_aa_b_go, 1);

            set_instance_id(far_box, 3004001);
            set_instance_id(far_cir, 3004002);
            set_instance_id(far_rbox, 3004003);
            set_instance_id(far_rcir, 3004004);
            set_instance_id(far_cc_a, 3004005);
            set_instance_id(far_cc_b, 3004006);
            set_instance_id(far_aa_a, 3004007);
            set_instance_id(far_aa_b, 3004008);

            // Sweep across each exact grazing boundary in fine increments covering multiple ULPs at 16384/65536.
            // Box half-width 0.5 + polygon radius 0.01 + circle radius 0.5 = 1.01; rotated box corner at 30 deg is ~0.683 + 0.51 = 1.193.
            for (int k = 0; k < 25; k++) {
                const float delta = -0.006f + k * 0.0005f;
                far_cir_go->transform()->set_position({kFarX + 1.01f + delta, kFarY + 0.125f, 0.0f});
                far_rcir_go->transform()->set_position({kFarX + 1.193f + delta, kFarY + 20.0f, 0.0f});
                far_cc_b_go->transform()->set_position({kFarX + 1.0f + delta, kFarY + 40.0f, 0.0f});
                far_aa_b_go->transform()->set_position({65536.0f + 1.02f + delta, 32768.0f, 0.0f});
                do_step(32 + k);
            }

            for (size_t i = cleanup.size(); i-- > 0;) destroy(cleanup[i]);
            return log;
        };

        const std::vector<StepRecord> ref = run_cross_frame(false);
        const std::vector<StepRecord> opt = run_cross_frame(true);
        bool identical = ref.size() == opt.size();
        for (size_t i = 0; identical && i < ref.size(); i++) {
            if (ref[i].step != opt[i].step || ref[i].kind != opt[i].kind || ref[i].a != opt[i].a ||
                ref[i].b != opt[i].b) {
                std::printf("  mismatch at idx %zu: ref=(step=%d kind=%d a=%d b=%d) opt=(step=%d kind=%d a=%d b=%d)\n",
                            i, ref[i].step, int(ref[i].kind), ref[i].a, ref[i].b, opt[i].step, int(opt[i].kind),
                            opt[i].a, opt[i].b);
                identical = false;
            }
        }
        expect(!ref.empty() && identical,
               "cross-frame trigger cache (parents, overrides, destroy mid-contact, layer-31 early-out, >128 fallback, translated-origin grazing) matches full scan event-for-event");
    }

    // 21. Solid collision-pair grouping: multi-fixture contacts for one pair aggregate into a single CollisionEnter
    // preserving all contact points, and many simultaneous resting pairs report in sorted pair-key order.
    {
        reset_for_test();
        settings().gravity = {0, -10};
        set_event_sink(sink);
        std::vector<GameObject*> cleanup;
        auto track = [&](GameObject* go) {
            cleanup.push_back(go);
            return go;
        };

        GameObject* floor_go = track(make_go("grp_floor", {0.0f, 0.0f, 0.0f}, 0));
        Collider2D* floor_col = add_box(floor_go, {200.0f, 1.0f}, false);
        set_instance_id(floor_col, 4000001);

        // Concave U-shape PolygonCollider2D decomposed into multiple fixtures, resting both feet on the floor.
        GameObject* u_go = track(make_go("grp_ushape", {-20.0f, 1.5f, 0.0f}, 0));
        auto* u_poly = new Collider2D(ClassID::PolygonCollider2D);
        u_poly->paths = {{{-1.5f, -1.0f}, {-0.8f, -1.0f}, {-0.8f, 0.0f}, {0.8f, 0.0f},
                          {0.8f, -1.0f}, {1.5f, -1.0f}, {1.5f, 0.8f}, {-1.5f, 0.8f}}};
        u_go->add_component(u_poly);
        mark_dirty();
        add_body(u_go, 0);
        set_instance_id(u_poly, 4000002);

        // Row of 48 dynamic boxes resting on the floor (creates 48 distinct solid collision pairs).
        constexpr int kBoxCount = 48;
        for (int i = 0; i < kBoxCount; i++) {
            GameObject* bg = track(make_go("grp_box", {-10.0f + i * 1.5f, 1.02f, 0.0f}, 0));
            Collider2D* bc = add_box(bg, {1.0f, 1.0f}, false);
            add_body(bg, 0);
            set_instance_id(bc, 4000100 + i);
        }

        int u_enters = 0;
        size_t u_contacts = 0;
        int box_enters = 0;
        bool sorted_order = true;
        for (int s = 0; s < 15; s++) {
            g_seen.clear();
            fixed_update(0.02f);
            int32_t prev_b = 0;
            for (const Event& e : g_seen) {
                if (e.kind == EventKind::CollisionEnter && e.collider_a == floor_col->instance_id) {
                    if (e.collider_b <= prev_b) sorted_order = false;
                    prev_b = e.collider_b;
                    if (e.collider_b == u_poly->instance_id) {
                        u_enters++;
                        u_contacts = e.contacts.size();
                    } else if (e.collider_b >= 4000100 && e.collider_b < 4000100 + kBoxCount) {
                        box_enters++;
                    }
                }
            }
        }
        expect(u_enters == 1 && u_contacts >= 2,
               "multi-fixture PolygonCollider2D aggregates contacts into one CollisionEnter per pair");
        expect(box_enters == kBoxCount && sorted_order,
               "all resting solid collision pairs grouped and delivered in sorted key order");

        for (size_t i = cleanup.size(); i-- > 0;) destroy(cleanup[i]);
    }

    // Time of impact, as Unity's CollisionDetectionMode2D: only a pair with a Continuous body gets it. A fast Discrete
    // body passes through a thin wall (static or kinematic), whatever else the world holds; a Continuous one doesn't.
    {
        // Box (0.2 wide) at x=0 moving +x at 60 u/s (1.2 per 0.02 s step) into a 0.1-thick wall at x=0.7, or the wall
        // moving -x at 60 u/s from x=1.45 into the box at rest: neither lands overlapping the other at a step's end.
        auto shot_through = [](int32_t wall_type, int wall_mode, int shot_mode, bool bullet_elsewhere, bool wall_moves) {
            begin();
            settings().gravity = {0, 0};
            GameObject* wall = make_go("thin wall", {wall_moves ? 1.45f : 0.7f, 0, 0});
            add_box(wall, {0.1f, 4});
            Rigidbody2D* wrb = wall_type >= 0 ? add_body(wall, wall_type) : nullptr;
            GameObject* box = make_go("box", {0, 0, 0});
            add_box(box, {0.2f, 0.2f});
            Rigidbody2D* brb = add_body(box);
            brb->collision_detection = shot_mode;
            body_changed(brb);
            if (wrb) {
                wrb->collision_detection = wall_mode;
                body_changed(wrb);
            }
            GameObject* other = nullptr;
            if (bullet_elsewhere) {
                other = make_go("unrelated bullet", {0, 50, 0});
                add_circle(other, 0.1f);
                Rigidbody2D* orb = add_body(other);
                orb->collision_detection = 1;
                body_changed(orb);
            }
            steps(1);
            if (wall_moves) set_body_velocity(wrb, {-60, 0});
            else set_body_velocity(brb, {60, 0});
            if (bullet_elsewhere) set_body_velocity(static_cast<Rigidbody2D*>(other->components[2]), {0, 5});
            steps(3);
            const float x = box->transform()->position().x;
            const float wx = wall->transform()->position().x;
            const bool through = wall_moves ? wx < x - 0.2f : x > wx;
            if (other) destroy(other);
            destroy(box);
            destroy(wall);
            return through;
        };
        expect(shot_through(-1, 0, 0, false, false), "a fast Discrete body passes through a thin static wall");
        expect(!shot_through(-1, 0, 1, false, false), "a Continuous one stops at it");
        expect(shot_through(-1, 0, 0, true, false),
               "a Continuous body elsewhere in the world doesn't give a Discrete body time of impact");
        expect(shot_through(1, 0, 0, false, false), "a fast Discrete body passes through a Discrete kinematic wall");
        expect(!shot_through(1, 1, 0, false, true), "a fast Continuous kinematic wall hits a Discrete body at rest");
        expect(shot_through(1, 0, 0, false, true), "a fast Discrete kinematic wall passes through a Discrete body");
    }

    // Box2D's no-pair sensor proxies (runtime/physics2d/physics2d.cmake), on bare worlds with Box2D's default filter:
    // with SetSensorPairs(false) a sensor overlapping a solid forms no contact but queries still find it; made solid,
    // it pairs again; the setting applies to sensors already in the world.
    {
        struct World {
            b2World w{b2Vec2(0, 0)};
            b2Body* sensor_body = nullptr;
            b2Fixture* sensor = nullptr;
            explicit World(bool sensor_pairs, bool set_after) {
                if (!set_after) w.SetSensorPairs(sensor_pairs);
                b2BodyDef gd;
                b2PolygonShape box;
                box.SetAsBox(2, 2);
                w.CreateBody(&gd)->CreateFixture(&box, 0);
                b2BodyDef bd;
                bd.type = b2_dynamicBody;
                bd.position = {0.5f, 0.5f};
                sensor_body = w.CreateBody(&bd);
                b2FixtureDef fd;
                fd.shape = &box;
                fd.isSensor = true;
                fd.density = 1;
                sensor = sensor_body->CreateFixture(&fd);
                if (set_after) w.SetSensorPairs(sensor_pairs);
            }
            int found() {
                struct Q final : b2QueryCallback {
                    const b2Fixture* want = nullptr;
                    int n = 0;
                    bool ReportFixture(b2Fixture* f) override {
                        n += f == want;
                        return true;
                    }
                } q;
                q.want = sensor;
                b2AABB a;
                a.lowerBound = {-1, -1};
                a.upperBound = {1, 1};
                w.QueryAABB(&q, a);
                return q.n;
            }
        };
        World paired(true, false);
        paired.w.Step(1.0f / 60, 8, 3);
        expect(paired.w.GetContactCount() == 1, "Box2D: a sensor pairs with the ground by default");
        World np(false, false);
        np.w.Step(1.0f / 60, 8, 3);
        expect(np.w.GetContactCount() == 0 && np.found() == 1,
               "Box2D: SetSensorPairs(false): no sensor contact, QueryAABB still finds the sensor");
        np.sensor_body->SetTransform({0.7f, 0.5f}, 0);
        np.w.Step(1.0f / 60, 8, 3);
        expect(np.w.GetContactCount() == 0 && np.found() == 1, "Box2D: and none after the sensor moves");
        np.sensor->SetSensor(false);
        np.w.Step(1.0f / 60, 8, 3);
        expect(np.w.GetContactCount() == 1, "Box2D: the sensor made solid pairs again");
        World late(false, true);
        late.w.Step(1.0f / 60, 8, 3);
        expect(late.w.GetContactCount() == 0 && late.found() == 1,
               "Box2D: SetSensorPairs(false) applies to sensors already in the world");
    }


    // Joints.
    // a. enableCollision off with no connected body: no contacts, solid or trigger, with colliders without a
    //    Rigidbody2D (Unity's static ground body); on: both.
    for (bool collide : {false, true}) {
        begin();
        GameObject* ground = make_go("ground", {0, 0, 0});
        Collider2D* gc = add_box(ground, {20, 1});
        GameObject* zone = make_go("zone", {0, 1, 0});
        Collider2D* zc = add_box(zone, {1, 1}, true);
        GameObject* box = make_go("box", {0, 0.8f, 0});
        Collider2D* bc = add_box(box, {1, 1});
        Rigidbody2D* rb = add_body(box);
        rb->constraints = 4;
        add_spring(box, nullptr, {0, 0}, {0, 0.8f}, 0, 0, collide);  // pinned where it is
        steps(5);
        const bool solid = count(EventKind::CollisionEnter, gc->instance_id, bc->instance_id) > 0;
        const bool trigger = count(EventKind::TriggerEnter, zc->instance_id, bc->instance_id) > 0;
        expect(solid == collide && trigger == collide,
               collide ? "joint to the world, enableCollision on: contacts with static colliders"
                       : "joint to the world, enableCollision off: no contacts with static colliders");
        expect(std::fabs(box->transform()->position().y - 0.8f) < 0.05f, "and the joint holds the box");
        destroy(box);
        destroy(zone);
        destroy(ground);
    }
    // b. enableCollision off between two bodies: no trigger contacts between them; a third body still meets both.
    {
        begin();
        GameObject* a = make_go("a", {0, 0, 0});
        Collider2D* ac = add_box(a, {1, 1}, true);
        Rigidbody2D* ra = add_body(a, 1);
        GameObject* b = make_go("b", {0.5f, 0, 0});
        Collider2D* bc = add_box(b, {1, 1});
        add_body(b, 1);
        GameObject* c = make_go("c", {-0.5f, 0, 0});
        Collider2D* cc = add_box(c, {1, 1});
        add_body(c, 1);
        Joint2D* j = add_spring(a, nullptr, {0, 0}, {0, 0}, 0, 0, false);
        j->connected_body_id = static_cast<Rigidbody2D*>(b->components[2])->instance_id;
        (void)ra;
        steps(2);
        expect(count(EventKind::TriggerEnter, ac->instance_id, bc->instance_id) == 0,
               "joined bodies, enableCollision off: no trigger contact");
        expect(count(EventKind::TriggerEnter, ac->instance_id, cc->instance_id) == 1, "another body's still is");
        // Destroying the joint lets them meet at the next step.
        retire_object(j);
        flush_graveyard();
        steps(1);
        expect(count(EventKind::TriggerEnter, ac->instance_id, bc->instance_id) == 1,
               "the joint gone: the trigger contact begins");
        destroy(c);
        destroy(b);
        destroy(a);
    }
    // c. Auto configuration, at once (configure_joint, as AddComponent and the setters call it): the connected anchor at
    //    the anchor's world point, the distance between the anchors; a joint being made doesn't configure itself.
    {
        begin();
        GameObject* box = make_go("box", {2, 3, 0});
        add_box(box, {1, 1});
        Rigidbody2D* rb = add_body(box);
        rb->gravity_scale = 0;
        GameObject* other = make_go("other", {2, 6, 0});
        set_scale(other, {2, 2, 1});
        Rigidbody2D* orb = add_body(other, 2);
        Joint2D* j = add_spring(box, nullptr, {0.5f, 0}, {0, 0}, 1, 2, true);
        j->auto_configure_connected_anchor = true;
        j->auto_configure_distance = true;
        steps(1);
        expect(std::fabs(j->connected_anchor.x - 2.5f) < 1e-4f && std::fabs(j->connected_anchor.y - 3) < 1e-4f,
               "made in the world: auto connected anchor at the anchor's world point");
        expect(std::fabs(j->distance - 0.005f) < 1e-6f, "auto distance: Unity's least (0.005) between coinciding anchors");
        j->auto_configure_connected_anchor = false;
        j->connected_anchor = {0, 0};
        j->connected_body_id = orb->instance_id;
        configure_joint(j, true, true);
        expect(std::fabs(j->distance - std::sqrt(0.25f + 9.0f)) < 1e-3f,
               "auto distance to another body's anchor (its Transform's scale and position)");
        j->auto_configure_connected_anchor = true;
        box->transform()->set_position({2, 3, 0});
        configure_joint(j, true, false);
        expect(std::fabs(j->connected_anchor.x - 0.25f) < 1e-4f && std::fabs(j->connected_anchor.y + 1.5f) < 1e-4f,
               "auto connected anchor in the connected body's (scaled) space");
        rb->constraints = 3;  // held still: only the Transform moves it
        body_changed(rb);
        steps(1);  // the joint is made again for the other body (and configured again, as Unity does)
        const Vector2 before = j->connected_anchor;
        j->reconfigure = false;
        box->transform()->set_position({4, 3, 0});
        steps(1);
        expect(j->connected_anchor.x == before.x && j->connected_anchor.y == before.y,
               "not continuously: a moved body leaves it as configured");
        j->reconfigure = true;  // an anchor set: configured again at the next sync, from where the body is then
        steps(1);
        expect(std::fabs(j->connected_anchor.x - before.x - 1.0f) < 1e-3f, "and again after an anchor is set");
        destroy(other);
        destroy(box);
    }
    // d. Anchors in the Transform's space, scale and mirroring included: a box pinned by its anchor (1, 0) under a
    //    scale of (-2, 1) hangs with its centre 2 to the right of the pin.
    {
        begin();
        GameObject* box = make_go("box", {0, 5, 0});
        set_scale(box, {-2, 1, 1});
        add_box(box, {1, 1});
        Rigidbody2D* rb = add_body(box);
        rb->constraints = 4;
        add_spring(box, nullptr, {1, 0}, {0, 5}, 0, 0, true);
        steps(50);
        const Vector3 p = box->transform()->position();
        expect(std::fabs(p.x - 2) < 0.02f && std::fabs(p.y - 5) < 0.02f,
               ("a mirrored, scaled anchor (centre " + std::to_string(p.x) + ", " + std::to_string(p.y) + ")").c_str());
        // Unmirrored: the anchor moves in place and the box swings to the other side.
        Joint2D* j = static_cast<Joint2D*>(box->components.back());
        b2Joint* before = j->joint;
        set_scale(box, {2, 1, 1});
        steps(150);
        const Vector3 q = box->transform()->position();
        expect(j->joint == before && q.x < -1.5f, "unmirrored: the same joint, its anchor moved");
        destroy(box);
    }
    // e. The spring from each step's effective mass (Box2D 2.3's soft distance joint): a mass change re-tunes it.
    {
        begin();
        GameObject* box = make_go("box", {0, 0, 0});
        Rigidbody2D* rb = add_body(box);
        rb->use_auto_mass = false;
        rb->mass = 2;
        rb->gravity_scale = 0;
        rb->constraints = 4;
        Joint2D* j = add_spring(box, nullptr, {0, 0}, {0, 1}, 0.5f, 3, true);
        steps(1);
        const float omega = 2 * 3.14159265359f * 3;
        auto* dj = static_cast<b2DistanceJoint*>(j->joint);
        expect(dj && std::fabs(dj->GetStiffness() - 2 * omega * omega) < 1e-2f, "spring stiffness: mass x omega^2");
        rb->mass = 4;
        body_changed(rb);
        steps(1);
        expect(std::fabs(dj->GetStiffness() - 4 * omega * omega) < 1e-2f, "and follows a mass change");
        // In place: a new distance and frequency keep the Box2D joint.
        j->distance = 2;
        j->frequency = 0;
        j->params_changed();
        steps(1);
        expect(j->joint == dj && dj->GetLength() == 2 && dj->GetMinLength() == 2 && dj->GetMaxLength() == 2,
               "distance and frequency change the joint in place (rigid at 0 Hz)");
        destroy(box);
    }
    // f. Breaking: Destroy takes the joint out of the world and calls back once; CallbackOnly keeps it; Ignore
    //    neither.
    for (int32_t action : {0, 1, 3}) {
        begin();
        g_broke.clear();
        set_joint_break_sink(break_sink);
        GameObject* box = make_go("box", {0, 0, 0});
        add_box(box, {1, 1});
        Rigidbody2D* rb = add_body(box);
        rb->constraints = 4;
        Joint2D* j = add_spring(box, nullptr, {0, 0}, {0, 1}, 1, 0, true);  // hung 1 below a point
        j->break_force = 1;  // gravity on a unit box is ~10 N
        j->break_action = action;
        steps(3);
        const char* what = action == 0 ? "breakAction Ignore: no callback, the joint stays"
                          : action == 1 ? "breakAction CallbackOnly: a callback each step, the joint stays"
                                        : "breakAction Destroy: one callback, the joint leaves the world";
        const bool ok = action == 0   ? g_broke.empty() && j->joint
                        : action == 1 ? g_broke.size() >= 2 && j->joint
                                      : g_broke.size() == 1 && !j->joint && j->broken;
        expect(ok, what);
        set_joint_break_sink(nullptr);
        destroy(box);
    }

    // 22. Overlap certificates: triggers moved in tiny steps (a FixedUpdate catch-up) and large ones, turning, deep
    //     inside a large area trigger, grazing and crossing the parts of a concave wall, give the same events as the
    //     uncached full scan, step for step.
    {
        struct StepRecord {
            int step;
            EventKind kind;
            int32_t a, b;
        };
        auto run = [&](bool cache_enabled) -> std::vector<StepRecord> {
            begin();
            set_substep_cache_enabled_for_test(cache_enabled);
            settings().gravity = {0, 0};
            // A concave solid wall (a U: several convex fixtures) and a large quad area trigger, both static.
            GameObject* wall_go = make_go("wall", {0.0f, 0.0f, 0.0f}, 0);
            auto* wall = new Collider2D(ClassID::PolygonCollider2D);
            wall->paths = {{{-6, -1}, {6, -1}, {6, 4}, {5, 4}, {5, 0}, {-5, 0}, {-5, 4}, {-6, 4}}};
            wall_go->add_component(wall);
            GameObject* area_go = make_go("area", {0.0f, 2.0f, 0.0f}, 0);
            auto* area = new Collider2D(ClassID::PolygonCollider2D);
            area->paths = {{{-8, -4}, {8, -4}, {8, 4}, {-8, 4}}};
            area->is_trigger = true;
            area_go->add_component(area);
            mark_dirty();
            // Kinematic box triggers: one sliding into the wall's side, one turning near the U's floor, one crossing
            // the area's edge.
            GameObject* slide_go = make_go("slide", {3.0f, 2.0f, 0.0f}, 0);
            Collider2D* slide = add_box(slide_go, {0.5f, 0.5f}, true);
            Rigidbody2D* slide_rb = add_body(slide_go, 1);
            GameObject* turn_go = make_go("turn", {0.0f, 0.6f, 0.0f}, 0);
            Collider2D* turn = add_box(turn_go, {1.2f, 0.4f}, true);
            Rigidbody2D* turn_rb = add_body(turn_go, 1);
            GameObject* edge_go = make_go("edge", {-7.0f, 2.0f, 0.0f}, 0);
            Collider2D* edge = add_box(edge_go, {0.6f, 0.6f}, true);
            Rigidbody2D* edge_rb = add_body(edge_go, 1);
            set_instance_id(wall, 2100001);
            set_instance_id(area, 2100002);
            set_instance_id(slide, 2100003);
            set_instance_id(turn, 2100004);
            set_instance_id(edge, 2100005);
            set_body_velocity(slide_rb, {2.0f, 0.0f});
            set_body_angular_velocity(turn_rb, 90.0f);
            set_body_velocity(edge_rb, {-1.5f, 0.0f});
            std::vector<StepRecord> log;
            int s = 0;
            auto step = [&](float dt) {
                g_seen.clear();
                fixed_update(dt);
                s++;
                for (const Event& e : g_seen) log.push_back({s, e.kind, e.collider_a, e.collider_b});
            };
            for (int i = 0; i < 40; i++) step(0.02f);
            for (int i = 0; i < 300; i++) step(0.02f * 0.03f);  // a hit-stop's catch-up
            set_body_velocity(slide_rb, {-2.0f, 0.3f});
            set_body_velocity(edge_rb, {1.5f, 0.0f});
            for (int i = 0; i < 60; i++) step(0.02f);
            slide_go->transform()->set_position({5.5f, 2.0f, 0.0f});  // teleported into the wall
            for (int i = 0; i < 5; i++) step(0.02f * 0.03f);
            destroy(edge_go);
            destroy(turn_go);
            destroy(slide_go);
            destroy(area_go);
            destroy(wall_go);
            return log;
        };
        const std::vector<StepRecord> ref = run(false);
        const std::vector<StepRecord> opt = run(true);
        bool identical = ref.size() == opt.size();
        for (size_t i = 0; identical && i < ref.size(); i++)
            identical = ref[i].step == opt[i].step && ref[i].kind == opt[i].kind && ref[i].a == opt[i].a &&
                        ref[i].b == opt[i].b;
        int enters = 0, exits = 0;
        for (const StepRecord& r : ref) {
            if (r.kind == EventKind::TriggerEnter) enters++;
            if (r.kind == EventKind::TriggerExit) exits++;
        }
        expect(enters >= 3 && exits >= 2 && identical,
               "overlap certificates: tiny and large steps, turning, a concave wall and an area match the full scan");
    }

    // 23. Pose sync's kept walk below a body: colliders under a moving, turning body (two and three Transforms below
    //     it, scaled and turned), whose locals change now and then, which are reparented under the body and out from
    //     under it. The uncached walk checks every collider on every step, so it also rebuilds fixtures for the lag
    //     between a body and its Transform that the step's own write leaves (write_pose's tolerance); the cached sync
    //     skips what only the body's own writes changed. So, collider by collider, the cached run rebuilds only on
    //     steps where something below the body changed, rebuilds the colliders those changes moved, and keeps each
    //     collider-to-body affine within the lag of the uncached walk's.
    {
        struct ColStep {
            uint32_t seq;
            Affine rel;
        };
        auto run = [&](bool cache_enabled, std::vector<int>* changed_steps) -> std::vector<std::vector<ColStep>> {
            begin();
            set_substep_cache_enabled_for_test(cache_enabled);
            settings().gravity = {0, 0};
            GameObject* root = make_go("root", {3.0f, -2.0f, 0.0f}, 0);
            root->transform()->set_rotation({0.0f, 0.0f, std::sin(0.2f), std::cos(0.2f)});
            GameObject* body_go = make_go("body", {0.0f, 0.0f, 0.0f}, 0);
            body_go->transform()->set_parent(root->transform(), false);
            Rigidbody2D* rb = add_body(body_go, 1);
            GameObject* mid = make_go("mid", {0.7f, 0.2f, 0.0f}, 0);
            mid->transform()->set_parent(body_go->transform(), false);
            mid->transform()->local_scale = {1.5f, 0.75f, 1.0f};
            mid->transform()->mark_transform_changed();
            mid->transform()->set_rotation({0.0f, 0.0f, std::sin(0.35f), std::cos(0.35f)});
            GameObject* leaf = make_go("leaf", {0.0f, 0.0f, 0.0f}, 0);
            leaf->transform()->set_parent(mid->transform(), false);
            leaf->transform()->set_local_position({0.4f, -0.3f, 0.0f});
            GameObject* side = make_go("side", {0.0f, 0.0f, 0.0f}, 0);
            side->transform()->set_parent(body_go->transform(), false);
            side->transform()->set_local_position({-0.5f, 0.9f, 0.0f});
            Collider2D* on_body = add_box(body_go, {0.5f, 0.5f}, true);
            Collider2D* on_mid = add_box(mid, {0.6f, 0.3f}, true);
            Collider2D* on_leaf = add_box(leaf, {0.2f, 0.4f}, true);
            Collider2D* on_side = add_circle(side, 0.25f);
            on_side->is_trigger = true;
            set_body_velocity(rb, {1.3f, -0.4f});
            set_body_angular_velocity(rb, 75.0f);
            const Collider2D* cols[] = {on_body, on_mid, on_leaf, on_side};
            std::vector<std::vector<ColStep>> log(4);
            auto step = [&](float dt) {
                fixed_update(dt);
                for (size_t k = 0; k < 4; k++) log[k].push_back({cols[k]->build_seq, cols[k]->built_relative});
            };
            for (int i = 0; i < 20; i++) step(0.02f);
            for (int i = 0; i < 200; i++) {
                bool changed = false;
                if (i % 37 == 5) {
                    mid->transform()->local_scale = {1.5f + 0.01f * i, 0.75f, 1.0f};
                    mid->transform()->mark_transform_changed();
                    changed = true;
                }
                if (i % 53 == 11) {
                    leaf->transform()->set_local_position({0.4f, -0.3f + 0.002f * i, 0.0f});
                    changed = true;
                }
                if (i == 120) {
                    leaf->transform()->set_parent(side->transform(), false);  // still under the body, same locals
                    changed = true;
                }
                if (i == 160) {
                    side->transform()->set_parent(root->transform(), true);  // out from under it
                    changed = true;
                }
                if (changed && changed_steps) changed_steps->push_back(int(log[0].size()));
                step(0.02f * 0.03f);  // a hit-stop's catch-up
            }
            for (int i = 0; i < 20; i++) step(0.02f);
            destroy(leaf);
            destroy(side);
            destroy(mid);
            destroy(body_go);
            destroy(root);
            return log;
        };
        std::vector<int> changed_steps;
        const auto ref = run(false, nullptr);
        const auto opt = run(true, &changed_steps);
        auto is_changed = [&](size_t i) {
            return std::find(changed_steps.begin(), changed_steps.end(), int(i)) != changed_steps.end();
        };
        auto near = [](const Affine& x, const Affine& y, float tol) {
            return std::fabs(x.a - y.a) <= tol && std::fabs(x.b - y.b) <= tol && std::fabs(x.c - y.c) <= tol &&
                   std::fabs(x.d - y.d) <= tol && std::fabs(x.tx - y.tx) <= tol && std::fabs(x.ty - y.ty) <= tol;
        };
        bool only_on_change = true, close = true;
        size_t rebuilt_on_change = 0, ref_extra = 0;
        for (size_t k = 0; k < 4; k++) {
            for (size_t i = 1; i < opt[k].size(); i++) {
                const bool rebuilt = opt[k][i].seq != opt[k][i - 1].seq;
                // From the step `side` leaves the body (20 + 160), its collider and leaf's no longer ride the body and
                // are checked as it moves, as the full walk does (`close` below covers them).
                const bool rides = k < 2 || i < 20 + 160;
                if (i >= 20 && rides && rebuilt && !is_changed(i)) only_on_change = false;
                if (i >= 20 && ref[k][i].seq != ref[k][i - 1].seq && !is_changed(i)) ref_extra++;
                if (!near(opt[k][i].rel, ref[k][i].rel, 1e-3f)) close = false;
            }
        }
        for (int ci : changed_steps) {
            if (ci == 20 + 160) continue;  // side leaving the body moves nothing on it
            bool any = false;
            for (size_t k = 0; k < 4; k++) any = any || opt[k][size_t(ci)].seq != opt[k][size_t(ci) - 1].seq;
            if (any) rebuilt_on_change++;
        }
        // mid's scale moves on_mid and on_leaf; leaf's moves and reparent move on_leaf: each of those steps rebuilds.
        expect(only_on_change && rebuilt_on_change + 1 == changed_steps.size(),
               "pose sync's kept walk below a body: each collider rebuilt only on steps that moved something below the "
               "body");
        expect(close, "pose sync's kept walk below a body: each collider-to-body affine matches the full walk's");
        expect(ref_extra > 0, "pose sync, uncached: the full walk still rebuilds for the write lag (the case above skips)");
    }

    // 24. A body far from the origin, moved only by its own steps: its colliders, on its Transform and below it, keep
    //     their fixtures. The Transform trails the body by up to write_pose's tolerance (1e-6 of the coordinate, 1e-4
    //     at x = 100), more than the rebuild tolerance of a collider sitting at the body's origin: the step's own writes
    //     must not count as the collider moving on its body.
    {
        begin();
        settings().gravity = {0, -9.81f};
        GameObject* body_go = make_go("far body", {100.0f, 50.0f, 0.0f}, 0);
        Rigidbody2D* rb = add_body(body_go, 0);
        GameObject* child = make_go("far child", {0.0f, 0.0f, 0.0f}, 0);
        child->transform()->set_parent(body_go->transform(), false);
        Collider2D* on_body = add_box(body_go, {0.5f, 0.5f}, true);
        Collider2D* on_child = add_box(child, {0.3f, 0.3f}, true);
        set_body_velocity(rb, {3.7f, 1.1f});
        set_body_angular_velocity(rb, 40.0f);
        fixed_update(0.02f);
        const uint32_t seq_body = on_body->build_seq, seq_child = on_child->build_seq;
        for (int i = 0; i < 300; i++) fixed_update(i % 3 ? 0.02f : 0.02f * 0.03f);
        expect(on_body->build_seq == seq_body && on_child->build_seq == seq_child,
               "pose sync: a body's own steps don't rebuild its colliders' fixtures far from the origin");
        child->transform()->set_local_position({0.25f, 0.0f, 0.0f});
        fixed_update(0.02f);
        expect(on_child->build_seq != seq_child && on_body->build_seq == seq_body,
               "pose sync: a collider moved on its body is rebuilt, and only that one");
        destroy(child);
        destroy(body_go);
    }

    // 25. The body's own writes don't hide edits pose_sync hasn't seen. An interpolated kinematic body steps; its scale
    //     (or its parent's) is set; the frame's interpolation writes its pose; then the transforms are synced. Its
    //     colliders, on it and below it, are rebuilt at the new scale, as the uncached sync rebuilds them.
    for (int variant = 0; variant < 2; variant++) {
        auto run = [&](bool cache_enabled) -> std::vector<Affine> {
            begin();
            set_substep_cache_enabled_for_test(cache_enabled);
            settings().gravity = {0, 0};
            GameObject* parent = make_go("parent", {1.0f, 2.0f, 0.0f}, 0);
            GameObject* body_go = make_go("interp body", {0.0f, 0.0f, 0.0f}, 0);
            body_go->transform()->set_parent(parent->transform(), false);
            Rigidbody2D* rb = add_body(body_go, 1);
            rb->interpolation = 1;
            GameObject* child = make_go("interp child", {0.0f, 0.0f, 0.0f}, 0);
            child->transform()->set_parent(body_go->transform(), false);
            child->transform()->set_local_position({0.5f, 0.0f, 0.0f});
            Collider2D* on_body = add_box(body_go, {1.0f, 1.0f});
            Collider2D* on_child = add_box(child, {1.0f, 1.0f});
            set_body_velocity(rb, {variant ? 0.0f : 1.0f, 0.0f});  // variant 1: the body doesn't move
            fixed_update(0.02f, 0.02);
            set_scale(variant ? parent : body_go, {2.0f, 2.0f, 1.0f});
            frame_update(0.016f, 0.03);
            sync_transforms();
            std::vector<Affine> out{on_body->built_relative, on_child->built_relative};
            destroy(child);
            destroy(body_go);
            destroy(parent);
            return out;
        };
        const auto ref = run(false);
        const auto opt = run(true);
        const bool scaled = std::fabs(opt[0].a - 2.0f) < 1e-4f && std::fabs(opt[0].d - 2.0f) < 1e-4f &&
                            std::fabs(opt[1].a - 2.0f) < 1e-4f && std::fabs(opt[1].d - 2.0f) < 1e-4f &&
                            std::fabs(opt[1].tx - 1.0f) < 1e-4f;
        bool same = true;
        for (size_t k = 0; k < 2; k++)
            same = same && std::fabs(opt[k].a - ref[k].a) < 1e-5f && std::fabs(opt[k].d - ref[k].d) < 1e-5f &&
                   std::fabs(opt[k].tx - ref[k].tx) < 1e-5f && std::fabs(opt[k].ty - ref[k].ty) < 1e-5f;
        expect(scaled && same, variant ? "pose sync: a parent's scale set before the interpolation's write rebuilds "
                                         "the body's colliders"
                                       : "pose sync: a body's scale set before the interpolation's write rebuilds its "
                                         "colliders");
    }

    // 26. A body turned by the simulation under a non-uniformly scaled parent: where its colliders sit on it changes
    //     as it turns (the parent's scale shears them), so the shortcut is off there. The cached sync gives the
    //     uncached sync's fixtures, bit for bit, step for step.
    {
        auto run = [&](bool cache_enabled) -> std::vector<uint32_t> {
            begin();
            set_substep_cache_enabled_for_test(cache_enabled);
            settings().gravity = {0, 0};
            GameObject* parent = make_go("stretched", {0.0f, 0.0f, 0.0f}, 0);
            set_scale(parent, {2.0f, 1.0f, 1.0f});
            GameObject* body_go = make_go("turning body", {0.0f, 0.0f, 0.0f}, 0);
            body_go->transform()->set_parent(parent->transform(), false);
            Rigidbody2D* rb = add_body(body_go, 1);
            GameObject* child = make_go("turning child", {0.0f, 0.0f, 0.0f}, 0);
            child->transform()->set_parent(body_go->transform(), false);
            child->transform()->set_local_position({0.5f, 0.0f, 0.0f});
            Collider2D* on_body = add_box(body_go, {1.0f, 1.0f});
            Collider2D* on_child = add_box(child, {1.0f, 1.0f});
            set_body_angular_velocity(rb, 45.0f / 0.4f);  // 45 degrees over 20 steps
            std::vector<uint32_t> log;
            for (int i = 0; i < 20; i++) {
                fixed_update(0.02f);
                for (const Collider2D* c : {on_body, on_child}) {
                    uint32_t bits[6];
                    std::memcpy(bits, &c->built_relative, sizeof bits);
                    log.push_back(c->build_seq);
                    log.insert(log.end(), bits, bits + 6);
                }
            }
            const Affine r = on_body->built_relative;
            log.push_back(std::fabs(r.a - 2.0f) > 0.1f || std::fabs(r.b) > 0.1f ? 1u : 0u);  // it did change
            destroy(child);
            destroy(body_go);
            destroy(parent);
            return log;
        };
        const auto ref = run(false);
        const auto opt = run(true);
        expect(!opt.empty() && opt == ref && opt.back() == 1u,
               "pose sync: a body turning under a non-uniform scale gets the uncached sync's fixtures");
    }

    // 27. Layer-pruned query walks: the tree's layer bits stay right through moves (proxies taken out and put back),
    // layer changes, trigger changes and bodies leaving the world and coming back, and every query finds what a
    // brute-force test finds. A grid of unit boxes 2 apart, queries with integer bounds (every edge 0.5 from a box's).
    {
        begin();
        uint32_t seed = 12345;
        auto rnd = [&seed](uint32_t n) {
            seed = seed * 1664525u + 1013904223u;
            return (seed >> 8) % n;
        };
        struct Cell {
            GameObject* go;
            Collider2D* c;
            int x, y;  // grid slot (world 2x, 2y)
        };
        constexpr int kSide = 14;
        std::vector<Cell> cells;
        std::vector<int> used(kSide * kSide, 0);
        for (int i = 0; i < 150; i++) {
            int x, y;
            do {
                x = int(rnd(kSide));
                y = int(rnd(kSide));
            } while (used[y * kSide + x]);
            used[y * kSide + x] = 1;
            GameObject* go = make_go("crowd", {2.0f * x, 2.0f * y, 0}, int32_t(rnd(32)));
            Collider2D* c = add_box(go, {1, 1}, rnd(3) == 0);
            if (rnd(4) == 0) add_body(go, 1);  // kinematic: a body of its own (a few share none)
            cells.push_back({go, c, x, y});
        }
        steps(1);
        auto filter_of = [&](uint32_t mask, bool masked, bool triggers) {
            ContactFilter f;
            f.use_layer_mask = masked;
            f.layer_mask = int32_t(mask);
            f.use_triggers = triggers;
            return f;
        };
        auto takes = [](const Cell& cell, const ContactFilter& f) {
            if (!cell.go->active_self() || !cell.c->enabled) return false;
            if (!f.use_triggers && cell.c->is_trigger) return false;
            return !f.use_layer_mask || ((uint32_t(f.layer_mask) >> (cell.go->layer & 31)) & 1u);
        };
        int mismatches = 0, checked = 0, nonempty = 0;
        auto check = [&](const std::set<Collider2D*>& got, const std::set<Collider2D*>& want) {
            checked++;
            if (!want.empty()) nonempty++;
            if (got != want) mismatches++;
        };
        for (int round = 0; round < 40; round++) {
            // Change things: move (to a free slot), relayer, flip trigger, deactivate or reactivate.
            for (int k = 0; k < 12; k++) {
                Cell& cell = cells[rnd(uint32_t(cells.size()))];
                switch (rnd(4)) {
                    case 0: {
                        int x, y;
                        do {
                            x = int(rnd(kSide));
                            y = int(rnd(kSide));
                        } while (used[y * kSide + x]);
                        used[cell.y * kSide + cell.x] = 0;
                        used[y * kSide + x] = 1;
                        cell.x = x;
                        cell.y = y;
                        cell.go->transform()->set_position({2.0f * x, 2.0f * y, 0});
                        break;
                    }
                    case 1:
                        cell.go->layer = int32_t(rnd(32));
                        bump_layer_generation();
                        break;
                    case 2:
                        cell.c->is_trigger = !cell.c->is_trigger;
                        collider_changed(cell.c, true);
                        break;
                    default:
                        player::set_active(cell.go, !cell.go->active_self());
                        break;
                }
            }
            // Moves reach the bodies at the step (autoSyncTransforms off); odd rounds also change layers and triggers
            // after it, which the queries see before any step.
            steps(1);
            if (round % 2 == 1)
                for (int k = 0; k < 6; k++) {
                    Cell& cell = cells[rnd(uint32_t(cells.size()))];
                    if (rnd(2) == 0) {
                        cell.go->layer = int32_t(rnd(32));
                        bump_layer_generation();
                    } else {
                        cell.c->is_trigger = !cell.c->is_trigger;
                        collider_changed(cell.c, true);
                    }
                }
            for (int q = 0; q < 30; q++) {
                const uint32_t mask = rnd(4) == 0 ? ~0u : (1u << rnd(32)) | (1u << rnd(32)) | (1u << rnd(32));
                const ContactFilter f = filter_of(mask, rnd(5) != 0, rnd(2) == 0);
                // OverlapBox with integer bounds.
                const int cx = int(rnd(2 * kSide)), cy = int(rnd(2 * kSide)), hx = 1 + int(rnd(6)), hy = 1 + int(rnd(6));
                std::vector<Collider2D*> found;
                overlap_shape(1, {float(cx), float(cy)}, {2.0f * hx, 2.0f * hy}, 0, 0, f, found);
                std::set<Collider2D*> want;
                for (const Cell& cell : cells)
                    if (takes(cell, f) && std::abs(2 * cell.x - cx) < hx + 1 && std::abs(2 * cell.y - cy) < hy + 1)
                        want.insert(cell.c);
                check(std::set<Collider2D*>(found.begin(), found.end()), want);
                // A ray along a row, from left of the grid, of an even length.
                const int row = int(rnd(kSide)), len = 2 * int(rnd(kSide + 1));
                std::vector<Hit> hits;
                raycast({-1.0f, 2.0f * row}, {1, 0}, float(len), f, hits);
                std::set<Collider2D*> got_ray;
                for (const Hit& h : hits) got_ray.insert(h.collider);
                want.clear();
                for (const Cell& cell : cells)
                    if (takes(cell, f) && cell.y == row && 2 * cell.x - 1 < len - 1) want.insert(cell.c);
                check(got_ray, want);
                // A point in a slot.
                const int px = int(rnd(kSide)), py = int(rnd(kSide));
                found = overlap_point({2.0f * px, 2.0f * py}, f);
                want.clear();
                for (const Cell& cell : cells)
                    if (takes(cell, f) && cell.x == px && cell.y == py) want.insert(cell.c);
                check(std::set<Collider2D*>(found.begin(), found.end()), want);
            }
        }
        expect(mismatches == 0 && nonempty > checked / 4,
               ("layer-pruned queries find what brute force finds (" + std::to_string(mismatches) + " of " +
                std::to_string(checked) + " differ, " + std::to_string(nonempty) + " non-empty)").c_str());
        for (Cell& cell : cells) destroy(cell.go);
    }

    // Query sync fast path: non-physics Transform writes do not bump physics_transform_change_generation() or trigger
    // pose_sync(), while physics Transform / ancestor / reparent moves do, and read-only queries skip sync_joints().
    {
        begin();
        settings().auto_sync_transforms = true;
        set_substep_cache_enabled_for_test(true);

        const ContactFilter all_filter{};
        GameObject* ui_go = make_go("ui_sprite", {0, 0, 0});
        GameObject* parent_a = make_go("parent_a", {0, 0, 0});
        GameObject* parent_b = make_go("parent_b", {10, 0, 0});
        GameObject* box_go = make_go("box", {0, 0, 0});
        Collider2D* box = add_box(box_go, {2, 2});
        box_go->transform()->set_parent(parent_a->transform(), false);

        GameObject* joint_go = make_go("joint_body", {0, 5, 0});
        add_body(joint_go, 0);
        add_box(joint_go, {1, 1});
        add_spring(joint_go, nullptr, {0, 0}, {0, 6}, 1.0f, 4.0f, true);

        // Initial simulate populates bodies, fixtures, and joints cleanly.
        simulate(1.0f / 60.0f);
        const uint64_t jcalls0 = joint_sync_calls_for_test();
        expect(jcalls0 >= 1, "simulate() runs sync_joints()");

        // Warm query after step: write_pose moved joint_go once; settle it.
        std::vector<Hit> hits;
        raycast({-5, 0}, {1, 0}, 20, all_filter, hits);
        const uint64_t walks_settled = pose_sync_walks_for_test();
        const uint64_t jcalls_settled = joint_sync_calls_for_test();

        // Moving a non-physics Transform bumps transform_change_generation() but NOT physics_transform_change_generation()
        // and triggers zero pose_sync() walks or sync_joints() work during repeated queries.
        const uint64_t tgen_before = transform_change_generation();
        const uint64_t pgen_before = physics_transform_change_generation();
        ui_go->transform()->set_position({42.0f, -13.0f, 0.0f});
        expect(transform_change_generation() > tgen_before && physics_transform_change_generation() == pgen_before,
               "moving a non-physics Transform leaves physics_transform_change_generation() unchanged");
        hits.clear();
        raycast({-5, 0}, {1, 0}, 20, all_filter, hits);
        auto ov = overlap_point({0, 0}, all_filter);
        expect(pose_sync_walks_for_test() == walks_settled && joint_sync_calls_for_test() == jcalls_settled,
               "queries after non-physics Transform move trigger zero pose_sync walks and zero sync_joints work");
        expect(!hits.empty() && hits[0].collider == box && ov.size() == 1 && ov[0] == box,
               "queries still hit collider at original position");

        // Moving the collider's own Transform bumps physics_transform_change_generation() and updates queries,
        // while still doing zero joint anchor work because joint_go did not move.
        box_go->transform()->set_local_position({0, 4, 0});
        expect(physics_transform_change_generation() > pgen_before,
               "moving a physics Transform bumps physics_transform_change_generation()");
        ov = overlap_point({0, 4}, all_filter);
        expect(pose_sync_walks_for_test() == walks_settled + 1 && joint_sync_calls_for_test() == jcalls_settled &&
                   ov.size() == 1 && ov[0] == box,
               "query after moving non-joint collider triggers pose_sync, skips joint anchors, and finds collider");
        expect(overlap_point({0, 0}, all_filter).empty(), "old collider position is now empty");

        // Moving an ancestor (parent_a) of the collider bumps physics_transform_change_generation() and updates queries.
        const uint64_t walks_before_parent = pose_sync_walks_for_test();
        parent_a->transform()->set_position({5, 0, 0});
        ov = overlap_point({5, 4}, all_filter);
        expect(pose_sync_walks_for_test() == walks_before_parent + 1 && joint_sync_calls_for_test() == jcalls_settled &&
                   ov.size() == 1 && ov[0] == box,
               "moving ancestor of collider triggers pose_sync and updates overlap_point without joint anchor work");

        // Reparenting collider from parent_a -> parent_b transfers physics_subtree_count cleanly.
        box_go->transform()->set_parent(parent_b->transform(), false);
        ov = overlap_point({10, 4}, all_filter);
        expect(ov.size() == 1 && ov[0] == box, "reparenting collider under parent_b moves it to parent_b's world pose");
        const uint64_t walks_after_reparent = pose_sync_walks_for_test();
        const uint64_t pgen_after_reparent = physics_transform_change_generation();
        // Old parent (parent_a) now has no physics descendants -> moving it does NOT trigger pose_sync!
        parent_a->transform()->set_position({-100, 0, 0});
        expect(physics_transform_change_generation() == pgen_after_reparent,
               "moving old parent after reparenting collider away leaves physics_transform_change_generation unchanged");
        ov = overlap_point({10, 4}, all_filter);
        expect(pose_sync_walks_for_test() == walks_after_reparent && ov.size() == 1 && ov[0] == box,
               "query after moving old parent skips pose_sync");
        // New parent (parent_b) DOES have the collider -> moving it DOES trigger pose_sync!
        parent_b->transform()->set_position({20, 0, 0});
        ov = overlap_point({20, 4}, all_filter);
        expect(pose_sync_walks_for_test() == walks_after_reparent + 1 && ov.size() == 1 && ov[0] == box,
               "moving new parent after reparenting collider triggers pose_sync and updates query");

        // Destroying collider decrements physics_subtree_count on parent_b.
        destroy(box_go);
        ov = overlap_point({20, 4}, all_filter);
        expect(ov.empty(), "destroyed collider no longer overlaps");
        const uint64_t walks_after_destroy = pose_sync_walks_for_test();
        const uint64_t jcalls_after_destroy = joint_sync_calls_for_test();
        const uint64_t pgen_after_destroy = physics_transform_change_generation();
        parent_b->transform()->set_position({99, 0, 0});
        expect(physics_transform_change_generation() == pgen_after_destroy,
               "moving parent after destroying its collider leaves physics_transform_change_generation unchanged");
        ov = overlap_point({99, 4}, all_filter);
        expect(pose_sync_walks_for_test() == walks_after_destroy && joint_sync_calls_for_test() == jcalls_after_destroy &&
                   ov.empty(),
               "query after moving former parent skips both pose_sync and sync_joints");

        // Pure translation of joint_go leaves body_anchor() invariant so queries/simulate skip redundant sync_joints(),
        // while changing its linear basis (scale or rotation) immediately marks joint anchors dirty and updates them.
        joint_go->transform()->set_position({1, 5, 0});
        raycast({-5, 0}, {1, 0}, 20, all_filter, hits);
        expect(joint_sync_calls_for_test() == jcalls_after_destroy,
               "pure translation of a joint-bearing body skips redundant sync_joints");
        joint_go->transform()->local_scale = {2, 1, 1};
        joint_go->transform()->mark_transform_changed();
        raycast({-5, 0}, {1, 0}, 20, all_filter, hits);
        expect(joint_sync_calls_for_test() == jcalls_after_destroy + 1,
               "scaling a joint-bearing body runs joint anchor check on the next sync");
        const uint64_t jcalls_after_joint_move = joint_sync_calls_for_test();
        sync_transforms();
        expect(joint_sync_calls_for_test() == jcalls_after_joint_move,
               "subsequent SyncTransforms with no joint-body move skips sync_joints");
        simulate(1.0f / 60.0f);
        expect(joint_sync_calls_for_test() == jcalls_after_joint_move,
               "subsequent simulate() with already-synced joint body skips redundant anchor recomputation");

        // Disabling substep cache reverts to uncached full-scan pose_sync and sync_joints on query and simulate().
        set_substep_cache_enabled_for_test(false);
        const uint64_t walks_uncached = pose_sync_walks_for_test();
        const uint64_t full_uncached = pose_sync_full_walks_for_test();
        const uint64_t jcalls_uncached = joint_sync_calls_for_test();
        raycast({-5, 0}, {1, 0}, 20, all_filter, hits);
        expect(pose_sync_walks_for_test() == walks_uncached + 1 &&
                   pose_sync_full_walks_for_test() == full_uncached + 1 &&
                   joint_sync_calls_for_test() == jcalls_uncached + 1,
               "RADICAL_PHYSICS2D_SUBSTEP_CACHE=0 runs full pose_sync and sync_joints on query");
        simulate(1.0f / 60.0f);
        expect(joint_sync_calls_for_test() == jcalls_uncached + 2,
               "RADICAL_PHYSICS2D_SUBSTEP_CACHE=0 runs sync_joints on simulate()");
        set_substep_cache_enabled_for_test(true);

        destroy(joint_go);
        destroy(parent_b);
        destroy(parent_a);
        destroy(ui_go);
    }

    // Incremental dirty-transform pose_sync: ancestor moves above child Collider2D + Rigidbody2D, overlapping
    // parent+child moves (no double-visit), retiring dirty Transforms before sync, SyncTransforms + no-op fast path,
    // write_pose incremental path, SpringJoint2D selective anchor updates, and world reset / scene unload cleanup.
    {
        begin();
        settings().auto_sync_transforms = true;
        settings().gravity = {0, 0};
        set_substep_cache_enabled_for_test(true);
        const ContactFilter all_filter{};

        // Populate 40 stationary background colliders so a full scan would touch >= 40 colliders.
        std::vector<GameObject*> bg;
        for (int i = 0; i < 40; i++) {
            GameObject* g = make_go("bg", {100.0f + 3.0f * float(i), 100.0f, 0.0f});
            add_box(g, {1, 1});
            bg.push_back(g);
        }

        // Hierarchy: ancestor -> body_go (Rigidbody2D + BoxCollider2D) -> child_col_go (BoxCollider2D).
        GameObject* ancestor = make_go("ancestor", {0, 0, 0});
        GameObject* body_go = make_go("body_go", {0, 0, 0});
        Rigidbody2D* rb = add_body(body_go, 0);
        Collider2D* body_col = add_box(body_go, {1, 1});
        body_go->transform()->set_parent(ancestor->transform(), false);

        GameObject* child_col_go = make_go("child_col", {2, 0, 0});
        Collider2D* child_col = add_box(child_col_go, {1, 1});
        child_col_go->transform()->set_parent(body_go->transform(), false);

        // Initial simulate populates and settles everything with a full scan.
        simulate(1.0f / 60.0f);
        sync_transforms();
        const uint64_t full0 = pose_sync_full_walks_for_test();
        const uint64_t visits0 = pose_sync_dirty_visits_for_test();

        // 1. Move ancestor above child Rigidbody2D + Collider2D, then query immediately (Linecast/Raycast + OverlapPoint).
        ancestor->transform()->set_position({10, 5, 0});
        Hit line_hit;
        const bool hit_new = raycast_first({8, 5}, {1, 0}, 6, all_filter, line_hit);
        auto ov_body = overlap_point({10, 5}, all_filter);
        auto ov_child = overlap_point({12, 5}, all_filter);
        auto ov_old = overlap_point({0, 0}, all_filter);
        expect(hit_new && line_hit.collider == body_col && ov_body.size() == 1 && ov_body[0] == body_col &&
                   ov_child.size() == 1 && ov_child[0] == child_col && ov_old.empty(),
               "moving ancestor updates both child Rigidbody2D and child Collider2D for immediate Linecast/OverlapPoint");
        expect(pose_sync_full_walks_for_test() == full0 && pose_sync_dirty_visits_for_test() == visits0 + 3,
               "ancestor move uses incremental pose_sync visiting only the 1 body + 2 colliders (zero full walks)");

        // 2. Move BOTH ancestor, body_go, and child_col_go (including scale) before one sync: no double-visit.
        const uint64_t visits_before_overlap = pose_sync_dirty_visits_for_test();
        ancestor->transform()->set_position({20, 0, 0});
        body_go->transform()->set_local_position({1, 0, 0});
        child_col_go->transform()->set_local_position({3, 0, 0});
        set_scale(child_col_go, {2, 2, 1});
        auto ov_body2 = overlap_point({21, 0}, all_filter);
        auto ov_child2_edge = overlap_point({24.8f, 0.8f}, all_filter);  // inside scaled 2x2 box centered at x=24
        expect(ov_body2.size() == 1 && ov_body2[0] == body_col && ov_child2_edge.size() == 1 &&
                   ov_child2_edge[0] == child_col,
               "moving parent + child + scale before one sync computes exact world poses and scaled shape");
        expect(pose_sync_full_walks_for_test() == full0 &&
                   pose_sync_dirty_visits_for_test() == visits_before_overlap + 3,
               "overlapping ancestor/descendant dirty transforms deduplicate to a single visit per component");

        // 3. Repeated queries after SyncTransforms hit the no-op fast path (zero walks, zero joint syncs).
        sync_transforms();
        const uint64_t walks_noop = pose_sync_walks_for_test();
        const uint64_t full_noop = pose_sync_full_walks_for_test();
        const uint64_t jcalls_noop = joint_sync_calls_for_test();
        for (int i = 0; i < 10; i++) {
            auto r = overlap_point({21, 0}, all_filter);
            expect(r.size() == 1 && r[0] == body_col, "repeated no-op query still finds body_col");
        }
        expect(pose_sync_walks_for_test() == walks_noop && pose_sync_full_walks_for_test() == full_noop &&
                   joint_sync_calls_for_test() == jcalls_noop,
               "SyncTransforms followed by repeated queries hits zero-work no-op fast path");

        // 4. auto_sync_transforms = false preserves dirty transforms across queries until SyncTransforms runs.
        settings().auto_sync_transforms = false;
        ancestor->transform()->set_position({30, 0, 0});
        expect(overlap_point({21, 0}, all_filter).size() == 1 && overlap_point({31, 0}, all_filter).empty(),
               "query with autoSyncTransforms=false does not consume pending dirty transforms");
        sync_transforms();
        expect(overlap_point({31, 0}, all_filter).size() == 1 && overlap_point({21, 0}, all_filter).empty() &&
                   pose_sync_full_walks_for_test() == full_noop,
               "SyncTransforms incrementally syncs pending dirty transforms after autoSyncTransforms=false queries");
        settings().auto_sync_transforms = true;

        // 5. Moving dynamic body via simulate() (write_pose) stays on incremental pose_sync (no full scan).
        set_body_velocity(rb, {6.0f, 0.0f});
        simulate(1.0f / 60.0f);
        const uint64_t full_after_step = pose_sync_full_walks_for_test();
        auto ov_moved = overlap_point({31.1f, 0}, all_filter);
        expect(!ov_moved.empty() && ov_moved[0] == body_col && pose_sync_full_walks_for_test() == full_after_step,
               "write_pose after simulate() uses incremental pose_sync on subsequent query (no full scan)");
        simulate(1.0f / 60.0f);
        expect(pose_sync_full_walks_for_test() == full_after_step,
               "consecutive simulate() steps with moving dynamic body trigger zero full-world pose scans");

        // 6. Destroy/retire a dirty Transform (and flush graveyard) before sync() runs: no UAF, survivor updates.
        GameObject* doomed_a = make_go("doomed_a", {-20, 0, 0});
        add_box(doomed_a, {1, 1});
        GameObject* survivor = make_go("survivor", {-30, 0, 0});
        Collider2D* survivor_col = add_box(survivor, {1, 1});
        sync_transforms();
        doomed_a->transform()->set_position({-25, 0, 0});
        survivor->transform()->set_position({-35, 0, 0});
        destroy(doomed_a);
        flush_graveyard();
        auto ov_surv = overlap_point({-35, 0}, all_filter);
        auto ov_dead = overlap_point({-25, 0}, all_filter);
        expect(ov_surv.size() == 1 && ov_surv[0] == survivor_col && ov_dead.empty(),
               "retiring and freeing a dirty Transform before sync() causes no UAF and still syncs surviving transforms");

        // 7. SpringJoint2D: moving unrelated bodies skips sync_joints, while scaling a sleeping spring body
        //    immediately updates its anchor and wakes the body on SyncTransforms() (preserving Unity wake-up
        //    semantics), updating only the moved joint (1 check, not 2).
        GameObject* j1_go = make_go("j1_body", {0, -20, 0});
        Rigidbody2D* j1_rb = add_body(j1_go, 0);
        add_box(j1_go, {1, 1});
        Joint2D* j1 = add_spring(j1_go, nullptr, {0.5f, 0}, {0.5f, -18}, 2.0f, 4.0f, true);
        j1->auto_configure_connected_anchor = false;
        j1->auto_configure_distance = false;
        GameObject* j2_go = make_go("j2_body", {10, -20, 0});
        add_body(j2_go, 0);
        add_box(j2_go, {1, 1});
        Joint2D* j2 = add_spring(j2_go, nullptr, {0.5f, 0}, {10.5f, -18}, 2.0f, 4.0f, true);
        j2->auto_configure_connected_anchor = false;
        j2->auto_configure_distance = false;
        set_body_velocity(rb, {0, 0});
        auto near = [](float a, float b) { return std::fabs(a - b) < 1e-4f; };
        simulate(1.0f / 60.0f);  // builds j1 and j2 at exact equilibrium (distance 2.0, zero gravity)
        expect(near(j1->built_anchor_a.x, 0.5f) && near(j2->built_anchor_a.x, 0.5f),
               "both SpringJoint2Ds start with expected local anchor");
        const uint64_t jcalls_steady = joint_sync_calls_for_test();
        // Stationary equilibrium step: neither joint body moves -> zero joint anchor recomputations.
        simulate(1.0f / 60.0f);
        expect(joint_sync_calls_for_test() == jcalls_steady,
               "simulate() with stationary joint bodies skips joint anchor recomputation");
        // Moving an unrelated body (ancestor/body_go) skips sync_joints during SyncTransforms and queries.
        ancestor->transform()->set_position({32, 0, 0});
        sync_transforms();
        (void)overlap_point({33, 0}, all_filter);
        expect(joint_sync_calls_for_test() == jcalls_steady,
               "moving unrelated physics body skips sync_joints during SyncTransforms and queries");
        // Put j1_rb to sleep, then scale j1_go and call SyncTransforms(): anchor must update and wake j1_rb immediately.
        j1_rb->body->SetAwake(false);
        expect(!j1_rb->body->IsAwake(), "j1_rb starts asleep before scale + SyncTransforms");
        const uint64_t jcalls_before_scale = joint_sync_calls_for_test();
        set_scale(j1_go, {2, 1, 1});  // scales j1's anchor in body space from 0.5 -> 1.0
        sync_transforms();
        expect(joint_sync_calls_for_test() == jcalls_before_scale + 1 && near(j1->built_anchor_a.x, 1.0f) &&
                   near(j2->built_anchor_a.x, 0.5f) && j1_rb->body->IsAwake(),
               "scaling a sleeping SpringJoint2D body + SyncTransforms updates only j1's anchor and wakes the body immediately");

        // Queries with autoSyncTransforms=false must also update scaled sleeping spring anchors and wake the body.
        settings().auto_sync_transforms = false;
        j1_rb->body->SetAwake(false);
        set_scale(j1_go, {3, 1, 1});  // scales anchor from 1.0 -> 1.5
        (void)overlap_point({0, -20}, all_filter);
        expect(near(j1->built_anchor_a.x, 1.5f) && j1_rb->body->IsAwake(),
               "query with autoSyncTransforms=false still updates scaled sleeping SpringJoint2D anchor and wakes body");
        settings().auto_sync_transforms = true;
        sync_transforms();

        // Structural joint changes (e.g. disabling a joint) still sync on SyncTransforms so the Box2D
        // joint is destroyed immediately (preventing stale reactionForce reads).
        j1_go->transform()->set_position({0, -25, 0});  // stretch spring so reactionForce is non-zero
        simulate(1.0f / 60.0f);
        expect(j1->joint != nullptr, "stretched SpringJoint2D has a live Box2D joint");
        j1->enabled = false;
        behaviour_enabled_changed(j1);
        sync_transforms();
        expect(j1->joint == nullptr,
               "disabling a SpringJoint2D + SyncTransforms destroys the Box2D joint immediately");

        // Moving an existing Collider2D between sibling GameObjects under a newer ancestor version (where both
        // siblings share the ancestor's transform version) must still resync pose, MUST NOT wake unrelated sleeping
        // bodies or clobber pending Rigidbody2D.position writes, and moving a Collider2D between two Rigidbody2D
        // hosts must structurally reattach it to the destination Rigidbody2D.
        GameObject* sleeper_go = make_go("sleeper_go", {-60, -10, 0});
        Rigidbody2D* sleeper_rb = add_body(sleeper_go, 0);
        add_box(sleeper_go, {1, 1});
        GameObject* pending_pos_go = make_go("pending_pos_go", {-70, -10, 0});
        Rigidbody2D* pending_pos_rb = add_body(pending_pos_go, 0);
        add_box(pending_pos_go, {1, 1});
        sync_transforms();
        sleeper_rb->body->SetAwake(false);
        set_body_position(pending_pos_rb, {-75, -10});  // direct Box2D write awaiting write-back

        GameObject* sib_parent = make_go("sib_parent", {40, -10, 0});
        GameObject* sib_a = make_go("sib_a", {0, 0, 0});
        GameObject* sib_b = make_go("sib_b", {20, 0, 0});
        sib_a->transform()->set_parent(sib_parent->transform(), false);
        sib_b->transform()->set_parent(sib_parent->transform(), false);
        Collider2D* mover_col = add_box(sib_a, {1, 1});
        // Move parent so sib_parent's transform version exceeds both sib_a and sib_b (giving them equal effective wv).
        sib_parent->transform()->set_position({41, -10, 0});
        expect(overlap_point({41, -10}, all_filter).size() == 1 && overlap_point({41, -10}, all_filter)[0] == mover_col,
               "standalone collider initially found at source sibling under newer ancestor version");
        sib_b->add_component(mover_col);
        auto ov_moved_dst = overlap_point({61, -10}, all_filter);
        auto ov_moved_src = overlap_point({41, -10}, all_filter);
        expect(ov_moved_dst.size() == 1 && ov_moved_dst[0] == mover_col && ov_moved_src.empty(),
               "moving Collider2D between siblings sharing a newer ancestor version syncs to destination pose");
        expect(!sleeper_rb->body->IsAwake() && near(body_pose(pending_pos_rb).x, -75.0f),
               "moving a collider via add_component() does not wake unrelated sleeping bodies or clobber pending body position");

        // Moving a connected Rigidbody2D between differently scaled siblings under a newer shared ancestor must
        // recompute the joint's connected local anchor even when Box2D body pointer and effective wv are unchanged.
        GameObject* jconn_parent = make_go("jconn_parent", {120, -10, 0});
        GameObject* jconn_a = make_go("jconn_a", {0, 0, 0});
        GameObject* jconn_b = make_go("jconn_b", {0, 0, 0});
        jconn_a->transform()->set_parent(jconn_parent->transform(), false);
        jconn_b->transform()->set_parent(jconn_parent->transform(), false);
        set_scale(jconn_b, {4, 1, 1});
        Rigidbody2D* conn_rb = add_body(jconn_a, 2);  // static
        GameObject* jconn_owner = make_go("jconn_owner", {120, -15, 0});
        add_body(jconn_owner, 0);
        Joint2D* jconn = add_spring(jconn_owner, conn_rb, {0, 0}, {0.5f, 0}, 5.0f, 4.0f, true);
        jconn->auto_configure_connected_anchor = false;
        jconn->auto_configure_distance = false;
        jconn_parent->transform()->set_position({121, -10, 0});  // newer ancestor version shared by jconn_a & jconn_b
        sync_transforms();
        expect(near(jconn->built_anchor_b.x, 0.5f), "connected joint starts with unscaled anchor_b (0.5)");
        jconn_b->add_component(conn_rb);
        sync_transforms();
        expect(near(jconn->built_anchor_b.x, 2.0f),
               "moving connected Rigidbody2D to 4x-scaled sibling under newer ancestor updates joint anchor_b to 2.0");

        // Move a Collider2D between two Rigidbody2D hosts via add_component().
        GameObject* rb_host_a = make_go("rb_host_a", {80, -10, 0});
        GameObject* rb_host_b = make_go("rb_host_b", {95, -10, 0});
        Rigidbody2D* rb_a = add_body(rb_host_a, 2);  // static
        Rigidbody2D* rb_b = add_body(rb_host_b, 2);  // static
        Collider2D* host_mover = add_box(rb_host_a, {1, 1});
        sync_transforms();
        expect(host_mover->attached_id == rb_a->instance_id && host_mover->host == rb_a->body,
               "collider initially attached to rb_host_a");
        rb_host_b->add_component(host_mover);
        auto ov_rb_dst = overlap_point({95, -10}, all_filter);
        auto ov_rb_src = overlap_point({80, -10}, all_filter);
        expect(host_mover->attached_id == rb_b->instance_id && host_mover->host == rb_b->body &&
                   ov_rb_dst.size() == 1 && ov_rb_dst[0] == host_mover && ov_rb_src.empty(),
               "moving Collider2D between Rigidbody2D hosts via add_component() structurally reattaches it");

        // Moving a Collider2D or Rigidbody2D from an inactive GameObject (no Box2D host/body yet) onto an active
        // GameObject after syncing must structurally create its fixtures/body on the next sync/query.
        GameObject* inactive_src = make_go("inactive_src", {140, -10, 0});
        inactive_src->set_active_self(false);
        Collider2D* dormant_col = add_box(inactive_src, {1, 1});
        Rigidbody2D* dormant_rb = add_body(inactive_src, 0);
        GameObject* active_col_dst = make_go("active_col_dst", {150, -10, 0});
        GameObject* active_rb_dst = make_go("active_rb_dst", {160, -10, 0});
        sync_transforms();
        expect(dormant_col->host == nullptr && dormant_rb->body == nullptr,
               "components on inactive GameObject start out of Box2D");
        active_col_dst->add_component(dormant_col);
        auto ov_dormant = overlap_point({150, -10}, all_filter);
        expect(dormant_col->host != nullptr && ov_dormant.size() == 1 && ov_dormant[0] == dormant_col,
               "moving Collider2D from inactive to active GameObject enters Box2D on next query");
        active_rb_dst->add_component(dormant_rb);
        sync_transforms();
        expect(dormant_rb->body != nullptr && near(body_pose(dormant_rb).x, 160.0f),
               "moving Rigidbody2D from inactive to active GameObject creates Box2D body at destination");
        // Round-trip: active A -> inactive B -> sync (destroys fixtures, must clear synced_go_id) -> back to active A.
        inactive_src->add_component(dormant_col);
        sync_transforms();
        expect(dormant_col->host == nullptr, "moving Collider2D from active A to inactive B removes its fixtures");
        active_col_dst->add_component(dormant_col);
        auto ov_roundtrip = overlap_point({150, -10}, all_filter);
        expect(dormant_col->host != nullptr && ov_roundtrip.size() == 1 && ov_roundtrip[0] == dormant_col,
               "moving Collider2D active A -> inactive B -> sync -> active A rebuilds its fixtures");
        destroy(active_rb_dst);
        destroy(active_col_dst);
        destroy(inactive_src);
        destroy(rb_host_b);
        destroy(rb_host_a);
        destroy(jconn_owner);
        destroy(jconn_b);
        destroy(jconn_a);
        destroy(jconn_parent);
        destroy(pending_pos_go);
        destroy(sleeper_go);
        destroy(sib_b);
        destroy(sib_a);
        destroy(sib_parent);

        // 8. Scene unload / world reset with pending dirty transforms clears dirty state cleanly.
        settings().auto_sync_transforms = false;
        survivor->transform()->set_position({-40, 0, 0});
        ancestor->transform()->set_position({50, 0, 0});
        expect(has_physics_dirty_transforms(), "pending dirty transforms queued before reset/unload");
        reset_for_test();
        expect(!has_physics_dirty_transforms() && !survivor->transform()->physics_dirty() &&
                   !ancestor->transform()->physics_dirty(),
               "world reset with pending dirty transforms clears dirty list and flags cleanly");

        destroy(j2_go);
        destroy(j1_go);
        destroy(survivor);
        destroy(child_col_go);
        destroy(body_go);
        destroy(ancestor);
        for (GameObject* g : bg) destroy(g);
        flush_graveyard();
        expect(!has_physics_dirty_transforms(), "scene unload / retiring all objects leaves dirty list empty");

        // Fresh world after reset + unload works cleanly.
        begin();
        settings().auto_sync_transforms = true;
        GameObject* fresh = make_go("fresh", {3, 4, 0});
        Collider2D* fresh_col = add_box(fresh, {2, 2});
        expect(overlap_point({3, 4}, all_filter).size() == 1 && overlap_point({3, 4}, all_filter)[0] == fresh_col,
               "fresh world after reset/unload syncs and queries cleanly");
        destroy(fresh);
        flush_graveyard();

        // 9. Rigid-body linear basis cache: translating/rotating a Rigidbody2D without scale/shear changes
        // preserves collider_pose_seq so rigidly-attached colliders skip world_affine/relative_to, while
        // scale flips, parent scale changes, and child local edits still invalidate and rebuild fixtures.
        {
            begin();
            settings().auto_sync_transforms = true;
            GameObject* parent = make_go("basis_parent", {0, 0, 0});
            GameObject* body = make_go("basis_body", {1, 2, 0});
            body->transform()->set_parent(parent->transform(), false);
            auto* rb = new Rigidbody2D();
            rb->body_type = 1;  // Kinematic
            body->add_component(rb);
            Collider2D* body_col = add_box(body, {2, 2});
            GameObject* child = make_go("basis_child", {3, 0, 0});
            child->transform()->set_parent(body->transform(), false);
            Collider2D* child_col = add_box(child, {1, 1});
            sync_transforms();
            expect(rb->has_synced_body_basis, "initial pose_sync records synced_body_basis");
            const uint32_t seq0 = rb->collider_pose_seq;
            const uint32_t build0_body = body_col->build_seq;
            const uint32_t build0_child = child_col->build_seq;

            // Pure translation of body: collider_pose_seq stays unchanged, fixtures are not rebuilt, query tracks new pos.
            body->transform()->set_position({10, 5, 0});
            sync_transforms();
            expect(rb->collider_pose_seq == seq0 && body_col->build_seq == build0_body &&
                       child_col->build_seq == build0_child,
                   "pure translation preserves collider_pose_seq and avoids fixture rebuilds");
            auto ov_tr = overlap_point({13, 5}, all_filter);
            expect(ov_tr.size() == 1 && ov_tr[0] == child_col,
                   "child collider tracks rigidly translated body");

            // Scale flip on body (-1 on X): basis changes -> collider_pose_seq bumps and child collider moves to x=7.
            set_scale(body, {-1, 1, 1});
            sync_transforms();
            expect(rb->collider_pose_seq == seq0 + 1 && child_col->build_seq > build0_child,
                   "body scale flip bumps collider_pose_seq and rebuilds child fixtures");
            auto ov_flip = overlap_point({7, 5}, all_filter);
            expect(ov_flip.size() == 1 && ov_flip[0] == child_col,
                   "child collider reflects body X scale flip");

            // Child local offset edit: rebuilds child collider even when body basis did not change.
            const uint32_t seq1 = rb->collider_pose_seq;
            const uint32_t build1_child = child_col->build_seq;
            child->transform()->set_local_position({5, 0, 0});
            sync_transforms();
            expect(rb->collider_pose_seq == seq1 && child_col->build_seq > build1_child,
                   "child local offset edit rebuilds child collider without bumping body basis");
            auto ov_child = overlap_point({5, 5}, all_filter);
            expect(ov_child.size() == 1 && ov_child[0] == child_col,
                   "child collider reflects local offset edit");

            // Parent non-uniform scale change: bumps collider_pose_seq and rebuilds fixtures.
            set_scale(parent, {2, 1, 1});
            sync_transforms();
            expect(rb->collider_pose_seq == seq1 + 1, "parent scale change invalidates synced_body_basis");

            // Small move at x=-50 (2e-4 > pose_coord_tol(-50,-50) ~= 4.77e-5) now moves the body via SetTransform
            // with zero fixture rebuilds instead of hitting the old 1e-5*(1+|x|) deadzone.
            set_scale(parent, {1, 1, 1});
            set_scale(body, {1, 1, 1});
            body->transform()->set_position({-50.0f, 0.0f, 0.0f});
            sync_transforms();
            expect(rb->has_synced_body_basis, "large-coord move records synced_body_basis");
            const uint32_t seq2a = rb->collider_pose_seq;
            const uint32_t build2a_body = body_col->build_seq;
            body->transform()->set_position({-50.0002f, 0.0f, 0.0f});
            sync_transforms();
            expect(rb->has_synced_body_basis && rb->collider_pose_seq == seq2a &&
                       body_col->build_seq == build2a_body && std::fabs(body_pose(rb).x - (-50.0002f)) < 1e-6f,
                   "small large-coord move past ULP tolerance calls SetTransform without fixture rebuild");

            // Small external move at x=-500 (2e-4): comparing against synced_transform_pose detects the edit
            // cleanly and moves b2Body via SetTransform with zero fixture rebuilds on both body_col and child_col.
            body->transform()->set_position({-500.0f, 0.0f, 0.0f});
            sync_transforms();
            expect(rb->has_synced_body_basis, "x=-500 move records synced_body_basis");
            const uint32_t seq2 = rb->collider_pose_seq;
            const uint32_t build2_body = body_col->build_seq;
            const uint32_t build2_child = child_col->build_seq;
            body->transform()->set_position({-500.0002f, 0.0f, 0.0f});
            sync_transforms();
            expect(rb->has_synced_body_basis && rb->collider_pose_seq == seq2 &&
                       body_col->build_seq == build2_body && child_col->build_seq == build2_child &&
                       std::fabs(body_pose(rb).x - (-500.0002f)) < 1e-6f,
                   "small external move at x=-500 calls SetTransform without diverging or rebuilding fixtures");

            destroy(child);
            destroy(body);
            destroy(parent);
            flush_graveyard();
        }

        // 10. Rigid-body basis cache invalidation across write_pose() and build_fixtures():
        //     - write_pose() sub-tolerance skip (<= 1e-6f) leaving rb->synced != transform_pose(body_t),
        //       followed by child collider activation while residual exists, then external body move must bump
        //       collider_pose_seq and re-establish synced_body_basis;
        //     - normal unparented dynamic translation via write_pose() preserves has_synced_body_basis;
        //     - write_pose() rotation under a non-uniformly scaled or mirrored parent invalidates the basis cache so a
        //       collider built while rotated rebuilds when rotated back;
        //     - build_fixtures() invalidates has_synced_body_basis when built while rb->synced != transform_pose(body_t)
        //       or while body_t's unrotated linear basis differs from synced_body_basis.
        {
            // 10a. Exact write_pose() sub-tolerance skip (<= 1e-6f) -> child collider activated -> external move.
            begin();
            settings().gravity = {0, 0};
            settings().auto_sync_transforms = true;
            GameObject* body = make_go("subtol_body", {0.0f, 0.0f, 0.0f});
            auto* rb = add_body(body, 0);  // Dynamic
            rb->linear_damping = 0.0f;
            rb->angular_damping = 0.0f;
            rb->constraints = 4;  // FreezeRotation
            GameObject* child = make_go("subtol_child", {0.0f, 0.0f, 0.0f});
            child->transform()->set_parent(body->transform(), false);
            Collider2D* child_col = add_box(child, {1.0f, 1.0f});
            player::set_active(child, false);
            sync_transforms();
            expect(rb->has_synced_body_basis && rb->synced.x == 0.0f,
                   "subtol: initial sync records synced_body_basis at x=0");

            // Step with tiny velocity so Box2D moves by ~ -5e-7 <= 1e-6f write tolerance.
            // write_pose() skips set_position(), leaving Transform at 0 while rb->synced moves by -5e-7.
            set_body_velocity(rb, {-2.5e-5f, 0.0f});
            simulate(0.02f);
            expect(body->transform()->position().x == 0.0f && rb->synced.x < -1e-7f,
                   "subtol: write_pose skipped set_position while advancing rb->synced");
            expect(!rb->has_synced_body_basis,
                   "subtol: write_pose sub-tolerance skip invalidates has_synced_body_basis");

            // Activate child collider while rb->synced != transform_pose(body_t) and sync:
            // build_fixtures() bakes the +5e-7 residual into built_relative.tx, and sync_body_pose() takes
            // the written_version fast path so child_col syncs to current collider_pose_seq with that residual.
            player::set_active(child, true);
            sync_transforms();
            expect(child_col->built_relative.tx > 1e-7f,
                   "subtol: child collider built while rb->synced diverged bakes residual offset");
            expect(!rb->has_synced_body_basis,
                   "subtol: has_synced_body_basis remains invalidated until external sync catches up");

            // External body move snaps rb->synced back to Transform: collider_pose_seq must bump and re-establish cache.
            const uint32_t seq_before = rb->collider_pose_seq;
            body->transform()->set_position({1.0f, 0.0f, 0.0f});
            sync_transforms();
            expect(rb->collider_pose_seq == seq_before + 1 && rb->synced.x == 1.0f && rb->has_synced_body_basis,
                   "subtol: external body move bumps collider_pose_seq and re-establishes synced_body_basis");

            // Subsequent rigid external move reuses the re-established basis cache without rebuilding.
            const uint32_t seq_after = rb->collider_pose_seq;
            const uint32_t build_after = child_col->build_seq;
            body->transform()->set_position({2.0f, 0.0f, 0.0f});
            sync_transforms();
            expect(rb->collider_pose_seq == seq_after && child_col->build_seq == build_after,
                   "subtol: subsequent rigid move preserves collider_pose_seq with no redundant rebuild");

            destroy(child);
            destroy(body);
            flush_graveyard();

            // 10b. Normal unparented dynamic translation via write_pose() preserves has_synced_body_basis.
            begin();
            settings().gravity = {0, 0};
            settings().auto_sync_transforms = true;
            GameObject* dyn = make_go("dyn_body", {0.0f, 0.0f, 0.0f});
            auto* dyn_rb = add_body(dyn, 0);
            dyn_rb->linear_damping = 0.0f;
            dyn_rb->constraints = 4;  // FreezeRotation
            GameObject* dyn_child = make_go("dyn_child", {2.0f, 0.0f, 0.0f});
            dyn_child->transform()->set_parent(dyn->transform(), false);
            Collider2D* dyn_col = add_box(dyn_child, {1.0f, 1.0f});
            sync_transforms();
            expect(dyn_rb->has_synced_body_basis, "dyn: initial sync records synced_body_basis");
            set_body_velocity(dyn_rb, {5.0f, 0.0f});  // moves 0.1 > write tolerance, no rotation
            simulate(0.02f);
            expect(dyn_rb->has_synced_body_basis,
                   "dyn: unparented dynamic translation via write_pose preserves has_synced_body_basis");
            const uint32_t dyn_seq = dyn_rb->collider_pose_seq;
            const uint32_t dyn_build = dyn_col->build_seq;
            dyn->transform()->set_position({10.0f, 0.0f, 0.0f});
            sync_transforms();
            expect(dyn_rb->collider_pose_seq == dyn_seq && dyn_col->build_seq == dyn_build,
                   "dyn: external move after normal write_pose still skips redundant collider rebuilds");

            destroy(dyn_child);
            destroy(dyn);
            flush_graveyard();

            // 10c. write_pose() rotation under a non-uniformly scaled parent (positive and mirrored) invalidates
            // has_synced_body_basis so a collider built while rotated rebuilds cleanly when rotated back.
            // (Pure equal-magnitude reflection (-1,1,1) is rigid with Unity's conjugated set_rotation: S*R(-a)=R(a)*S.)
            for (int mode = 0; mode < 2; mode++) {
                begin();
                settings().gravity = {0, 0};
                settings().auto_sync_transforms = true;
                GameObject* p_go = make_go("rot_parent", {0.0f, 0.0f, 0.0f});
                set_scale(p_go, mode == 0 ? Vector3{2.0f, 1.0f, 1.0f} : Vector3{-2.0f, 1.0f, 1.0f});
                GameObject* b_go = make_go("rot_body", {0.0f, 0.0f, 0.0f});
                b_go->transform()->set_parent(p_go->transform(), false);
                auto* b_rb = add_body(b_go, 0);
                b_rb->angular_damping = 0.0f;
                GameObject* c_go = make_go("rot_child", {1.0f, 0.0f, 0.0f});
                c_go->transform()->set_parent(b_go->transform(), false);
                Collider2D* c_col = add_box(c_go, {1.0f, 1.0f});
                player::set_active(c_go, false);
                sync_transforms();
                expect(b_rb->has_synced_body_basis,
                       mode == 0 ? "rot non-uniform: initial sync records basis"
                                 : "rot mirrored: initial sync records basis");

                // Rotate body via physics step (write_pose() writes rotation).
                set_body_angular_velocity(b_rb, 900.0f);  // 18 deg in 0.02s
                simulate(0.02f);
                expect(!b_rb->has_synced_body_basis,
                       mode == 0 ? "rot non-uniform: write_pose rotation invalidates basis cache"
                                 : "rot mirrored: write_pose rotation invalidates basis cache");

                // Activate child collider while body is rotated; sync with auto_sync_transforms=false so it builds now.
                settings().auto_sync_transforms = false;
                player::set_active(c_go, true);
                prepare_query();
                const float rot_a = c_col->built_relative.a;
                const float rot_b = c_col->built_relative.b;
                const uint32_t rot_build = c_col->build_seq;

                // Rotate body back to angle 0 (matching the original synced_body_basis before the step).
                // Because has_synced_body_basis was invalidated, sync_transforms() must rebuild c_col to the angle-0 basis.
                b_go->transform()->set_local_rotation({0.0f, 0.0f, 0.0f, 1.0f});
                sync_transforms();
                const float want_a = mode == 0 ? 2.0f : -2.0f;
                expect(c_col->build_seq > rot_build &&
                           std::fabs(c_col->built_relative.a - want_a) < 1e-5f &&
                           std::fabs(c_col->built_relative.b) < 1e-5f &&
                           (std::fabs(rot_a - want_a) > 1e-3f || std::fabs(rot_b) > 1e-3f),
                       mode == 0 ? "rot non-uniform: collider built while rotated rebuilds cleanly on return to 0"
                                 : "rot mirrored: collider built while rotated rebuilds cleanly on return to 0");

                destroy(c_go);
                destroy(b_go);
                destroy(p_go);
                flush_graveyard();
            }

            // 10c (physics-driven reversal under mirrored parent): rotating via Box2D (+900 deg/s then -900 deg/s
            // back to angle 0) under parent scale (-1, 1, 1) must not treat the reflection as rigid in write_pose()
            // (written_version must not short-circuit sync_body_pose()), so cached built_relative matches uncached.
            {
                auto run_mirrored_reversal = [&](bool cache_enabled) -> Affine {
                    begin();
                    set_substep_cache_enabled_for_test(cache_enabled);
                    settings().gravity = {0, 0};
                    settings().auto_sync_transforms = true;
                    GameObject* p_go = make_go("mrev_parent", {0.0f, 0.0f, 0.0f});
                    set_scale(p_go, {-1.0f, 1.0f, 1.0f});
                    GameObject* b_go = make_go("mrev_body", {0.0f, 0.0f, 0.0f});
                    b_go->transform()->set_parent(p_go->transform(), false);
                    auto* b_rb = add_body(b_go, 0);
                    b_rb->angular_damping = 0.0f;
                    GameObject* c_go = make_go("mrev_child", {1.0f, 0.0f, 0.0f});
                    c_go->transform()->set_parent(b_go->transform(), false);
                    Collider2D* c_col = add_box(c_go, {1.0f, 1.0f});
                    player::set_active(c_go, false);
                    sync_transforms();

                    // Step +18 deg via Box2D, then activate child collider while rotated and sync.
                    set_body_angular_velocity(b_rb, 900.0f);
                    simulate(0.02f);
                    player::set_active(c_go, true);
                    sync_transforms();

                    // Reverse angular velocity and step back to angle 0 purely via Box2D (no external Transform edit),
                    // then sync again so the post-step write_pose() is reconciled.
                    set_body_angular_velocity(b_rb, -900.0f);
                    simulate(0.02f);
                    sync_transforms();
                    const Affine rel = c_col->built_relative;

                    destroy(c_go);
                    destroy(b_go);
                    destroy(p_go);
                    flush_graveyard();
                    return rel;
                };
                const Affine uncached = run_mirrored_reversal(false);
                const Affine cached = run_mirrored_reversal(true);
                expect(std::fabs(cached.tx - (-1.0f)) < 1e-4f && std::fabs(cached.ty) < 1e-4f &&
                           std::fabs(cached.tx - uncached.tx) < 1e-6f &&
                           std::fabs(cached.ty - uncached.ty) < 1e-6f &&
                           std::fabs(cached.a - uncached.a) < 1e-6f && std::fabs(cached.b - uncached.b) < 1e-6f,
                       "rot mirrored reversal: physics-driven rotation back to 0 rebuilds child collider to (-1, 0) matching uncached");
            }

            // 10d. build_fixtures() invalidation when collider is built while rb->synced != transform_pose(body_t)
            // or while body_t's unrotated linear basis differs from synced_body_basis (without write_pose()).
            {
                begin();
                settings().auto_sync_transforms = false;
                GameObject* k_go = make_go("bf_body", {0.0f, 0.0f, 0.0f});
                auto* k_rb = add_body(k_go, 1);  // Kinematic
                GameObject* c1_go = make_go("bf_c1", {0.0f, 0.0f, 0.0f});
                c1_go->transform()->set_parent(k_go->transform(), false);
                Collider2D* c1 = add_box(c1_go, {1.0f, 1.0f});
                player::set_active(c1_go, false);
                GameObject* c2_go = make_go("bf_c2", {0.0f, 0.0f, 0.0f});
                c2_go->transform()->set_parent(k_go->transform(), false);
                Collider2D* c2 = add_box(c2_go, {1.0f, 1.0f});
                player::set_active(c2_go, false);
                sync_transforms();
                expect(k_rb->has_synced_body_basis, "bf: initial sync records synced_body_basis");

                // Diverge Transform position from rb->synced without running pose_sync, then build c1.
                k_go->transform()->set_position({10.0f, 0.0f, 0.0f});
                player::set_active(c1_go, true);
                prepare_query();  // structural only (auto_sync_transforms=false) -> build_fixtures(c1, k_rb)
                expect(std::fabs(c1->built_relative.tx - 10.0f) < 1e-5f,
                       "bf pos: c1 built with offset while Transform ahead of rb->synced");
                expect(!k_rb->has_synced_body_basis,
                       "bf pos: build_fixtures clears has_synced_body_basis when transform_pose != rb->synced");
                sync_transforms();
                expect(std::fabs(c1->built_relative.tx) < 1e-5f && k_rb->has_synced_body_basis,
                       "bf pos: sync_transforms rebuilds c1 to tx==0 and restores basis cache");

                // Diverge Transform scale from synced_body_basis (same position) without running pose_sync, build c2,
                // then restore original scale before sync_transforms().
                set_scale(k_go, {2.0f, 1.0f, 1.0f});
                player::set_active(c2_go, true);
                prepare_query();  // build_fixtures(c2, k_rb) sees scale (2,1) != cached (1,1)
                expect(std::fabs(c2->built_relative.a - 2.0f) < 1e-5f,
                       "bf basis: c2 built with temporary scale (2,1)");
                expect(!k_rb->has_synced_body_basis,
                       "bf basis: build_fixtures clears has_synced_body_basis when basis differs from cached");
                const uint32_t seq_scale = k_rb->collider_pose_seq;
                const uint32_t build_c2 = c2->build_seq;
                set_scale(k_go, {1.0f, 1.0f, 1.0f});  // back to original cached basis (1,1)
                sync_transforms();
                expect(k_rb->collider_pose_seq == seq_scale + 1 && c2->build_seq > build_c2 &&
                           std::fabs(c2->built_relative.a - 1.0f) < 1e-5f,
                       "bf basis: restoring original scale still bumps collider_pose_seq and rebuilds c2 to scale 1");

                destroy(c2_go);
                destroy(c1_go);
                destroy(k_go);
                flush_graveyard();
            }

            // 10e. Parented dynamic body write_pose(): identity parent keeps exact pose & preserves basis cache,
            // while parent float rounding (e.g. non-power-of-two scale) clears has_synced_body_basis if
            // Transform::position() does not round-trip bit-exactly to rb->synced.
            {
                begin();
                settings().gravity = {0, 0};
                settings().auto_sync_transforms = true;
                GameObject* id_parent = make_go("id_parent", {0.0f, 0.0f, 0.0f});
                GameObject* id_body = make_go("id_body", {1.0f, 0.0f, 0.0f});
                id_body->transform()->set_parent(id_parent->transform(), false);
                auto* id_rb = add_body(id_body, 0);
                id_rb->linear_damping = 0.0f;
                id_rb->constraints = 4;
                sync_transforms();
                expect(id_rb->has_synced_body_basis, "parented exact: initial sync records basis");
                set_body_velocity(id_rb, {5.0f, 0.0f});
                simulate(0.02f);
                expect(id_body->transform()->position().x == id_rb->synced.x && id_rb->has_synced_body_basis,
                       "parented exact: write_pose with exact round-trip preserves has_synced_body_basis");

                // Rotated + scaled parent with body far from parent origin: inverse/forward transform_point rounds off
                // vs Box2D's world position.
                GameObject* rd_parent = make_go("rd_parent", {0.0f, 0.0f, 0.0f});
                set_scale(rd_parent, {3.0f, 3.0f, 3.0f});
                rd_parent->transform()->set_local_rotation({0.0f, 0.0f, std::sin(0.25f), std::cos(0.25f)});
                GameObject* rd_body = make_go("rd_body", {33.7f, 17.3f, 0.0f});
                rd_body->transform()->set_parent(rd_parent->transform(), false);
                auto* rd_rb = add_body(rd_body, 0);
                rd_rb->linear_damping = 0.0f;
                rd_rb->constraints = 4;
                sync_transforms();
                set_body_velocity(rd_rb, {10.0f, 3.0f});
                bool saw_roundoff = false;
                for (int i = 0; i < 20; i++) {
                    sync_transforms();
                    simulate(0.02f);
                    const Vector3 pos_after = rd_body->transform()->position();
                    if (pos_after.x != rd_rb->synced.x || pos_after.y != rd_rb->synced.y) {
                        saw_roundoff = true;
                        expect(!rd_rb->has_synced_body_basis,
                               "parented roundoff: write_pose clears has_synced_body_basis when position rounds");
                        break;
                    }
                }
                expect(saw_roundoff, "parented roundoff: exercised non-exact parent position round-trip");

                destroy(rd_body);
                destroy(rd_parent);
                destroy(id_body);
                destroy(id_parent);
                flush_graveyard();
            }

            // 10f. 3D-tilted body: flipping X rotation (+60 deg -> -60 deg) preserves the 2D XY columns (ex, ey)
            // while negating local-Z's XY projection (ez.xy). synced_body_basis[6] tracks col_z so a child with
            // nonzero local Z bumps collider_pose_seq and rebuilds built_relative.ty identically to uncached sync.
            {
                auto run_tilted = [&](bool cache_enabled, uint32_t* out_seq_before, uint32_t* out_seq_after) -> Affine {
                    begin();
                    set_substep_cache_enabled_for_test(cache_enabled);
                    settings().auto_sync_transforms = true;
                    GameObject* t_go = make_go("tilt_body", {0.0f, 0.0f, 0.0f});
                    auto* t_rb = add_body(t_go, 1);  // Kinematic
                    const float half60 = 30.0f * 3.14159265358979323846f / 180.0f;
                    t_go->transform()->set_local_rotation({std::sin(half60), 0.0f, 0.0f, std::cos(half60)});
                    GameObject* tc_go = make_go("tilt_child", {3.0f, 0.0f, 1.0f});
                    tc_go->transform()->set_parent(t_go->transform(), false);
                    Collider2D* tc_col = add_box(tc_go, {1.0f, 1.0f});
                    sync_transforms();
                    if (out_seq_before) *out_seq_before = t_rb->collider_pose_seq;

                    // Flip X tilt from +60 deg to -60 deg: ex=(1,0,0), ey.xy=(0,0.5) unchanged, ez.xy flips -0.866 -> +0.866.
                    t_go->transform()->set_local_rotation({-std::sin(half60), 0.0f, 0.0f, std::cos(half60)});
                    sync_transforms();
                    if (out_seq_after) *out_seq_after = t_rb->collider_pose_seq;
                    const Affine rel = tc_col->built_relative;

                    destroy(tc_go);
                    destroy(t_go);
                    flush_graveyard();
                    return rel;
                };
                uint32_t seq_before = 0, seq_after = 0;
                const Affine uncached = run_tilted(false, nullptr, nullptr);
                const Affine cached = run_tilted(true, &seq_before, &seq_after);
                expect(seq_after == seq_before + 1 && std::fabs(cached.ty - 0.8660254f) < 1e-4f &&
                           std::fabs(cached.ty - uncached.ty) < 1e-6f &&
                           std::fabs(cached.tx - uncached.tx) < 1e-6f,
                       "tilted body: X tilt flip +60 -> -60 bumps collider_pose_seq and updates child built_relative.ty to +0.866025 matching uncached");
            }
        }
    }

    // 11. Zero-direction, zero/negative/infinite-distance, and degenerate Physics2D casts & raycasts (Unity parity).
    {
        begin();
        settings().gravity = {0, 0};
        settings().queries_start_in_colliders = true;
        settings().queries_hit_triggers = true;

        const float kNan = std::numeric_limits<float>::quiet_NaN();
        const float kInf = std::numeric_limits<float>::infinity();

        // Isolated solid box at (100, 0, 0), size (2, 2) -> X in [99, 101], Y in [-1, 1], layer 8.
        GameObject* iso_go = make_go("iso_box", {100.0f, 0.0f, 0.0f}, 8);
        Collider2D* iso_col = add_box(iso_go, {2.0f, 2.0f}, false);

        // Isolated trigger box at (200, 0, 0), size (2, 2), layer 9.
        GameObject* trig_go = make_go("iso_trig", {200.0f, 0.0f, 0.0f}, 9);
        Collider2D* trig_col = add_box(trig_go, {2.0f, 2.0f}, true);

        // Circle target at (120, 0, 0), radius 1.0, layer 8; Edge target at (140, 0, 0), layer 8.
        GameObject* cir_target_go = make_go("cir_target", {120.0f, 0.0f, 0.0f}, 8);
        Collider2D* cir_target = add_circle(cir_target_go, 1.0f);
        GameObject* edge_target_go = make_go("edge_target", {140.0f, 0.0f, 0.0f}, 8);
        auto* edge_target = new Collider2D(ClassID::EdgeCollider2D);
        edge_target->points = {{0.0f, -2.0f}, {0.0f, 2.0f}};
        edge_target_go->add_component(edge_target);
        mark_dirty();

        // Multi-hit cluster at (300, 0) with distinct Z depths and layers/triggers.
        GameObject* cl_a_go = make_go("cl_a", {300.0f, 0.0f, 0.5f}, 10);
        Collider2D* cl_a = add_box(cl_a_go, {2.0f, 2.0f}, false);
        GameObject* cl_b_go = make_go("cl_b", {300.2f, 0.0f, -0.5f}, 10);
        Collider2D* cl_b = add_box(cl_b_go, {2.0f, 2.0f}, false);
        GameObject* cl_c_go = make_go("cl_c", {299.8f, 0.0f, 0.0f}, 11);
        Collider2D* cl_c = add_box(cl_c_go, {2.0f, 2.0f}, true);

        // Kinematic caster with sibling collider overlapping iso_box at (100.3, 0.2).
        GameObject* caster_go = make_go("caster", {100.3f, 0.2f, 0.0f}, 12);
        add_body(caster_go, 1);
        Collider2D* caster_col = add_box(caster_go, {0.5f, 0.9f}, false);
        GameObject* sib_go = make_go("caster_sib", {0.0f, 0.0f, -0.1f}, 12);
        sib_go->transform()->set_parent(caster_go->transform(), false);
        Collider2D* sib_col = add_box(sib_go, {0.5f, 0.9f}, false);

        GameObject* far_caster_go = make_go("far_caster", {105.0f, 0.0f, 0.0f}, 12);
        add_body(far_caster_go, 1);
        Collider2D* far_caster_col = add_box(far_caster_go, {0.5f, 0.9f}, false);

        steps(1);

        ContactFilter f_iso;
        f_iso.use_layer_mask = true;
        f_iso.layer_mask = 1 << 8;
        f_iso.use_triggers = true;

        const Vector2 iso_in{100.3f, 0.2f};
        const Vector2 iso_edge{98.9f, 0.2f};
        const Vector2 iso_far{105.0f, 0.0f};
        const Vector2 box_sz{0.5f, 0.9f};

        // 11a. BoxCast / CircleCast / CapsuleCast with dir=(0,0) across dist = 0.01, 0, +Inf, -1.
        for (float dist : {0.01f, 0.0f, kInf, -1.0f}) {
            auto bh = shape_cast(1, iso_in, box_sz, 0.0f, 0, {0.0f, 0.0f}, dist, f_iso);
            expect(bh.size() == 1 && bh[0].collider == iso_col && bh[0].distance == 0.0f && bh[0].fraction == 0.0f &&
                       std::fabs(bh[0].centroid.x - 100.3f) < 1e-5f && std::fabs(bh[0].centroid.y - 0.2f) < 1e-5f &&
                       std::fabs(bh[0].point.x - 100.525f) < 1e-4f && std::fabs(bh[0].point.y - 0.2f) < 1e-4f &&
                       bh[0].normal.x == 1.0f && bh[0].normal.y == 0.0f,
                   "zero-dir BoxCast hits overlapping target with Unity manifold point/normal");

            auto ch = shape_cast(0, iso_in, {0.25f, 0.25f}, 0.0f, 0, {0.0f, 0.0f}, dist, f_iso);
            expect(ch.size() == 1 && ch[0].collider == iso_col && ch[0].distance == 0.0f && ch[0].fraction == 0.0f &&
                       std::fabs(ch[0].point.x - 100.53f) < 1e-4f && ch[0].normal.x == 1.0f && ch[0].normal.y == 0.0f,
                   "zero-dir CircleCast hits overlapping target with Unity manifold point/normal");

            auto caph = shape_cast(2, iso_in, box_sz, 0.0f, 0, {0.0f, 0.0f}, dist, f_iso);
            expect(caph.size() == 1 && caph[0].collider == iso_col && caph[0].distance == 0.0f &&
                       caph[0].fraction == 0.0f && std::fabs(caph[0].point.x - 100.53f) < 1e-4f &&
                       caph[0].normal.x == 1.0f && caph[0].normal.y == 0.0f,
                   "zero-dir CapsuleCast hits overlapping target with Unity manifold point/normal");
        }

        // Edge overlap (origin outside target, shape overlaps edge) and non-overlapping miss.
        auto box_edge = shape_cast(1, iso_edge, box_sz, 0.0f, 0, {0.0f, 0.0f}, 0.01f, f_iso);
        expect(box_edge.size() == 1 && box_edge[0].collider == iso_col &&
                   std::fabs(box_edge[0].point.x - 99.075f) < 1e-4f && box_edge[0].normal.x == -1.0f,
               "zero-dir BoxCast overlapping left edge gives outward normal (-1, 0)");
        expect(shape_cast(1, iso_far, box_sz, 0.0f, 0, {0.0f, 0.0f}, 0.01f, f_iso).empty(),
               "zero-dir BoxCast non-overlapping returns 0 hits");
        expect(shape_cast(0, iso_far, {0.25f, 0.25f}, 0.0f, 0, {0.0f, 0.0f}, 0.01f, f_iso).empty(),
               "zero-dir CircleCast non-overlapping returns 0 hits");
        expect(shape_cast(2, iso_far, box_sz, 0.0f, 1, {0.0f, 0.0f}, 0.01f, f_iso).empty(),
               "zero-dir horizontal CapsuleCast non-overlapping returns 0 hits");

        // Overlap manifolds against circle and edge targets (all b2Collide* dispatch pairs).
        auto box_vs_cir = shape_cast(1, {120.4f, 0.0f}, box_sz, 0.0f, 0, {0.0f, 0.0f}, 0.01f, f_iso);
        expect(box_vs_cir.size() == 1 && box_vs_cir[0].collider == cir_target && box_vs_cir[0].normal.x > 0.99f,
               "zero-dir BoxCast overlapping CircleCollider2D produces outward normal");
        auto cir_vs_cir = shape_cast(0, {120.4f, 0.0f}, {0.3f, 0.3f}, 0.0f, 0, {0.0f, 0.0f}, 0.01f, f_iso);
        expect(cir_vs_cir.size() == 1 && cir_vs_cir[0].collider == cir_target && cir_vs_cir[0].normal.x > 0.99f,
               "zero-dir CircleCast overlapping CircleCollider2D produces outward normal");
        auto box_vs_edge = shape_cast(1, {140.1f, 0.0f}, box_sz, 0.0f, 0, {0.0f, 0.0f}, 0.01f, f_iso);
        expect(box_vs_edge.size() == 1 && box_vs_edge[0].collider == edge_target &&
                   std::fabs(box_vs_edge[0].normal.x) > 0.99f,
               "zero-dir BoxCast overlapping EdgeCollider2D produces edge normal");
        auto cir_vs_edge = shape_cast(0, {140.1f, 0.0f}, {0.3f, 0.3f}, 0.0f, 0, {0.0f, 0.0f}, 0.01f, f_iso);
        expect(cir_vs_edge.size() == 1 && cir_vs_edge[0].collider == edge_target && cir_vs_edge[0].normal.x > 0.99f,
               "zero-dir CircleCast overlapping EdgeCollider2D produces edge normal");

        // Negative finite distance casts backwards for both BoxCast and Raycast.
        auto box_back = shape_cast(1, iso_far, box_sz, 0.0f, 0, {1.0f, 0.0f}, -10.0f, f_iso);
        expect(box_back.size() == 1 && box_back[0].collider == iso_col && box_back[0].distance > 3.5f &&
                   box_back[0].fraction > 0.35f && box_back[0].normal.x == 1.0f && box_back[0].normal.y == 0.0f,
               "BoxCast with negative distance casts in reversed direction with positive distance/fraction");
        auto ray_back = raycast(iso_far, {1.0f, 0.0f}, -10.0f, f_iso);
        expect(ray_back.size() == 1 && ray_back[0].collider == iso_col &&
                   std::fabs(ray_back[0].distance - 4.0f) < 1e-4f && std::fabs(ray_back[0].fraction - 0.4f) < 1e-4f &&
                   ray_back[0].normal.x == 1.0f,
               "Raycast with negative distance casts in reversed direction");
        expect(raycast(iso_far, {-1.0f, 0.0f}, -10.0f, f_iso).empty(),
               "Raycast with negative distance pointing away misses");

        // 11b. Collider2D.Cast and Rigidbody2D.Cast with zero direction.
        auto col_hits = collider_cast({caster_col}, {0.0f, 0.0f}, 0.01f, f_iso, true);
        expect(col_hits.size() == 1 && col_hits[0].collider == iso_col && col_hits[0].distance == 0.0f &&
                   std::fabs(col_hits[0].point.x - 100.525f) < 1e-4f && col_hits[0].normal.x == 1.0f,
               "zero-dir Collider2D.Cast hits overlapping target");
        ContactFilter f_iso_and_caster = f_iso;
        f_iso_and_caster.layer_mask = (1 << 8) | (1 << 12);
        auto col_sib_ignore = collider_cast({caster_col}, {0.0f, 0.0f}, 0.01f, f_iso_and_caster, true);
        auto col_sib_keep = collider_cast({caster_col}, {0.0f, 0.0f}, 0.01f, f_iso_and_caster, false);
        expect(col_sib_ignore.size() == 1 && col_sib_ignore[0].collider == iso_col && col_sib_keep.size() == 2 &&
                   col_sib_keep[0].collider == sib_col && col_sib_keep[1].collider == iso_col,
               "zero-dir Collider2D.Cast honors ignore_siblings and Z-order tie break");
        auto rb_hits = collider_cast({caster_col, sib_col}, {0.0f, 0.0f}, 0.01f, f_iso, true);
        expect(rb_hits.size() == 2 && rb_hits[0].collider == iso_col && rb_hits[1].collider == iso_col,
               "zero-dir Rigidbody2D.Cast reports one hit per overlapping attached collider");
        expect(collider_cast({far_caster_col}, {0.0f, 0.0f}, 0.01f, f_iso, true).empty(),
               "zero-dir Collider2D.Cast non-overlapping returns 0 hits");

        // 11c. Raycast, Linecast, and GetRayIntersection with zero direction / zero distance.
        for (float dist : {0.01f, 0.0f, kInf, -1.0f}) {
            auto rh = raycast(iso_in, {0.0f, 0.0f}, dist, f_iso);
            Hit rf{};
            expect(rh.size() == 1 && rh[0].collider == iso_col && rh[0].distance == 0.0f && rh[0].fraction == 0.0f &&
                       rh[0].normal.x == 0.0f && rh[0].normal.y == 0.0f && raycast_first(iso_in, {0.0f, 0.0f}, dist, f_iso, rf) &&
                       rf.collider == iso_col && rf.normal.x == 0.0f && rf.normal.y == 0.0f,
                   "zero-dir Raycast and raycast_first hit containing collider with normal (0,0)");
        }
        auto ray_r_0 = raycast(iso_in, {1.0f, 0.0f}, 0.0f, f_iso);
        expect(ray_r_0.size() == 1 && ray_r_0[0].normal.x == 0.0f && ray_r_0[0].normal.y == 0.0f,
               "zero-distance Raycast with non-zero dir reports normal (0,0)");
        auto ray_r_neg = raycast(iso_in, {1.0f, 0.0f}, -1.0f, f_iso);
        expect(ray_r_neg.size() == 1 && ray_r_neg[0].normal.x == 1.0f && ray_r_neg[0].normal.y == 0.0f,
               "negative-distance start-in Raycast flips normal to (+1,0)");
        SmallBuf<Hit, 32> lh;
        linecast(iso_in, iso_in, f_iso, lh);
        Hit lf{};
        expect(lh.size() == 1 && lh[0].collider == iso_col && lh[0].normal.x == 0.0f && lh[0].normal.y == 0.0f &&
                   linecast_first(iso_in, iso_in, f_iso, lf) && lf.collider == iso_col,
               "zero-length Linecast(p, p) hits containing collider with normal (0,0)");
        expect(!linecast_first(iso_far, iso_far, f_iso, lf), "zero-length Linecast outside misses");
        expect(ray_intersection({iso_in.x, iso_in.y, 0.0f}, {0.0f, 0.0f, 0.0f}, 10.0f, 1 << 8).empty() &&
                   ray_intersection({iso_in.x, iso_in.y, 0.0f}, {0.0f, 0.0f, 1.0f}, 0.0f, 1 << 8).empty() &&
                   ray_intersection({iso_in.x, iso_in.y, 0.0f}, {0.0f, 0.0f, 1.0f}, -1.0f, 1 << 8).empty(),
               "GetRayIntersection returns 0 hits for zero direction or non-positive distance");

        // 11d. queriesStartInColliders = false blocks all zero-dir / zero-dist hits.
        settings().queries_start_in_colliders = false;
        expect(shape_cast(1, iso_in, box_sz, 0.0f, 0, {0.0f, 0.0f}, 0.01f, f_iso).empty() &&
                   shape_cast(1, iso_edge, box_sz, 0.0f, 0, {0.0f, 0.0f}, 0.01f, f_iso).empty() &&
                   shape_cast(0, iso_in, {0.25f, 0.25f}, 0.0f, 0, {0.0f, 0.0f}, 0.01f, f_iso).empty() &&
                   shape_cast(2, iso_in, box_sz, 0.0f, 0, {0.0f, 0.0f}, 0.01f, f_iso).empty() &&
                   collider_cast({caster_col}, {0.0f, 0.0f}, 0.01f, f_iso, true).empty() &&
                   raycast(iso_in, {0.0f, 0.0f}, 0.01f, f_iso).empty() && !linecast_first(iso_in, iso_in, f_iso, lf),
               "queriesStartInColliders=false returns 0 hits for all zero-dir casts, raycasts, and linecasts");
        settings().queries_start_in_colliders = true;

        // 11e. ContactFilter: triggers, layerMask, and useNormalAngle.
        ContactFilter f_trig_on;
        f_trig_on.use_layer_mask = true;
        f_trig_on.layer_mask = 1 << 9;
        f_trig_on.use_triggers = true;
        ContactFilter f_trig_off = f_trig_on;
        f_trig_off.use_triggers = false;
        expect(shape_cast(1, {200.3f, 0.2f}, box_sz, 0.0f, 0, {0.0f, 0.0f}, 0.01f, f_trig_on).size() == 1 &&
                   shape_cast(1, {200.3f, 0.2f}, box_sz, 0.0f, 0, {0.0f, 0.0f}, 0.01f, f_trig_off).empty() &&
                   shape_cast(1, iso_in, box_sz, 0.0f, 0, {0.0f, 0.0f}, 0.01f, f_trig_on).empty(),
               "zero-dir BoxCast honors trigger and layerMask filters");

        ContactFilter f_na_pass = f_iso;
        f_na_pass.use_normal_angle = true;
        f_na_pass.min_normal_angle = 0.0f;
        f_na_pass.max_normal_angle = 10.0f;
        ContactFilter f_na_fail = f_na_pass;
        f_na_fail.min_normal_angle = 80.0f;
        f_na_fail.max_normal_angle = 100.0f;
        expect(shape_cast(1, iso_in, box_sz, 0.0f, 0, {0.0f, 0.0f}, 0.01f, f_na_pass).size() == 1 &&
                   shape_cast(1, iso_in, box_sz, 0.0f, 0, {0.0f, 0.0f}, 0.01f, f_na_fail).empty(),
               "zero-dir BoxCast filters by ContactFilter2D.useNormalAngle on manifold normal");
        expect(raycast(iso_in, {0.0f, 0.0f}, 0.01f, f_na_fail).size() == 1 &&
                   raycast(iso_in, {1.0f, 0.0f}, 1.0f, f_na_fail).size() == 1,
               "start-in Raycast ignores ContactFilter2D.useNormalAngle (matches Unity)");

        // 11f. Multi-hit Z-depth ordering on distance-0 ties.
        ContactFilter f_cluster;
        f_cluster.use_layer_mask = true;
        f_cluster.layer_mask = (1 << 10) | (1 << 11);
        f_cluster.use_triggers = true;
        auto cl_box = shape_cast(1, {300.0f, 0.0f}, box_sz, 0.0f, 0, {0.0f, 0.0f}, 0.01f, f_cluster);
        auto cl_ray = raycast({300.0f, 0.0f}, {0.0f, 0.0f}, 0.01f, f_cluster);
        expect(cl_box.size() == 3 && cl_box[0].collider == cl_b && cl_box[1].collider == cl_c &&
                   cl_box[2].collider == cl_a && cl_ray.size() == 3 && cl_ray[0].collider == cl_b &&
                   cl_ray[1].collider == cl_c && cl_ray[2].collider == cl_a,
               "zero-dir multi-hit orders ties by ascending Transform.z");

        // 11g. NaN / Inf / tiny direction edge values.
        expect(shape_cast(1, iso_in, box_sz, 0.0f, 0, {kNan, 0.0f}, 0.01f, f_iso).empty() &&
                   shape_cast(1, iso_in, box_sz, 0.0f, 0, {kInf, 0.0f}, 0.01f, f_iso).empty() &&
                   shape_cast(1, {kNan, 0.0f}, box_sz, 0.0f, 0, {0.0f, 0.0f}, 0.01f, f_iso).empty() &&
                   shape_cast(1, {kInf, 0.0f}, box_sz, 0.0f, 0, {0.0f, 0.0f}, 0.01f, f_iso).empty() &&
                   shape_cast(1, iso_in, box_sz, 0.0f, 0, {0.0f, 0.0f}, kNan, f_iso).empty() &&
                   shape_cast(1, iso_in, box_sz, 0.0f, 0, {0.0f, 0.0f}, -kInf, f_iso).empty() &&
                   collider_cast({caster_col}, {kNan, 0.0f}, 0.01f, f_iso, true).empty() &&
                   collider_cast({caster_col}, {kInf, 0.0f}, 0.01f, f_iso, true).empty() &&
                   collider_cast({caster_col}, {0.0f, 0.0f}, kNan, f_iso, true).empty(),
               "shape/collider casts reject NaN/Inf direction, origin, NaN distance, and -Infinity distance");
        expect(raycast({kNan, 0.0f}, {0.0f, 0.0f}, 0.01f, f_iso).empty() &&
                   raycast({kInf, 0.0f}, {0.0f, 0.0f}, 0.01f, f_iso).empty() &&
                   !linecast_first({kNan, 0.0f}, {kNan, 0.0f}, f_iso, lf),
               "Raycast and Linecast reject non-finite origin");
        auto ray_tiny_hi = raycast(iso_in, {1e-6f, 0.0f}, 0.01f, f_iso);
        auto ray_tiny_lo = raycast(iso_in, {1e-25f, 0.0f}, 0.01f, f_iso);
        auto ray_dir_nan = raycast(iso_in, {kNan, 0.0f}, 0.01f, f_iso);
        expect(ray_tiny_hi.size() == 1 && ray_tiny_hi[0].normal.x == -1.0f && ray_tiny_lo.size() == 1 &&
                   ray_tiny_lo[0].normal.x == 0.0f && ray_dir_nan.size() == 1 && ray_dir_nan[0].normal.x == 0.0f,
               "Raycast tiny/NaN direction matches Unity NormalizeSafe threshold");

        // 11h. Strict weak ordering with NaN Transform.z ([1, NaN, -1]) across multi-hit and *_first queries.
        {
            GameObject* nz_pos = make_go("nz_pos", {350.0f, 0.0f, 1.0f}, 13);
            Collider2D* nz_pos_c = add_box(nz_pos, {2.0f, 2.0f}, false);
            GameObject* nz_nan = make_go("nz_nan", {350.0f, 0.0f, kNan}, 13);
            Collider2D* nz_nan_c = add_box(nz_nan, {2.0f, 2.0f}, false);
            GameObject* nz_neg = make_go("nz_neg", {350.0f, 0.0f, -1.0f}, 13);
            Collider2D* nz_neg_c = add_box(nz_neg, {2.0f, 2.0f}, false);
            steps(1);

            ContactFilter f_nz;
            f_nz.use_layer_mask = true;
            f_nz.layer_mask = 1 << 13;
            f_nz.use_triggers = true;

            auto r_nz = raycast({350.0f, 0.0f}, {0.0f, 0.0f}, 0.01f, f_nz);
            Hit rf_nz{};
            const bool rf_ok = raycast_first({350.0f, 0.0f}, {0.0f, 0.0f}, 0.01f, f_nz, rf_nz);
            expect(r_nz.size() == 3 && r_nz[0].collider == nz_neg_c && r_nz[1].collider == nz_pos_c &&
                       r_nz[2].collider == nz_nan_c && rf_ok && rf_nz.collider == r_nz[0].collider,
                   "NaN Transform.z [1, NaN, -1]: zero-dir raycast and raycast_first agree (finite sorted, NaN last)");

            SmallBuf<Hit, 32> l_nz;
            linecast({350.0f, 0.0f}, {350.0f, 0.0f}, f_nz, l_nz);
            Hit lf_nz{};
            const bool lf_ok = linecast_first({350.0f, 0.0f}, {350.0f, 0.0f}, f_nz, lf_nz);
            expect(l_nz.size() == 3 && l_nz[0].collider == nz_neg_c && l_nz[2].collider == nz_nan_c && lf_ok &&
                       lf_nz.collider == l_nz[0].collider,
                   "NaN Transform.z [1, NaN, -1]: zero-length linecast and linecast_first agree");

            auto ov_nz = overlap_point({350.0f, 0.0f}, f_nz);
            Collider2D* ovf_nz = overlap_point_first({350.0f, 0.0f}, f_nz);
            expect(ov_nz.size() == 3 && ov_nz[0] == nz_neg_c && ov_nz[1] == nz_pos_c && ov_nz[2] == nz_nan_c &&
                       ovf_nz == ov_nz[0],
                   "NaN Transform.z [1, NaN, -1]: overlap_point and overlap_point_first agree");

            destroy(nz_neg);
            destroy(nz_nan);
            destroy(nz_pos);
        }

        // 11i. Offset & child collider centroids in Collider2D.Cast / Rigidbody2D.Cast (Unity uses body origin).
        {
            GameObject* off_go = make_go("off_caster", {100.3f, 0.2f, 0.0f}, 12);
            add_body(off_go, 1);
            Collider2D* off_col = add_box(off_go, {0.5f, 0.9f}, false);
            off_col->offset = {0.4f, -0.1f};
            collider_changed(off_col);

            GameObject* off_move_go = make_go("off_move_caster", {105.0f, 0.0f, 0.0f}, 12);
            add_body(off_move_go, 1);
            Collider2D* off_move_col = add_box(off_move_go, {0.5f, 0.9f}, false);
            off_move_col->offset = {0.4f, 0.1f};
            collider_changed(off_move_col);

            GameObject* ch_parent = make_go("ch_parent", {99.8f, -0.2f, 0.0f}, 12);
            add_body(ch_parent, 1);
            GameObject* ch_go = make_go("ch_child", {0.5f, 0.4f, 0.0f}, 12);
            ch_go->transform()->set_parent(ch_parent->transform(), false);
            Collider2D* ch_col = add_box(ch_go, {0.5f, 0.9f}, false);
            ch_col->offset = {0.2f, -0.1f};
            collider_changed(ch_col);

            steps(1);

            auto oh = collider_cast({off_col}, {0.0f, 0.0f}, 0.01f, f_iso, true);
            expect(oh.size() == 1 && oh[0].collider == iso_col && std::fabs(oh[0].point.x - 100.725f) < 1e-4f &&
                       std::fabs(oh[0].point.y - 0.1f) < 1e-4f && std::fabs(oh[0].centroid.x - 100.3f) < 1e-5f &&
                       std::fabs(oh[0].centroid.y - 0.2f) < 1e-5f,
                   "offset Collider2D.Cast reports body origin as centroid and offset box manifold point (matches Unity)");

            auto omh = collider_cast({off_move_col}, {-1.0f, 0.0f}, 10.0f, f_iso, true);
            expect(omh.size() == 1 && omh[0].collider == iso_col &&
                       std::fabs((omh[0].centroid.x + omh[0].distance) - 105.0f) < 1e-4f &&
                       std::fabs(omh[0].centroid.y) < 1e-5f,
                   "moving offset Collider2D.Cast tracks centroid from body origin (matches Unity)");

            auto chh = collider_cast({ch_col}, {0.0f, 0.0f}, 0.01f, f_iso, true);
            expect(chh.size() == 1 && chh[0].collider == iso_col && std::fabs(chh[0].point.x - 100.625f) < 1e-4f &&
                       std::fabs(chh[0].point.y - 0.1f) < 1e-4f && std::fabs(chh[0].centroid.x - 99.8f) < 1e-5f &&
                       std::fabs(chh[0].centroid.y - (-0.2f)) < 1e-5f,
                   "child+offset Collider2D.Cast reports attached Rigidbody2D origin as centroid (matches Unity)");

            destroy(ch_go);
            destroy(ch_parent);
            destroy(off_move_go);
            destroy(off_go);
        }

        // 11j. CapsuleCast & CapsuleCollider2D.Cast normal-angle filtering must not leak end-cap normals.
        {
            ContactFilter f_na_out = f_na_pass;
            f_na_out.use_outside_normal_angle = true;

            expect(shape_cast(2, iso_in, box_sz, 0.0f, 0, {0.0f, 0.0f}, 0.01f, f_na_pass).size() == 1 &&
                       shape_cast(2, iso_in, box_sz, 0.0f, 0, {0.0f, 0.0f}, 0.01f, f_na_fail).empty() &&
                       shape_cast(2, iso_in, box_sz, 0.0f, 0, {0.0f, 0.0f}, 0.01f, f_na_out).empty(),
                   "CapsuleCast useNormalAngle 80-100 deg rejects +X overlap without leaking +Y end-cap hit");

            // End-cap-only overlap (capsule center at y=1.3 above IsoBox top y=1.0, bottom cap at y=1.1 with r=0.25)
            // still resolves against the end cap with +Y normal (90 deg).
            auto cap_tip = shape_cast(2, {100.3f, 1.3f}, box_sz, 0.0f, 0, {0.0f, 0.0f}, 0.01f, f_na_fail);
            expect(cap_tip.size() == 1 && cap_tip[0].collider == iso_col && cap_tip[0].normal.y > 0.99f,
                   "CapsuleCast with end-cap-only overlap reports +Y normal and passes 80-100 deg filter");

            GameObject* cap_go = make_go("cap_caster", {100.3f, 0.2f, 0.0f}, 12);
            add_body(cap_go, 1);
            auto* cap_col = new Collider2D(ClassID::CapsuleCollider2D);
            cap_col->size = box_sz;
            cap_col->direction = 0;
            cap_go->add_component(cap_col);
            mark_dirty();
            steps(1);

            auto ccap_all = collider_cast({cap_col}, {0.0f, 0.0f}, 0.01f, f_iso, true);
            expect(ccap_all.size() == 1 && ccap_all[0].collider == iso_col &&
                       std::fabs(ccap_all[0].point.x - 100.53f) < 1e-4f &&
                       std::fabs(ccap_all[0].point.y - 0.2f) < 1e-4f && ccap_all[0].normal.x == 1.0f &&
                       collider_cast({cap_col}, {0.0f, 0.0f}, 0.01f, f_na_pass, true).size() == 1 &&
                       collider_cast({cap_col}, {0.0f, 0.0f}, 0.01f, f_na_fail, true).empty() &&
                       collider_cast({cap_col}, {0.0f, 0.0f}, 0.01f, f_na_out, true).empty(),
                   "CapsuleCollider2D.Cast matches CapsuleCast point/normal and useNormalAngle filtering");

            // Near-miss gap (0.015 between IsoBox x=101 and vertical capsule left edge x=101.015 at center 101.265):
            // must NOT false-overlap in b2TestOverlap, so zero-dir misses and moving left hits even with
            // queriesStartInColliders = false for both CapsuleCast and CapsuleCollider2D.Cast.
            GameObject* cap_gap_go = make_go("cap_gap", {101.265f, 0.0f, 0.0f}, 12);
            add_body(cap_gap_go, 1);
            auto* cap_gap_col = new Collider2D(ClassID::CapsuleCollider2D);
            cap_gap_col->size = box_sz;
            cap_gap_col->direction = 0;
            cap_gap_go->add_component(cap_gap_col);
            mark_dirty();
            steps(1);

            const Vector2 gap_pos{101.265f, 0.0f};
            settings().queries_start_in_colliders = true;
            expect(shape_cast(2, gap_pos, box_sz, 0.0f, 0, {0.0f, 0.0f}, 0.01f, f_iso).empty() &&
                       collider_cast({cap_gap_col}, {0.0f, 0.0f}, 0.01f, f_iso, true).empty(),
                   "0.015 near-miss gap: zero-dir CapsuleCast and CapsuleCollider2D.Cast do not false-overlap");
            settings().queries_start_in_colliders = false;
            auto sc_gap = shape_cast(2, gap_pos, box_sz, 0.0f, 0, {-1.0f, 0.0f}, 1.0f, f_iso);
            auto cc_gap = collider_cast({cap_gap_col}, {-1.0f, 0.0f}, 1.0f, f_iso, true);
            expect(sc_gap.size() == 1 && sc_gap[0].collider == iso_col && sc_gap[0].distance > 0.0f &&
                       sc_gap[0].normal.x == 1.0f && cc_gap.size() == 1 && cc_gap[0].collider == iso_col &&
                       cc_gap[0].distance > 0.0f && cc_gap[0].normal.x == 1.0f,
                   "0.015 near-miss gap with queriesStartInColliders=false: moving left hits for both CapsuleCast and CapsuleCollider2D.Cast");
            settings().queries_start_in_colliders = true;

            destroy(cap_gap_go);
            destroy(cap_go);
        }
        (void)trig_col;

        destroy(far_caster_go);
        destroy(sib_go);
        destroy(caster_go);
        destroy(cl_c_go);
        destroy(cl_b_go);
        destroy(cl_a_go);
        destroy(edge_target_go);
        destroy(cir_target_go);
        destroy(trig_go);
        destroy(iso_go);
        flush_graveyard();
    }

    // 12. Physics2D.IgnoreCollision waking sleeping bodies, symmetric refiltering, and g_ignored retirement cleanup.
    {
        // 12a. Sleeping dynamic body resting on static floor: set_ignore_collision(floor, box, true) wakes and drops it.
        begin();
        GameObject* floor_go = make_go("ig_floor", {0, 0, 0});
        Collider2D* floor_col = add_box(floor_go, {20, 1});
        GameObject* box_go = make_go("ig_box", {0, 1.5f, 0});
        Collider2D* box_col = add_box(box_go, {1, 1});
        Rigidbody2D* rb = add_body(box_go);
        steps(200);
        expect(rb->body != nullptr && !rb->body->IsAwake(),
               "IgnoreCollision(true): dynamic box falls asleep resting on static floor");
        expect(std::fabs(box_go->transform()->position().y - 1.0f) < 0.05f && touching(floor_col, box_col),
               "IgnoreCollision(true): sleeping box rests on floor and touches it");
        g_seen.clear();
        set_ignore_collision(floor_col, box_col, true);
        expect(rb->body->IsAwake(),
               "IgnoreCollision(static, sleeping_dynamic, true) wakes the sleeping dynamic body");
        steps(60);
        expect(box_go->transform()->position().y < -1.0f,
               "IgnoreCollision(true): woken box falls through static floor");
        expect(count(EventKind::CollisionExit, floor_col->instance_id, box_col->instance_id) == 1 &&
                   !touching(floor_col, box_col),
               "IgnoreCollision(true): fires CollisionExit and clears touching state");
        destroy(box_go);
        destroy(floor_go);
        flush_graveyard();
    }
    {
        // 12b. Sleeping dynamic body overlapping static collider with ignore=true: set_ignore_collision(floor, box, false)
        //      wakes it, resolves the overlap, and fires CollisionEnter; redundant false call does not wake it.
        begin();
        settings().gravity = {0, 0};
        GameObject* floor_go = make_go("ig_ov_floor", {0, 0, 0});
        Collider2D* floor_col = add_box(floor_go, {2, 2});
        GameObject* box_go = make_go("ig_ov_box", {0, 0.5f, 0});
        Collider2D* box_col = add_box(box_go, {1, 1});
        Rigidbody2D* rb = add_body(box_go);
        set_ignore_collision(floor_col, box_col, true);
        steps(60);
        expect(rb->body != nullptr && !rb->body->IsAwake(),
               "IgnoreCollision(false): overlapping ignored dynamic box falls asleep");
        expect(std::fabs(box_go->transform()->position().y - 0.5f) < 1e-4f &&
                   count(EventKind::CollisionEnter, floor_col->instance_id, box_col->instance_id) == 0,
               "IgnoreCollision(false): ignored overlap stays unresolved with no CollisionEnter");
        g_seen.clear();
        set_ignore_collision(floor_col, box_col, false);
        expect(rb->body->IsAwake(),
               "IgnoreCollision(static, sleeping_dynamic, false) wakes the sleeping dynamic body");
        steps(1);
        expect(count(EventKind::CollisionEnter, floor_col->instance_id, box_col->instance_id) == 1,
               "IgnoreCollision(false): fires CollisionEnter on the very first step after un-ignoring sleeping overlap");
        steps(29);
        expect(box_go->transform()->position().y > 1.2f,
               "IgnoreCollision(false): resolves overlap and pushes dynamic box out of static collider");
        // Wait for sleep again, then verify a redundant no-op IgnoreCollision(false) and self-ignore do not wake it.
        steps(120);
        expect(!rb->body->IsAwake(), "IgnoreCollision no-op: box falls back asleep");
        set_ignore_collision(floor_col, box_col, false);
        expect(!rb->body->IsAwake(), "IgnoreCollision no-op: unchanged ignore state does not wake sleeping body");
        const size_t before_self = ignored_pair_count_for_test();
        set_ignore_collision(box_col, box_col, true);
        expect(!rb->body->IsAwake() && ignored_pair_count_for_test() == before_self && !ignore_collision(box_col, box_col),
               "IgnoreCollision(c, c, true): self-pair is ignored, does not insert into g_ignored or wake sleeping body");
        destroy(box_go);
        destroy(floor_go);
        flush_graveyard();
    }
    {
        // 12c. Retiring a collider purges all of its g_ignored entries while preserving unrelated pairs.
        begin();
        expect(ignored_pair_count_for_test() == 0, "g_ignored starts empty");
        GameObject* go1 = make_go("ig_c1", {0, 0, 0});
        GameObject* go2 = make_go("ig_c2", {2, 0, 0});
        GameObject* go3 = make_go("ig_c3", {4, 0, 0});
        GameObject* go4 = make_go("ig_c4", {6, 0, 0});
        GameObject* go_plain = make_go("ig_plain", {8, 0, 0});
        Collider2D* c1 = add_box(go1, {1, 1});
        Collider2D* c2 = add_box(go2, {1, 1});
        Collider2D* c3 = add_box(go3, {1, 1});
        Collider2D* c4 = add_box(go4, {1, 1});
        Collider2D* c_plain = add_box(go_plain, {1, 1});
        steps(1);

        set_ignore_collision(c1, c2, true);
        set_ignore_collision(c1, c3, true);
        set_ignore_collision(c3, c4, true);
        set_ignore_collision(c_plain, c_plain, true);
        expect(c1->has_ignored && c2->has_ignored && c3->has_ignored && c4->has_ignored && !c_plain->has_ignored,
               "has_ignored tracks only colliders that entered g_ignored (excluding self-pair)");
        expect(ignored_pair_count_for_test() == 3, "g_ignored holds 3 pairs before retire");

        // Retiring an unignored collider leaves g_ignored untouched.
        destroy(go_plain);
        expect(ignored_pair_count_for_test() == 3, "retiring collider without ignored pairs keeps g_ignored intact");

        // Retiring c1 (even before flush_graveyard) purges (c1, c2) and (c1, c3), keeping (c3, c4).
        const int32_t retired_c1_id = c1->instance_id;
        retire_object(c1);
        expect(ignored_pair_count_for_test() == 1 && ignore_collision(c3, c4),
               "Collider2D::on_retire purges all pairs referencing retired collider and keeps unrelated pairs");
        destroy(go1);

        // A freshly created collider explicitly assigned c1's retired instance_id must not inherit stale ignore pairs.
        GameObject* go1_new = make_go("ig_c1_new", {0, 0, 0});
        Collider2D* c1_new = add_box(go1_new, {1, 1});
        expect(set_instance_id(c1_new, retired_c1_id),
               "explicitly assign retired instance_id to newly created collider");
        expect(!ignore_collision(c1_new, c2) && !ignore_collision(c1_new, c3) && ignored_pair_count_for_test() == 1,
               "newly created collider reusing retired instance_id does not inherit stale g_ignored entries");

        // Retiring c4 clears the last remaining pair (c3, c4).
        destroy(go4);
        expect(ignored_pair_count_for_test() == 0, "retiring last paired collider empties g_ignored");
        destroy(go1_new);
        destroy(go3);
        destroy(go2);
        flush_graveyard();
    }

    // 13. Rigidbody2D attached collider subtree walk (count, overlap point, closest point, is_touching).
    {
        begin();
        using CountF = int32_t (*)(intptr_t, bool);
        using OverlapPtF = bool (*)(intptr_t, Vector2*);
        using ClosestPtF = void (*)(Vector2*, intptr_t, Vector2*);
        using TouchingF = bool (*)(intptr_t, intptr_t);
        auto rb_count = reinterpret_cast<CountF>(icalls::registered_for_test(
            "UnityEngine.Rigidbody2D::GetAttachedColliderCount_Internal_Injected(System.IntPtr,System.Boolean)"));
        auto rb_overlap_pt = reinterpret_cast<OverlapPtF>(icalls::registered_for_test(
            "UnityEngine.Rigidbody2D::OverlapPoint_Injected(System.IntPtr,UnityEngine.Vector2&)"));
        auto rb_closest_pt = reinterpret_cast<ClosestPtF>(icalls::registered_for_test(
            "UnityEngine.Physics2D::ClosestPoint_Rigidbody_Injected(UnityEngine.Vector2&,System.IntPtr,UnityEngine.Vector2&)"));
        auto rb_is_touching = reinterpret_cast<TouchingF>(icalls::registered_for_test(
            "UnityEngine.Rigidbody2D::IsTouching_Injected(System.IntPtr,System.IntPtr)"));
        expect(rb_count && rb_overlap_pt && rb_closest_pt && rb_is_touching,
               "attached_colliders: Rigidbody2D query icalls registered");

        if (rb_count && rb_overlap_pt && rb_closest_pt && rb_is_touching) {
            GameObject* root = make_go("att_root", {200.0f, 0.0f, 0.0f});
            Rigidbody2D* rb_root = add_body(root, 1);  // kinematic
            Collider2D* c_root_solid = add_box(root, {2.0f, 2.0f}, false);
            Collider2D* c_root_trig = add_box(root, {2.0f, 2.0f}, true);

            // Child without RB (and grandchild under it) attach to rb_root.
            GameObject* child = make_go("att_child", {4.0f, 0.0f, 0.0f});
            player::set_parent(child->transform(), root->transform(), false);
            Collider2D* c_child = add_box(child, {2.0f, 2.0f}, false);

            GameObject* grand = make_go("att_grand", {4.0f, 0.0f, 0.0f});
            player::set_parent(grand->transform(), child->transform(), false);
            Collider2D* c_grand = add_box(grand, {2.0f, 2.0f}, true);

            // Child WITH its own RB stops attachment descent: its collider & subchild attach to rb_sub, NOT rb_root.
            GameObject* sub_rb_go = make_go("att_sub_rb", {0.0f, 6.0f, 0.0f});
            player::set_parent(sub_rb_go->transform(), root->transform(), false);
            Rigidbody2D* rb_sub = add_body(sub_rb_go, 1);
            Collider2D* c_sub = add_box(sub_rb_go, {2.0f, 2.0f}, false);

            GameObject* sub_child = make_go("att_sub_child", {2.0f, 0.0f, 0.0f});
            player::set_parent(sub_child->transform(), sub_rb_go->transform(), false);
            Collider2D* c_sub_child = add_box(sub_child, {2.0f, 2.0f}, false);

            // Separate sensor overlapping grand's world position (208, 0) to test IsTouching via attached_colliders.
            GameObject* probe_go = make_go("att_probe", {208.0f, 0.0f, 0.0f});
            Collider2D* c_probe = add_box(probe_go, {1.0f, 1.0f}, true);

            steps(1);

            const intptr_t root_ptr = reinterpret_cast<intptr_t>(rb_root);
            const intptr_t sub_ptr = reinterpret_cast<intptr_t>(rb_sub);
            // root has: c_root_solid, c_root_trig, c_child (solid), c_grand (trig) -> 4 total, 2 non-trigger.
            expect(rb_count(root_ptr, true) == 4 && rb_count(root_ptr, false) == 2,
                   "attached_colliders: counts self, child, grandchild, excludes nested RB subtree");
            expect(rb_count(sub_ptr, true) == 2 && rb_count(sub_ptr, false) == 2,
                   "attached_colliders: nested child RB owns itself and its own children");

            Vector2 pt_grand{208.0f, 0.0f};
            Vector2 pt_sub{200.0f, 6.0f};
            expect(rb_overlap_pt(root_ptr, &pt_grand) && !rb_overlap_pt(root_ptr, &pt_sub) &&
                       rb_overlap_pt(sub_ptr, &pt_sub),
                   "attached_colliders: OverlapPoint checks attached subtree only and stops at nested RB");
            expect(rb_is_touching(root_ptr, reinterpret_cast<intptr_t>(c_probe)) &&
                       !rb_is_touching(sub_ptr, reinterpret_cast<intptr_t>(c_probe)),
                   "attached_colliders: IsTouching finds contact on attached grandchild collider");

            Vector2 query_pt{210.0f, 0.0f}, closest{0, 0};
            const Vector2 grand_closest = closest_point(c_grand, query_pt);
            rb_closest_pt(&query_pt, root_ptr, &closest);
            expect(std::fabs(closest.x - grand_closest.x) < 1e-4f && std::fabs(closest.y - grand_closest.y) < 1e-4f &&
                       closest.x < 209.05f && closest.x > 208.95f,
                   "attached_colliders: ClosestPoint_Rigidbody uses nearest attached child collider");

            // Zero-fixture collider (empty PolygonCollider2D) still has c->host == rb->body && attached_id == rb->id.
            auto* c_empty_poly = new Collider2D(ClassID::PolygonCollider2D);
            root->add_component(c_empty_poly);
            mark_dirty();
            expect(rb_count(root_ptr, true) == 5 && rb_count(root_ptr, false) == 3,
                   "attached_colliders: includes zero-fixture attached collider");

            // Disabling a collider excludes it immediately via prepare_query().
            player::set_behaviour_enabled(c_child, false);
            expect(rb_count(root_ptr, true) == 4 && rb_count(root_ptr, false) == 2,
                   "attached_colliders: disabled collider excluded");
            player::set_behaviour_enabled(c_child, true);
            expect(rb_count(root_ptr, true) == 5, "attached_colliders: re-enabled collider included");

            // Deactivating child excludes both child and grandchild.
            player::set_active(child, false);
            expect(rb_count(root_ptr, true) == 3 && rb_count(root_ptr, false) == 2,
                   "attached_colliders: deactivated child subtree excluded");
            player::set_active(child, true);
            expect(rb_count(root_ptr, true) == 5, "attached_colliders: reactivated child subtree included");

            // Reparenting child out to world root detaches child+grand from rb_root; reparenting under sub_rb_go attaches to rb_sub.
            player::set_parent(child->transform(), nullptr, false);
            expect(rb_count(root_ptr, true) == 3 && rb_count(sub_ptr, true) == 2,
                   "attached_colliders: reparenting child to root detaches it from parent RB");
            player::set_parent(child->transform(), sub_rb_go->transform(), false);
            expect(rb_count(root_ptr, true) == 3 && rb_count(sub_ptr, true) == 4,
                   "attached_colliders: reparenting child under nested RB transfers it to nested RB");

            // Inactive RB returns 0 attached colliders.
            player::set_active(root, false);
            expect(rb_count(root_ptr, true) == 0 && rb_count(sub_ptr, true) == 0,
                   "attached_colliders: inactive RB GameObject returns 0");

            (void)c_root_solid;
            (void)c_root_trig;
            (void)c_grand;
            (void)c_sub;
            (void)c_sub_child;
            auto destroy_tree = [](auto& self, GameObject* go) -> void {
                if (!go || go->is_destroyed()) return;
                if (Transform* t = go->transform()) {
                    for (Transform* ch : std::vector<Transform*>(t->children))
                        if (ch && ch->game_object) self(self, ch->game_object);
                }
                destroy(go);
            };
            destroy_tree(destroy_tree, probe_go);
            destroy_tree(destroy_tree, root);
        }
    }

    // Symmetry-aware pose check in sync_collider_pose: skip redundant Box2D fixture teardowns and broadphase
    // rebuilds when a Transform flip or rotation produces the exact same host-space fixture geometry, while
    // always rebuilding genuinely different shapes and never accumulating drift across small incremental steps.
    {
        begin();
        settings().auto_sync_transforms = true;
        settings().gravity = {0, 0};
        ContactFilter all_filter;
        all_filter.use_triggers = true;
        all_filter.use_layer_mask = false;
        constexpr float kPiF = 3.14159265358979323846f;
        auto rot_z = [](float deg) -> Quaternion {
            const float half = deg * (kPiF / 180.0f) * 0.5f;
            return {0.0f, 0.0f, std::sin(half), std::cos(half)};
        };

        // 1. CircleCollider2D: centered rotation & X/Y flips skip rebuild; off-center & radius changes rebuild.
        {
            GameObject* body = make_go("sym_circle_body", {0.0f, 0.0f, 0.0f});
            add_body(body, 1);  // kinematic
            GameObject* centered_go = make_go("sym_circle_centered", {0.0f, 0.0f, 0.0f});
            centered_go->transform()->set_parent(body->transform(), false);
            Collider2D* c_cent = add_circle(centered_go, 1.0f);

            GameObject* off_go = make_go("sym_circle_off", {0.0f, 0.0f, 0.0f});
            off_go->transform()->set_parent(body->transform(), false);
            Collider2D* c_off = add_circle(off_go, 0.5f);
            c_off->offset = {2.0f, 0.0f};
            c_off->changed();

            sync_transforms();
            const uint32_t cent_seq0 = c_cent->build_seq;
            const uint32_t off_seq0 = c_off->build_seq;

            // Spin centered circle through arbitrary angles + flip X and Y: zero rebuilds.
            for (float deg : {17.0f, 45.0f, 90.0f, 180.0f, 273.5f}) {
                centered_go->transform()->set_local_rotation(rot_z(deg));
                sync_transforms();
            }
            set_scale(centered_go, {-1.0f, 1.0f, 1.0f});
            sync_transforms();
            set_scale(centered_go, {-1.0f, -1.0f, 1.0f});
            sync_transforms();
            expect(c_cent->build_seq == cent_seq0,
                   "symmetry circle: centered rotations and X/Y flips skip fixture rebuild");

            // Non-uniform scale with unchanged max(sx, sy) skips rebuild; larger max(sx, sy) rebuilds.
            set_scale(centered_go, {2.0f, 1.0f, 1.0f});
            sync_transforms();
            const uint32_t cent_seq_scaled = c_cent->build_seq;
            expect(cent_seq_scaled > cent_seq0,
                   "symmetry circle: radius-changing scale (2, 1) rebuilds fixture");
            set_scale(centered_go, {1.0f, 2.0f, 1.0f});
            sync_transforms();
            expect(c_cent->build_seq == cent_seq_scaled,
                   "symmetry circle: non-uniform scale (2,1)->(1,2) with same max scale skips rebuild");
            set_scale(centered_go, {3.0f, 1.0f, 1.0f});
            sync_transforms();
            expect(c_cent->build_seq > cent_seq_scaled && !overlap_point({2.8f, 0.0f}, all_filter).empty(),
                   "symmetry circle: radius growth (1,2)->(3,1) rebuilds and updates overlap");

            // Off-center circle: Y-flip leaves center (2,0) fixed -> skips rebuild; X-flip & rotation -> rebuild!
            set_scale(off_go, {1.0f, -1.0f, 1.0f});
            sync_transforms();
            expect(c_off->build_seq == off_seq0,
                   "symmetry circle: off-center (2,0) Y-flip keeps center fixed and skips rebuild");
            set_scale(off_go, {-1.0f, -1.0f, 1.0f});
            sync_transforms();
            const uint32_t off_seq_xflip = c_off->build_seq;
            expect(off_seq_xflip > off_seq0 && !overlap_point({-2.0f, 0.0f}, all_filter).empty(),
                   "symmetry circle: off-center (2,0) X-flip moves center to (-2,0) and rebuilds");
            off_go->transform()->set_local_rotation(rot_z(90.0f));
            sync_transforms();
            expect(c_off->build_seq > off_seq_xflip && !overlap_point({0.0f, -2.0f}, all_filter).empty(),
                   "symmetry circle: off-center 90-deg rotation rebuilds at new center");

            destroy(off_go);
            destroy(centered_go);
            destroy(body);
            flush_graveyard();
        }

        // 2. BoxCollider2D: X/Y/180 flips, square 90-deg, non-square 90-deg, off-center, skew, edge_radius, effector.
        {
            GameObject* body = make_go("sym_box_body", {20.0f, 0.0f, 0.0f});
            add_body(body, 1);  // kinematic
            GameObject* rect_go = make_go("sym_box_rect", {0.0f, 0.0f, 0.0f});
            rect_go->transform()->set_parent(body->transform(), false);
            Collider2D* c_rect = add_box(rect_go, {4.0f, 2.0f});

            GameObject* sq_go = make_go("sym_box_sq", {0.0f, 8.0f, 0.0f});
            sq_go->transform()->set_parent(body->transform(), false);
            Collider2D* c_sq = add_box(sq_go, {2.0f, 2.0f});

            GameObject* off_go = make_go("sym_box_off", {0.0f, -8.0f, 0.0f});
            off_go->transform()->set_parent(body->transform(), false);
            Collider2D* c_off = add_box(off_go, {2.0f, 2.0f});
            c_off->offset = {1.5f, 0.0f};
            c_off->changed();

            GameObject* skew_parent = make_go("sym_skew_parent", {40.0f, 0.0f, 0.0f});
            set_scale(skew_parent, {2.0f, 1.0f, 1.0f});
            GameObject* skew_go = make_go("sym_box_skew", {0.0f, 0.0f, 0.0f});
            skew_go->transform()->set_parent(skew_parent->transform(), false);
            skew_go->transform()->set_local_rotation(rot_z(30.0f));
            Collider2D* c_skew = add_box(skew_go, {4.0f, 2.0f});

            GameObject* er_go = make_go("sym_box_er", {60.0f, 0.0f, 0.0f});
            Collider2D* c_er = add_box(er_go, {2.0f, 2.0f});
            c_er->edge_radius = 0.25f;
            c_er->changed();

            GameObject* eff_go = make_go("sym_box_eff", {70.0f, 0.0f, 0.0f});
            Collider2D* c_eff = add_box(eff_go, {2.0f, 2.0f});
            c_eff->used_by_effector = true;
            c_eff->changed();

            sync_transforms();
            const uint32_t rect_seq0 = c_rect->build_seq;
            const uint32_t sq_seq0 = c_sq->build_seq;
            const uint32_t off_seq0 = c_off->build_seq;
            const uint32_t skew_seq0 = c_skew->build_seq;
            const uint32_t er_seq0 = c_er->build_seq;
            const uint32_t eff_seq0 = c_eff->build_seq;

            // Centered 4x2 box: X-flip, Y-flip, and 180-deg rotation preserve geometry -> zero rebuilds.
            set_scale(rect_go, {-1.0f, 1.0f, 1.0f});
            sync_transforms();
            set_scale(rect_go, {-1.0f, -1.0f, 1.0f});
            sync_transforms();
            set_scale(rect_go, {1.0f, 1.0f, 1.0f});
            rect_go->transform()->set_local_rotation(rot_z(180.0f));
            sync_transforms();
            expect(c_rect->build_seq == rect_seq0 && !overlap_point({21.8f, 0.0f}, all_filter).empty(),
                   "symmetry box: centered X-flip, Y-flip, and 180-deg rotation skip fixture rebuild");

            // Centered 4x2 box rotated 90 deg -> MUST rebuild (2x4 instead of 4x2).
            rect_go->transform()->set_local_rotation(rot_z(90.0f));
            sync_transforms();
            expect(c_rect->build_seq > rect_seq0 && !overlap_point({20.0f, 1.8f}, all_filter).empty() &&
                       overlap_point({21.8f, 0.0f}, all_filter).empty(),
                   "symmetry box: non-square 90-deg rotation rebuilds fixture");

            // Centered 2x2 square rotated 90 deg -> swapped axes match -> skips rebuild.
            sq_go->transform()->set_local_rotation(rot_z(90.0f));
            sync_transforms();
            expect(c_sq->build_seq == sq_seq0,
                   "symmetry box: centered square 90-deg rotation skips fixture rebuild");

            // Off-center box (offset = (1.5, 0)): Y-flip skips rebuild; X-flip rebuilds!
            set_scale(off_go, {1.0f, -1.0f, 1.0f});
            sync_transforms();
            expect(c_off->build_seq == off_seq0,
                   "symmetry box: off-center (1.5,0) Y-flip skips fixture rebuild");
            set_scale(off_go, {-1.0f, -1.0f, 1.0f});
            sync_transforms();
            expect(c_off->build_seq > off_seq0 && !overlap_point({18.5f, -8.0f}, all_filter).empty() &&
                       overlap_point({21.5f, -8.0f}, all_filter).empty(),
                   "symmetry box: off-center (1.5,0) X-flip rebuilds at mirrored center");

            // Skewed 30-deg box under parent scale (2,1): parent X-flip changes parallelogram -> MUST rebuild!
            set_scale(skew_parent, {-2.0f, 1.0f, 1.0f});
            sync_transforms();
            expect(c_skew->build_seq > skew_seq0,
                   "symmetry box: skewed rotated box under parent X-flip rebuilds fixture");

            // Edge-radius box: X-flip with same scale skips rebuild; scale change rebuilds!
            set_scale(er_go, {-1.0f, 1.0f, 1.0f});
            sync_transforms();
            expect(c_er->build_seq == er_seq0,
                   "symmetry box: edge_radius box X-flip at same scale skips rebuild");
            set_scale(er_go, {-2.0f, 1.0f, 1.0f});
            sync_transforms();
            expect(c_er->build_seq > er_seq0,
                   "symmetry box: edge_radius box scale change rebuilds fixture");

            // used_by_effector box: conservatively rebuilds on X-flip.
            set_scale(eff_go, {-1.0f, 1.0f, 1.0f});
            sync_transforms();
            expect(c_eff->build_seq > eff_seq0,
                   "symmetry box: used_by_effector conservatively rebuilds on scale flip");

            destroy(eff_go);
            destroy(er_go);
            destroy(skew_go);
            destroy(skew_parent);
            destroy(off_go);
            destroy(sq_go);
            destroy(rect_go);
            destroy(body);
            flush_graveyard();
        }

        // 3. CapsuleCollider2D: vertical/horizontal flips, 90-deg rotation, off-center, and degenerate circle.
        {
            GameObject* body = make_go("sym_cap_body", {-20.0f, 0.0f, 0.0f});
            add_body(body, 1);
            GameObject* vcap_go = make_go("sym_vcap", {0.0f, 0.0f, 0.0f});
            vcap_go->transform()->set_parent(body->transform(), false);
            auto* c_vcap = new Collider2D(ClassID::CapsuleCollider2D);
            c_vcap->size = {1.0f, 3.0f};
            c_vcap->direction = 0;  // Vertical
            vcap_go->add_component(c_vcap);
            mark_dirty();

            GameObject* hcap_go = make_go("sym_hcap", {0.0f, 8.0f, 0.0f});
            hcap_go->transform()->set_parent(body->transform(), false);
            auto* c_hcap = new Collider2D(ClassID::CapsuleCollider2D);
            c_hcap->size = {3.0f, 1.0f};
            c_hcap->direction = 1;  // Horizontal
            hcap_go->add_component(c_hcap);
            mark_dirty();

            GameObject* dcap_go = make_go("sym_dcap", {0.0f, -8.0f, 0.0f});
            dcap_go->transform()->set_parent(body->transform(), false);
            auto* c_dcap = new Collider2D(ClassID::CapsuleCollider2D);
            c_dcap->size = {2.0f, 2.0f};  // half == 0 -> single circle
            c_dcap->direction = 0;
            dcap_go->add_component(c_dcap);
            mark_dirty();

            sync_transforms();
            const uint32_t vseq0 = c_vcap->build_seq;
            const uint32_t hseq0 = c_hcap->build_seq;
            const uint32_t dseq0 = c_dcap->build_seq;

            set_scale(vcap_go, {-1.0f, 1.0f, 1.0f});
            sync_transforms();
            set_scale(vcap_go, {-1.0f, -1.0f, 1.0f});
            sync_transforms();
            set_scale(vcap_go, {1.0f, 1.0f, 1.0f});
            vcap_go->transform()->set_local_rotation(rot_z(180.0f));
            sync_transforms();
            expect(c_vcap->build_seq == vseq0,
                   "symmetry capsule: vertical X-flip, Y-flip, and 180-deg rotation skip rebuild");

            vcap_go->transform()->set_local_rotation(rot_z(90.0f));
            sync_transforms();
            expect(c_vcap->build_seq > vseq0 && !overlap_point({-18.7f, 0.0f}, all_filter).empty() &&
                       overlap_point({-20.0f, 1.3f}, all_filter).empty(),
                   "symmetry capsule: vertical 90-deg rotation rebuilds horizontally");

            set_scale(hcap_go, {-1.0f, 1.0f, 1.0f});
            sync_transforms();
            set_scale(hcap_go, {1.0f, -1.0f, 1.0f});
            sync_transforms();
            expect(c_hcap->build_seq == hseq0,
                   "symmetry capsule: horizontal X-flip and Y-flip skip rebuild");

            dcap_go->transform()->set_local_rotation(rot_z(45.0f));
            sync_transforms();
            expect(c_dcap->build_seq == dseq0,
                   "symmetry capsule: degenerate circle capsule rotation skips rebuild");

            destroy(dcap_go);
            destroy(hcap_go);
            destroy(vcap_go);
            destroy(body);
            flush_graveyard();
        }

        // 4. Zero drift accumulation over 1,000 tiny incremental translations and 1,000 tiny rotations:
        //    c->built_relative is NEVER overwritten when a step is skipped, so cumulative drift always triggers
        //    rebuilds once the total delta from the built fixtures exceeds tolerance.
        {
            GameObject* body = make_go("sym_drift_body", {-50.0f, 0.0f, 0.0f});
            add_body(body, 1);
            GameObject* t_go = make_go("sym_drift_trans", {0.0f, 0.0f, 0.0f});
            t_go->transform()->set_parent(body->transform(), false);
            Collider2D* c_trans = add_box(t_go, {2.0f, 2.0f});

            GameObject* r_go = make_go("sym_drift_rot", {0.0f, 6.0f, 0.0f});
            r_go->transform()->set_parent(body->transform(), false);
            Collider2D* c_rot = add_box(r_go, {4.0f, 1.0f});

            sync_transforms();
            const uint32_t t_seq0 = c_trans->build_seq;
            const uint32_t r_seq0 = c_rot->build_seq;

            for (int step = 1; step <= 1000; ++step) {
                t_go->transform()->set_local_position({step * 5e-6f, 0.0f, 0.0f});
                const float rad = step * 5e-6f;  // 0.005 rad total (~0.286 deg)
                r_go->transform()->set_local_rotation({0.0f, 0.0f, std::sin(rad * 0.5f), std::cos(rad * 0.5f)});
                sync_transforms();
            }
            expect(c_trans->build_seq > t_seq0 && std::fabs(c_trans->built_relative.tx - 0.005f) < 2e-5f,
                   "symmetry drift: 1000 tiny translations do not accumulate drift (built_relative.tx tracks 0.005)");
            expect(c_rot->build_seq > r_seq0 && std::fabs(c_rot->built_relative.b - std::sin(0.005f)) < 2e-5f,
                   "symmetry drift: 1000 tiny rotations do not accumulate drift (built_relative tracks angle)");

            destroy(r_go);
            destroy(t_go);
            destroy(body);
            flush_graveyard();
        }

        // 5. Dynamic solid body: centered (offset.x == 0) skips rebuild on X-flip; tiny non-zero serialized
        //    offset (1e-8) on a dynamic solid body MUST rebuild so Box2D's m_sweep.localCenter stays bit-exact.
        {
            GameObject* dyn = make_go("sym_dyn_body", {-70.0f, 0.0f, 0.0f});
            add_body(dyn, 0);  // Dynamic
            GameObject* exact_go = make_go("sym_dyn_exact", {0.0f, 0.0f, 0.0f});
            exact_go->transform()->set_parent(dyn->transform(), false);
            Collider2D* c_exact = add_box(exact_go, {2.0f, 2.0f}, false);
            c_exact->offset = {0.0f, 0.5f};
            c_exact->changed();

            GameObject* tiny_go = make_go("sym_dyn_tiny_off", {0.0f, 0.0f, 0.0f});
            tiny_go->transform()->set_parent(dyn->transform(), false);
            Collider2D* c_tiny = add_box(tiny_go, {2.0f, 2.0f}, false);
            c_tiny->offset = {1e-8f, 0.5f};
            c_tiny->changed();

            sync_transforms();
            const uint32_t exact_seq0 = c_exact->build_seq;
            const uint32_t tiny_seq0 = c_tiny->build_seq;

            set_scale(exact_go, {-1.0f, 1.0f, 1.0f});
            set_scale(tiny_go, {-1.0f, 1.0f, 1.0f});
            sync_transforms();
            expect(c_exact->build_seq == exact_seq0,
                   "symmetry dynamic solid: exact centered (0, 0.5) X-flip skips rebuild");
            expect(c_tiny->build_seq > tiny_seq0,
                   "symmetry dynamic solid: tiny non-zero offset.x (1e-8) X-flip rebuilds to keep localCenter exact");

            destroy(tiny_go);
            destroy(exact_go);
            destroy(dyn);
            flush_graveyard();
        }

        // 6. Shape-validity, hull-welding, and sheared-aspect boundary safety: never skip rebuilds when any
        //    dimension is within 5*b2_linearSlop (0.025) of Box2D's weld/collinearity/zero-radius thresholds,
        //    and bound sheared box matching by minimum altitude rather than long edge length.
        {
            // 6a. Box (0.020005, 1) scaled to (0.9995, 1) crosses 4*b2_linearSlop -> must rebuild to 0 fixtures!
            // 6a. Box (0.00251, 1) scaled to (0.99, 1) crosses geom::convex_hull's 0.0025 weld threshold -> 0 fixtures.
            GameObject* b_go = make_go("sym_thin_box", {-90.0f, 0.0f, 0.0f});
            Collider2D* c_thin_box = add_box(b_go, {0.00251f, 1.0f}, false);
            sync_transforms();
            expect(c_thin_box->fixtures.size() == 1, "symmetry boundary: Box (0.00251, 1) starts with 1 fixture");
            const uint32_t thin_box_seq0 = c_thin_box->build_seq;
            set_scale(b_go, {0.99f, 1.0f, 1.0f});
            sync_transforms();
            expect(c_thin_box->build_seq > thin_box_seq0 && c_thin_box->fixtures.empty(),
                   "symmetry boundary: Box (0.00251, 1) scaled to (0.99, 1) rebuilds to 0 fixtures");

            // 6b. Box (0.002505, 1), offset (0.125, 0), child X-flip + slight shrink crosses 0.0025 weld -> 0 fixtures.
            GameObject* b_off_host = make_go("sym_thin_off_host", {-93.0f, 0.0f, 0.0f});
            add_body(b_off_host, 1);
            GameObject* b_off_go = make_go("sym_thin_off_child", {0.0f, 0.0f, 0.0f});
            b_off_go->transform()->set_parent(b_off_host->transform(), false);
            Collider2D* c_thin_off = add_box(b_off_go, {0.002505f, 1.0f}, true);
            c_thin_off->offset = {0.125f, 0.0f};
            c_thin_off->changed();
            sync_transforms();
            expect(c_thin_off->fixtures.size() == 1,
                   "symmetry boundary: Box (0.002505, 1) offset (0.125, 0) starts with 1 fixture");
            const uint32_t thin_off_seq0 = c_thin_off->build_seq;
            b_off_go->transform()->set_local_position({0.25f, 0.0f, 0.0f});
            set_scale(b_off_go, {-0.995f, 1.0f, 1.0f});
            sync_transforms();
            expect(c_thin_off->build_seq > thin_off_seq0 && c_thin_off->fixtures.empty(),
                   "symmetry boundary: Box (0.002505, 1) offset (0.125, 0) X-flip + shrink rebuilds to 0 fixtures");

            // 6c. Vertical capsule (0.00251, 1) scaled to (0.99, 1) drops the middle box -> 2 fixtures & circle-only mass!
            GameObject* cap_go = make_go("sym_thin_cap", {-100.0f, 0.0f, 0.0f});
            Rigidbody2D* cap_rb = add_body(cap_go, 0);
            cap_rb->use_auto_mass = true;
            auto* c_thin_cap = new Collider2D(ClassID::CapsuleCollider2D);
            c_thin_cap->size = {0.00251f, 1.0f};
            c_thin_cap->direction = 0;  // Vertical
            cap_go->add_component(c_thin_cap);
            mark_dirty();
            sync_transforms();
            const float mass_before = cap_rb->body->GetMass();
            expect(c_thin_cap->fixtures.size() == 3 && mass_before > 0.001f,
                   "symmetry boundary: Vertical capsule (0.00251, 1) starts with 3 fixtures");
            set_scale(cap_go, {0.99f, 1.0f, 1.0f});
            sync_transforms();
            const float mass_after = cap_rb->body->GetMass();
            expect(c_thin_cap->fixtures.size() == 2 && mass_after > 0.0f && mass_after < 1e-5f,
                   "symmetry boundary: Vertical capsule (0.00251, 1) scaled to (0.99, 1) rebuilds to 2 fixtures and circle-only mass");

            // 6d. Vertical capsule (0.00251, 1), child X-flip + slight shrink -> rebuilds to 2 fixtures!
            GameObject* cap2_host = make_go("sym_thin_cap2_host", {-103.0f, 0.0f, 0.0f});
            add_body(cap2_host, 1);
            GameObject* cap2_go = make_go("sym_thin_cap2_child", {0.05f, 0.0f, 0.0f});
            cap2_go->transform()->set_parent(cap2_host->transform(), false);
            auto* c_thin_cap2 = new Collider2D(ClassID::CapsuleCollider2D);
            c_thin_cap2->size = {0.00251f, 1.0f};
            c_thin_cap2->direction = 0;  // Vertical
            c_thin_cap2->is_trigger = true;
            cap2_go->add_component(c_thin_cap2);
            mark_dirty();
            sync_transforms();
            const uint32_t cap2_seq0 = c_thin_cap2->build_seq;
            cap2_go->transform()->set_local_position({0.049999f, 0.0f, 0.0f});
            set_scale(cap2_go, {-0.99f, 1.0f, 1.0f});
            sync_transforms();
            expect(c_thin_cap2->build_seq > cap2_seq0 && c_thin_cap2->fixtures.size() == 2,
                   "symmetry boundary: Vertical capsule (0.00251, 1) X-flip + shrink rebuilds to 2 fixtures");

            // 6e. Unit box rotated 45 deg, parent scale (600, 5e-5) -> (600, 2e-8) with child X-flip:
            //     high-aspect shear must never tolerate perpendicular drift across min_area -> 0 fixtures!
            GameObject* sh_host = make_go("sym_shear_host", {-110.0f, 0.0f, 0.0f});
            add_body(sh_host, 1);
            set_scale(sh_host, {600.0f, 5e-5f, 1.0f});
            GameObject* sh_child = make_go("sym_shear_child", {0.0f, 0.0f, 0.0f});
            sh_child->transform()->set_parent(sh_host->transform(), false);
            sh_child->transform()->set_local_rotation(rot_z(45.0f));
            Collider2D* c_shear = add_box(sh_child, {1.0f, 1.0f}, true);
            sync_transforms();
            expect(c_shear->fixtures.size() == 1,
                   "symmetry boundary: rotated unit box under (600, 5e-5) starts with 1 fixture");
            const uint32_t shear_seq0 = c_shear->build_seq;
            set_scale(sh_host, {600.0f, 2e-8f, 1.0f});
            set_scale(sh_child, {-1.0f, 1.0f, 1.0f});
            sync_transforms();
            expect(c_shear->build_seq > shear_seq0 && c_shear->fixtures.empty(),
                   "symmetry boundary: rotated unit box (600, 5e-5)->(600, 2e-8) + X-flip rebuilds to 0 fixtures");

            // 6f. Tiny circle radius 0.000005 scaled to (0, 0) crosses zero-radius validity -> 0 fixtures!
            GameObject* cir_go = make_go("sym_tiny_cir", {-120.0f, 0.0f, 0.0f});
            Collider2D* c_tiny_cir = add_circle(cir_go, 0.000005f);
            sync_transforms();
            expect(c_tiny_cir->fixtures.size() == 1, "symmetry boundary: Circle r=0.000005 starts with 1 fixture");
            set_scale(cir_go, {0.0f, 0.0f, 1.0f});
            sync_transforms();
            expect(c_tiny_cir->fixtures.empty(),
                   "symmetry boundary: Circle r=0.000005 scaled to (0, 0) rebuilds to 0 fixtures");

            destroy(cir_go);
            destroy(sh_child);
            destroy(sh_host);
            destroy(cap2_go);
            destroy(cap2_host);
            destroy(cap_go);
            destroy(b_off_go);
            destroy(b_off_host);
            destroy(b_go);
            flush_graveyard();
        }
    }

    // 32. Rigidbody2D interpolation vs external Transform/body edits (e.g., teleport while Time.timeScale == 0
    //     or between FixedUpdate steps, ancestor moves, Z-only edits, scale flips, SyncTransforms, and direct
    //     Rigidbody2D.position / rotation / interpolation changes).
    for (int cache_mode = 0; cache_mode < 2; cache_mode++) {
        const bool cache_on = cache_mode == 1;
        auto near_f = [](float a, float b, float tol = 1e-4f) { return std::fabs(a - b) <= tol; };
        auto rot_z_deg = [](float deg) -> Quaternion {
            const float rad = deg * 0.5f * (3.14159265358979323846f / 180.0f);
            return {0.0f, 0.0f, std::sin(rad), std::cos(rad)};
        };
        const char* tag = cache_on ? "[cached] " : "[uncached] ";

        // 32a. Teleport Transform.position while Time.timeScale == 0 (0 FixedUpdate steps, multiple frame_update
        //      interpolation calls) -> keeps teleported position, and resuming FixedUpdate picks it up into Box2D.
        {
            begin();
            set_substep_cache_enabled_for_test(cache_on);
            settings().gravity = {0, 0};
            GameObject* go = make_go("interp_tp_pos", {0.0f, 0.0f, 0.0f});
            Rigidbody2D* rb = add_body(go, 1);  // kinematic
            rb->interpolation = 1;
            set_body_velocity(rb, {10.0f, 0.0f});
            fixed_update(0.02f, 0.02);  // 0 -> 0.2
            fixed_update(0.02f, 0.04);  // 0.2 -> 0.4
            frame_update(0.005f, 0.045);  // t = 0.25 -> x = 0.25
            expect(near_f(go->transform()->position().x, 0.25f),
                   (std::string(tag) + "interp teleport pos: initial sub-step interpolates to 0.25").c_str());

            // Simulate Time.timeScale == 0: teleport Transform, then run multiple frame_updates at frozen time.
            go->transform()->set_position({50.0f, 12.0f, 0.0f});
            for (int f = 0; f < 4; f++) frame_update(0.0f, 0.045);
            const Vector3 held = go->transform()->position();
            expect(near_f(held.x, 50.0f) && near_f(held.y, 12.0f),
                   (std::string(tag) + "interp teleport pos: Transform keeps teleport across zero-timeScale frames").c_str());

            // Resume FixedUpdate: sync() must push the teleported Transform into Box2D, then step from (50, 12).
            fixed_update(0.02f, 0.06);  // 50.0 -> 50.2
            const Pose after_resume = body_pose(rb);
            expect(near_f(after_resume.x, 50.2f) && near_f(after_resume.y, 12.0f) &&
                       near_f(go->transform()->position().x, 50.2f),
                   (std::string(tag) + "interp teleport pos: resumed FixedUpdate steps Box2D from teleported pose").c_str());
            frame_update(0.01f, 0.07);  // t = 0.5 -> 50.1
            expect(near_f(go->transform()->position().x, 50.1f),
                   (std::string(tag) + "interp teleport pos: interpolation resumes smoothly after next step").c_str());

            // Also verify teleport + SyncTransforms() before frame_update does not snap back to stale interval.
            go->transform()->set_position({-30.0f, 4.0f, 0.0f});
            sync_transforms();
            frame_update(0.0f, 0.07);
            frame_update(0.0f, 0.07);
            expect(near_f(go->transform()->position().x, -30.0f) && near_f(go->transform()->position().y, 4.0f) &&
                       near_f(body_pose(rb).x, -30.0f),
                   (std::string(tag) + "interp teleport pos: SyncTransforms after teleport clears stale interpolation").c_str());
            destroy(go);
        }

        // 32b. External Transform.rotation edit while Time.timeScale == 0 / between FixedUpdate steps.
        {
            begin();
            set_substep_cache_enabled_for_test(cache_on);
            settings().gravity = {0, 0};
            GameObject* go = make_go("interp_tp_rot", {0.0f, 0.0f, 0.0f});
            Rigidbody2D* rb = add_body(go, 1);
            rb->interpolation = 1;
            set_body_angular_velocity(rb, 90.0f / 0.02f);  // +90 deg per step -> 0 -> 90 deg
            fixed_update(0.02f, 0.02);
            frame_update(0.01f, 0.03);  // t = 0.5 -> 45 deg
            constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
            expect(near_f(transform_pose(go->transform()).angle, 45.0f * kDegToRad, 1e-3f),
                   (std::string(tag) + "interp teleport rot: initial sub-step interpolates to 45 deg").c_str());

            go->transform()->set_rotation(rot_z_deg(150.0f));
            frame_update(0.0f, 0.03);
            frame_update(0.005f, 0.035);
            expect(near_f(transform_pose(go->transform()).angle, 150.0f * kDegToRad, 1e-3f),
                   (std::string(tag) + "interp teleport rot: external rotation edit survives subsequent interpolations").c_str());

            set_body_angular_velocity(rb, 0.0f);
            fixed_update(0.02f, 0.04);
            expect(near_f(body_pose(rb).angle, 150.0f * kDegToRad, 1e-3f),
                   (std::string(tag) + "interp teleport rot: resumed FixedUpdate syncs edited rotation into Box2D").c_str());
            destroy(go);
        }

        // 32c. External ancestor Transform move (plain parent) and nested interpolated Rigidbody2D parent/child.
        {
            begin();
            set_substep_cache_enabled_for_test(cache_on);
            settings().gravity = {0, 0};
            GameObject* anc = make_go("interp_anc", {0.0f, 0.0f, 0.0f});
            GameObject* child = make_go("interp_child", {0.0f, 0.0f, 0.0f});
            child->transform()->set_parent(anc->transform(), false);
            Rigidbody2D* rb = add_body(child, 1);
            rb->interpolation = 1;
            set_body_velocity(rb, {10.0f, 0.0f});
            fixed_update(0.02f, 0.02);  // world x: 0 -> 0.2
            frame_update(0.01f, 0.03);  // t = 0.5 -> world x: 0.1
            expect(near_f(child->transform()->position().x, 0.1f),
                   (std::string(tag) + "interp ancestor move: child interpolates before ancestor edit").c_str());

            anc->transform()->set_position({100.0f, -5.0f, 0.0f});  // child world pos becomes (100.1, -5)
            frame_update(0.0f, 0.03);
            frame_update(0.005f, 0.035);
            expect(near_f(child->transform()->position().x, 100.1f) &&
                       near_f(child->transform()->position().y, -5.0f),
                   (std::string(tag) + "interp ancestor move: moving ancestor preserves child world pose").c_str());
            fixed_update(0.02f, 0.04);  // 100.1 -> 100.3
            expect(near_f(body_pose(rb).x, 100.3f) && near_f(body_pose(rb).y, -5.0f),
                   (std::string(tag) + "interp ancestor move: resumed FixedUpdate syncs moved child into Box2D").c_str());
            destroy(child);
            destroy(anc);

            // Nested interpolated Rigidbody2D parent + Dynamic child: both must keep interpolating independently across
            // multiple sub-step frames without the parent's write falsely cancelling the child's interpolation.
            begin();
            set_substep_cache_enabled_for_test(cache_on);
            settings().gravity = {0, 0};
            GameObject* p_go = make_go("interp_nest_p", {0.0f, 0.0f, 0.0f});
            GameObject* c_go = make_go("interp_nest_c", {0.0f, 2.0f, 0.0f});
            c_go->transform()->set_parent(p_go->transform(), false);
            Rigidbody2D* p_rb = add_body(p_go, 1);
            Rigidbody2D* c_rb = add_body(c_go, 0);
            c_rb->gravity_scale = 0.0f;
            p_rb->interpolation = 1;
            c_rb->interpolation = 1;
            set_body_velocity(p_rb, {10.0f, 0.0f});  // 0 -> 0.2
            set_body_velocity(c_rb, {0.0f, 20.0f});  // y: 2.0 -> 2.4, x stays 0.0
            fixed_update(0.02f, 0.02);
            frame_update(0.005f, 0.025);  // t = 0.25: p=(0.05,0), c=(0.0,2.1)
            const Vector3 p25 = p_go->transform()->position();
            const Vector3 c25 = c_go->transform()->position();
            frame_update(0.01f, 0.035);  // t = 0.75: p=(0.15,0), c=(0.0,2.3)
            const Vector3 p75 = p_go->transform()->position();
            const Vector3 c75 = c_go->transform()->position();
            expect(near_f(p25.x, 0.05f) && near_f(c25.x, 0.0f) && near_f(c25.y, 2.1f) &&
                       near_f(p75.x, 0.15f) && near_f(c75.x, 0.0f) && near_f(c75.y, 2.3f),
                   (std::string(tag) + "interp nested bodies: parent and child both interpolate cleanly across frames").c_str());
            destroy(c_go);
            destroy(p_go);
        }

        // 32d. Normal uninterrupted interpolation (Interpolate=1 and Extrapolate=2) + local_scale.x sprite flip.
        {
            begin();
            set_substep_cache_enabled_for_test(cache_on);
            settings().gravity = {0, 0};
            GameObject* go1 = make_go("interp_smooth_1", {0.0f, 0.0f, 0.0f});
            Rigidbody2D* rb1 = add_body(go1, 1);
            rb1->interpolation = 1;
            set_body_velocity(rb1, {20.0f, 10.0f});  // (0,0) -> (0.4, 0.2)

            GameObject* go2 = make_go("interp_smooth_2", {0.0f, 0.0f, 0.0f});
            Rigidbody2D* rb2 = add_body(go2, 1);
            rb2->interpolation = 2;  // Extrapolate: interp_to + velocity * (time - step_time)
            set_body_velocity(rb2, {20.0f, 0.0f});

            fixed_update(0.02f, 0.02);
            frame_update(0.005f, 0.025);  // t = 0.25 -> interp=(0.1, 0.05), extrap=0.4 + 20*0.005 = 0.5
            const Vector3 a1 = go1->transform()->position();
            const Vector3 a2 = go2->transform()->position();
            // Flipping sprite facing via local_scale.x must NOT cancel 2D interpolation.
            set_scale(go1, {-1.0f, 1.0f, 1.0f});
            frame_update(0.01f, 0.035);  // t = 0.75 -> interp=(0.3, 0.15), extrap=0.4 + 20*0.015 = 0.7
            const Vector3 b1 = go1->transform()->position();
            const Vector3 b2 = go2->transform()->position();
            expect(near_f(a1.x, 0.1f) && near_f(a1.y, 0.05f) && near_f(b1.x, 0.3f) && near_f(b1.y, 0.15f) &&
                       near_f(a2.x, 0.5f) && near_f(b2.x, 0.7f),
                   (std::string(tag) + "interp smooth: Interpolate/Extrapolate advance smoothly across sub-steps and scale flips").c_str());
            destroy(go2);
            destroy(go1);
        }

        // 32e. Z-only edit on a 2D Transform preserves Z cleanly and keeps 2D interpolation active.
        {
            begin();
            set_substep_cache_enabled_for_test(cache_on);
            settings().gravity = {0, 0};
            GameObject* go = make_go("interp_z_only", {0.0f, 0.0f, 1.0f});
            Rigidbody2D* rb = add_body(go, 1);
            rb->interpolation = 1;
            set_body_velocity(rb, {20.0f, 0.0f});  // x: 0 -> 0.4
            fixed_update(0.02f, 0.02);
            frame_update(0.005f, 0.025);  // t = 0.25 -> (0.1, 0, 1)
            const Vector3 p0 = go->transform()->position();
            // Edit ONLY Z (keeping x, y unchanged).
            go->transform()->set_position({p0.x, p0.y, 7.5f});
            frame_update(0.01f, 0.035);  // t = 0.75 -> (0.3, 0, 7.5)
            const Vector3 p1 = go->transform()->position();
            expect(near_f(p0.x, 0.1f) && near_f(p0.z, 1.0f) && near_f(p1.x, 0.3f) && near_f(p1.y, 0.0f) &&
                       near_f(p1.z, 7.5f),
                   (std::string(tag) + "interp Z-only edit: preserves new Z and continues 2D interpolation").c_str());
            destroy(go);
        }

        // 32f. Direct Rigidbody2D.position / rotation / interpolation=None / SetActive(false) stop stale interpolation.
        {
            begin();
            set_substep_cache_enabled_for_test(cache_on);
            settings().gravity = {0, 0};
            GameObject* go_pos = make_go("interp_rb_pos", {0.0f, 0.0f, 0.0f});
            Rigidbody2D* rb_pos = add_body(go_pos, 1);
            rb_pos->interpolation = 1;
            set_body_velocity(rb_pos, {20.0f, 0.0f});

            GameObject* go_rot = make_go("interp_rb_rot", {0.0f, 0.0f, 0.0f});
            Rigidbody2D* rb_rot = add_body(go_rot, 1);
            rb_rot->interpolation = 1;
            set_body_angular_velocity(rb_rot, 90.0f / 0.02f);

            GameObject* go_none = make_go("interp_rb_none", {0.0f, 0.0f, 0.0f});
            Rigidbody2D* rb_none = add_body(go_none, 1);
            rb_none->interpolation = 1;
            set_body_velocity(rb_none, {20.0f, 0.0f});

            GameObject* go_inact = make_go("interp_rb_inact", {0.0f, 0.0f, 0.0f});
            Rigidbody2D* rb_inact = add_body(go_inact, 1);
            rb_inact->interpolation = 1;
            set_body_velocity(rb_inact, {20.0f, 0.0f});

            fixed_update(0.02f, 0.02);  // pos bodies at x = 0.4, rot body at 90 deg
            constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
            set_body_position(rb_pos, {99.0f, 0.0f});
            set_body_angle(rb_rot, 135.0f * kDegToRad);
            rb_none->interpolation = 0;
            body_changed(rb_none);
            player::set_active(go_inact, false);

            frame_update(0.005f, 0.025);  // t = 0.25: none should snap back to stale pre-step interval
            expect(near_f(go_pos->transform()->position().x, 0.4f) && near_f(body_pose(rb_pos).x, 99.0f) &&
                       near_f(transform_pose(go_rot->transform()).angle, 90.0f * kDegToRad, 1e-3f) &&
                       near_f(body_pose(rb_rot).angle, 135.0f * kDegToRad, 1e-3f) &&
                       near_f(go_none->transform()->position().x, 0.4f) &&
                       near_f(go_inact->transform()->position().x, 0.4f),
                   (std::string(tag) + "interp invalidation: set_body_position / set_body_angle / interpolation=None / SetActive(false) stop stale writes").c_str());
            destroy(go_inact);
            destroy(go_none);
            destroy(go_rot);
            destroy(go_pos);
        }
    }

    // 33. Core Physics2D correctness suite: reset_interpolation() + rb->synced preservation + Extrapolate,
    //     unclamped MovePosition / MoveRotation (> 2.0 units / > 90 deg), Rigidbody2D.position / rotation setters
    //     (Static writeback + non-pose Transform edit preservation), sleeping dynamic body waking on static moves /
    //     scales / layer changes, multi-fixture internal seam suppression, and GetRayIntersection semantics.
    {
        auto near_f = [](float a, float b, float tol = 1e-4f) { return std::fabs(a - b) <= tol; };
        constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;

        // 33a. reset_interpolation() restores interp_to without corrupting rb->synced, preserves external edits,
        //      preserves Z/scale edits, keeps SyncTransforms() from dragging b2Body back to visual pose, and handles
        //      Extrapolate (position + rotation) and nested bodies.
        for (int cache_mode = 0; cache_mode < 2; cache_mode++) {
            const bool cache_on = cache_mode == 1;
            const char* tag = cache_on ? "[cached] " : "[uncached] ";
            begin();
            set_substep_cache_enabled_for_test(cache_on);
            settings().gravity = {0, -10.0f};

            GameObject* go_i = make_go("reset_interp", {0.0f, 0.0f, 2.0f});
            Rigidbody2D* rb_i = add_body(go_i, 1);
            rb_i->interpolation = 1;
            set_body_velocity(rb_i, {20.0f, 0.0f});

            GameObject* go_e = make_go("reset_extrap", {0.0f, 10.0f, 0.0f});
            Rigidbody2D* rb_e = add_body(go_e, 1);
            rb_e->interpolation = 2;
            set_body_velocity(rb_e, {20.0f, 0.0f});
            set_body_angular_velocity(rb_e, 90.0f);

            GameObject* go_edyn = make_go("reset_extrap_dyn", {0.0f, 20.0f, 0.0f});
            add_box(go_edyn, {1.0f, 1.0f});
            Rigidbody2D* rb_edyn = add_body(go_edyn, 0);
            rb_edyn->interpolation = 2;

            GameObject* go_edit = make_go("reset_edit", {0.0f, 30.0f, 0.0f});
            Rigidbody2D* rb_edit = add_body(go_edit, 1);
            rb_edit->interpolation = 1;
            set_body_velocity(rb_edit, {20.0f, 0.0f});

            fixed_update(0.02f, 0.02);  // i: 0->0.4, e: 0->0.4 & 0->1.8 deg, edyn: vy=-0.2, y=19.996
            frame_update(0.005f, 0.025);  // t = 0.25, dt_ex = 0.005
            expect(near_f(go_i->transform()->position().x, 0.1f) && near_f(rb_i->synced.x, 0.4f),
                   (std::string(tag) + "33a: interpolate writes visual 0.1 without corrupting rb->synced (0.4)").c_str());
            expect(near_f(go_e->transform()->position().x, 0.5f) &&
                       near_f(transform_pose(go_e->transform()).angle, (1.8f + 0.45f) * kDegToRad, 1e-3f),
                   (std::string(tag) + "33a: Extrapolate advances position and angle forward by velocity*dt").c_str());
            expect(near_f(go_edyn->transform()->position().y, 19.996f + (-0.2f) * 0.005f, 1e-4f),
                   (std::string(tag) + "33a: dynamic Extrapolate uses post-step velocity").c_str());

            // SyncTransforms() while displaying visual pose must NOT drag b2Body back to 0.1.
            sync_transforms();
            expect(near_f(body_pose(rb_i).x, 0.4f) && near_f(body_pose(rb_e).x, 0.4f),
                   (std::string(tag) + "33a: SyncTransforms while interpolated does not corrupt b2Body pose").c_str());

            // Scale + Z edit on go_i; external XY teleport on go_edit.
            set_scale(go_i, {-1.0f, 1.0f, 1.0f});
            const Vector3 cur_i = go_i->transform()->position();
            go_i->transform()->set_position({cur_i.x, cur_i.y, 9.5f});
            go_edit->transform()->set_position({77.0f, 30.0f, 0.0f});

            reset_interpolation();
            expect(near_f(go_i->transform()->position().x, 0.4f) && near_f(go_i->transform()->position().z, 9.5f) &&
                       near_f(go_i->transform()->local_scale.x, -1.0f),
                   (std::string(tag) + "33a: reset_interpolation restores XY to interp_to while preserving Z and scale").c_str());
            expect(near_f(go_e->transform()->position().x, 0.4f) &&
                       near_f(transform_pose(go_e->transform()).angle, 1.8f * kDegToRad, 1e-3f),
                   (std::string(tag) + "33a: reset_interpolation restores Extrapolate Transform to interp_to").c_str());
            expect(near_f(go_edit->transform()->position().x, 77.0f),
                   (std::string(tag) + "33a: reset_interpolation preserves external Transform teleport").c_str());

            fixed_update(0.02f, 0.04);
            expect(near_f(body_pose(rb_i).x, 0.8f) && near_f(body_pose(rb_e).x, 0.8f) &&
                       near_f(body_pose(rb_edit).x, 77.4f),
                   (std::string(tag) + "33a: subsequent FixedUpdate steps from interp_to and edited teleport").c_str());

            destroy(go_edit);
            destroy(go_edyn);
            destroy(go_e);
            destroy(go_i);
        }

        // 33b. Large-step MovePosition / MoveRotation (> 2.0 units / > 90 deg) reach target in 1 step for both
        //      Kinematic and Dynamic bodies, while normal linearVelocity remains clamped at b2_maxTranslation (2.0).
        {
            begin();
            settings().gravity = {0, 0};

            GameObject* k_go = make_go("move_big_kin", {0.0f, 0.0f, 0.0f});
            add_box(k_go, {1.0f, 1.0f});
            Rigidbody2D* k_rb = add_body(k_go, 1);

            GameObject* d_go = make_go("move_big_dyn", {0.0f, 10.0f, 0.0f});
            add_box(d_go, {1.0f, 1.0f});
            Rigidbody2D* d_rb = add_body(d_go, 0);

            GameObject* v_go = make_go("vel_clamped", {0.0f, 20.0f, 0.0f});
            add_box(v_go, {1.0f, 1.0f});
            Rigidbody2D* v_rb = add_body(v_go, 0);
            set_body_velocity(v_rb, {500.0f, 0.0f});

            steps(1);
            k_rb->move_position = true;
            k_rb->move_target = {10.0f, 0.0f};
            k_rb->move_rotation = true;
            k_rb->move_angle = 135.0f * kDegToRad;
            note_move(k_rb, true, true);

            d_rb->move_position = true;
            d_rb->move_target = {10.0f, 10.0f};
            d_rb->move_rotation = true;
            d_rb->move_angle = 135.0f * kDegToRad;
            note_move(d_rb, true, true);

            const float vx0 = body_pose(v_rb).x;
            steps(1);
            expect(near_f(body_pose(k_rb).x, 10.0f, 1e-3f) &&
                       near_f(body_pose(k_rb).angle, 135.0f * kDegToRad, 1e-3f) &&
                       near_f(k_go->transform()->position().x, 10.0f, 1e-3f),
                   "33b: Kinematic MovePosition (10u) and MoveRotation (135 deg) reach target in one step");
            expect(near_f(body_pose(d_rb).x, 10.0f, 1e-3f) &&
                       near_f(body_pose(d_rb).angle, 135.0f * kDegToRad, 1e-3f),
                   "33b: Dynamic MovePosition (10u) and MoveRotation (135 deg) reach target in one step");
            expect(near_f(body_pose(v_rb).x - vx0, 2.0f, 1e-3f),
                   "33b: normal linearVelocity remains clamped at b2_maxTranslation (2.0 units/step)");

            destroy(v_go);
            destroy(d_go);
            destroy(k_go);
        }

        // 33c. Rigidbody2D.position / rotation setters: Static writeback, preservation across scale/Z edits and
        //      prior un-synced Transform moves, and override by subsequent Transform.position edits.
        {
            begin();
            settings().gravity = {0, 0};

            GameObject* s_go = make_go("set_static", {0.0f, 0.0f, 0.0f});
            add_box(s_go, {1.0f, 1.0f});
            Rigidbody2D* s_rb = add_body(s_go, 2);  // Static

            GameObject* k_go = make_go("set_kin_scale", {0.0f, 10.0f, 0.0f});
            add_box(k_go, {1.0f, 1.0f});
            Rigidbody2D* k_rb = add_body(k_go, 1);

            GameObject* d_go = make_go("set_dyn_override", {0.0f, 20.0f, 0.0f});
            add_box(d_go, {1.0f, 1.0f});
            Rigidbody2D* d_rb = add_body(d_go, 0);

            GameObject* p_go = make_go("set_after_tr_move", {0.0f, 30.0f, 0.0f});
            add_box(p_go, {1.0f, 1.0f});
            Rigidbody2D* p_rb = add_body(p_go, 1);

            steps(1);

            set_body_position(s_rb, {5.0f, 0.0f});
            set_body_angle(s_rb, 45.0f * kDegToRad);
            expect(near_f(body_pose(s_rb).x, 5.0f) && near_f(s_go->transform()->position().x, 0.0f),
                   "33c: Static set_body_position updates b2Body immediately without immediate Transform write");

            set_body_position(k_rb, {5.0f, 10.0f});
            set_scale(k_go, {-1.0f, 1.0f, 1.0f});

            set_body_position(d_rb, {5.0f, 20.0f});
            d_go->transform()->set_position({9.0f, 20.0f, 0.0f});

            p_go->transform()->set_position({1.0f, 30.0f, 0.0f});
            set_body_position(p_rb, {5.0f, 30.0f});

            steps(1);
            expect(near_f(body_pose(s_rb).x, 5.0f) && near_f(s_go->transform()->position().x, 5.0f) &&
                       near_f(transform_pose(s_go->transform()).angle, 45.0f * kDegToRad, 1e-3f),
                   "33c: Static Rigidbody2D writes updated rb.position/rotation back to Transform after step");
            expect(near_f(body_pose(k_rb).x, 5.0f) && near_f(k_go->transform()->position().x, 5.0f),
                   "33c: scale change after set_body_position does not clobber rb.position back to stale Transform");
            expect(near_f(body_pose(d_rb).x, 9.0f) && near_f(d_go->transform()->position().x, 9.0f),
                   "33c: later explicit Transform.position edit overrides earlier set_body_position");
            expect(near_f(body_pose(p_rb).x, 5.0f) && near_f(p_go->transform()->position().x, 5.0f),
                   "33c: set_body_position after unsynced Transform move is not clobbered at next step");

            destroy(p_go);
            destroy(d_go);
            destroy(k_go);
            destroy(s_go);
        }

        // 33d. Sleeping dynamic bodies wake when supporting static colliders/bodies move, scale, change layer,
        //      or lose collision via layer_matrix_changed().
        {
            begin();
            settings().gravity = {0, -10.0f};
            constexpr int kDynLayer = 14, kFloorLayer = 15, kOtherLayer = 16;
            settings().layer_collision[kDynLayer] &= ~(1u << kOtherLayer);
            settings().layer_collision[kOtherLayer] &= ~(1u << kDynLayer);

            auto make_pair = [&](const char* name, float x, bool static_rb, Rigidbody2D*& out_dyn,
                                 GameObject*& out_floor, Rigidbody2D*& out_floor_rb) {
                out_floor = make_go(name, {x, 0.0f, 0.0f}, kFloorLayer);
                out_floor_rb = static_rb ? add_body(out_floor, 2) : nullptr;
                add_box(out_floor, {4.0f, 1.0f});
                GameObject* d = make_go("dyn", {x, 1.0f, 0.0f}, kDynLayer);
                add_box(d, {1.0f, 1.0f});
                out_dyn = add_body(d, 0);
                return d;
            };
            Rigidbody2D *da, *db, *dc, *dd, *de, *df;
            Rigidbody2D *fa_rb, *fb_rb, *fc_rb, *fd_rb, *fe_rb, *ff_rb;
            GameObject *fa, *fb, *fc, *fd, *fe, *ff;
            GameObject* go_a = make_pair("fa", 0.0f, false, da, fa, fa_rb);
            GameObject* go_b = make_pair("fb", 10.0f, true, db, fb, fb_rb);
            GameObject* go_c = make_pair("fc", 20.0f, true, dc, fc, fc_rb);
            GameObject* go_d = make_pair("fd", 30.0f, false, dd, fd, fd_rb);
            GameObject* go_e = make_pair("fe", 40.0f, false, de, fe, fe_rb);
            GameObject* go_f = make_pair("ff", 50.0f, false, df, ff, ff_rb);

            // Let all 6 settle naturally and sleep.
            steps(80);
            expect(!da->body->IsAwake() && !db->body->IsAwake() && !dc->body->IsAwake() &&
                       !dd->body->IsAwake() && !de->body->IsAwake() && !df->body->IsAwake(),
                   "33d: all 6 settled dynamic boxes are asleep on their static floors");
            const float y0 = body_pose(da).y;

            fa->transform()->set_position({0.0f, -10.0f, 0.0f});          // static own_body move
            fb->transform()->set_position({10.0f, -10.0f, 0.0f});         // static Rigidbody2D Transform move
            set_body_position(fc_rb, {20.0f, -10.0f});                    // static Rigidbody2D set_body_position
            set_scale(fd, {1.0f, 0.2f, 1.0f});                            // static Transform-driven scale rebuild
            fe->layer = kOtherLayer;                                      // static gameObject.layer change
            bump_layer_generation();

            steps(5);
            expect(da->body->IsAwake() && body_pose(da).y < y0 - 0.01f,
                   "33d: moving static own_body collider wakes sleeping dynamic body");
            expect(db->body->IsAwake() && body_pose(db).y < y0 - 0.01f,
                   "33d: moving static Rigidbody2D via Transform wakes sleeping dynamic body");
            expect(dc->body->IsAwake() && body_pose(dc).y < y0 - 0.01f,
                   "33d: moving static Rigidbody2D via set_body_position wakes sleeping dynamic body");
            expect(dd->body->IsAwake() && body_pose(dd).y < y0 - 0.01f,
                   "33d: scaling static collider wakes sleeping dynamic body");
            expect(de->body->IsAwake() && body_pose(de).y < y0 - 0.01f,
                   "33d: changing static collider layer wakes sleeping dynamic body");
            expect(!df->body->IsAwake(), "33d: untouched 6th body remains asleep before layer_matrix_changed");

            settings().layer_collision[kDynLayer] &= ~(1u << kFloorLayer);
            settings().layer_collision[kFloorLayer] &= ~(1u << kDynLayer);
            layer_matrix_changed();
            steps(5);
            expect(df->body->IsAwake() && body_pose(df).y < y0 - 0.01f,
                   "33d: layer_matrix_changed wakes sleeping dynamic body");

            destroy(go_f); destroy(ff);
            destroy(go_e); destroy(fe);
            destroy(go_d); destroy(fd);
            destroy(go_c); destroy(fc);
            destroy(go_b); destroy(fb);
            destroy(go_a); destroy(fa);
        }

        // 33e. Multi-fixture internal seam suppression when queriesStartInColliders == false, plus
        //      GetRayIntersection trigger, XY-plane (|d.z| <= 1e-6), and infinite-distance fraction fixes.
        {
            begin();
            settings().gravity = {0, 0};

            // Vertical CapsuleCollider2D at (0, 0), size (1, 3): 3 fixtures (box + 2 end circles).
            GameObject* cap_go = make_go("seam_cap", {0.0f, 0.0f, 0.0f});
            auto* cap = new Collider2D(ClassID::CapsuleCollider2D);
            cap->size = {1.0f, 3.0f};
            cap->direction = 0;
            cap_go->add_component(cap);
            mark_dirty();

            // Concave L-shaped PolygonCollider2D at (10, 0): decomposed into 2 convex fixtures.
            GameObject* poly_go = make_go("seam_poly", {10.0f, 0.0f, 0.0f});
            auto* poly = new Collider2D(ClassID::PolygonCollider2D);
            poly->paths = {{{0, 0}, {2, 0}, {2, 1}, {1, 1}, {1, 2}, {0, 2}}};
            poly_go->add_component(poly);
            mark_dirty();

            // Distant box beyond the capsule to verify valid exterior hits are still returned.
            GameObject* beyond_go = make_go("seam_beyond", {0.0f, 5.0f, 0.0f});
            Collider2D* beyond = add_box(beyond_go, {2.0f, 1.0f});

            // GetRayIntersection solid & trigger targets at z = 0.
            GameObject* ri_solid_go = make_go("ri_solid", {50.0f, 0.0f, 0.0f});
            Collider2D* ri_solid = add_box(ri_solid_go, {2.0f, 2.0f}, false);
            GameObject* ri_trig_go = make_go("ri_trig", {55.0f, 0.0f, 0.0f});
            Collider2D* ri_trig = add_box(ri_trig_go, {2.0f, 2.0f}, true);

            steps(1);
            ContactFilter all;
            settings().queries_start_in_colliders = false;

            auto cap_rays = raycast({0.0f, 0.0f}, {0.0f, 1.0f}, 3.0f, all);
            Hit cap_first{};
            const bool cap_first_hit = raycast_first({0.0f, 0.0f}, {0.0f, 1.0f}, 3.0f, all, cap_first);
            auto cap_sc = shape_cast(0, {0.0f, 0.0f}, {0.1f, 0.1f}, 0.0f, 0, {0.0f, 1.0f}, 3.0f, all);
            expect(cap_rays.empty() && !cap_first_hit && cap_sc.empty(),
                   "33e: CapsuleCollider2D internal seams suppressed for raycast/raycast_first/shape_cast when queriesStartInColliders=false");

            Hit beyond_hit{};
            expect(raycast_first({0.0f, 0.0f}, {0.0f, 1.0f}, 10.0f, all, beyond_hit) && beyond_hit.collider == beyond,
                   "33e: raycast starting inside capsule still hits exterior collider beyond it");

            auto poly_rays = raycast({10.5f, 0.5f}, {0.0f, 1.0f}, 2.0f, all);
            Hit poly_first{};
            const bool poly_first_hit = raycast_first({10.5f, 0.5f}, {0.0f, 1.0f}, 2.0f, all, poly_first);
            auto poly_sc = shape_cast(0, {10.5f, 0.5f}, {0.1f, 0.1f}, 0.0f, 0, {0.0f, 1.0f}, 2.0f, all);
            expect(poly_rays.empty() && !poly_first_hit && poly_sc.empty(),
                   "33e: PolygonCollider2D internal seams suppressed for raycast/raycast_first/shape_cast when queriesStartInColliders=false");
            settings().queries_start_in_colliders = true;

            // GetRayIntersection tests.
            settings().queries_hit_triggers = true;
            auto ri_t_on = ray_intersection({55.0f, 0.0f, -5.0f}, {0.0f, 0.0f, 1.0f}, 20.0f, -1);
            settings().queries_hit_triggers = false;
            auto ri_t_off = ray_intersection({55.0f, 0.0f, -5.0f}, {0.0f, 0.0f, 1.0f}, 20.0f, -1);
            settings().queries_hit_triggers = true;
            expect(ri_t_on.size() == 1 && ri_t_on[0].collider == ri_trig && ri_t_off.empty(),
                   "33e: GetRayIntersection respects queriesHitTriggers");

            auto ri_xy0 = ray_intersection({50.0f, 0.0f, 0.0f}, {1.0f, 0.0f, 0.0f}, 10.0f, -1);
            auto ri_xym5 = ray_intersection({50.0f, 0.0f, -5.0f}, {1.0f, 0.0f, 0.0f}, 10.0f, -1);
            expect(ri_xy0.empty() && ri_xym5.empty(),
                   "33e: GetRayIntersection returns no hit for XY-parallel ray (|d.z| <= 1e-6)");

            auto ri_inf = ray_intersection({50.0f, 0.0f, -5.0f}, {0.0f, 0.0f, 1.0f},
                                           std::numeric_limits<float>::infinity(), -1);
            auto ri_fin = ray_intersection({50.0f, 0.0f, -5.0f}, {0.0f, 0.0f, 1.0f}, 20.0f, -1);
            expect(ri_inf.size() == 1 && ri_inf[0].collider == ri_solid &&
                       near_f(ri_inf[0].distance, 5.0f) && near_f(ri_inf[0].fraction, 5.0f),
                   "33e: GetRayIntersection with +inf distance sets fraction = t (matching Unity 6000.3)");
            expect(ri_fin.size() == 1 && ri_fin[0].collider == ri_solid &&
                       near_f(ri_fin[0].distance, 5.0f) && near_f(ri_fin[0].fraction, 0.25f),
                   "33e: GetRayIntersection with finite distance sets fraction = t / distance");

            destroy(ri_trig_go);
            destroy(ri_solid_go);
            destroy(beyond_go);
            destroy(poly_go);
            destroy(cap_go);
        }
    }

    // 34. Step sleep-skip / g_saved_bodies pruning / zero-velocity Extrapolate skip, and stateless trigger bucket-skip.
    {
        auto near_f = [](float a, float b, float tol = 1e-4f) { return std::fabs(a - b) <= tol; };

        // 34a. Sleep skip in step() g_saved_bodies prep/post & write_pose() + zero-velocity Extrapolate skip:
        //      exact pose, interpolation, reset, wakeup (Transform pos/rot, parent scale, reparent, simulated,
        //      bodyType, ApplyImpulse), parent-child, FreezePositionX, FreezeRotation, held+MovePosition,
        //      MovePosition/MoveRotation, body_pose_dirty+Sleep, and sub-tolerance parity against uncached.
        {
            struct SleepSnapshot {
                int step;
                std::vector<Vector3> positions;
                std::vector<float> angles;
                std::vector<bool> awake;
            };
            auto run_sleep_scenario = [&](bool cache_enabled, uint64_t& steady_writes,
                                          uint64_t& steady_saved) -> std::vector<SleepSnapshot> {
                begin();
                set_substep_cache_enabled_for_test(cache_enabled);
                settings().gravity = {0.0f, -9.81f};
                std::vector<GameObject*> cleanup;
                auto track = [&](GameObject* go) {
                    cleanup.push_back(go);
                    return go;
                };

                // Static floor for settled boxes.
                GameObject* floor_go = track(make_go("s34_floor", {0.0f, 0.0f, 0.0f}));
                add_box(floor_go, {240.0f, 1.0f});

                std::vector<GameObject*> tracked_gos;
                std::vector<Rigidbody2D*> tracked_rbs;
                auto add_tracked = [&](GameObject* go, Rigidbody2D* rb) {
                    tracked_gos.push_back(go);
                    tracked_rbs.push_back(rb);
                };

                // 0..11: 12 unconstrained dynamic boxes that settle and sleep (mix of interpolation 0, 1, 2).
                for (int i = 0; i < 12; i++) {
                    GameObject* g = track(make_go("s34_box", {-40.0f + i * 3.0f, 1.05f, 0.0f}));
                    add_box(g, {1.0f, 1.0f});
                    Rigidbody2D* rb = add_body(g, 0);
                    rb->interpolation = i % 3;  // 0 None, 1 Interpolate, 2 Extrapolate
                    add_tracked(g, rb);
                }

                // 12: StartAsleep body floating with gravityScale=0.
                GameObject* start_asleep_go = track(make_go("s34_start_asleep", {10.0f, 5.0f, 0.0f}));
                add_box(start_asleep_go, {1.0f, 1.0f});
                Rigidbody2D* start_asleep_rb = add_body(start_asleep_go, 0);
                start_asleep_rb->gravity_scale = 0.0f;
                start_asleep_rb->sleep_mode = 2;  // StartAsleep
                add_tracked(start_asleep_go, start_asleep_rb);

                // 13: Sleeping body under a non-uniformly scaled static parent.
                GameObject* nu_parent = track(make_go("s34_nu_parent", {15.0f, 0.0f, 0.0f}));
                set_scale(nu_parent, {2.0f, 1.0f, 1.0f});
                GameObject* nu_child = track(make_go("s34_nu_child", {0.0f, 1.05f, 0.0f}));
                nu_child->transform()->set_parent(nu_parent->transform(), false);
                add_box(nu_child, {1.0f, 1.0f});
                Rigidbody2D* nu_rb = add_body(nu_child, 0);
                add_tracked(nu_child, nu_rb);

                // 14 & 15: Moving parent Kinematic Rigidbody2D with sleeping Extrapolate child (tests both step() and
                //          interpolate() parent-child world-pose preservation).
                GameObject* mov_parent = track(make_go("s34_mov_parent", {25.0f, 8.0f, 0.0f}));
                add_box(mov_parent, {1.0f, 1.0f});
                Rigidbody2D* mov_parent_rb = add_body(mov_parent, 1);  // Kinematic
                mov_parent_rb->gravity_scale = 0.0f;
                mov_parent_rb->interpolation = 1;  // Interpolate
                add_tracked(mov_parent, mov_parent_rb);

                GameObject* sleep_child = track(make_go("s34_sleep_child", {30.0f, 8.0f, 0.0f}));
                sleep_child->transform()->set_parent(mov_parent->transform(), true);
                add_box(sleep_child, {1.0f, 1.0f});
                Rigidbody2D* sleep_child_rb = add_body(sleep_child, 0);
                sleep_child_rb->gravity_scale = 0.0f;
                sleep_child_rb->interpolation = 2;  // Extrapolate with zero velocity
                sleep_child_rb->sleep_mode = 2;     // StartAsleep
                add_tracked(sleep_child, sleep_child_rb);

                // 16 & 17: Sleeping body with FreezePositionX (constraints=1) hit by an awake projectile.
                GameObject* frozen_go = track(make_go("s34_frozen_x", {45.0f, 5.0f, 0.0f}));
                add_box(frozen_go, {1.0f, 1.0f});
                Rigidbody2D* frozen_rb = add_body(frozen_go, 0);
                frozen_rb->gravity_scale = 0.0f;
                frozen_rb->constraints = 1;  // FreezePositionX
                frozen_rb->sleep_mode = 2;   // StartAsleep
                add_tracked(frozen_go, frozen_rb);

                GameObject* hitter_go = track(make_go("s34_hitter", {41.0f, 5.0f, 0.0f}));
                add_box(hitter_go, {1.0f, 1.0f});
                Rigidbody2D* hitter_rb = add_body(hitter_go, 0);
                hitter_rb->gravity_scale = 0.0f;
                add_tracked(hitter_go, hitter_rb);

                // 18: Body for body_pose_dirty + Sleep(), MovePosition, and MoveRotation while asleep.
                GameObject* dirty_sleep_go = track(make_go("s34_dirty_sleep", {60.0f, 5.0f, 0.0f}));
                add_box(dirty_sleep_go, {1.0f, 1.0f});
                Rigidbody2D* dirty_sleep_rb = add_body(dirty_sleep_go, 0);
                dirty_sleep_rb->gravity_scale = 0.0f;
                dirty_sleep_rb->sleep_mode = 2;  // StartAsleep
                add_tracked(dirty_sleep_go, dirty_sleep_rb);

                // 19: Body for Interpolate wakeup + direct Simulate without reset_interpolation().
                GameObject* interp_wake_go = track(make_go("s34_interp_wake", {70.0f, 5.0f, 0.0f}));
                add_box(interp_wake_go, {1.0f, 1.0f});
                Rigidbody2D* interp_wake_rb = add_body(interp_wake_go, 0);
                interp_wake_rb->gravity_scale = 0.0f;
                interp_wake_rb->interpolation = 1;  // Interpolate
                add_tracked(interp_wake_go, interp_wake_rb);

                // 20: Body for Extrapolate velocity-while-asleep before frame_update.
                GameObject* extrap_sleep_go = track(make_go("s34_extrap_sleep", {80.0f, 5.0f, 0.0f}));
                add_box(extrap_sleep_go, {1.0f, 1.0f});
                Rigidbody2D* extrap_sleep_rb = add_body(extrap_sleep_go, 0);
                extrap_sleep_rb->gravity_scale = 0.0f;
                extrap_sleep_rb->interpolation = 2;  // Extrapolate
                extrap_sleep_rb->sleep_mode = 2;     // StartAsleep
                add_tracked(extrap_sleep_go, extrap_sleep_rb);

                // 21: FreezeRotation (constraints=4) body (starts asleep, later hit off-center by impulse/velocity).
                GameObject* frot_go = track(make_go("s34_freeze_rot", {90.0f, 5.0f, 0.0f}));
                add_box(frot_go, {2.0f, 1.0f});
                Rigidbody2D* frot_rb = add_body(frot_go, 0);
                frot_rb->gravity_scale = 0.0f;
                frot_rb->constraints = 4;  // FreezeRotation
                frot_rb->sleep_mode = 2;   // StartAsleep
                add_tracked(frot_go, frot_rb);

                // 22: Held body on layer 4 (excluded by simulationLayers while holding a pending MovePosition).
                GameObject* held_go = track(make_go("s34_held", {100.0f, 5.0f, 0.0f}, 4));
                add_box(held_go, {1.0f, 1.0f});
                Rigidbody2D* held_rb = add_body(held_go, 0);
                held_rb->gravity_scale = 0.0f;
                held_rb->sleep_mode = 2;  // StartAsleep
                add_tracked(held_go, held_rb);

                // 23..28: Wakeup suite (Transform pos, Transform rot, parent scale, reparent, simulated+bodyType, ApplyImpulse).
                GameObject* w_pos_go = track(make_go("s34_w_pos", {-55.0f, 5.0f, 0.0f}));
                add_box(w_pos_go, {1.0f, 1.0f});
                Rigidbody2D* w_pos_rb = add_body(w_pos_go, 0);
                w_pos_rb->gravity_scale = 0.0f;
                w_pos_rb->sleep_mode = 2;
                add_tracked(w_pos_go, w_pos_rb);

                GameObject* w_rot_go = track(make_go("s34_w_rot", {-60.0f, 5.0f, 0.0f}));
                add_box(w_rot_go, {1.0f, 1.0f});
                Rigidbody2D* w_rot_rb = add_body(w_rot_go, 0);
                w_rot_rb->gravity_scale = 0.0f;
                w_rot_rb->sleep_mode = 2;
                add_tracked(w_rot_go, w_rot_rb);

                GameObject* w_scale_parent = track(make_go("s34_w_scale_p", {-65.0f, 5.0f, 0.0f}));
                GameObject* w_scale_go = track(make_go("s34_w_scale", {0.0f, 0.0f, 0.0f}));
                w_scale_go->transform()->set_parent(w_scale_parent->transform(), false);
                add_box(w_scale_go, {1.0f, 1.0f});
                Rigidbody2D* w_scale_rb = add_body(w_scale_go, 0);
                w_scale_rb->gravity_scale = 0.0f;
                w_scale_rb->sleep_mode = 2;
                add_tracked(w_scale_go, w_scale_rb);

                GameObject* w_reparent_dst = track(make_go("s34_w_rep_dst", {-72.0f, 8.0f, 0.0f}));
                GameObject* w_reparent_go = track(make_go("s34_w_rep", {-70.0f, 5.0f, 0.0f}));
                add_box(w_reparent_go, {1.0f, 1.0f});
                Rigidbody2D* w_reparent_rb = add_body(w_reparent_go, 0);
                w_reparent_rb->gravity_scale = 0.0f;
                w_reparent_rb->sleep_mode = 2;
                add_tracked(w_reparent_go, w_reparent_rb);

                GameObject* w_sim_go = track(make_go("s34_w_sim", {-80.0f, 5.0f, 0.0f}));
                add_box(w_sim_go, {1.0f, 1.0f});
                Rigidbody2D* w_sim_rb = add_body(w_sim_go, 0);
                w_sim_rb->gravity_scale = 0.0f;
                w_sim_rb->sleep_mode = 2;
                add_tracked(w_sim_go, w_sim_rb);

                GameObject* w_imp_go = track(make_go("s34_w_imp", {-90.0f, 5.0f, 0.0f}));
                add_box(w_imp_go, {1.0f, 1.0f});
                Rigidbody2D* w_imp_rb = add_body(w_imp_go, 0);
                w_imp_rb->gravity_scale = 0.0f;
                w_imp_rb->sleep_mode = 2;
                add_tracked(w_imp_go, w_imp_rb);

                std::vector<SleepSnapshot> snaps;
                double sim_t = 0.0;
                auto snap = [&](int step_id) {
                    SleepSnapshot s;
                    s.step = step_id;
                    for (size_t i = 0; i < tracked_gos.size(); i++) {
                        s.positions.push_back(tracked_gos[i]->transform()->position());
                        s.angles.push_back(transform_pose(tracked_gos[i]->transform()).angle);
                        s.awake.push_back(tracked_rbs[i]->body && tracked_rbs[i]->body->IsAwake());
                    }
                    snaps.push_back(std::move(s));
                };

                // 1. Settle all sleepers naturally (80 steps).
                for (int i = 0; i < 80; i++) {
                    reset_interpolation();
                    fixed_update(0.02f, sim_t);
                    sim_t += 0.02;
                }
                snap(1);

                // Put floating bodies asleep and run one settle step so transforms & pose_written_version are synced.
                hitter_rb->body->SetAwake(false);
                interp_wake_rb->body->SetAwake(false);
                mov_parent_rb->body->SetAwake(false);
                reset_interpolation();
                fixed_update(0.02f, sim_t);
                sim_t += 0.02;

                // Measure 5 steady-state steps where ALL bodies are asleep (including Extrapolate bodies!):
                // write_pose_calls_for_test() counts BOTH step() and reset_interpolation() writes.
                const uint64_t writes_before = write_pose_calls_for_test();
                const uint64_t saved_before = step_saved_bodies_for_test();
                for (int i = 0; i < 5; i++) {
                    reset_interpolation();
                    fixed_update(0.02f, sim_t);
                    frame_update(0.01f, sim_t + 0.01);
                    sim_t += 0.02;
                }
                reset_interpolation();
                steady_writes = write_pose_calls_for_test() - writes_before;
                steady_saved = step_saved_bodies_for_test() - saved_before;
                snap(2);

                // 2. Move parent Kinematic Rigidbody2D while sleep_child_rb (Extrapolate, v=0) is asleep:
                //    child must keep world pos (30, 8) both after step() and during frame_update() interpolation!
                set_body_velocity(mov_parent_rb, {5.0f, 0.0f});
                for (int i = 0; i < 3; i++) {
                    reset_interpolation();
                    fixed_update(0.02f, sim_t);
                    frame_update(0.01f, sim_t + 0.01);
                    sim_t += 0.02;
                }
                snap(3);
                reset_interpolation();
                set_body_velocity(mov_parent_rb, {0.0f, 0.0f});

                // 3. Fire hitter into sleeping FreezePositionX body: frozen_rb must wake/collide yet keep X == 45.
                set_body_velocity(hitter_rb, {25.0f, 0.0f});
                for (int i = 0; i < 12; i++) {
                    reset_interpolation();
                    fixed_update(0.02f, sim_t);
                    sim_t += 0.02;
                }
                snap(4);

                // 4. set_body_position + immediate Sleep() -> body_pose_dirty must still write Transform on step().
                set_body_position(dirty_sleep_rb, {63.5f, 6.25f});
                dirty_sleep_rb->body->SetAwake(false);
                reset_interpolation();
                fixed_update(0.02f, sim_t);
                sim_t += 0.02;
                snap(5);

                // 5. MovePosition AND MoveRotation on sleeping body: must wake and reach target pose in one step.
                dirty_sleep_rb->body->SetAwake(false);
                dirty_sleep_rb->move_position = true;
                dirty_sleep_rb->move_target = {67.0f, 7.0f};
                dirty_sleep_rb->move_rotation = true;
                dirty_sleep_rb->move_angle = 0.75f;  // radians
                note_move(dirty_sleep_rb, true, true);
                reset_interpolation();
                fixed_update(0.02f, sim_t);
                sim_t += 0.02;
                snap(6);

                // 6. Interpolate wakeup + sleeping frame_update + direct Simulate without reset_interpolation().
                set_body_velocity(interp_wake_rb, {10.0f, 0.0f});
                reset_interpolation();
                fixed_update(0.02f, sim_t);
                frame_update(0.01f, sim_t + 0.01);
                snap(7);
                sim_t += 0.02;
                interp_wake_rb->body->SetAwake(false);
                simulate(0.02f);
                snap(8);
                frame_update(0.01f, sim_t + 0.01);
                snap(9);
                reset_interpolation();
                set_body_velocity(interp_wake_rb, {10.0f, 0.0f});
                fixed_update(0.02f, sim_t);
                frame_update(0.01f, sim_t + 0.01);
                snap(10);
                sim_t += 0.02;

                // 7. Extrapolate body: asleep during fixed_update, then velocity set before frame_update.
                reset_interpolation();
                fixed_update(0.02f, sim_t);
                set_body_velocity(extrap_sleep_rb, {10.0f, 0.0f});
                frame_update(0.01f, sim_t + 0.01);
                snap(11);
                reset_interpolation();
                snap(12);

                // 8. Sub-tolerance Transform edit (5e-6) on sleeping body snaps back identically to uncached.
                const Vector3 before_sub = start_asleep_go->transform()->position();
                start_asleep_go->transform()->set_position({before_sub.x + 5e-6f, before_sub.y, before_sub.z});
                fixed_update(0.02f, sim_t);
                sim_t += 0.02;
                snap(13);

                // 9. FreezeRotation (constraints=4): apply angular velocity & off-center impulse; rotation stays 0.
                frot_rb->body->ApplyAngularImpulse(50.0f, true);
                frot_rb->body->ApplyLinearImpulse({0.0f, 5.0f}, {90.8f, 5.0f}, true);
                fixed_update(0.02f, sim_t);
                sim_t += 0.02;
                snap(14);

                // 10. Held body (simulationLayers excludes layer 4) with pending MovePosition:
                //     excluded step holds body still and carries MovePosition to the next step simulating layer 4.
                held_rb->move_position = true;
                held_rb->move_target = {104.0f, 6.0f};
                note_move(held_rb, true, false);
                simulate(0.02f, ~(1u << 4));
                snap(15);
                simulate(0.02f, 0xffffffffu);
                snap(16);

                // 11. Wakeup suite on sleeping bodies:
                //     Transform.position, Transform.rotation, parent scale, reparent, simulated toggle, bodyType switch,
                //     and ApplyLinearImpulseToCenter.
                w_pos_go->transform()->set_position({-53.0f, 5.0f, 0.0f});
                w_rot_go->transform()->set_rotation({0.0f, 0.0f, std::sin(0.25f), std::cos(0.25f)});
                set_scale(w_scale_parent, {1.5f, 1.5f, 1.0f});
                w_reparent_go->transform()->set_parent(w_reparent_dst->transform(), false);
                w_sim_rb->simulated = false;
                body_changed(w_sim_rb);
                w_imp_rb->body->ApplyLinearImpulseToCenter({5.0f, 0.0f}, true);
                fixed_update(0.02f, sim_t);
                sim_t += 0.02;
                snap(17);

                // Re-enable simulated, switch bodyType Static -> Dynamic with gravity enabled so it falls.
                w_sim_rb->simulated = true;
                w_sim_rb->body_type = 2;  // Static
                body_changed(w_sim_rb);
                fixed_update(0.02f, sim_t);
                sim_t += 0.02;
                w_sim_rb->body_type = 0;  // Dynamic
                w_sim_rb->gravity_scale = 1.0f;
                body_changed(w_sim_rb);
                w_sim_rb->body->SetAwake(true);
                fixed_update(0.02f, sim_t);
                sim_t += 0.02;
                snap(18);

                for (size_t i = cleanup.size(); i-- > 0;) destroy(cleanup[i]);
                return snaps;
            };

            uint64_t ref_writes = 0, ref_saved = 0, opt_writes = 0, opt_saved = 0;
            const auto ref = run_sleep_scenario(false, ref_writes, ref_saved);
            const auto opt = run_sleep_scenario(true, opt_writes, opt_saved);
            bool exact = ref.size() == opt.size();
            for (size_t s = 0; exact && s < ref.size(); s++) {
                if (ref[s].step != opt[s].step || ref[s].positions.size() != opt[s].positions.size() ||
                    ref[s].awake != opt[s].awake) {
                    exact = false;
                    break;
                }
                for (size_t i = 0; i < ref[s].positions.size(); i++) {
                    if (std::fabs(ref[s].positions[i].x - opt[s].positions[i].x) > 1e-6f ||
                        std::fabs(ref[s].positions[i].y - opt[s].positions[i].y) > 1e-6f ||
                        std::fabs(ref[s].angles[i] - opt[s].angles[i]) > 1e-6f) {
                        exact = false;
                        break;
                    }
                }
            }
            expect(exact, "34a: sleep skip, g_saved_bodies pruning & zero-vel Extrapolate skip match uncached state");
            expect(opt_writes == 0 && ref_writes > 0,
                   "34a: steady-state sleeping bodies (incl. Extrapolate) perform 0 write_pose() calls under cache");
            expect(opt_saved == 5,  // only frozen_rb (constraints=1) x 5 steps
                   "34a: g_saved_bodies only saves bodies needing post-step restoration");
            // Direct semantic spot-checks:
            expect(opt.size() >= 18 && opt[2].positions[14].x > 25.2f && near_f(opt[2].positions[15].x, 30.0f, 1e-4f),
                   "34a: sleeping Extrapolate child under moving Interpolate parent keeps its world pose");
            expect(opt.size() >= 18 && near_f(opt[3].positions[16].x, 45.0f, 1e-4f),
                   "34a: sleeping FreezePositionX body woken by collision still clamps X");
            expect(opt.size() >= 18 && near_f(opt[4].positions[18].x, 63.5f, 1e-4f) &&
                       near_f(opt[4].positions[18].y, 6.25f, 1e-4f),
                   "34a: set_body_position + Sleep() still writes Transform on next step");
            expect(opt.size() >= 18 && near_f(opt[5].positions[18].x, 67.0f, 1e-3f) &&
                       near_f(opt[5].positions[18].y, 7.0f, 1e-3f) && near_f(opt[5].angles[18], 0.75f, 1e-3f),
                   "34a: MovePosition + MoveRotation wake sleeping body and reach target pose");
            expect(opt.size() >= 18 && near_f(opt[7].positions[19].x, opt[8].positions[19].x, 1e-5f),
                   "34a: sleeping Interpolate body does not replay prior step interpolation");
            expect(opt.size() >= 18 && opt[10].positions[20].x > 80.05f && near_f(opt[11].positions[20].x, 80.0f, 1e-4f),
                   "34a: sleeping Extrapolate body still extrapolates on velocity set before frame_update and resets");
            expect(opt.size() >= 18 && near_f(opt[13].angles[21], 0.0f, 1e-5f) && opt[13].positions[21].y > 5.05f,
                   "34a: FreezeRotation (constraints=4) translates on off-center impulse while keeping angle 0");
            expect(opt.size() >= 18 && near_f(opt[14].positions[22].x, 100.0f, 1e-5f) &&
                       near_f(opt[15].positions[22].x, 104.0f, 1e-3f) && near_f(opt[15].positions[22].y, 6.0f, 1e-3f),
                   "34a: held body stays still on excluded layer and executes carried MovePosition when layer simulates");
            expect(opt.size() >= 18 && opt[16].awake[23] && near_f(opt[16].positions[23].x, -53.0f, 1e-4f) &&
                       opt[16].awake[24] && near_f(opt[16].angles[24], 0.5f, 1e-4f) && opt[16].awake[25] &&
                       opt[16].awake[26] && near_f(opt[16].positions[26].x, -142.0f, 1e-4f) &&
                       opt[16].awake[28] && opt[16].positions[28].x > -89.95f && opt[17].positions[27].y < 5.0f,
                   "34a: wakeups via Transform pos/rot, parent scale, reparent, simulated/bodyType, and ApplyImpulse");
        }

        // 34b. Stateless trigger bucket-skip: when all dirty queries exceed kLinearScanThreshold (>128 candidates),
        //      find_trigger_pairs skips building flat AABB buckets and goes straight to QueryAABB with exact parity.
        {
            struct StepRecord {
                int step;
                EventKind kind;
                int32_t a, b;
            };
            auto run_bucket_skip = [&](bool cache_enabled, uint64_t& tree_only_buckets,
                                       uint64_t& linear_buckets) -> std::vector<StepRecord> {
                begin();
                set_substep_cache_enabled_for_test(cache_enabled);
                settings().gravity = {0.0f, 0.0f};
                std::vector<GameObject*> cleanup;
                auto track = [&](GameObject* go) {
                    cleanup.push_back(go);
                    return go;
                };

                int32_t next_id = 3450001;
                // 140 bulk static walls on layer 8 (> kLinearScanThreshold = 128).
                for (int i = 0; i < 140; i++) {
                    GameObject* w = track(make_go("s34b_wall", {float(i) * 3.0f, 0.0f, 0.0f}, 8));
                    Collider2D* wc = add_box(w, {1.0f, 1.0f}, false);
                    set_instance_id(wc, next_id++);
                }
                // 6 static trigger zones on layer 5 (<= kLinearScanThreshold).
                for (int i = 0; i < 6; i++) {
                    GameObject* z = track(make_go("s34b_zone", {float(i) * 2.0f, 20.0f, 0.0f}, 5));
                    Collider2D* zc = add_box(z, {1.5f, 1.5f}, true);
                    set_instance_id(zc, next_id++);
                }
                // Moving trigger on layer 8 (tree-query fallback path).
                GameObject* tree_t_go = track(make_go("s34b_tree_t", {-2.0f, 0.0f, 0.0f}, 8));
                Collider2D* tree_t = add_box(tree_t_go, {1.5f, 1.5f}, true);
                Rigidbody2D* tree_rb = add_body(tree_t_go, 1);
                set_instance_id(tree_t, next_id++);

                // Moving solid on layer 5 (linear-scan path).
                GameObject* lin_s_go = track(make_go("s34b_lin_s", {-2.0f, 20.0f, 0.0f}, 5));
                Collider2D* lin_s = add_box(lin_s_go, {1.0f, 1.0f}, false);
                Rigidbody2D* lin_rb = add_body(lin_s_go, 1);
                set_instance_id(lin_s, next_id++);

                // Isolate layers 8 and 5 so layer 8 only sees layer 8 (>128) and layer 5 only sees layer 5 (6).
                settings().layer_collision[8] = (1u << 8);
                settings().layer_collision[5] = (1u << 5);
                layer_matrix_changed();

                std::vector<StepRecord> log;
                int step_num = 0;
                auto do_step = [&]() {
                    step_num++;
                    g_seen.clear();
                    fixed_update(0.02f);
                    for (const Event& e : g_seen) log.push_back({step_num, e.kind, e.collider_a, e.collider_b});
                };

                // Settle initial cache.
                do_step();
                do_step();

                // Phase 1: ONLY tree_rb moves (layer 8, >128 candidates) -> 0 flat bucket builds!
                set_body_velocity(tree_rb, {50.0f, 0.0f});
                const uint64_t b0 = trigger_bucket_builds_for_test();
                for (int i = 0; i < 6; i++) do_step();
                tree_only_buckets = trigger_bucket_builds_for_test() - b0;
                set_body_velocity(tree_rb, {0.0f, 0.0f});

                // Phase 2: lin_rb moves (layer 5, <=128 candidates) -> linear scan builds buckets.
                set_body_velocity(lin_rb, {50.0f, 0.0f});
                const uint64_t b1 = trigger_bucket_builds_for_test();
                for (int i = 0; i < 6; i++) do_step();
                linear_buckets = trigger_bucket_builds_for_test() - b1;

                for (size_t i = cleanup.size(); i-- > 0;) destroy(cleanup[i]);
                return log;
            };

            uint64_t ref_tree_b = 0, ref_lin_b = 0, opt_tree_b = 0, opt_lin_b = 0;
            const auto ref = run_bucket_skip(false, ref_tree_b, ref_lin_b);
            const auto opt = run_bucket_skip(true, opt_tree_b, opt_lin_b);
            bool identical = ref.size() == opt.size();
            for (size_t i = 0; identical && i < ref.size(); i++) {
                if (ref[i].step != opt[i].step || ref[i].kind != opt[i].kind || ref[i].a != opt[i].a ||
                    ref[i].b != opt[i].b) {
                    identical = false;
                }
            }
            expect(!ref.empty() && identical,
                   "34b: stateless trigger bucket-skip matches full scan event-for-event");
            expect(opt_tree_b == 0 && opt_lin_b == 6,
                   "34b: >128 tree-query fallback skips AABB bucket packing while <=128 linear scan packs buckets");
        }
    }

    // 35. Unity 2020 direct/array Physics2D / Rigidbody2D / Collider2D / Box/Circle/PolygonCollider2D icalls.
    {
        begin();
        settings().gravity = {0.0f, -10.0f};
        auto near_f = [](float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; };
        auto resolve = [](const char* name) {
            void* p = icalls::registered_for_test(name);
            if (!p) std::printf("FAIL: missing icall %s\n", name);
            return p;
        };
        auto box_get_size = reinterpret_cast<void (*)(Il2CppObject*, Vector2*)>(
            resolve("UnityEngine.BoxCollider2D::get_size_Injected(UnityEngine.Vector2&)"));
        auto box_set_size = reinterpret_cast<void (*)(Il2CppObject*, Vector2*)>(
            resolve("UnityEngine.BoxCollider2D::set_size_Injected(UnityEngine.Vector2&)"));
        auto circle_get_radius = reinterpret_cast<float (*)(Il2CppObject*)>(
            resolve("UnityEngine.CircleCollider2D::get_radius()"));
        auto col_get_bounds = reinterpret_cast<void (*)(Il2CppObject*, Vector3*)>(
            resolve("UnityEngine.Collider2D::get_bounds_Injected(UnityEngine.Bounds&)"));
        auto col_get_trigger = reinterpret_cast<bool (*)(Il2CppObject*)>(
            resolve("UnityEngine.Collider2D::get_isTrigger()"));
        auto col_set_trigger = reinterpret_cast<void (*)(Il2CppObject*, bool)>(
            resolve("UnityEngine.Collider2D::set_isTrigger(System.Boolean)"));
        auto col_get_offset = reinterpret_cast<void (*)(Il2CppObject*, Vector2*)>(
            resolve("UnityEngine.Collider2D::get_offset_Injected(UnityEngine.Vector2&)"));
        auto col_set_offset = reinterpret_cast<void (*)(Il2CppObject*, Vector2*)>(
            resolve("UnityEngine.Collider2D::set_offset_Injected(UnityEngine.Vector2&)"));
        auto col_get_mat = reinterpret_cast<Il2CppObject* (*)(Il2CppObject*)>(
            resolve("UnityEngine.Collider2D::get_sharedMaterial()"));
        auto col_set_mat = reinterpret_cast<void (*)(Il2CppObject*, Il2CppObject*)>(
            resolve("UnityEngine.Collider2D::set_sharedMaterial(UnityEngine.PhysicsMaterial2D)"));
        auto raycast_all = reinterpret_cast<Il2CppArray* (*)(int32_t*, Vector2*, Vector2*, float, ContactFilter*)>(
            resolve("UnityEngine.Physics2D::RaycastAll_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&)"));
        auto poly_get_count = reinterpret_cast<int32_t (*)(Il2CppObject*)>(
            resolve("UnityEngine.PolygonCollider2D::get_pathCount()"));
        auto poly_get_points = reinterpret_cast<Il2CppArray* (*)(Il2CppObject*)>(
            resolve("UnityEngine.PolygonCollider2D::get_points()"));
        auto poly_set_points = reinterpret_cast<void (*)(Il2CppObject*, Il2CppArray*)>(
            resolve("UnityEngine.PolygonCollider2D::set_points(UnityEngine.Vector2[])"));
        auto poly_get_path = reinterpret_cast<Il2CppArray* (*)(Il2CppObject*, int32_t)>(
            resolve("UnityEngine.PolygonCollider2D::GetPath_Internal(System.Int32)"));
        auto poly_set_path = reinterpret_cast<void (*)(Il2CppObject*, int32_t, Il2CppArray*)>(
            resolve("UnityEngine.PolygonCollider2D::SetPath_Internal(System.Int32,UnityEngine.Vector2[])"));
        auto rb_move_pos = reinterpret_cast<void (*)(Il2CppObject*, Vector2*)>(
            resolve("UnityEngine.Rigidbody2D::MovePosition_Injected(UnityEngine.Vector2&)"));
        auto rb_move_rot = reinterpret_cast<void (*)(Il2CppObject*, float)>(
            resolve("UnityEngine.Rigidbody2D::MoveRotation_Angle(System.Single)"));
        auto rb_get_type = reinterpret_cast<int32_t (*)(Il2CppObject*)>(
            resolve("UnityEngine.Rigidbody2D::get_bodyType()"));
        auto rb_set_grav = reinterpret_cast<void (*)(Il2CppObject*, float)>(
            resolve("UnityEngine.Rigidbody2D::set_gravityScale(System.Single)"));
        auto rb_add_force = reinterpret_cast<void (*)(Il2CppObject*, Vector2*, int32_t)>(
            resolve("UnityEngine.Rigidbody2D::AddForce_Injected(UnityEngine.Vector2&,UnityEngine.ForceMode2D)"));
        auto rb_get_vel = reinterpret_cast<void (*)(Il2CppObject*, Vector2*)>(
            resolve("UnityEngine.Rigidbody2D::get_velocity_Injected(UnityEngine.Vector2&)"));
        auto rb_set_vel = reinterpret_cast<void (*)(Il2CppObject*, Vector2*)>(
            resolve("UnityEngine.Rigidbody2D::set_velocity_Injected(UnityEngine.Vector2&)"));

        const bool all_found = box_get_size && box_set_size && circle_get_radius && col_get_bounds && col_get_trigger &&
                               col_set_trigger && col_get_offset && col_set_offset && col_get_mat && col_set_mat &&
                               raycast_all && poly_get_count && poly_get_points && poly_set_points && poly_get_path &&
                               poly_set_path && rb_move_pos && rb_move_rot && rb_get_type && rb_set_grav &&
                               rb_add_force && rb_get_vel && rb_set_vel;
        expect(all_found, "u2020 physics2d: all 23 direct/array icalls registered");
        if (all_found) {
            // Mock managed arrays for Vector2[] and RaycastHit2D[].
            struct ManagedHit2D {
                Vector2 centroid, point, normal;
                float distance, fraction;
                int32_t collider;
            };
            struct Vec2Arr { uint32_t len; Vector2 data[8]; };
            struct Hit2DArr { uint32_t len; ManagedHit2D data[8]; };
            static Vec2Arr vec2_out{};
            static Hit2DArr hit2d_out{};
            static struct { uint32_t len; Il2CppObject* data[2]; } collider_out{};
            static int vec2_tag, hit2d_tag;

            auto prev_domain = il2cpp::il2cpp_domain_get;
            auto prev_asms = il2cpp::il2cpp_domain_get_assemblies;
            auto prev_img = il2cpp::il2cpp_assembly_get_image;
            auto prev_img_name = il2cpp::il2cpp_image_get_name;
            auto prev_cls = il2cpp::il2cpp_class_from_name;
            auto prev_arr_new = il2cpp::il2cpp_array_new;
            auto prev_arr_len = il2cpp::il2cpp_array_length;
            auto prev_arr_data = il2cpp::il2cpp_array_data_ptr;
            auto prev_gc_alloc = il2cpp::il2cpp_gc_alloc_fixed;
            auto prev_wbarrier = il2cpp::il2cpp_gc_wbarrier_set_field;
            auto prev_obj_cls = il2cpp::il2cpp_object_get_class;

            il2cpp::il2cpp_gc_alloc_fixed = [](size_t size) { return std::calloc(1, size); };
            il2cpp::il2cpp_gc_wbarrier_set_field = [](Il2CppObject*, void** slot, void* value) { *slot = value; };
            il2cpp::il2cpp_object_get_class = [](Il2CppObject*) -> Il2CppClass* { return nullptr; };
            il2cpp::il2cpp_domain_get = []() -> Il2CppDomain* { return nullptr; };
            il2cpp::il2cpp_domain_get_assemblies = [](const Il2CppDomain*, size_t* n) -> const Il2CppAssembly** {
                static const Il2CppAssembly* a = nullptr;
                *n = 1;
                return &a;
            };
            il2cpp::il2cpp_assembly_get_image = [](const Il2CppAssembly*) -> const Il2CppImage* { return nullptr; };
            il2cpp::il2cpp_image_get_name = [](const Il2CppImage*) { return "Physics2D"; };
            il2cpp::il2cpp_class_from_name = [](const Il2CppImage*, const char*, const char* name) -> Il2CppClass* {
                if (!std::strcmp(name, "Vector2")) return reinterpret_cast<Il2CppClass*>(&vec2_tag);
                if (!std::strcmp(name, "RaycastHit2D")) return reinterpret_cast<Il2CppClass*>(&hit2d_tag);
                return nullptr;
            };
            il2cpp::il2cpp_array_new = [](Il2CppClass* k, uintptr_t n) -> Il2CppArray* {
                if (k == reinterpret_cast<Il2CppClass*>(&vec2_tag) && n <= 8) {
                    vec2_out.len = uint32_t(n);
                    return reinterpret_cast<Il2CppArray*>(&vec2_out);
                }
                if (k == reinterpret_cast<Il2CppClass*>(&hit2d_tag) && n <= 8) {
                    hit2d_out.len = uint32_t(n);
                    return reinterpret_cast<Il2CppArray*>(&hit2d_out);
                }
                return nullptr;
            };
            il2cpp::il2cpp_array_length = [](Il2CppArray* a) -> uint32_t { return *reinterpret_cast<uint32_t*>(a); };
            il2cpp::il2cpp_array_data_ptr = [](Il2CppArray* a) -> void* {
                if (a == reinterpret_cast<Il2CppArray*>(&hit2d_out)) return hit2d_out.data;
                if (a == reinterpret_cast<Il2CppArray*>(&collider_out)) return collider_out.data;
                return reinterpret_cast<Vec2Arr*>(a)->data;
            };

            // BoxCollider2D + Collider2D direct properties & sharedMaterial.
            GameObject* box_go = make_go("u2020_box", {4.0f, 0.0f, 0.0f});
            Collider2D* box_c = add_box(box_go, {2.0f, 2.0f});
            auto* box_self = reinterpret_cast<Il2CppObject*>(&box_c);
            Vector2 sz{4.0f, 6.0f}, off{1.0f, -0.5f}, got_sz{}, got_off{};
            box_set_size(box_self, &sz);
            box_get_size(box_self, &got_sz);
            col_set_offset(box_self, &off);
            col_get_offset(box_self, &got_off);
            col_set_trigger(box_self, true);
            expect(near_f(got_sz.x, 4.0f) && near_f(got_sz.y, 6.0f) && near_f(got_off.x, 1.0f) &&
                       near_f(got_off.y, -0.5f) && col_get_trigger(box_self),
                   "u2020 physics2d: BoxCollider2D size, Collider2D offset & isTrigger round-trip");
            col_set_trigger(box_self, false);

            auto* pm = new PhysicsMaterial2D();
            pm->friction = 0.25f;
            auto* pm_self = reinterpret_cast<Il2CppObject*>(&pm);
            managed::bind_wrapper(pm, pm_self);
            col_set_mat(box_self, pm_self);
            expect(col_get_mat(box_self) == pm_self && box_c->material_id == pm->instance_id,
                   "u2020 physics2d: Collider2D sharedMaterial direct getter/setter");

            Vector3 bnds[2]{};
            col_get_bounds(box_self, bnds);
            expect(near_f(bnds[0].x, 5.0f) && near_f(bnds[0].y, -0.5f) && near_f(bnds[1].x, 2.0f) &&
                       near_f(bnds[1].y, 3.0f),
                   "u2020 physics2d: Collider2D get_bounds_Injected");

            // CircleCollider2D.radius.
            GameObject* circ_go = make_go("u2020_circ", {10.0f, 0.0f, 0.0f});
            Collider2D* circ_c = add_circle(circ_go, 1.75f);
            auto* circ_self = reinterpret_cast<Il2CppObject*>(&circ_c);
            expect(near_f(circle_get_radius(circ_self), 1.75f), "u2020 physics2d: CircleCollider2D get_radius");

            // Physics2D.RaycastAll_Internal_Injected returning RaycastHit2D[] directly.
            int32_t scene2d = 0;
            Vector2 ro{0.0f, 0.0f}, rd{1.0f, 0.0f};
            ContactFilter cf{};
            auto* hits_arr = raycast_all(&scene2d, &ro, &rd, 20.0f, &cf);
            expect(hits_arr == reinterpret_cast<Il2CppArray*>(&hit2d_out) && hit2d_out.len == 2 &&
                       hit2d_out.data[0].collider == box_c->instance_id &&
                       hit2d_out.data[1].collider == circ_c->instance_id,
                   "u2020 physics2d: RaycastAll_Internal_Injected returns RaycastHit2D[] directly");
            auto raycast_array = test::test_icall<int32_t (*)(int32_t*, Vector2*, Vector2*, float, ContactFilter*, Il2CppArray*)>(
                "UnityEngine.PhysicsScene2D::RaycastArray_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&,UnityEngine.RaycastHit2D[])");
            hit2d_out.len = 1;
            hit2d_out.data[0] = {};
            hit2d_out.data[1].collider = -1;
            expect(raycast_array && raycast_array(&scene2d, &ro, &rd, 20, &cf, hits_arr) == 1 &&
                       hit2d_out.data[0].collider == box_c->instance_id && near_f(hit2d_out.data[0].distance, 3) &&
                       hit2d_out.data[1].collider == -1,
                   "2019 raycast fills only the nearest hit in a one-element managed array");
            hit2d_out.len = 2;
            expect(raycast_array && raycast_array(&scene2d, &ro, &rd, 20, &cf, hits_arr) == 2 &&
                       hit2d_out.data[1].collider == circ_c->instance_id,
                   "2019 raycast uses the managed RaycastHit2D stride");
            Vector2 miss_o{0.0f, 50.0f};
            auto* miss_arr = raycast_all(&scene2d, &miss_o, &rd, 5.0f, &cf);
            expect(miss_arr == reinterpret_cast<Il2CppArray*>(&hit2d_out) && hit2d_out.len == 0,
                   "u2020 physics2d: RaycastAll miss returns empty RaycastHit2D[]");

            using Size = void (*)(Il2CppObject*, Vector2*);
            auto set_size = test::test_icall<Size>("UnityEngine.CapsuleCollider2D::set_size_Injected(UnityEngine.Vector2&)");
            auto get_size = test::test_icall<Size>("UnityEngine.CapsuleCollider2D::get_size_Injected(UnityEngine.Vector2&)");
            auto set_dir = test::test_icall<void (*)(Il2CppObject*, int32_t)>(
                "UnityEngine.CapsuleCollider2D::set_direction(UnityEngine.CapsuleDirection2D)");
            auto get_dir = test::test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.CapsuleCollider2D::get_direction()");
            auto point = test::test_icall<bool (*)(Il2CppObject*, Vector2*)>(
                "UnityEngine.Collider2D::OverlapPoint_Injected(UnityEngine.Vector2&)");
            auto attached = test::test_icall<Il2CppObject* (*)(Il2CppObject*)>("UnityEngine.Collider2D::get_attachedRigidbody()");
            auto overlap = test::test_icall<int32_t (*)(Il2CppObject*, ContactFilter*, Il2CppArray*)>(
                "UnityEngine.PhysicsScene2D::OverlapColliderArray_Internal_Injected(UnityEngine.Collider2D,UnityEngine.ContactFilter2D&,UnityEngine.Collider2D[])");
            const bool found = set_size && get_size && set_dir && get_dir && point && attached && overlap;
            expect(found, "2019 collider bindings registered");
            if (found) {
                auto* go = make_go("capsule", {5, 0, 0});
                auto* capsule = new Collider2D(ClassID::CapsuleCollider2D);
                go->add_component(capsule);
                auto* rb = add_body(go, 1);
                auto* self = reinterpret_cast<Il2CppObject*>(&capsule);
                auto* body_self = reinterpret_cast<Il2CppObject*>(&rb);
                managed::bind_wrapper(rb, body_self);
                managed::bind_wrapper(box_c, box_self);
                Vector2 size{3, 1}, actual{}, center{5, 0};
                set_size(self, &size);
                set_dir(self, 1);
                get_size(self, &actual);
                expect(actual.x == 3 && actual.y == 1 && get_dir(self) == 1 && point(self, &center) && !point(self, &ro),
                       "2019 capsule dimensions, direction and point query use the managed receiver");
                expect(attached(self) == body_self && !attached(box_self), "attachedRigidbody returns a wrapper or null");
                collider_out.len = 1;
                auto* results = reinterpret_cast<Il2CppArray*>(&collider_out);
                expect(overlap(self, &cf, results) == 1 && collider_out.data[0] == box_self,
                       "2019 overlap writes the other collider wrapper");
                ContactFilter exclude{};
                exclude.use_layer_mask = true;
                exclude.layer_mask = 0;
                expect(overlap(self, &exclude, results) == 0, "2019 overlap honors the contact filter");
                destroy(go);
            }

            // PolygonCollider2D set_points / get_points / SetPath_Internal / GetPath_Internal / get_pathCount.
            GameObject* poly_go = make_go("u2020_poly", {0.0f, 20.0f, 0.0f});
            auto* poly_c = new Collider2D(ClassID::PolygonCollider2D);
            poly_go->add_component(poly_c);
            mark_dirty();
            auto* poly_self = reinterpret_cast<Il2CppObject*>(&poly_c);
            Vec2Arr tri{3, {{-1.0f, -1.0f}, {1.0f, -1.0f}, {0.0f, 1.0f}}};
            poly_set_points(poly_self, reinterpret_cast<Il2CppArray*>(&tri));
            expect(poly_get_count(poly_self) == 1, "u2020 physics2d: PolygonCollider2D pathCount after set_points");
            auto* got_pts = poly_get_points(poly_self);
            expect(got_pts == reinterpret_cast<Il2CppArray*>(&vec2_out) && vec2_out.len == 3 &&
                       near_f(vec2_out.data[2].y, 1.0f),
                   "u2020 physics2d: PolygonCollider2D get_points returns Vector2[]");
            Vec2Arr quad{4, {{2.0f, -1.0f}, {4.0f, -1.0f}, {4.0f, 1.0f}, {2.0f, 1.0f}}};
            poly_set_path(poly_self, 1, reinterpret_cast<Il2CppArray*>(&quad));
            auto* got_path1 = poly_get_path(poly_self, 1);
            expect(poly_get_count(poly_self) == 2 && got_path1 == reinterpret_cast<Il2CppArray*>(&vec2_out) &&
                       vec2_out.len == 4 && near_f(vec2_out.data[1].x, 4.0f),
                   "u2020 physics2d: PolygonCollider2D SetPath_Internal / GetPath_Internal multi-path round-trip");

            // Rigidbody2D direct velocity, AddForce, gravityScale, bodyType, MovePosition, MoveRotation.
            GameObject* dyn_go = make_go("u2020_dyn", {0.0f, -20.0f, 0.0f});
            Rigidbody2D* dyn_rb = add_body(dyn_go, 0);
            add_box(dyn_go, {1.0f, 1.0f});
            auto* dyn_self = reinterpret_cast<Il2CppObject*>(&dyn_rb);
            rb_set_grav(dyn_self, 0.0f);
            Vector2 v_set{3.0f, -2.0f}, v_got{};
            rb_set_vel(dyn_self, &v_set);
            rb_get_vel(dyn_self, &v_got);
            expect(rb_get_type(dyn_self) == 0 && near_f(dyn_rb->gravity_scale, 0.0f) &&
                       near_f(v_got.x, 3.0f) && near_f(v_got.y, -2.0f),
                   "u2020 physics2d: Rigidbody2D bodyType, gravityScale & velocity direct round-trip");
            steps(1);
            Vector2 impulse{5.0f, 0.0f};
            rb_add_force(dyn_self, &impulse, 1);  // ForceMode2D.Impulse
            steps(1);
            rb_get_vel(dyn_self, &v_got);
            expect(v_got.x > 7.5f, "u2020 physics2d: Rigidbody2D AddForce_Injected Impulse accelerates body");

            GameObject* kin_go = make_go("u2020_kin", {0.0f, -30.0f, 0.0f});
            add_box(kin_go, {1.0f, 1.0f});
            Rigidbody2D* kin_rb = add_body(kin_go, 1);
            steps(1);
            auto* kin_self = reinterpret_cast<Il2CppObject*>(&kin_rb);
            Vector2 target_p{0.8f, -29.4f};
            rb_move_pos(kin_self, &target_p);
            rb_move_rot(kin_self, 30.0f);
            steps(1);
            expect(rb_get_type(kin_self) == 1 && near_f(kin_go->transform()->position().x, 0.8f, 1e-3f) &&
                       near_f(kin_go->transform()->position().y, -29.4f, 1e-3f) &&
                       near_f(body_pose(kin_rb).angle, 30.0f * (3.14159265f / 180.0f), 1e-3f),
                   "u2020 physics2d: Rigidbody2D MovePosition_Injected & MoveRotation_Angle");

            il2cpp::il2cpp_domain_get = prev_domain;
            il2cpp::il2cpp_domain_get_assemblies = prev_asms;
            il2cpp::il2cpp_assembly_get_image = prev_img;
            il2cpp::il2cpp_image_get_name = prev_img_name;
            il2cpp::il2cpp_class_from_name = prev_cls;
            il2cpp::il2cpp_array_new = prev_arr_new;
            il2cpp::il2cpp_array_length = prev_arr_len;
            il2cpp::il2cpp_array_data_ptr = prev_arr_data;
            il2cpp::il2cpp_gc_alloc_fixed = prev_gc_alloc;
            il2cpp::il2cpp_gc_wbarrier_set_field = prev_wbarrier;
            il2cpp::il2cpp_object_get_class = prev_obj_cls;

            destroy(kin_go);
            destroy(dyn_go);
            destroy(poly_go);
            destroy(circ_go);
            destroy(box_go);
            retire_object(pm);
        }

        // In-place pose rebuild avoids full pose_sync walks, refresh_live(), and own_body recreation,
        // while keeping geometry, auto-mass, triggers, and overlap wake-ups accurate; plus idle simulate() skip.
        {
            begin();
            settings().gravity = {0, 0};
            settings().auto_sync_transforms = true;
            ContactFilter all_filter;

            // Populate background colliders so any accidental full scan or refresh_live stands out.
            std::vector<GameObject*> bg;
            for (int i = 0; i < 16; i++) {
                std::string name = "bg_inplace_" + std::to_string(i);
                GameObject* g = make_go(name.c_str(), {100.0f + float(i) * 3.0f, 0, 0});
                add_box(g, {1, 1});
                bg.push_back(g);
            }

            // 1. Static own_body collider with animated 3D tilt / scale changes (triggering !reshaped pose rebuild).
            GameObject* tilted_go = make_go("tilted_own", {0, 0, 0});
            Collider2D* tilted_col = add_box(tilted_go, {2, 2}, true);

            // 2. Dynamic Rigidbody2D with use_auto_mass and an animated child BoxCollider2D.
            GameObject* dyn_go = make_go("dyn_parent", {5, 0, 0});
            Rigidbody2D* dyn_rb = add_body(dyn_go, 0);
            dyn_rb->use_auto_mass = true;
            GameObject* child_go = make_go("dyn_child", {5, 0, 0});
            child_go->transform()->set_parent(dyn_go->transform(), false);
            child_go->transform()->set_local_position({0, 0, 0});
            Collider2D* child_col = add_box(child_go, {1, 1});

            // 3. Sleeping dynamic probe that tilted_own will expand into (testing wake_overlapping + triggers).
            GameObject* probe_go = make_go("sleep_probe", {2.2f, 0, 0});
            Rigidbody2D* probe_rb = add_body(probe_go, 0);
            probe_rb->sleep_mode = 2;  // StartAsleep
            Collider2D* probe_col = add_box(probe_go, {0.5f, 0.5f});

            simulate(1.0f / 60.0f);
            sync_transforms();
            expect(tilted_col->own_body && tilted_col->host != nullptr, "in-place test: tilted_col has own_body");
            b2Body* const orig_own_host = tilted_col->host;
            b2Body* const orig_child_host = child_col->host;
            expect(orig_child_host == dyn_rb->body, "in-place test: child_col attaches to dyn_rb->body");
            expect(probe_rb->body && !probe_rb->body->IsAwake(), "in-place test: probe starts asleep");

            const uint64_t full0 = pose_sync_full_walks_for_test();
            const uint64_t live0 = live_refresh_count_for_test();

            // Tilt tilted_go around X (3D tilt changes 2D XY projection) and scale X to reach probe at x=2.2.
            tilted_go->transform()->set_local_rotation({0.258819f, 0, 0, 0.965926f});  // 30 deg X tilt
            set_scale(tilted_go, {2.5f, 1.0f, 1.0f});  // half-width 2.5 covers x=2.2
            // Scale child collider on dynamic body (2x2 -> 4x mass via use_auto_mass).
            set_scale(child_go, {2.0f, 2.0f, 1.0f});

            g_seen.clear();
            simulate(1.0f / 60.0f);
            expect(pose_sync_full_walks_for_test() == full0,
                   "in-place pose rebuild does not force a full pose_sync scan");
            expect(live_refresh_count_for_test() == live0,
                   "in-place pose rebuild does not dirty g_live_dirty / trigger refresh_live");
            expect(tilted_col->host == orig_own_host && child_col->host == orig_child_host,
                   "in-place pose rebuild reuses own_body and host b2Body without destroy/recreate");
            expect(probe_rb->body->IsAwake(), "in-place pose rebuild still wakes overlapping sleeping body");

            expect(count(EventKind::TriggerEnter, tilted_col->instance_id, probe_col->instance_id) == 1,
                   "in-place pose rebuild expanding own_body trigger fires TriggerEnter");
            expect(std::fabs(dyn_rb->body->GetMass() - 4.0f) < 0.05f,
                   "in-place pose rebuild on dynamic child collider recomputes use_auto_mass");

            // Shrink tilted_go back so probe exits, and check next step STILL has 0 full scans / 0 live refreshes.
            set_scale(tilted_go, {0.5f, 1.0f, 1.0f});
            g_seen.clear();
            simulate(1.0f / 60.0f);
            expect(count(EventKind::TriggerExit, tilted_col->instance_id, probe_col->instance_id) == 1,
                   "in-place pose rebuild shrinking own_body trigger fires TriggerExit");
            expect(pose_sync_full_walks_for_test() == full0 && live_refresh_count_for_test() == live0,
                   "consecutive in-place pose rebuilds never trigger full scan or refresh_live");

            // Verify geometry queries see the updated shape right away.
            auto ov_hit = overlap_point({0.3f, 0.0f}, all_filter);
            auto ov_miss = overlap_point({2.2f, 0.0f}, all_filter);
            bool has_tilted = std::find(ov_hit.begin(), ov_hit.end(), tilted_col) != ov_hit.end();
            bool miss_tilted = std::find(ov_miss.begin(), ov_miss.end(), tilted_col) == ov_miss.end();
            expect(has_tilted && miss_tilted, "in-place pose rebuild updates Box2D broadphase/fixture geometry");

            // 4. Idle simulate() early-out when g_world exists but all bodies/colliders are disabled/inactive.
            for (GameObject* g : bg) destroy(g);
            bg.clear();
            destroy(probe_go);
            destroy(child_go);
            destroy(dyn_go);
            player::set_active(tilted_go, false);
            simulate(1.0f / 60.0f);  // flushes removals; g_live_bodies and g_live_colliders are now empty

            const uint64_t b2_before_idle = b2_step_calls_for_test();
            for (int i = 0; i < 5; i++) {
                expect(simulate(1.0f / 60.0f), "idle simulate() with 0 live bodies/colliders still returns true");
            }
            expect(b2_step_calls_for_test() == b2_before_idle && last_events().empty(),
                   "idle simulate() with 0 live bodies/colliders skips b2World::Step");

            // Re-activating tilted_go resumes stepping normally (and genuine structural add bumps live_refresh).
            const uint64_t live_before_reactivate = live_refresh_count_for_test();
            player::set_active(tilted_go, true);
            expect(simulate(1.0f / 60.0f) && b2_step_calls_for_test() == b2_before_idle + 1 &&
                       live_refresh_count_for_test() > live_before_reactivate,
                   "re-activating a collider resumes b2World::Step and refreshes live lists");

            destroy(tilted_go);
        }

        // 36. Large-coordinate pose tolerance & collider stability (x=500..1000):
        //     - No spurious Box2D fixture rebuilds for static own_body, kinematic, and dynamic colliders at large
        //       world coordinates when stationary, under sub-ULP jitter, under slow continuous motion (which used
        //       to fall inside the old 1 cm deadzone at x=1000 and rebuild every step), or under cancelling 3D
        //       parent/child X rotations (-90 deg X parent + +90 deg X child).
        //     - Real movement (> ULP tolerance) updates b2Body pose immediately via SetTransform without fixture
        //       rebuilds, while real rotation/scale/offset/shape edits rebuild fixtures immediately.
        {
            begin();
            settings().gravity = {0, 0};
            settings().auto_sync_transforms = true;
            ContactFilter all_filter;
            all_filter.use_triggers = true;

            // Static own_body collider at x=1000.
            GameObject* st_go = make_go("large_static", {1000.0f, 500.0f, 0.0f});
            Collider2D* st_col = add_box(st_go, {2.0f, 2.0f}, true);

            // Kinematic Rigidbody2D with same-GO collider at x=800.
            GameObject* kin_go = make_go("large_kin", {800.0f, 600.0f, 0.0f});
            Rigidbody2D* kin_rb = add_body(kin_go, 1);
            Collider2D* kin_col = add_box(kin_go, {2.0f, 2.0f});

            // Dynamic Rigidbody2D parented under cancelling 3D rotations (-90 deg X parent, +90 deg X child) at x=900.
            GameObject* room = make_go("large_room", {900.0f, 700.0f, 0.0f});
            const float s45 = std::sqrt(0.5f);
            room->transform()->set_local_rotation({-s45, 0.0f, 0.0f, s45});  // -90 deg X
            GameObject* dyn_go = make_go("large_dyn", {0.0f, 0.0f, 0.0f});
            dyn_go->transform()->set_parent(room->transform(), false);
            dyn_go->transform()->set_local_rotation({s45, 0.0f, 0.0f, s45});  // +90 deg X -> upright world Z
            Rigidbody2D* dyn_rb = add_body(dyn_go, 0);
            dyn_rb->linear_damping = 0.0f;
            Collider2D* dyn_col = add_box(dyn_go, {1.0f, 1.0f});

            simulate(1.0f / 60.0f);
            const uint32_t st_b0 = st_col->build_seq;
            const uint32_t kin_b0 = kin_col->build_seq;
            const uint32_t dyn_b0 = dyn_col->build_seq;

            // Stationary steps at x=800..1000: zero spurious fixture rebuilds.
            for (int i = 0; i < 5; i++) simulate(1.0f / 60.0f);
            expect(st_col->build_seq == st_b0 && kin_col->build_seq == kin_b0 && dyn_col->build_seq == dyn_b0,
                   "36: stationary colliders at x=800..1000 perform zero spurious fixture rebuilds");

            // Sub-ULP / sub-pose_coord_tol jitter at x=1000 (2e-4 < pose_coord_tol(1000,1000) ~= 9.5e-4):
            // same-GO kinematic & static colliders must not spuriously rebuild.
            st_go->transform()->set_position({1000.0002f, 500.0f, 0.0f});
            kin_go->transform()->set_position({800.0002f, 600.0f, 0.0f});
            simulate(1.0f / 60.0f);
            expect(st_col->build_seq == st_b0 && kin_col->build_seq == kin_b0,
                   "36: sub-tolerance jitter at x=800..1000 triggers zero spurious fixture rebuilds");

            // Slow continuous movement (0.003 per step at x=800..1000 — inside the old ~0.01 deadzone!):
            // must update b2Body pose immediately every step with zero fixture rebuilds.
            bool pose_tracked = true;
            for (int i = 1; i <= 10; i++) {
                const float sx = 1000.0f + i * 0.003f;
                const float kx = 800.0f + i * 0.003f;
                st_go->transform()->set_position({sx, 500.0f, 0.0f});
                kin_go->transform()->set_position({kx, 600.0f, 0.0f});
                simulate(1.0f / 60.0f);
                if (std::fabs(st_col->host->GetPosition().x - sx) > 1e-4f ||
                    std::fabs(body_pose(kin_rb).x - kx) > 1e-4f) {
                    pose_tracked = false;
                }
            }
            expect(pose_tracked && st_col->build_seq == st_b0 && kin_col->build_seq == kin_b0,
                   "36: slow 3mm/step motion at x=800..1000 tracks b2Body immediately without fixture rebuilds");

            // Dynamic body moving & spinning under cancelling 3D parent/child X rotations at x=900:
            // body_chain_rigid_2d recognizes upright composed Z rotation -> own write -> zero fixture rebuilds.
            set_body_velocity(dyn_rb, {1.5f, -0.5f});
            set_body_angular_velocity(dyn_rb, 90.0f);
            for (int i = 0; i < 6; i++) simulate(1.0f / 60.0f);
            expect(dyn_col->build_seq == dyn_b0 && dyn_rb->written_version != 0,
                   "36: dynamic body under cancelling 3D X rotations at x=900 preserves own-write fast path with 0 rebuilds");

            // Real scale, offset, shape, and non-uniform-parent rotation changes rebuild immediately and update queries.
            const uint32_t st_before_scale = st_col->build_seq;
            set_scale(st_go, {3.0f, 1.0f, 1.0f});  // half-width 1 -> 3
            sync_transforms();
            expect(st_col->build_seq > st_before_scale, "36: real scale change at x=1000 rebuilds fixtures immediately");
            auto ov_scaled = overlap_point({1002.5f, 500.0f}, all_filter);
            expect(std::find(ov_scaled.begin(), ov_scaled.end(), st_col) != ov_scaled.end(),
                   "36: scaled collider at x=1000 updates query geometry immediately");

            const uint32_t kin_before_off = kin_col->build_seq;
            kin_col->offset = {4.0f, 0.0f};
            collider_changed(kin_col);
            expect(kin_col->build_seq > kin_before_off, "36: offset change at x=800 rebuilds fixtures immediately");
            auto ov_off = overlap_point({804.0f, 600.0f}, all_filter);
            expect(std::find(ov_off.begin(), ov_off.end(), kin_col) != ov_off.end(),
                   "36: offset collider at x=800 updates query geometry immediately");

            const uint32_t kin_before_size = kin_col->build_seq;
            kin_col->size = {6.0f, 2.0f};
            collider_changed(kin_col);
            expect(kin_col->build_seq > kin_before_size, "36: shape resize at x=800 rebuilds fixtures immediately");

            // Real rotation on a static collider with non-uniform scale (3,1,1) rotates the box in world space.
            const uint32_t st_before_rot = st_col->build_seq;
            const float cur_sx = st_go->transform()->position().x;
            st_go->transform()->set_local_rotation({0.0f, 0.0f, 0.70710678f, 0.70710678f});
            sync_transforms();
            auto ov_rot_y = overlap_point({cur_sx, 502.5f}, all_filter);
            auto ov_rot_x = overlap_point({cur_sx + 2.5f, 500.0f}, all_filter);
            expect(std::find(ov_rot_y.begin(), ov_rot_y.end(), st_col) != ov_rot_y.end() &&
                       std::find(ov_rot_x.begin(), ov_rot_x.end(), st_col) == ov_rot_x.end(),
                   "36: real rotation at x=1000 updates b2Body and query geometry immediately");
            (void)st_before_rot;

            // Genuine 3D tilt (non-cancelling 30 deg X on parent) must NOT claim own-write fast path.
            room->transform()->set_local_rotation({0.258819f, 0.0f, 0.0f, 0.965926f});
            dyn_go->transform()->set_local_rotation({0.0f, 0.0f, 0.0f, 1.0f});
            simulate(1.0f / 60.0f);
            expect(dyn_rb->written_version == 0,
                   "36: genuine 3D tilt rejects body_chain_rigid_2d own-write fast path");

            destroy(dyn_go);
            destroy(room);
            destroy(kin_go);
            destroy(st_go);
            flush_graveyard();
        }

        // 37. Persistent g_step_cols & cached static AABB buckets: steady-state reuse, incremental static mutations,
        //     full lifecycle transitions, scene reset, mid-dispatch callback re-entrancy, and cached vs uncached parity.
        {
            struct StepEventRec {
                int step;
                int kind;
                int32_t a, b;
                bool operator==(const StepEventRec& o) const {
                    return step == o.step && kind == o.kind && a == o.a && b == o.b;
                }
            };

            auto run_persistent_scenario = [&](bool cache_enabled, bool verify_counters) -> std::vector<StepEventRec> {
                begin();
                set_substep_cache_enabled_for_test(cache_enabled);
                settings().gravity = {0, 0};
                settings().callbacks_on_disable = true;
                settings().auto_sync_transforms = true;
                settings().layer_collision[4] &= ~(1u << 5);
                settings().layer_collision[5] &= ~(1u << 4);
                layer_matrix_changed();

                std::vector<int32_t> tracked_ids;
                auto track = [&](GameObject* g) {
                    tracked_ids.push_back(g->instance_id);
                    return g;
                };
                int32_t next_id = 3700001;
                auto tag = [&](Collider2D* c) {
                    set_instance_id(c, next_id++);
                    return c;
                };

                // Background static solids & triggers across layers 0, 1, 2 plus override layer 4/5.
                for (int i = 0; i < 36; i++) {
                    GameObject* g = track(make_go("bg_st", {100.0f + i * 3.0f, 0.0f, 0.0f}, i % 3));
                    tag(add_box(g, {1.0f, 1.0f}, (i % 2) == 0));
                }

                // Static own_body trigger on layer 0.
                GameObject* st_trig_go = track(make_go("st_trig", {0.0f, 0.0f, 0.0f}, 0));
                Collider2D* st_trig = tag(add_box(st_trig_go, {2.0f, 2.0f}, true));

                // Static Rigidbody2D with trigger collider on layer 0.
                GameObject* st_rb_go = track(make_go("st_rb", {10.0f, 0.0f, 0.0f}, 0));
                Rigidbody2D* st_rb = add_body(st_rb_go, 2);  // Static
                Collider2D* st_rb_col = tag(add_box(st_rb_go, {2.0f, 2.0f}, true));

                // Static override trigger (layer 4, include_layers = layer 5).
                GameObject* ovr_trig_go = track(make_go("ovr_trig", {20.0f, 0.0f, 0.0f}, 4));
                Collider2D* ovr_trig = tag(add_box(ovr_trig_go, {2.0f, 2.0f}, true));
                ovr_trig->include_layers = 1u << 5;

                // Dynamic moving solid on layer 0.
                GameObject* dyn_go = track(make_go("dyn_mover", {-5.0f, 0.0f, 0.0f}, 0));
                Rigidbody2D* dyn_rb = add_body(dyn_go, 0);
                dyn_rb->linear_damping = 0.0f;
                Collider2D* dyn_col = tag(add_box(dyn_go, {1.0f, 1.0f}, false));

                // Kinematic solid on layer 5 for override trigger.
                GameObject* kin_go = track(make_go("kin_ovr", {25.0f, 0.0f, 0.0f}, 5));
                add_body(kin_go, 1);
                Collider2D* kin_col = tag(add_box(kin_go, {1.0f, 1.0f}, false));
                (void)kin_col;

                // Parent hierarchy for activation / reparenting tests.
                GameObject* parent_go = track(make_go("act_parent", {30.0f, 0.0f, 0.0f}, 0));
                GameObject* child_go = track(make_go("act_child", {0.0f, 0.0f, 0.0f}, 0));
                child_go->transform()->set_parent(parent_go->transform(), false);
                Collider2D* child_trig = tag(add_box(child_go, {2.0f, 2.0f}, true));

                GameObject* probe_go = track(make_go("probe", {30.0f, 0.0f, 0.0f}, 0));
                add_body(probe_go, 1);
                Collider2D* probe_col = tag(add_box(probe_go, {1.0f, 1.0f}, false));
                (void)probe_col;

                std::vector<StepEventRec> log;
                g_seen.clear();
                auto do_step = [&](int s) {
                    simulate(1.0f / 60.0f);
                    for (const Event& e : g_seen) log.push_back({s, int(e.kind), e.collider_a, e.collider_b});
                    g_seen.clear();
                };

                // Step 1: initial full build.
                do_step(1);
                const uint64_t rb_after_1 = step_cols_full_rebuilds_for_test();
                if (verify_counters) {
                    expect(rb_after_1 == 1, "37: initial step performs exactly 1 g_step_cols full rebuild");
                }

                // Steps 2..9: steady-state dynamic motion through static triggers (normal + override):
                // ZERO additional g_step_cols full rebuilds!
                for (int s = 2; s <= 5; s++) {
                    dyn_go->transform()->set_position({-3.0f + float(s - 2) * 1.5f, 0.0f, 0.0f});
                    kin_go->transform()->set_position({23.0f - float(s - 2) * 1.5f, 0.0f, 0.0f});
                    do_step(s);
                }
                for (int s = 6; s <= 9; s++) {
                    dyn_go->transform()->set_position({1.5f - float(s - 6) * 1.5f, 0.0f, 0.0f});
                    kin_go->transform()->set_position({20.0f + float(s - 6) * 1.5f, 0.0f, 0.0f});
                    do_step(s);
                }
                if (verify_counters) {
                    expect(step_cols_full_rebuilds_for_test() == rb_after_1,
                           "37: steady-state steps across normal & override static triggers do 0 full rebuilds");
                }

                // Steps 10..13: move own_body static trigger into & out of dyn_col (incremental, 0 full rebuilds).
                dyn_go->transform()->set_position({-5.0f, 0.0f, 0.0f});
                do_step(10);
                st_trig_go->transform()->set_position({-5.0f, 0.0f, 0.0f});
                do_step(11);
                do_step(12);  // stays clean on following step
                st_trig_go->transform()->set_position({0.0f, 0.0f, 0.0f});
                do_step(13);
                if (verify_counters) {
                    expect(step_cols_full_rebuilds_for_test() == rb_after_1,
                           "37: moving own_body static trigger updates incrementally with 0 full rebuilds");
                }

                // Steps 14..18: move Static Rigidbody2D via Transform, set_body_position, and set_body_angle (0 full rebuilds).
                st_rb_go->transform()->set_position({-5.0f, 0.0f, 0.0f});
                do_step(14);
                set_body_position(st_rb, {10.0f, 0.0f});
                do_step(15);
                set_body_position(st_rb, {-5.0f, 0.0f});
                do_step(16);
                set_body_angle(st_rb, 0.785398f);
                do_step(17);
                set_body_position(st_rb, {10.0f, 0.0f});
                do_step(18);
                if (verify_counters) {
                    expect(step_cols_full_rebuilds_for_test() == rb_after_1,
                           "37: moving Static Rigidbody2D via Transform/set_body_position/angle does 0 full rebuilds");
                }

                // Steps 19..21: reshape static own_body trigger in place & IgnoreCollision toggle (0 full rebuilds).
                st_trig_go->transform()->set_position({-5.0f, 0.0f, 0.0f});
                st_trig->size = {0.2f, 0.2f};
                collider_changed(st_trig);
                do_step(19);
                set_ignore_collision(st_trig, dyn_col, true);
                do_step(20);
                set_ignore_collision(st_trig, dyn_col, false);
                do_step(21);
                st_trig->size = {2.0f, 2.0f};
                collider_changed(st_trig);
                st_trig_go->transform()->set_position({0.0f, 0.0f, 0.0f});
                do_step(22);
                if (verify_counters) {
                    expect(step_cols_full_rebuilds_for_test() == rb_after_1,
                           "37: in-place static shape resize and IgnoreCollision toggle do 0 full rebuilds");
                }

                // Steps 23..25: degenerate resize to 0 fixtures and restore to valid size.
                st_trig_go->transform()->set_position({-5.0f, 0.0f, 0.0f});
                do_step(23);
                st_trig->size = {0.0f, 0.0f};
                collider_changed(st_trig);
                do_step(24);
                st_trig->size = {2.0f, 2.0f};
                collider_changed(st_trig);
                do_step(25);
                st_trig_go->transform()->set_position({0.0f, 0.0f, 0.0f});
                do_step(26);

                // Steps 27..29: toggle Collider2D.enabled and parent GameObject SetActive.
                child_trig->enabled = false;
                behaviour_enabled_changed(child_trig);
                do_step(27);
                child_trig->enabled = true;
                behaviour_enabled_changed(child_trig);
                do_step(28);
                player::set_active(parent_go, false);
                do_step(29);
                player::set_active(parent_go, true);
                do_step(30);

                // Steps 31..34: reparent static collider ONTO a Rigidbody2D and back OFF a Rigidbody2D.
                st_trig_go->transform()->set_parent(dyn_go->transform(), false);
                st_trig_go->transform()->set_local_position({0.0f, 0.0f, 0.0f});
                mark_dirty(st_trig_go);
                do_step(31);  // now attached to dyn_rb (same host -> no self-overlap with dyn_col)
                st_trig_go->transform()->set_parent(nullptr, false);
                st_trig_go->transform()->set_position({-5.0f, 0.0f, 0.0f});
                mark_dirty(st_trig_go);
                do_step(32);  // back to own_body static -> overlaps dyn_col again!
                st_trig_go->transform()->set_position({0.0f, 0.0f, 0.0f});
                do_step(33);

                // Steps 34..37: add a new static trigger mid-run -> 1 rebuild, then 0 rebuilds on subsequent steps.
                GameObject* late_go = track(make_go("late_trig", {-5.0f, 0.0f, 0.0f}, 0));
                Collider2D* late_trig = tag(add_box(late_go, {2.0f, 2.0f}, true));
                do_step(34);
                const uint64_t rb_after_add = step_cols_full_rebuilds_for_test();
                do_step(35);
                do_step(36);
                if (verify_counters) {
                    expect(step_cols_full_rebuilds_for_test() == rb_after_add,
                           "37: after adding a new static collider, subsequent steady steps do 0 full rebuilds");
                }
                // Flip is_trigger, body_type (Static -> Kinematic -> Static), simulated (false -> true), layer.
                late_trig->is_trigger = false;
                collider_changed(late_trig);
                do_step(37);
                late_trig->is_trigger = true;
                collider_changed(late_trig);
                do_step(38);
                st_rb->body_type = 1;  // Kinematic
                body_changed(st_rb);
                do_step(39);
                st_rb->simulated = false;
                body_changed(st_rb);
                do_step(40);
                st_rb->simulated = true;
                st_rb->body_type = 2;  // back to Static
                body_changed(st_rb);
                do_step(41);
                late_go->layer = 4;
                bump_layer_generation();
                do_step(42);
                late_go->layer = 0;
                bump_layer_generation();
                do_step(43);

                // Steps 44..48: mid-step callback re-entrancy!
                // Inside dispatch() callbacks:
                //  - recursively call simulate() (must return false)
                //  - spawn a brand new static trigger & query overlap_point() (runs prepare_query -> sync mid-dispatch)
                //  - move & resize a static collider + sync_transforms()
                //  - disable one collider, deactivate parent_go, and destroy late_go
                struct ReentryCtx {
                    GameObject* kill_go = nullptr;
                    GameObject* deact_parent = nullptr;
                    Collider2D* disable_col = nullptr;
                    GameObject* move_go = nullptr;
                    Collider2D* move_col = nullptr;
                    std::vector<int32_t>* tracked_ids = nullptr;
                    int32_t* next_id = nullptr;
                    bool fired = false;
                    bool nested_sim_rejected = false;
                    bool query_saw_spawned = false;
                };
                static ReentryCtx s_ctx;
                s_ctx = {};
                s_ctx.kill_go = late_go;
                s_ctx.deact_parent = parent_go;
                s_ctx.disable_col = st_rb_col;
                s_ctx.move_go = st_trig_go;
                s_ctx.move_col = st_trig;
                s_ctx.tracked_ids = &tracked_ids;
                s_ctx.next_id = &next_id;

                set_event_sink([](const Event& e) {
                    g_seen.push_back(e);
                    if (!s_ctx.fired) {
                        s_ctx.fired = true;
                        s_ctx.nested_sim_rejected = !simulate(1.0f / 60.0f);
                        // Spawn a new static trigger and query it immediately mid-dispatch.
                        GameObject* sp = make_go("mid_spawn", {-5.0f, 0.0f, 0.0f}, 0);
                        s_ctx.tracked_ids->push_back(sp->instance_id);
                        Collider2D* sp_col = add_box(sp, {2.0f, 2.0f}, true);
                        set_instance_id(sp_col, (*s_ctx.next_id)++);
                        ContactFilter cf;
                        cf.use_triggers = true;
                        auto hits = overlap_point({-5.0f, 0.0f}, cf);
                        s_ctx.query_saw_spawned = std::find(hits.begin(), hits.end(), sp_col) != hits.end();
                        // Move and resize an existing static trigger mid-dispatch.
                        s_ctx.move_go->transform()->set_position({-5.0f, 0.0f, 0.0f});
                        s_ctx.move_col->size = {3.0f, 3.0f};
                        collider_changed(s_ctx.move_col, true);
                        sync_transforms();
                        // Disable st_rb_col, deactivate parent_go, destroy late_go.
                        s_ctx.disable_col->enabled = false;
                        behaviour_enabled_changed(s_ctx.disable_col);
                        player::set_active(s_ctx.deact_parent, false);
                        for (Component* c : std::vector<Component*>(s_ctx.kill_go->components)) retire_object(c);
                        retire_object(s_ctx.kill_go);
                        s_ctx.kill_go = nullptr;
                    }
                });
                do_step(44);
                set_event_sink(sink);
                flush_graveyard();
                if (verify_counters) {
                    expect(s_ctx.fired && s_ctx.nested_sim_rejected && s_ctx.query_saw_spawned,
                           "37: mid-dispatch callback re-entrancy rejects nested simulate() and safely syncs queries");
                }
                // Post-callback steps must work cleanly and return to 0 steady-state full rebuilds.
                do_step(45);
                const uint64_t rb_post_cb = step_cols_full_rebuilds_for_test();
                do_step(46);
                do_step(47);
                if (verify_counters) {
                    expect(step_cols_full_rebuilds_for_test() == rb_post_cb,
                           "37: steady-state steps after mid-dispatch mutations return to 0 full rebuilds");
                    auto has_exit_at = [&](int step_num, int32_t col_id) {
                        for (const StepEventRec& r : log) {
                            if (r.step == step_num && r.kind == int(EventKind::TriggerExit) &&
                                (r.a == col_id || r.b == col_id))
                                return true;
                        }
                        return false;
                    };
                    expect(has_exit_at(27, child_trig->instance_id) && has_exit_at(29, child_trig->instance_id),
                           "37: parity log captures synchronous TriggerExit callbacks from disable & SetActive(false)");
                }

                for (int32_t id : tracked_ids) {
                    if (Object* o = find_object(id); o && o->class_id == ClassID::GameObject && !o->destroyed) {
                        destroy(static_cast<GameObject*>(o));
                    }
                }
                flush_graveyard();

                // Scene reset clears persistent g_step_cols state and counters cleanly.
                reset_for_test();
                if (verify_counters) {
                    expect(step_cols_full_rebuilds_for_test() == 0,
                           "37: reset_for_test() clears persistent g_step_cols state and rebuild counter");
                }
                return log;
            };

            const std::vector<StepEventRec> ref = run_persistent_scenario(false, false);
            const std::vector<StepEventRec> opt = run_persistent_scenario(true, true);
            expect(!ref.empty() && ref == opt,
                   "37: persistent g_step_cols matches uncached full rebuild event-for-event across all mutations & callbacks");
            set_substep_cache_enabled_for_test(true);
        }

        // 38. Coincident own-GO and child colliders stay aligned after small Transform edits at large coordinates
        //     (x = 1000.000732 and x = 32768.023438) in both cached and uncached modes.
        {
            for (const float target_x : {1000.000732f, 32768.023438f}) {
                const float start_x = std::floor(target_x);
                std::vector<int> hit_counts_both_modes;
                for (bool cache_on : {false, true}) {
                    begin();
                    set_substep_cache_enabled_for_test(cache_on);
                    settings().gravity = {0, 0};
                    settings().auto_sync_transforms = true;
                    ContactFilter cf;
                    cf.use_triggers = true;

                    GameObject* body = make_go("coincident_kin", {start_x, 0.0f, 0.0f});
                    Rigidbody2D* rb = add_body(body, 1);  // Kinematic
                    Collider2D* own_col = add_box(body, {0.02f, 0.02f}, true);

                    GameObject* child = make_go("coincident_child", {0.0f, 0.0f, 0.0f});
                    child->transform()->set_parent(body->transform(), false);
                    child->transform()->set_local_position({0.0f, 0.0f, 0.0f});
                    Collider2D* child_col = add_box(child, {0.02f, 0.02f}, true);

                    sync_transforms();
                    simulate(1.0f / 60.0f);
                    const uint32_t own_b0 = own_col->build_seq;
                    const uint32_t child_b0 = child_col->build_seq;

                    // Small external move that used to sit inside pose_coord_tol while exceeding write_pose_coord_tol.
                    body->transform()->set_position({target_x, 0.0f, 0.0f});
                    sync_transforms();
                    for (int i = 0; i < 4; i++) simulate(1.0f / 60.0f);

                    const auto hits_edge_pos = overlap_point({target_x + 0.0095f, 0.0f}, cf);
                    const auto hits_edge_neg = overlap_point({target_x - 0.0095f, 0.0f}, cf);
                    const auto hits_center = overlap_point({target_x, 0.0f}, cf);
                    const bool body_exact = body_pose(rb).x == target_x && body->transform()->position().x == target_x;
                    const bool rel_same = own_col->built_relative.tx == 0.0f && child_col->built_relative.tx == 0.0f &&
                                          own_col->built_relative.ty == 0.0f && child_col->built_relative.ty == 0.0f;
                    const bool no_rebuilds = own_col->build_seq == own_b0 && child_col->build_seq == child_b0;
                    expect(body_exact && rel_same && no_rebuilds && hits_center.size() == 2 &&
                               hits_edge_pos.size() == 2 && hits_edge_neg.size() == 2,
                           "38: coincident own-GO & child colliders track small large-coord move identically without divergence");
                    hit_counts_both_modes.push_back(int(hits_edge_pos.size()));

                    destroy(child);
                    destroy(body);
                    flush_graveyard();
                }
                expect(hit_counts_both_modes.size() == 2 && hit_counts_both_modes[0] == 2 &&
                           hit_counts_both_modes[1] == 2,
                       "38: cached and uncached modes return identical 2 point-query hits after large-coord move");
            }
            set_substep_cache_enabled_for_test(true);
        }

        // 39. Camera.CopyFrom bumps layer generation so persistent static layer cache never goes stale.
        {
            using CopyFromFn = void (*)(Il2CppObject*, Il2CppObject*);
            auto copy_from = reinterpret_cast<CopyFromFn>(
                icalls::registered_for_test("UnityEngine.Camera::CopyFrom(UnityEngine.Camera)"));
            expect(copy_from != nullptr, "39: Camera::CopyFrom icall is registered");
            if (copy_from) {
                for (bool cache_on : {false, true}) {
                    begin();
                    set_substep_cache_enabled_for_test(cache_on);
                    settings().gravity = {0, 0};
                    settings().auto_sync_transforms = true;
                    // Layer 6 does not collide with layer 0.
                    settings().layer_collision[0] &= ~(1u << 6);
                    settings().layer_collision[6] &= ~(1u << 0);
                    layer_matrix_changed();

                    GameObject* dst_go = make_go("cam_static_trig", {0.0f, 0.0f, 0.0f}, 0);
                    auto* dst_cam = new Camera();
                    dst_go->add_component(dst_cam, false);
                    Collider2D* st_trig = add_box(dst_go, {2.0f, 2.0f}, true);

                    // Source camera at the exact same Transform position/rotation, but on non-colliding layer 6.
                    GameObject* src_go = make_go("cam_src_layer6", {0.0f, 0.0f, 0.0f}, 6);
                    auto* src_cam = new Camera();
                    src_go->add_component(src_cam, false);

                    GameObject* kin_go = make_go("cam_kin_overlap", {0.0f, 0.0f, 0.0f}, 0);
                    add_body(kin_go, 1);
                    Collider2D* kin_col = add_box(kin_go, {1.0f, 1.0f}, false);

                    g_seen.clear();
                    simulate(1.0f / 60.0f);
                    expect(count(EventKind::TriggerEnter, st_trig->instance_id, kin_col->instance_id) == 1,
                           "39: initial step establishes static trigger overlap before Camera.CopyFrom");
                    // Steady-state step keeps persistent static cache warm.
                    g_seen.clear();
                    simulate(1.0f / 60.0f);
                    expect(count(EventKind::TriggerStay, st_trig->instance_id, kin_col->instance_id) == 1,
                           "39: steady-state step keeps trigger contact active");

                    const uint64_t lgen_before = layer_generation();
                    intptr_t dst_ptr = reinterpret_cast<intptr_t>(dst_cam);
                    intptr_t src_ptr = reinterpret_cast<intptr_t>(src_cam);
                    copy_from(reinterpret_cast<Il2CppObject*>(&dst_ptr), reinterpret_cast<Il2CppObject*>(&src_ptr));
                    expect(dst_go->layer == 6 && layer_generation() > lgen_before,
                           "39: Camera.CopyFrom copies layer and bumps layer_generation");

                    g_seen.clear();
                    simulate(1.0f / 60.0f);
                    expect(count(EventKind::TriggerExit, st_trig->instance_id, kin_col->instance_id) == 1,
                           "39: static trigger contact immediately clears via TriggerExit after Camera.CopyFrom");

                    destroy(kin_go);
                    destroy(src_go);
                    destroy(dst_go);
                    flush_graveyard();
                }
                set_substep_cache_enabled_for_test(true);
            }
        }

        // 40. Non-finite poses (NaN / +Inf) reject invalid Box2D proxies and recover cleanly when finite returns.
        {
            const float kNaN = std::numeric_limits<float>::quiet_NaN();
            const float kInf = std::numeric_limits<float>::infinity();
            for (bool cache_on : {false, true}) {
                begin();
                set_substep_cache_enabled_for_test(cache_on);
                settings().gravity = {0, 0};
                settings().auto_sync_transforms = true;
                ContactFilter cf;
                cf.use_triggers = true;

                // 40a. Existing static own_body circle moved to NaN -> +Inf -> recovered to x=1.
                GameObject* st_go = make_go("nonfinite_circle", {0.0f, 0.0f, 0.0f});
                auto* st_col = new Collider2D(ClassID::CircleCollider2D);
                st_col->radius = 0.5f;
                st_go->add_component(st_col);
                sync_transforms();
                expect(st_col->fixtures.size() == 1 && st_col->fixtures[0]->GetAABB(0).IsValid(),
                       "40a: static circle starts with 1 valid fixture");

                st_go->transform()->set_position({kNaN, 0.0f, 0.0f});
                sync_transforms();
                simulate(1.0f / 60.0f);
                expect(st_col->fixtures.empty() && st_col->error_state == ColliderErrorState::NoShapes &&
                           overlap_point({0.0f, 0.0f}, cf).empty(),
                       "40a: moving static circle to NaN destroys fixtures cleanly without invalid Box2D proxies");

                st_go->transform()->set_position({kInf, 0.0f, 0.0f});
                sync_transforms();
                simulate(1.0f / 60.0f);
                expect(st_col->fixtures.empty() && st_col->error_state == ColliderErrorState::NoShapes &&
                           overlap_point({0.0f, 0.0f}, cf).empty(),
                       "40a: moving static circle to +Inf keeps 0 fixtures cleanly");

                st_go->transform()->set_position({1.0f, 0.0f, 0.0f});
                sync_transforms();
                simulate(1.0f / 60.0f);
                const auto hit_recovered = overlap_point({1.0f, 0.0f}, cf);
                const auto miss_origin = overlap_point({0.0f, 0.0f}, cf);
                expect(st_col->fixtures.size() == 1 && st_col->fixtures[0]->GetAABB(0).IsValid() &&
                           st_col->error_state == ColliderErrorState::None &&
                           std::find(hit_recovered.begin(), hit_recovered.end(), st_col) != hit_recovered.end() &&
                           std::find(miss_origin.begin(), miss_origin.end(), st_col) == miss_origin.end(),
                       "40a: moving static circle back to x=1 recreates valid fixture with accurate point query");

                // 40b. Static circle created directly at +Inf, then recovered to x=3.
                GameObject* inf_go = make_go("born_inf_circle", {kInf, 0.0f, 0.0f});
                auto* inf_col = new Collider2D(ClassID::CircleCollider2D);
                inf_col->radius = 0.5f;
                inf_go->add_component(inf_col);
                sync_transforms();
                simulate(1.0f / 60.0f);
                expect(inf_col->fixtures.empty() && inf_col->error_state == ColliderErrorState::NoShapes,
                       "40b: static circle created at +Inf builds 0 fixtures without invalid Box2D proxies");

                inf_go->transform()->set_position({3.0f, 0.0f, 0.0f});
                sync_transforms();
                simulate(1.0f / 60.0f);
                const auto hit_born = overlap_point({3.0f, 0.0f}, cf);
                expect(inf_col->fixtures.size() == 1 && inf_col->fixtures[0]->GetAABB(0).IsValid() &&
                           inf_col->error_state == ColliderErrorState::None &&
                           std::find(hit_born.begin(), hit_born.end(), inf_col) != hit_born.end(),
                       "40b: static circle born at +Inf recovers cleanly at x=3");

                // 40c. Kinematic Rigidbody2D moved to NaN / +Inf and recovered to x=5.
                GameObject* rb_go = make_go("nonfinite_kin", {4.0f, 0.0f, 0.0f});
                add_body(rb_go, 1);
                auto* rb_col = new Collider2D(ClassID::CircleCollider2D);
                rb_col->radius = 0.5f;
                rb_go->add_component(rb_col);
                sync_transforms();
                expect(rb_col->fixtures.size() == 1 && rb_col->fixtures[0]->GetAABB(0).IsValid(),
                       "40c: kinematic circle starts with 1 valid fixture");

                rb_go->transform()->set_position({kNaN, kInf, 0.0f});
                sync_transforms();
                simulate(1.0f / 60.0f);
                expect(rb_col->fixtures.empty() && rb_col->error_state == ColliderErrorState::NoShapes,
                       "40c: moving kinematic Rigidbody2D to NaN/+Inf destroys fixtures cleanly");

                rb_go->transform()->set_position({5.0f, 0.0f, 0.0f});
                sync_transforms();
                simulate(1.0f / 60.0f);
                const auto hit_rb = overlap_point({5.0f, 0.0f}, cf);
                expect(rb_col->fixtures.size() == 1 && rb_col->fixtures[0]->GetAABB(0).IsValid() &&
                           rb_col->error_state == ColliderErrorState::None &&
                           std::find(hit_rb.begin(), hit_rb.end(), rb_col) != hit_rb.end(),
                       "40c: moving kinematic Rigidbody2D back to x=5 recreates valid fixture cleanly");

                destroy(rb_go);
                destroy(inf_go);
                destroy(st_go);
                flush_graveyard();
            }
            set_substep_cache_enabled_for_test(true);
        }

        // 41. Switching an interpolated Dynamic/Kinematic body to Static while displaying a visual pose
        //     reconciles b2Body to Transform with zero collider offset and accurate point queries in both cache modes.
        {
            for (bool cache_on : {false, true}) {
                for (int init_type : {0, 1}) {  // 0 Dynamic, 1 Kinematic
                    for (bool sync_while_displayed : {false, true}) {
                        begin();
                        set_substep_cache_enabled_for_test(cache_on);
                        settings().gravity = {0, 0};
                        settings().auto_sync_transforms = true;
                        ContactFilter cf;
                        cf.use_triggers = true;

                        GameObject* go = make_go("interp_to_static", {0.0f, 0.0f, 0.0f});
                        Rigidbody2D* rb = add_body(go, init_type);
                        rb->linear_damping = 0.0f;
                        rb->interpolation = 1;  // Interpolate
                        Collider2D* col = add_box(go, {0.1f, 0.1f}, true);

                        // Establish initial pose at x=0, then advance Box2D to x=0.4 in one 0.02s step (v=20).
                        fixed_update(0.02f, 0.0);
                        set_body_velocity(rb, {20.0f, 0.0f});
                        fixed_update(0.02f, 0.02);
                        expect(std::fabs(body_pose(rb).x - 0.4f) < 1e-4f,
                               "41: Box2D body advances to x=0.4 before interpolation");

                        // Interpolate at t=0.25 -> visual Transform displays x=0.1 while Box2D is at x=0.4.
                        frame_update(0.005f, 0.025);
                        expect(std::fabs(go->transform()->position().x - 0.1f) < 1e-4f &&
                                   std::fabs(body_pose(rb).x - 0.4f) < 1e-4f && rb->interp_displayed,
                               "41: interpolation displays x=0.1 while Box2D remains at x=0.4");

                        if (sync_while_displayed) {
                            // Exercise cached synced_transform_version == wv while interp_displayed is true.
                            sync_transforms();
                        }

                        // Switch bodyType to Static, then sync/step.
                        rb->body_type = 2;  // Static
                        body_changed(rb);
                        reset_interpolation();
                        sync_transforms();
                        fixed_update(0.02f, 0.04);

                        const float final_tx = go->transform()->position().x;
                        const float final_bx = body_pose(rb).x;
                        const auto hit_body = overlap_point({final_tx, 0.0f}, cf);
                        const auto miss_old = overlap_point({0.4f, 0.0f}, cf);
                        expect(std::fabs(final_tx - 0.1f) < 1e-4f && std::fabs(final_bx - 0.1f) < 1e-4f &&
                                   std::fabs(col->built_relative.tx) < 1e-5f &&
                                   std::fabs(col->built_relative.ty) < 1e-5f &&
                                   std::find(hit_body.begin(), hit_body.end(), col) != hit_body.end() &&
                                   std::find(miss_old.begin(), miss_old.end(), col) == miss_old.end(),
                               "41: switching interpolated body to Static reconciles pose to x=0.1 with zero collider offset");

                        destroy(go);
                        flush_graveyard();
                    }
                }
            }
            set_substep_cache_enabled_for_test(true);
        }

        // 42. Small physics-driven movement at large coordinates (x = 32768, v = 0.390625, dt = 0.02 -> dx = 0.0078125)
        //     updates Transform and b2Body consistently with zero residual fixture displacement in both cache modes.
        {
            for (bool cache_on : {false, true}) {
                begin();
                set_substep_cache_enabled_for_test(cache_on);
                settings().gravity = {0, 0};
                settings().auto_sync_transforms = true;
                ContactFilter cf;
                cf.use_triggers = true;

                GameObject* go = make_go("large_kin_small_step", {32768.0f, 0.0f, 0.0f});
                Rigidbody2D* rb = add_body(go, 1);  // Kinematic
                Collider2D* col = add_box(go, {0.02f, 0.02f}, true);

                sync_transforms();
                simulate(0.02f);
                const uint32_t b0 = col->build_seq;

                // Move by dx = 0.390625 * 0.02 = 0.0078125 (2 ULP at 32768), then stop and step again.
                set_body_velocity(rb, {0.390625f, 0.0f});
                simulate(0.02f);
                set_body_velocity(rb, {0.0f, 0.0f});
                simulate(0.02f);

                const float expected_x = 32768.0078125f;
                const auto hit_pos_edge = overlap_point({expected_x + 0.008f, 0.0f}, cf);
                const auto hit_neg_edge = overlap_point({expected_x - 0.008f, 0.0f}, cf);
                expect(body_pose(rb).x == expected_x && go->transform()->position().x == expected_x &&
                           col->built_relative.tx == 0.0f && col->built_relative.ty == 0.0f &&
                           col->build_seq == b0 &&
                           std::find(hit_pos_edge.begin(), hit_pos_edge.end(), col) != hit_pos_edge.end() &&
                           std::find(hit_neg_edge.begin(), hit_neg_edge.end(), col) != hit_neg_edge.end(),
                       "42: small kinematic step at x=32768 updates Transform & keeps zero fixture offset");

                destroy(go);
                flush_graveyard();
            }
            set_substep_cache_enabled_for_test(true);
        }

        // 43. Finite Rigidbody2D.position (and MovePosition) recovers an invalid NaN Transform and restores fixtures
        //     for both Static and Kinematic bodies in both cached and uncached modes.
        {
            const float kNaN = std::numeric_limits<float>::quiet_NaN();
            for (bool cache_on : {false, true}) {
                for (int body_type : {2, 1}) {  // 2 Static, 1 Kinematic
                    begin();
                    set_substep_cache_enabled_for_test(cache_on);
                    settings().gravity = {0, 0};
                    settings().auto_sync_transforms = true;
                    ContactFilter cf;
                    cf.use_triggers = true;

                    GameObject* go = make_go("nan_recover_rb", {0.0f, 0.0f, 0.0f});
                    Rigidbody2D* rb = add_body(go, body_type);
                    Collider2D* col = add_box(go, {1.0f, 1.0f}, true);
                    sync_transforms();
                    expect(col->fixtures.size() == 1 && col->fixtures[0]->GetAABB(0).IsValid(),
                           "43: body starts with 1 valid fixture");

                    // Move Transform to NaN -> fixtures destroyed cleanly.
                    go->transform()->set_position({kNaN, 0.0f, 0.0f});
                    sync_transforms();
                    simulate(0.02f);
                    expect(col->fixtures.empty() && col->error_state == ColliderErrorState::NoShapes,
                           "43: NaN Transform clears fixtures");

                    // Recover via Rigidbody2D.position = (5, 0) and step 3 times.
                    set_body_position(rb, {5.0f, 0.0f});
                    for (int i = 0; i < 3; i++) simulate(0.02f);

                    const Vector3 pos = go->transform()->position();
                    const auto hits = overlap_point({5.0f, 0.0f}, cf);
                    expect(std::isfinite(pos.x) && std::isfinite(pos.y) &&
                               std::fabs(pos.x - 5.0f) < 1e-5f && std::fabs(pos.y) < 1e-5f &&
                               std::fabs(body_pose(rb).x - 5.0f) < 1e-5f &&
                               col->fixtures.size() == 1 && col->fixtures[0]->GetAABB(0).IsValid() &&
                               col->error_state == ColliderErrorState::None &&
                               std::find(hits.begin(), hits.end(), col) != hits.end(),
                           "43: finite set_body_position recovers NaN Transform and restores fixtures");

                    // Also verify MovePosition recovery for Kinematic bodies.
                    if (body_type == 1) {
                        go->transform()->set_position({kNaN, 0.0f, 0.0f});
                        sync_transforms();
                        simulate(0.02f);
                        expect(col->fixtures.empty(), "43: second NaN Transform clears kinematic fixtures");

                        rb->move_position = true;
                        rb->move_target = {9.0f, 0.0f};
                        note_move(rb, true, false);
                        for (int i = 0; i < 3; i++) simulate(0.02f);

                        const Vector3 mpos = go->transform()->position();
                        const auto mhits = overlap_point({9.0f, 0.0f}, cf);
                        expect(std::isfinite(mpos.x) && std::fabs(mpos.x - 9.0f) < 1e-5f &&
                                   col->fixtures.size() == 1 && col->fixtures[0]->GetAABB(0).IsValid() &&
                                   std::find(mhits.begin(), mhits.end(), col) != mhits.end(),
                               "43: finite MovePosition recovers NaN Transform and restores kinematic fixtures");
                    }

                    destroy(go);
                    flush_graveyard();
                }
            }
            set_substep_cache_enabled_for_test(true);
        }

        // 44. Nested Rigidbody2D synchronization (Unity 6000.3 parity):
        //     - Simulated Kinematic child rides with an awake non-static ancestor Rigidbody2D (no drift across
        //       patrols, localScale.x = +/-1 flips, rotations, offsets, FreezeAll, or sleeping initial state),
        //       while MovePosition / MoveRotation still win on their targeted channel(s).
        //     - Dynamic (awake, sleeping, FreezeAll) and Static children keep their own Box2D world pose when an
        //       ancestor body writes its Transform; Static or sleeping ancestors block Kinematic propagation.
        //     - External Transform moves sync all descendant body types; non-simulated children follow Transform.
        {
            auto near_f = [](float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; };
            constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
            for (bool cache_on : {false, true}) {
                const char* tag = cache_on ? "[cached] 44" : "[uncached] 44";

                // 44a. Patrolling Dynamic parent (vx = +/-3, flipping localScale.x = +/-1) + Kinematic child at
                //      localPosition = (0, 0, 0) over 200 steps (10 flips): zero drift + collider tracks parent.
                {
                    begin();
                    set_substep_cache_enabled_for_test(cache_on);
                    settings().gravity = {0, 0};
                    settings().auto_sync_transforms = false;
                    ContactFilter cf{};

                    GameObject* p = make_go("patrol_parent", {100.0f, 5.0f, 0.0f});
                    Rigidbody2D* prb = add_body(p, 0);  // Dynamic
                    prb->gravity_scale = 0.0f;
                    prb->linear_damping = 0.0f;
                    GameObject* c = make_go("patrol_kin_child", {0.0f, 0.0f, 0.0f});
                    c->transform()->set_parent(p->transform(), false);
                    Rigidbody2D* crb = add_body(c, 1);  // Kinematic
                    crb->sleep_mode = 2;  // StartAsleep: awake parent must wake and drive it
                    Collider2D* ccol = add_box(c, {0.5f, 0.5f}, false);
                    sync_transforms();
                    expect(!crb->body->IsAwake(), (std::string(tag) + "a: child starts asleep").c_str());

                    float dir = 1.0f;
                    bool locked_all = true;
                    for (int leg = 0; leg < 10; leg++) {
                        set_scale(p, {dir, 1.0f, 1.0f});
                        set_body_velocity(prb, {3.0f * dir, 0.0f});
                        for (int s = 0; s < 20; s++) {
                            simulate(0.02f);
                            const Vector3 pp = p->transform()->position();
                            const Vector3 cp = c->transform()->position();
                            const Vector3 clp = c->transform()->local_position;
                            const Pose crbp = body_pose(crb);
                            if (!near_f(clp.x, 0.0f) || !near_f(clp.y, 0.0f) ||
                                !near_f(cp.x, pp.x) || !near_f(crbp.x, pp.x) || !crb->body->IsAwake()) {
                                locked_all = false;
                            }
                        }
                        const Vector3 pp = p->transform()->position();
                        const auto hits = overlap_point({pp.x, pp.y}, cf);
                        if (std::find(hits.begin(), hits.end(), ccol) == hits.end()) locked_all = false;
                        dir = -dir;
                    }
                    expect(locked_all,
                           (std::string(tag) + "a: Kinematic child stays locked at localPosition=(0,0,0) across 200 steps and 10 scale flips").c_str());

                    // Kinematic child with FreezeAll still rides with awake Dynamic parent.
                    crb->constraints = 7;
                    body_changed(crb);
                    set_body_velocity(prb, {3.0f, 0.0f});
                    simulate(0.02f);
                    expect(near_f(c->transform()->local_position.x, 0.0f) &&
                               near_f(c->transform()->position().x, p->transform()->position().x) &&
                               near_f(body_pose(crb).x, p->transform()->position().x),
                           (std::string(tag) + "a: Kinematic child with FreezeAll still rides with parent").c_str());

                    // Kinematic child with simulated=false follows parent Transform without moving disabled b2Body.
                    const float before_unsim_x = body_pose(crb).x;
                    crb->simulated = false;
                    body_changed(crb);
                    simulate(0.02f);
                    expect(near_f(c->transform()->local_position.x, 0.0f) &&
                               near_f(c->transform()->position().x, p->transform()->position().x) &&
                               near_f(body_pose(crb).x, before_unsim_x),
                           (std::string(tag) + "a: simulated=false Kinematic child follows Transform without updating b2Body").c_str());

                    destroy(p);
                    flush_graveyard();
                }

                // 44b. Kinematic child velocity vs parent awake/sleep transition, MovePosition, MoveRotation,
                //      and pushing a Dynamic box while riding with Dynamic parent.
                {
                    begin();
                    set_substep_cache_enabled_for_test(cache_on);
                    settings().gravity = {0, 0};
                    settings().auto_sync_transforms = false;

                    // Awake stationary Dynamic parent suppresses Kinematic child linearVelocity until parent sleeps.
                    GameObject* p = make_go("sleep_trans_p", {100.0f, 0.0f, 0.0f});
                    Rigidbody2D* prb = add_body(p, 0);
                    prb->gravity_scale = 0.0f;
                    GameObject* c = make_go("sleep_trans_c", {0.0f, 0.0f, 0.0f});
                    c->transform()->set_parent(p->transform(), false);
                    Rigidbody2D* crb = add_body(c, 1);
                    sync_transforms();
                    set_body_velocity(crb, {1.0f, 0.0f});
                    for (int i = 0; i < 5; i++) simulate(0.02f);
                    expect(prb->body->IsAwake() && near_f(c->transform()->position().x, 100.0f) &&
                               near_f(body_pose(crb).x, 100.0f),
                           (std::string(tag) + "b: awake Dynamic parent holds Kinematic child despite child velocity").c_str());
                    prb->body->SetAwake(false);
                    simulate(0.02f);
                    expect(!prb->body->IsAwake() && near_f(c->transform()->position().x, 100.02f) &&
                               near_f(body_pose(crb).x, 100.02f),
                           (std::string(tag) + "b: sleeping Dynamic parent lets Kinematic child move by velocity").c_str());

                    // MovePosition and MoveRotation on Kinematic child win on their respective channel(s).
                    p->transform()->set_position({100.0f, 0.0f, 0.0f});
                    c->transform()->set_local_position({0.0f, 0.0f, 0.0f});
                    sync_transforms();
                    set_body_velocity(prb, {3.0f, 0.0f});
                    set_body_velocity(crb, {0.0f, 0.0f});
                    crb->move_position = true;
                    crb->move_target = {105.0f, 0.0f};
                    note_move(crb, true, false);
                    simulate(0.02f);
                    expect(near_f(p->transform()->position().x, 100.06f) &&
                               near_f(c->transform()->position().x, 105.0f) &&
                               near_f(c->transform()->local_position.x, 4.94f) &&
                               near_f(body_pose(crb).x, 105.0f),
                           (std::string(tag) + "b: MovePosition overrides position channel on Kinematic child").c_str());
                    // Next step without MovePosition rides along at new localPosition = 4.94.
                    simulate(0.02f);
                    expect(near_f(p->transform()->position().x, 100.12f) &&
                               near_f(c->transform()->position().x, 105.06f) &&
                               near_f(c->transform()->local_position.x, 4.94f) &&
                               near_f(body_pose(crb).x, 105.06f),
                           (std::string(tag) + "b: step after MovePosition rides at updated localPosition").c_str());
                    // MoveRotation alone rotates child while position continues riding with parent.
                    crb->move_rotation = true;
                    crb->move_angle = 45.0f * kDegToRad;
                    note_move(crb, false, true);
                    simulate(0.02f);
                    expect(near_f(p->transform()->position().x, 100.18f) &&
                               near_f(c->transform()->position().x, 105.12f) &&
                               near_f(c->transform()->local_position.x, 4.94f) &&
                               near_f(body_pose(crb).angle, 45.0f * kDegToRad, 1e-3f) &&
                               near_f(transform_pose(c->transform()).angle, 45.0f * kDegToRad, 1e-3f),
                           (std::string(tag) + "b: MoveRotation alone rotates Kinematic child while position rides with parent").c_str());

                    // Kinematic child riding with Dynamic parent physically pushes a Dynamic box.
                    GameObject* p2 = make_go("pusher_parent", {200.0f, 0.0f, 0.0f});
                    Rigidbody2D* p2rb = add_body(p2, 0);
                    p2rb->gravity_scale = 0.0f;
                    GameObject* c2 = make_go("pusher_child", {0.0f, 0.0f, 0.0f});
                    c2->transform()->set_parent(p2->transform(), false);
                    Rigidbody2D* c2rb = add_body(c2, 1);
                    add_box(c2, {1.0f, 1.0f}, false);
                    GameObject* box = make_go("pushed_box", {201.2f, 0.0f, 0.0f});
                    Rigidbody2D* boxrb = add_body(box, 0);
                    boxrb->gravity_scale = 0.0f;
                    add_box(box, {1.0f, 1.0f}, false);
                    sync_transforms();
                    set_body_velocity(p2rb, {10.0f, 0.0f});
                    for (int i = 0; i < 5; i++) simulate(0.02f);
                    expect(near_f(c2->transform()->local_position.x, 0.0f) &&
                               near_f(body_pose(c2rb).x, p2->transform()->position().x) &&
                               box->transform()->position().x > 201.35f,
                           (std::string(tag) + "b: riding Kinematic child pushes Dynamic obstacle while staying locked").c_str());

                    destroy(box);
                    destroy(p2);
                    destroy(p);
                    flush_graveyard();
                }

                // 44c. Static and Dynamic children (awake, sleeping, FreezeAll), Static parent rb.position,
                //      and external Transform moves on parent.
                {
                    begin();
                    set_substep_cache_enabled_for_test(cache_on);
                    settings().gravity = {0, 0};
                    settings().auto_sync_transforms = false;

                    GameObject* p = make_go("mixed_parent", {100.0f, 0.0f, 0.0f});
                    Rigidbody2D* prb = add_body(p, 0);
                    prb->gravity_scale = 0.0f;

                    GameObject* cs = make_go("child_static", {0.0f, 0.0f, 0.0f});
                    cs->transform()->set_parent(p->transform(), false);
                    Rigidbody2D* csrb = add_body(cs, 2);  // Static

                    GameObject* cd_awake = make_go("child_dyn_awake", {0.0f, 0.0f, 0.0f});
                    cd_awake->transform()->set_parent(p->transform(), false);
                    Rigidbody2D* cd_awake_rb = add_body(cd_awake, 0);
                    cd_awake_rb->gravity_scale = 0.0f;

                    GameObject* cd_sleep = make_go("child_dyn_sleep", {0.0f, 0.0f, 0.0f});
                    cd_sleep->transform()->set_parent(p->transform(), false);
                    Rigidbody2D* cd_sleep_rb = add_body(cd_sleep, 0);
                    cd_sleep_rb->gravity_scale = 0.0f;
                    cd_sleep_rb->sleep_mode = 2;

                    GameObject* cd_freeze = make_go("child_dyn_freeze", {0.0f, 0.0f, 0.0f});
                    cd_freeze->transform()->set_parent(p->transform(), false);
                    Rigidbody2D* cd_freeze_rb = add_body(cd_freeze, 0);
                    cd_freeze_rb->gravity_scale = 0.0f;
                    cd_freeze_rb->constraints = 7;  // FreezeAll (box2d_type == b2_kinematicBody, Unity Dynamic)

                    sync_transforms();
                    set_body_velocity(prb, {3.0f, 0.0f});
                    simulate(0.02f);
                    expect(near_f(p->transform()->position().x, 100.06f) &&
                               near_f(cs->transform()->position().x, 100.0f) &&
                               near_f(cs->transform()->local_position.x, -0.06f) &&
                               near_f(body_pose(csrb).x, 100.0f) &&
                               near_f(cd_awake->transform()->position().x, 100.0f) &&
                               near_f(cd_awake->transform()->local_position.x, -0.06f) &&
                               near_f(cd_sleep->transform()->position().x, 100.0f) &&
                               near_f(cd_sleep->transform()->local_position.x, -0.06f) &&
                               !cd_sleep_rb->body->IsAwake() &&
                               near_f(cd_freeze->transform()->position().x, 100.0f) &&
                               near_f(cd_freeze->transform()->local_position.x, -0.06f),
                           (std::string(tag) + "c: Static and Dynamic (awake/sleep/FreezeAll) children keep world pose").c_str());

                    // Static parent moved via set_body_position does NOT drive Kinematic child (not awake).
                    GameObject* sp = make_go("stat_parent", {100.0f, 10.0f, 0.0f});
                    Rigidbody2D* sprb = add_body(sp, 2);
                    GameObject* sk = make_go("stat_p_kin_c", {0.0f, 0.0f, 0.0f});
                    sk->transform()->set_parent(sp->transform(), false);
                    Rigidbody2D* skrb = add_body(sk, 1);
                    sync_transforms();
                    set_body_position(sprb, {105.0f, 10.0f});
                    simulate(0.02f);
                    expect(near_f(sp->transform()->position().x, 105.0f) &&
                               near_f(sk->transform()->position().x, 100.0f) &&
                               near_f(sk->transform()->local_position.x, -5.0f) &&
                               near_f(body_pose(skrb).x, 100.0f),
                           (std::string(tag) + "c: Static parent set_body_position does not drive Kinematic child").c_str());

                    // External Transform.set_position on parent moves all child body types together.
                    GameObject* tp = make_go("tmove_parent", {100.0f, 20.0f, 0.0f});
                    Rigidbody2D* tprb = add_body(tp, 0);
                    tprb->gravity_scale = 0.0f;
                    GameObject* tk = make_go("tmove_k", {0.0f, 0.0f, 0.0f});
                    tk->transform()->set_parent(tp->transform(), false);
                    Rigidbody2D* tkrb = add_body(tk, 1);
                    GameObject* ts = make_go("tmove_s", {0.0f, 0.0f, 0.0f});
                    ts->transform()->set_parent(tp->transform(), false);
                    Rigidbody2D* tsrb = add_body(ts, 2);
                    GameObject* td = make_go("tmove_d", {0.0f, 0.0f, 0.0f});
                    td->transform()->set_parent(tp->transform(), false);
                    Rigidbody2D* tdrb = add_body(td, 0);
                    tdrb->gravity_scale = 0.0f;
                    tdrb->sleep_mode = 2;
                    sync_transforms();
                    tp->transform()->set_position({105.0f, 20.0f, 0.0f});
                    simulate(0.02f);
                    expect(near_f(body_pose(tkrb).x, 105.0f) && near_f(tk->transform()->local_position.x, 0.0f) &&
                               near_f(body_pose(tsrb).x, 105.0f) && near_f(ts->transform()->local_position.x, 0.0f) &&
                               near_f(body_pose(tdrb).x, 105.0f) && near_f(td->transform()->local_position.x, 0.0f) &&
                               tdrb->body->IsAwake(),
                           (std::string(tag) + "c: external Transform move on parent syncs Static/Kinematic/Dynamic children").c_str());

                    destroy(tp);
                    destroy(sp);
                    destroy(p);
                    flush_graveyard();
                }

                // 44d. Nested rotation, negative parent scale with local offset + local rotation, 3-level chains,
                //      and interpolation with a riding Kinematic child.
                {
                    begin();
                    set_substep_cache_enabled_for_test(cache_on);
                    settings().gravity = {0, 0};
                    settings().auto_sync_transforms = false;

                    // Rotating Dynamic parent (w = 90 deg/s) + Kinematic child at local (1, 0, 0).
                    GameObject* rp = make_go("rot_parent", {100.0f, 0.0f, 0.0f});
                    Rigidbody2D* rprb = add_body(rp, 0);
                    rprb->gravity_scale = 0.0f;
                    rprb->angular_damping = 0.0f;
                    GameObject* rc = make_go("rot_kin_child", {1.0f, 0.0f, 0.0f});
                    rc->transform()->set_parent(rp->transform(), false);
                    Rigidbody2D* rcrb = add_body(rc, 1);
                    sync_transforms();
                    set_body_angular_velocity(rprb, 90.0f);
                    for (int i = 0; i < 5; i++) simulate(0.02f);  // 9 deg
                    const float a9 = 9.0f * kDegToRad;
                    expect(near_f(rc->transform()->local_position.x, 1.0f) &&
                               near_f(rc->transform()->local_position.y, 0.0f) &&
                               near_f(rc->transform()->position().x, 100.0f + std::cos(a9), 1e-3f) &&
                               near_f(rc->transform()->position().y, std::sin(a9), 1e-3f) &&
                               near_f(body_pose(rcrb).x, 100.0f + std::cos(a9), 1e-3f) &&
                               near_f(body_pose(rcrb).y, std::sin(a9), 1e-3f) &&
                               near_f(body_pose(rcrb).angle, a9, 1e-3f),
                           (std::string(tag) + "d: rotating Dynamic parent orbits Kinematic child preserving local offset").c_str());

                    // Moving Dynamic parent with localScale.x = -1 + Kinematic child with offset (2,0) & localRot 30 deg.
                    GameObject* np = make_go("neg_scale_p", {100.0f, 30.0f, 0.0f});
                    set_scale(np, {-1.0f, 1.0f, 1.0f});
                    Rigidbody2D* nprb = add_body(np, 0);
                    nprb->gravity_scale = 0.0f;
                    GameObject* nc = make_go("neg_scale_c", {2.0f, 0.0f, 0.0f});
                    nc->transform()->set_parent(np->transform(), false);
                    nc->transform()->set_local_rotation({0.0f, 0.0f, std::sin(15.0f * kDegToRad), std::cos(15.0f * kDegToRad)});
                    Rigidbody2D* ncrb = add_body(nc, 1);
                    sync_transforms();
                    set_body_velocity(nprb, {3.0f, 0.0f});
                    simulate(0.02f);
                    expect(near_f(np->transform()->position().x, 100.06f) &&
                               near_f(nc->transform()->local_position.x, 2.0f) &&
                               near_f(nc->transform()->position().x, 98.06f) &&
                               near_f(body_pose(ncrb).x, 98.06f) &&
                               near_f(body_pose(ncrb).angle, -30.0f * kDegToRad, 1e-3f),
                           (std::string(tag) + "d: negative parent scale preserves Kinematic child local offset and mirrored angle").c_str());

                    // 3-level chains:
                    //   (1) Dyn(awake) -> Empty -> Kin: Kin rides with Dyn.
                    //   (2) Dyn(awake) -> Kin -> Kin: both ride with Dyn.
                    //   (3) Dyn(awake) -> Static -> Kin(vx=1): Static blocks propagation, Kin moves by vx=1.
                    //   (4) Dyn(awake) -> Dyn(sleep) -> Kin(vx=1): sleeping Dyn blocks propagation, Kin moves by vx=1.
                    //   (5) Dyn(awake) -> Rb(simulated=false) -> Kin(vx=1): non-simulated Rb is skipped, Kin rides with Dyn.
                    GameObject* c1_p = make_go("c1_p", {100.0f, 40.0f, 0.0f});
                    Rigidbody2D* c1_prb = add_body(c1_p, 0);
                    c1_prb->gravity_scale = 0.0f;
                    GameObject* c1_m = make_go("c1_m", {0.0f, 0.0f, 0.0f});
                    c1_m->transform()->set_parent(c1_p->transform(), false);
                    GameObject* c1_g = make_go("c1_g", {0.0f, 0.0f, 0.0f});
                    c1_g->transform()->set_parent(c1_m->transform(), false);
                    Rigidbody2D* c1_grb = add_body(c1_g, 1);

                    GameObject* c2_p = make_go("c2_p", {100.0f, 50.0f, 0.0f});
                    Rigidbody2D* c2_prb = add_body(c2_p, 0);
                    c2_prb->gravity_scale = 0.0f;
                    GameObject* c2_m = make_go("c2_m", {0.0f, 0.0f, 0.0f});
                    c2_m->transform()->set_parent(c2_p->transform(), false);
                    Rigidbody2D* c2_mrb = add_body(c2_m, 1);
                    GameObject* c2_g = make_go("c2_g", {0.0f, 0.0f, 0.0f});
                    c2_g->transform()->set_parent(c2_m->transform(), false);
                    Rigidbody2D* c2_grb = add_body(c2_g, 1);

                    GameObject* c3_p = make_go("c3_p", {100.0f, 60.0f, 0.0f});
                    Rigidbody2D* c3_prb = add_body(c3_p, 0);
                    c3_prb->gravity_scale = 0.0f;
                    GameObject* c3_m = make_go("c3_m", {0.0f, 0.0f, 0.0f});
                    c3_m->transform()->set_parent(c3_p->transform(), false);
                    add_body(c3_m, 2);  // Static
                    GameObject* c3_g = make_go("c3_g", {0.0f, 0.0f, 0.0f});
                    c3_g->transform()->set_parent(c3_m->transform(), false);
                    Rigidbody2D* c3_grb = add_body(c3_g, 1);

                    GameObject* c4_p = make_go("c4_p", {100.0f, 70.0f, 0.0f});
                    Rigidbody2D* c4_prb = add_body(c4_p, 0);
                    c4_prb->gravity_scale = 0.0f;
                    GameObject* c4_m = make_go("c4_m", {0.0f, 0.0f, 0.0f});
                    c4_m->transform()->set_parent(c4_p->transform(), false);
                    Rigidbody2D* c4_mrb = add_body(c4_m, 0);
                    c4_mrb->gravity_scale = 0.0f;
                    c4_mrb->sleep_mode = 2;  // StartAsleep
                    GameObject* c4_g = make_go("c4_g", {0.0f, 0.0f, 0.0f});
                    c4_g->transform()->set_parent(c4_m->transform(), false);
                    Rigidbody2D* c4_grb = add_body(c4_g, 1);

                    GameObject* c5_p = make_go("c5_p", {100.0f, 75.0f, 0.0f});
                    Rigidbody2D* c5_prb = add_body(c5_p, 0);
                    c5_prb->gravity_scale = 0.0f;
                    GameObject* c5_m = make_go("c5_m", {0.0f, 0.0f, 0.0f});
                    c5_m->transform()->set_parent(c5_p->transform(), false);
                    Rigidbody2D* c5_mrb = add_body(c5_m, 2);  // Static, simulated=false
                    c5_mrb->simulated = false;
                    GameObject* c5_g = make_go("c5_g", {0.0f, 0.0f, 0.0f});
                    c5_g->transform()->set_parent(c5_m->transform(), false);
                    Rigidbody2D* c5_grb = add_body(c5_g, 1);

                    sync_transforms();
                    set_body_velocity(c1_prb, {3.0f, 0.0f});
                    set_body_velocity(c2_prb, {3.0f, 0.0f});
                    set_body_velocity(c3_prb, {3.0f, 0.0f});
                    set_body_velocity(c3_grb, {1.0f, 0.0f});
                    set_body_velocity(c4_prb, {3.0f, 0.0f});
                    set_body_velocity(c4_grb, {1.0f, 0.0f});
                    set_body_velocity(c5_prb, {3.0f, 0.0f});
                    set_body_velocity(c5_grb, {1.0f, 0.0f});
                    simulate(0.02f);

                    expect(near_f(c1_g->transform()->position().x, 100.06f) && near_f(body_pose(c1_grb).x, 100.06f) &&
                               near_f(c2_m->transform()->position().x, 100.06f) && near_f(body_pose(c2_mrb).x, 100.06f) &&
                               near_f(c2_g->transform()->position().x, 100.06f) && near_f(body_pose(c2_grb).x, 100.06f) &&
                               near_f(c3_m->transform()->position().x, 100.0f) &&
                               near_f(c3_g->transform()->position().x, 100.02f) && near_f(body_pose(c3_grb).x, 100.02f) &&
                               near_f(c4_m->transform()->position().x, 100.0f) && !c4_mrb->body->IsAwake() &&
                               near_f(c4_g->transform()->position().x, 100.02f) && near_f(body_pose(c4_grb).x, 100.02f) &&
                               near_f(c5_m->transform()->position().x, 100.06f) && near_f(body_pose(c5_mrb).x, 100.0f) &&
                               near_f(c5_g->transform()->position().x, 100.06f) &&
                               near_f(c5_g->transform()->local_position.x, 0.0f) &&
                               near_f(body_pose(c5_grb).x, 100.06f),
                           (std::string(tag) + "d: 3-level chains match Unity propagation/blocking rules").c_str());

                    // Interpolated Dynamic parent + riding Kinematic child (interpolation = None and Interpolate).
                    GameObject* ip = make_go("interp_ride_p", {0.0f, 80.0f, 0.0f});
                    Rigidbody2D* iprb = add_body(ip, 0);
                    iprb->gravity_scale = 0.0f;
                    iprb->interpolation = 1;
                    GameObject* ic0 = make_go("interp_ride_c0", {0.0f, 0.0f, 0.0f});
                    ic0->transform()->set_parent(ip->transform(), false);
                    Rigidbody2D* ic0rb = add_body(ic0, 1);
                    ic0rb->interpolation = 0;
                    GameObject* ic1 = make_go("interp_ride_c1", {1.0f, 0.0f, 0.0f});
                    ic1->transform()->set_parent(ip->transform(), false);
                    Rigidbody2D* ic1rb = add_body(ic1, 1);
                    ic1rb->interpolation = 1;
                    sync_transforms();
                    set_body_velocity(iprb, {10.0f, 0.0f});
                    fixed_update(0.02f, 0.02);    // 0.0 -> 0.2
                    frame_update(0.01f, 0.03);    // t = 0.5 -> 0.1
                    const float c0_mid = ic0->transform()->position().x;
                    const float c1_mid = ic1->transform()->position().x;
                    reset_interpolation();
                    fixed_update(0.02f, 0.04);    // 0.2 -> 0.4
                    expect(near_f(c0_mid, 0.1f) && near_f(c1_mid, 1.1f) &&
                               near_f(ic0->transform()->local_position.x, 0.0f) &&
                               near_f(ic1->transform()->local_position.x, 1.0f) &&
                               near_f(body_pose(ic0rb).x, 0.4f) && near_f(body_pose(ic1rb).x, 1.4f),
                           (std::string(tag) + "d: interpolated Dynamic parent + Kinematic children stay locked across interp/reset").c_str());

                    destroy(ip);
                    destroy(c5_p);
                    destroy(c4_p);
                    destroy(c3_p);
                    destroy(c2_p);
                    destroy(c1_p);
                    destroy(np);
                    destroy(rp);
                    flush_graveyard();
                }

                // 44e. Additional edge cases:
                //      - MovePosition on a driven Kinematic child under a rotating parent (rotation rides, position wins).
                //      - Physics2D.simulationLayers-held Kinematic child under awake moving Dynamic parent, and
                //        held Dynamic parent above a simulated Kinematic child.
                //      - Driven Kinematic child with active interp_displayed visual pose receiving non-finite
                //        MovePosition({NaN, 0}) properly invalidates via clear_interp_display().
                {
                    begin();
                    set_substep_cache_enabled_for_test(cache_on);
                    settings().gravity = {0, 0};
                    settings().auto_sync_transforms = false;
                    ContactFilter cf{};

                    // MovePosition on a driven Kinematic child under a rotating Dynamic parent.
                    GameObject* rmp = make_go("rot_mp_parent", {100.0f, 0.0f, 0.0f});
                    Rigidbody2D* rmprb = add_body(rmp, 0);
                    rmprb->gravity_scale = 0.0f;
                    rmprb->angular_damping = 0.0f;
                    GameObject* rmc = make_go("rot_mp_child", {1.0f, 0.0f, 0.0f});
                    rmc->transform()->set_parent(rmp->transform(), false);
                    Rigidbody2D* rmcrb = add_body(rmc, 1);
                    sync_transforms();
                    set_body_angular_velocity(rmprb, 450.0f);  // 9 deg per 0.02s step
                    rmcrb->move_position = true;
                    rmcrb->move_target = {105.0f, 2.0f};
                    note_move(rmcrb, true, false);
                    simulate(0.02f);
                    const float a9 = 9.0f * kDegToRad;
                    expect(near_f(transform_pose(rmp->transform()).angle, a9, 1e-3f) &&
                               near_f(rmc->transform()->position().x, 105.0f) &&
                               near_f(rmc->transform()->position().y, 2.0f) &&
                               near_f(body_pose(rmcrb).x, 105.0f) &&
                               near_f(body_pose(rmcrb).y, 2.0f) &&
                               near_f(transform_pose(rmc->transform()).angle, a9, 1e-3f) &&
                               near_f(body_pose(rmcrb).angle, a9, 1e-3f),
                           (std::string(tag) + "e: MovePosition on driven Kinematic child under rotating parent keeps parent rotation while position wins").c_str());

                    // Physics2D.simulationLayers: held Kinematic child under awake moving Dynamic parent keeps world pose.
                    GameObject* hcp = make_go("held_child_p", {100.0f, 20.0f, 0.0f});
                    hcp->layer = 0;
                    Rigidbody2D* hcprb = add_body(hcp, 0);
                    hcprb->gravity_scale = 0.0f;
                    GameObject* hcc = make_go("held_child_c", {0.0f, 0.0f, 0.0f});
                    hcc->layer = 1;
                    hcc->transform()->set_parent(hcp->transform(), false);
                    Rigidbody2D* hccrb = add_body(hcc, 1);

                    // Physics2D.simulationLayers: held Dynamic parent above simulated Kinematic child does not drive child.
                    GameObject* hpp = make_go("held_parent_p", {100.0f, 30.0f, 0.0f});
                    hpp->layer = 1;
                    Rigidbody2D* hpprb = add_body(hpp, 0);
                    hpprb->gravity_scale = 0.0f;
                    GameObject* hpc = make_go("held_parent_c", {0.0f, 0.0f, 0.0f});
                    hpc->layer = 0;
                    hpc->transform()->set_parent(hpp->transform(), false);
                    Rigidbody2D* hpcrb = add_body(hpc, 1);

                    sync_transforms();
                    set_body_velocity(hcprb, {3.0f, 0.0f});
                    set_body_velocity(hpprb, {3.0f, 0.0f});
                    set_body_velocity(hpcrb, {1.0f, 0.0f});
                    simulate(0.02f, 1u << 0);  // layer 0 simulated, layer 1 held
                    expect(near_f(hcp->transform()->position().x, 100.06f) &&
                               near_f(hcc->transform()->position().x, 100.0f) &&
                               near_f(hcc->transform()->local_position.x, -0.06f) &&
                               near_f(body_pose(hccrb).x, 100.0f),
                           (std::string(tag) + "e: simulationLayers-held Kinematic child stays at held world pose under moving Dynamic parent").c_str());
                    expect(near_f(hpp->transform()->position().x, 100.0f) &&
                               near_f(body_pose(hpprb).x, 100.0f) &&
                               near_f(hpc->transform()->position().x, 100.02f) &&
                               near_f(hpc->transform()->local_position.x, 0.02f) &&
                               near_f(body_pose(hpcrb).x, 100.02f),
                           (std::string(tag) + "e: simulationLayers-held Dynamic parent does not drive simulated Kinematic child").c_str());

                    // Driven Kinematic child with active interp_displayed visual pose receiving non-finite
                    // MovePosition({NaN, 0}): clear_interp_display() must see was_displayed=true and invalidate
                    // cached transform/physics state so the next sync_transforms() reconciles b2Body back to Transform.
                    GameObject* nip = make_go("nan_interp_p", {0.0f, 50.0f, 0.0f});
                    Rigidbody2D* niprb = add_body(nip, 0);
                    niprb->gravity_scale = 0.0f;
                    niprb->interpolation = 0;  // keep parent Transform version steady on the awake stationary step
                    GameObject* nic = make_go("nan_interp_c", {1.0f, 0.0f, 0.0f});
                    nic->transform()->set_parent(nip->transform(), false);
                    Rigidbody2D* nicrb = add_body(nic, 1);
                    nicrb->interpolation = 1;
                    Collider2D* niccol = add_box(nic, {0.5f, 0.5f}, false);
                    sync_transforms();
                    set_body_velocity(niprb, {10.0f, 0.0f});
                    fixed_update(0.02f, 0.02);    // parent 0 -> 0.2, child 1.0 -> 1.2
                    frame_update(0.01f, 0.03);    // child displays interpolated visual pose at x = 1.1
                    expect(nicrb->interp_displayed && nicrb->has_synced_transform_pose &&
                               near_f(nic->transform()->position().x, 1.1f),
                           (std::string(tag) + "e: driven Kinematic child displays interpolated visual pose before NaN MovePosition").c_str());

                    set_body_velocity(niprb, {0.0f, 0.0f});  // awake stationary parent still drives child
                    nicrb->move_position = true;
                    nicrb->move_target = {std::numeric_limits<float>::quiet_NaN(), 50.0f};
                    note_move(nicrb, true, false);
                    simulate(0.02f);  // intentionally skip reset_interpolation() so interp_displayed is active
                    expect(!nicrb->interp_displayed && !nicrb->interp_valid && nicrb->interp_written_version == 0 &&
                               !nicrb->has_synced_transform_pose && nicrb->synced_transform_version == 0 &&
                               nicrb->written_version == 0 && nicrb->accounted_version == 0 &&
                               !nicrb->has_synced_body_basis,
                           (std::string(tag) + "e: non-finite MovePosition on driven interpolated Kinematic child invalidates caches via clear_interp_display").c_str());

                    sync_transforms();
                    const auto nic_hits = overlap_point({1.1f, 50.0f}, cf);
                    expect(std::isfinite(body_pose(nicrb).x) && near_f(body_pose(nicrb).x, 1.1f) &&
                               near_f(nic->transform()->position().x, 1.1f) &&
                               std::find(nic_hits.begin(), nic_hits.end(), niccol) != nic_hits.end(),
                           (std::string(tag) + "e: sync_transforms reconciles b2Body and collider back to Transform after NaN MovePosition").c_str());

                    destroy(nip);
                    destroy(hpp);
                    destroy(hcp);
                    destroy(rmp);
                    flush_graveyard();
                }
            }
            set_substep_cache_enabled_for_test(true);
        }
    }

    // 45. HingeJoint2D, TargetJoint2D, and RelativeJoint2D: deserialization, simulation, Unity 6 + Unity 2020 icalls,
    //     Instantiate cloning + connectedBody remapping, and for_each_native_ref parity.
    {
        auto near_f = [](float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; };
        auto quat_z_deg = [](float deg) -> Quaternion {
            const float half = deg * (3.14159265359f / 360.0f);
            return {0.0f, 0.0f, std::sin(half), std::cos(half)};
        };
        // 45a. Deserialization of HingeJoint2D (233), RelativeJoint2D (254), and TargetJoint2D (257) from a synthetic
        //      Unity 6 serialized file + RTTS schema.
        {
            namespace fs = std::filesystem;
            begin();
            auto push_le16 = [](std::vector<uint8_t>& b, uint16_t v) {
                b.push_back(uint8_t(v));
                b.push_back(uint8_t(v >> 8));
            };
            auto push_le32 = [](std::vector<uint8_t>& b, uint32_t v) {
                for (int i = 0; i < 4; i++) b.push_back(uint8_t(v >> (8 * i)));
            };
            auto push_le64 = [](std::vector<uint8_t>& b, uint64_t v) {
                for (int i = 0; i < 8; i++) b.push_back(uint8_t(v >> (8 * i)));
            };
            auto push_be32 = [](std::vector<uint8_t>& b, uint32_t v) {
                for (int i = 3; i >= 0; i--) b.push_back(uint8_t(v >> (8 * i)));
            };
            auto push_be64 = [](std::vector<uint8_t>& b, uint64_t v) {
                for (int i = 7; i >= 0; i--) b.push_back(uint8_t(v >> (8 * i)));
            };
            auto push_f32 = [&](std::vector<uint8_t>& b, float v) {
                uint32_t u = 0;
                std::memcpy(&u, &v, 4);
                push_le32(b, u);
            };
            auto push_rtts_str = [&](std::vector<uint8_t>& b, const std::string& s) {
                push_le32(b, uint32_t(s.size()));
                b.insert(b.end(), s.begin(), s.end());
            };
            auto push_unity_str = [&](std::vector<uint8_t>& b, const std::string& s) {
                push_le32(b, uint32_t(s.size()));
                b.insert(b.end(), s.begin(), s.end());
                while (b.size() % 4) b.push_back(0);
            };
            auto align4 = [](std::vector<uint8_t>& b) {
                while (b.size() % 4) b.push_back(0);
            };

            struct NodeSpec {
                uint8_t level;
                const char* type;
                const char* name;
                int32_t byte_size;
                uint32_t meta_flag;
            };
            constexpr uint32_t kAlign = 0x4000u;

            const std::vector<NodeSpec> bs_nodes = {
                {0, "BuildSettings", "Base", -1, 0},
                {1, "vector", "scenes", -1, 0},
                {2, "Array", "Array", -1, 0},
                {3, "int", "size", 4, 0},
                {3, "string", "data", -1, 0},
                {4, "Array", "Array", -1, kAlign},
                {5, "int", "size", 4, 0},
                {5, "char", "data", 1, 0},
            };
            const std::vector<NodeSpec> go_nodes = {
                {0, "GameObject", "Base", -1, 0},
                {1, "vector", "m_Component", -1, 0},
                {2, "Array", "Array", -1, 0},
                {3, "int", "size", 4, 0},
                {3, "ComponentPair", "data", 12, 0},
                {4, "PPtr<Component>", "component", 12, 0},
                {5, "int", "m_FileID", 4, 0},
                {5, "SInt64", "m_PathID", 8, 0},
                {1, "unsigned int", "m_Layer", 4, 0},
                {1, "string", "m_Name", -1, 0},
                {2, "Array", "Array", -1, kAlign},
                {3, "int", "size", 4, 0},
                {3, "char", "data", 1, 0},
                {1, "UInt16", "m_Tag", 2, 0},
                {1, "bool", "m_IsActive", 1, kAlign},
            };
            const std::vector<NodeSpec> tf_nodes = {
                {0, "Transform", "Base", -1, 0},
                {1, "PPtr<GameObject>", "m_GameObject", 12, 0},
                {2, "int", "m_FileID", 4, 0}, {2, "SInt64", "m_PathID", 8, 0},
                {1, "Quaternionf", "m_LocalRotation", 16, 0},
                {2, "float", "x", 4, 0}, {2, "float", "y", 4, 0}, {2, "float", "z", 4, 0}, {2, "float", "w", 4, 0},
                {1, "Vector3f", "m_LocalPosition", 12, 0},
                {2, "float", "x", 4, 0}, {2, "float", "y", 4, 0}, {2, "float", "z", 4, 0},
                {1, "Vector3f", "m_LocalScale", 12, 0},
                {2, "float", "x", 4, 0}, {2, "float", "y", 4, 0}, {2, "float", "z", 4, 0},
                {1, "vector", "m_Children", -1, 0},
                {2, "Array", "Array", -1, 0},
                {3, "int", "size", 4, 0},
                {3, "PPtr<Transform>", "data", 12, 0},
                {4, "int", "m_FileID", 4, 0}, {4, "SInt64", "m_PathID", 8, 0},
                {1, "PPtr<Transform>", "m_Father", 12, 0},
                {2, "int", "m_FileID", 4, 0}, {2, "SInt64", "m_PathID", 8, 0},
            };
            const std::vector<NodeSpec> rb_nodes = {
                {0, "Rigidbody2D", "Base", -1, 0},
                {1, "PPtr<GameObject>", "m_GameObject", 12, 0},
                {2, "int", "m_FileID", 4, 0}, {2, "SInt64", "m_PathID", 8, 0},
                {1, "int", "m_BodyType", 4, 0},
                {1, "bool", "m_Simulated", 1, kAlign},
                {1, "float", "m_Mass", 4, 0},
                {1, "float", "m_GravityScale", 4, 0},
            };
            const std::vector<NodeSpec> hinge_nodes = {
                {0, "HingeJoint2D", "Base", -1, 0},
                {1, "PPtr<GameObject>", "m_GameObject", 12, 0},
                {2, "int", "m_FileID", 4, 0}, {2, "SInt64", "m_PathID", 8, 0},
                {1, "UInt8", "m_Enabled", 1, kAlign},
                {1, "bool", "m_EnableCollision", 1, kAlign},
                {1, "PPtr<Rigidbody2D>", "m_ConnectedRigidBody", 12, 0},
                {2, "int", "m_FileID", 4, 0}, {2, "SInt64", "m_PathID", 8, 0},
                {1, "float", "m_BreakForce", 4, 0},
                {1, "float", "m_BreakTorque", 4, 0},
                {1, "int", "m_BreakAction", 4, 0},
                {1, "bool", "m_AutoConfigureConnectedAnchor", 1, kAlign},
                {1, "Vector2f", "m_Anchor", 8, 0},
                {2, "float", "x", 4, 0}, {2, "float", "y", 4, 0},
                {1, "Vector2f", "m_ConnectedAnchor", 8, 0},
                {2, "float", "x", 4, 0}, {2, "float", "y", 4, 0},
                {1, "bool", "m_UseConnectedAnchor", 1, kAlign},
                {1, "bool", "m_UseMotor", 1, kAlign},
                {1, "JointMotor2D", "m_Motor", 8, 0},
                {2, "float", "m_MotorSpeed", 4, 0}, {2, "float", "m_MaximumMotorForce", 4, 0},
                {1, "bool", "m_UseLimits", 1, kAlign},
                {1, "JointAngleLimits2D", "m_AngleLimits", 8, 0},
                {2, "float", "m_LowerAngle", 4, 0}, {2, "float", "m_UpperAngle", 4, 0},
            };
            const std::vector<NodeSpec> rel_nodes = {
                {0, "RelativeJoint2D", "Base", -1, 0},
                {1, "PPtr<GameObject>", "m_GameObject", 12, 0},
                {2, "int", "m_FileID", 4, 0}, {2, "SInt64", "m_PathID", 8, 0},
                {1, "UInt8", "m_Enabled", 1, kAlign},
                {1, "bool", "m_EnableCollision", 1, kAlign},
                {1, "PPtr<Rigidbody2D>", "m_ConnectedRigidBody", 12, 0},
                {2, "int", "m_FileID", 4, 0}, {2, "SInt64", "m_PathID", 8, 0},
                {1, "float", "m_BreakForce", 4, 0},
                {1, "float", "m_BreakTorque", 4, 0},
                {1, "int", "m_BreakAction", 4, 0},
                {1, "float", "m_MaxForce", 4, 0},
                {1, "float", "m_MaxTorque", 4, 0},
                {1, "float", "m_CorrectionScale", 4, 0},
                {1, "bool", "m_AutoConfigureOffset", 1, kAlign},
                {1, "Vector2f", "m_LinearOffset", 8, 0},
                {2, "float", "x", 4, 0}, {2, "float", "y", 4, 0},
                {1, "float", "m_AngularOffset", 4, 0},
            };
            const std::vector<NodeSpec> tgt_nodes = {
                {0, "TargetJoint2D", "Base", -1, 0},
                {1, "PPtr<GameObject>", "m_GameObject", 12, 0},
                {2, "int", "m_FileID", 4, 0}, {2, "SInt64", "m_PathID", 8, 0},
                {1, "UInt8", "m_Enabled", 1, kAlign},
                {1, "bool", "m_EnableCollision", 1, kAlign},
                {1, "PPtr<Rigidbody2D>", "m_ConnectedRigidBody", 12, 0},
                {2, "int", "m_FileID", 4, 0}, {2, "SInt64", "m_PathID", 8, 0},
                {1, "float", "m_BreakForce", 4, 0},
                {1, "float", "m_BreakTorque", 4, 0},
                {1, "int", "m_BreakAction", 4, 0},
                {1, "Vector2f", "m_Anchor", 8, 0},
                {2, "float", "x", 4, 0}, {2, "float", "y", 4, 0},
                {1, "Vector2f", "m_Target", 8, 0},
                {2, "float", "x", 4, 0}, {2, "float", "y", 4, 0},
                {1, "bool", "m_AutoConfigureTarget", 1, kAlign},
                {1, "float", "m_MaxForce", 4, 0},
                {1, "float", "m_DampingRatio", 4, 0},
                {1, "float", "m_Frequency", 4, 0},
            };

            std::vector<std::string> strings;
            std::unordered_map<std::string, uint32_t> str_idx;
            auto sid = [&](const std::string& s) -> uint32_t {
                auto it = str_idx.find(s);
                if (it != str_idx.end()) return it->second;
                uint32_t id = uint32_t(strings.size());
                strings.push_back(s);
                str_idx[s] = id;
                return id;
            };
            sid("");
            struct ClassDef {
                int32_t id;
                const char* name;
                const std::vector<NodeSpec>* nodes;
            };
            const ClassDef classes[] = {
                {1, "GameObject", &go_nodes},
                {4, "Transform", &tf_nodes},
                {50, "Rigidbody2D", &rb_nodes},
                {141, "BuildSettings", &bs_nodes},
                {233, "HingeJoint2D", &hinge_nodes},
                {254, "RelativeJoint2D", &rel_nodes},
                {257, "TargetJoint2D", &tgt_nodes},
            };
            for (const auto& c : classes) {
                sid(c.name);
                for (const auto& n : *c.nodes) {
                    sid(n.type);
                    sid(n.name);
                }
            }
            std::vector<uint8_t> schema;
            schema.insert(schema.end(), {'R', 'T', 'T', 'S'});
            push_le32(schema, 1);
            push_rtts_str(schema, "6000.0.60f1");
            push_rtts_str(schema, "synthetic joint2d schema");
            push_le32(schema, uint32_t(strings.size()));
            for (const std::string& s : strings) push_rtts_str(schema, s);
            push_le32(schema, 0);
            push_le32(schema, uint32_t(sizeof(classes) / sizeof(classes[0])));
            for (const auto& c : classes) {
                push_le32(schema, uint32_t(c.id));
                push_le32(schema, sid(c.name));
                push_le32(schema, sid(""));
                push_le32(schema, 0);
                push_le64(schema, 0);
                push_le32(schema, uint32_t(c.nodes->size()));
                for (const auto& n : *c.nodes) {
                    schema.push_back(n.level);
                    schema.push_back(0);
                    push_le16(schema, 1);
                    push_le32(schema, sid(n.type));
                    push_le32(schema, sid(n.name));
                    push_le32(schema, uint32_t(n.byte_size));
                    push_le32(schema, n.meta_flag);
                }
            }

            struct ObjSpec {
                int64_t path_id;
                int32_t class_id;
                std::vector<uint8_t> payload;
            };
            auto ser_go = [&](const std::string& name, const std::vector<int64_t>& comps) {
                std::vector<uint8_t> p;
                push_le32(p, uint32_t(comps.size()));
                for (int64_t cid : comps) {
                    push_le32(p, 0u);
                    push_le64(p, uint64_t(cid));
                }
                push_le32(p, 0u);
                push_unity_str(p, name);
                push_le16(p, 0u);
                p.push_back(1);
                align4(p);
                return p;
            };
            auto ser_tf = [&](int64_t go_id) {
                std::vector<uint8_t> p;
                push_le32(p, 0u); push_le64(p, uint64_t(go_id));
                push_f32(p, 0); push_f32(p, 0); push_f32(p, 0); push_f32(p, 1);
                push_f32(p, 0); push_f32(p, 0); push_f32(p, 0);
                push_f32(p, 1); push_f32(p, 1); push_f32(p, 1);
                push_le32(p, 0u);
                push_le32(p, 0u); push_le64(p, 0u);
                return p;
            };
            auto ser_rb = [&](int64_t go_id, int32_t type) {
                std::vector<uint8_t> p;
                push_le32(p, 0u); push_le64(p, uint64_t(go_id));
                push_le32(p, uint32_t(type));
                p.push_back(1); align4(p);
                push_f32(p, 1.0f);
                push_f32(p, 0.0f);
                return p;
            };
            std::vector<uint8_t> hinge_bin;
            push_le32(hinge_bin, 0u); push_le64(hinge_bin, 10u);  // m_GameObject
            hinge_bin.push_back(1); align4(hinge_bin);            // m_Enabled
            hinge_bin.push_back(1); align4(hinge_bin);            // m_EnableCollision
            push_le32(hinge_bin, 0u); push_le64(hinge_bin, 22u);  // m_ConnectedRigidBody
            push_f32(hinge_bin, 120.0f);                          // m_BreakForce
            push_f32(hinge_bin, 80.0f);                           // m_BreakTorque
            push_le32(hinge_bin, 2u);                             // m_BreakAction = Disable
            hinge_bin.push_back(0); align4(hinge_bin);            // m_AutoConfigureConnectedAnchor
            push_f32(hinge_bin, 0.5f); push_f32(hinge_bin, -0.25f);
            push_f32(hinge_bin, 1.5f); push_f32(hinge_bin, 2.5f);
            hinge_bin.push_back(0); align4(hinge_bin);            // m_UseConnectedAnchor
            hinge_bin.push_back(1); align4(hinge_bin);            // m_UseMotor
            push_f32(hinge_bin, 135.0f); push_f32(hinge_bin, 450.0f);  // m_Motor
            hinge_bin.push_back(1); align4(hinge_bin);            // m_UseLimits
            push_f32(hinge_bin, -45.0f); push_f32(hinge_bin, 60.0f);   // m_AngleLimits

            std::vector<uint8_t> rel_bin;
            push_le32(rel_bin, 0u); push_le64(rel_bin, 10u);
            rel_bin.push_back(1); align4(rel_bin);
            rel_bin.push_back(0); align4(rel_bin);
            push_le32(rel_bin, 0u); push_le64(rel_bin, 22u);
            push_f32(rel_bin, 500.0f);
            push_f32(rel_bin, 250.0f);
            push_le32(rel_bin, 1u);
            push_f32(rel_bin, 800.0f);
            push_f32(rel_bin, 400.0f);
            push_f32(rel_bin, 0.65f);
            rel_bin.push_back(0); align4(rel_bin);
            push_f32(rel_bin, 3.0f); push_f32(rel_bin, -2.0f);
            push_f32(rel_bin, 25.0f);

            std::vector<uint8_t> tgt_bin;
            push_le32(tgt_bin, 0u); push_le64(tgt_bin, 10u);
            tgt_bin.push_back(1); align4(tgt_bin);
            tgt_bin.push_back(0); align4(tgt_bin);
            push_le32(tgt_bin, 0u); push_le64(tgt_bin, 0u);
            push_f32(tgt_bin, 999.0f);
            push_f32(tgt_bin, 888.0f);
            push_le32(tgt_bin, 3u);
            push_f32(tgt_bin, 0.25f); push_f32(tgt_bin, 0.75f);
            push_f32(tgt_bin, 4.0f); push_f32(tgt_bin, -3.0f);
            tgt_bin.push_back(0); align4(tgt_bin);
            push_f32(tgt_bin, 600.0f);
            push_f32(tgt_bin, 0.85f);
            push_f32(tgt_bin, 4.5f);

            const std::vector<ObjSpec> objs = {
                {10, 1, ser_go("joint_owner", {11, 12, 13, 14, 15})},
                {11, 4, ser_tf(10)},
                {12, 50, ser_rb(10, 0)},
                {13, 233, hinge_bin},
                {14, 254, rel_bin},
                {15, 257, tgt_bin},
                {20, 1, ser_go("joint_other", {21, 22})},
                {21, 4, ser_tf(20)},
                {22, 50, ser_rb(20, 1)},
            };

            auto build_file = [&](const std::vector<ObjSpec>& file_objs) {
                std::vector<uint8_t> meta;
                const char* ver = "6000.0.60f1";
                meta.insert(meta.end(), ver, ver + std::strlen(ver) + 1);
                push_le32(meta, 5);
                meta.push_back(0);
                push_le32(meta, uint32_t(file_objs.size()));
                for (const auto& o : file_objs) {
                    push_le32(meta, uint32_t(o.class_id));
                    meta.push_back(0); meta.push_back(0xFF); meta.push_back(0xFF);
                    for (int i = 0; i < 16; i++) meta.push_back(0);
                }
                push_le32(meta, uint32_t(file_objs.size()));
                align4(meta);
                std::vector<uint8_t> data;
                std::vector<uint64_t> offsets(file_objs.size(), 0);
                for (size_t i = 0; i < file_objs.size(); i++) {
                    while (data.size() % 8) data.push_back(0);
                    offsets[i] = data.size();
                    data.insert(data.end(), file_objs[i].payload.begin(), file_objs[i].payload.end());
                }
                for (size_t i = 0; i < file_objs.size(); i++) {
                    push_le64(meta, uint64_t(file_objs[i].path_id));
                    push_le64(meta, offsets[i]);
                    push_le32(meta, uint32_t(file_objs[i].payload.size()));
                    push_le32(meta, uint32_t(i));
                }
                push_le32(meta, 0); push_le32(meta, 0); push_le32(meta, 0); meta.push_back(0);
                const uint64_t data_offset = (48 + meta.size() + 15) & ~uint64_t(15);
                const uint64_t file_size = data_offset + data.size();
                std::vector<uint8_t> out;
                push_be32(out, 0); push_be32(out, 0); push_be32(out, 22); push_be32(out, 0);
                for (int i = 0; i < 4; i++) out.push_back(0);
                push_be32(out, uint32_t(meta.size()));
                push_be64(out, file_size);
                push_be64(out, data_offset);
                push_be64(out, 0);
                out.insert(out.end(), meta.begin(), meta.end());
                out.resize(size_t(data_offset), 0);
                out.insert(out.end(), data.begin(), data.end());
                return out;
            };
            std::vector<uint8_t> bs_payload;
            push_le32(bs_payload, 1u);
            push_unity_str(bs_payload, "Assets/JointScene.unity");
            const std::vector<uint8_t> ggm_bin = build_file({{1, 141, bs_payload}});
            const std::vector<uint8_t> asset_bin = build_file(objs);

            const fs::path tmp = fs::temp_directory_path() / "radical_physics2d_joints_deser_test";
            std::error_code ec;
            fs::remove_all(tmp, ec);
            fs::create_directories(tmp / "data", ec);
            fs::create_directories(tmp / "schemas", ec);
            {
                std::ofstream f(tmp / "schemas" / "6000.0.60f1.bin", std::ios::binary);
                f.write(reinterpret_cast<const char*>(schema.data()), std::streamsize(schema.size()));
            }
            {
                std::ofstream f(tmp / "data" / "globalgamemanagers", std::ios::binary);
                f.write(reinterpret_cast<const char*>(ggm_bin.data()), std::streamsize(ggm_bin.size()));
            }
            {
                std::ofstream f(tmp / "data" / "sharedassets0.assets", std::ios::binary);
                f.write(reinterpret_cast<const char*>(asset_bin.data()), std::streamsize(asset_bin.size()));
            }
            const auto prev_cls_from_name = il2cpp::il2cpp_class_from_name;
            if (!il2cpp::il2cpp_class_from_name) {
                il2cpp::il2cpp_class_from_name = [](const Il2CppImage*, const char*, const char*) -> Il2CppClass* {
                    return nullptr;
                };
            }
            const bool opened = assets::open((tmp / "data").string(), (tmp / "schemas").string());
            expect(opened, "45a: synthetic joint2d asset DB opens");
            auto* sf = opened ? assets::db().file("sharedassets0.assets") : nullptr;
            auto* loaded_owner = sf ? fast_object_cast<GameObject>(assets::load(assets::db().find(sf, 10))) : nullptr;
            auto* loaded_other = sf ? fast_object_cast<GameObject>(assets::load(assets::db().find(sf, 20))) : nullptr;
            auto* loaded_other_rb = sf ? fast_object_cast<Rigidbody2D>(assets::load(assets::db().find(sf, 22))) : nullptr;
            auto* loaded_hinge = sf ? fast_object_cast<Joint2D>(assets::load(assets::db().find(sf, 13))) : nullptr;
            auto* loaded_rel = sf ? fast_object_cast<Joint2D>(assets::load(assets::db().find(sf, 14))) : nullptr;
            auto* loaded_tgt = sf ? fast_object_cast<Joint2D>(assets::load(assets::db().find(sf, 15))) : nullptr;
            expect(loaded_hinge && loaded_hinge->class_id == ClassID::HingeJoint2D &&
                       loaded_hinge->game_object == loaded_owner &&
                       loaded_hinge->connected_body_id == (loaded_other_rb ? loaded_other_rb->instance_id : -1) &&
                       loaded_hinge->enable_collision && loaded_hinge->break_force == 120.0f &&
                       loaded_hinge->break_torque == 80.0f && loaded_hinge->break_action == 2 &&
                       !loaded_hinge->auto_configure_connected_anchor &&
                       loaded_hinge->anchor.x == 0.5f && loaded_hinge->anchor.y == -0.25f &&
                       loaded_hinge->connected_anchor.x == 1.5f && loaded_hinge->connected_anchor.y == 2.5f &&
                       !loaded_hinge->use_connected_anchor && loaded_hinge->use_motor &&
                       loaded_hinge->motor_speed == 135.0f && loaded_hinge->motor_max_torque == 450.0f &&
                       loaded_hinge->use_limits && loaded_hinge->limits_min == -45.0f &&
                       loaded_hinge->limits_max == 60.0f,
                   "45a: HingeJoint2D deserializes all fields including nested m_Motor and m_AngleLimits");
            expect(loaded_rel && loaded_rel->class_id == ClassID::RelativeJoint2D &&
                       loaded_rel->game_object == loaded_owner &&
                       loaded_rel->connected_body_id == (loaded_other_rb ? loaded_other_rb->instance_id : -1) &&
                       loaded_rel->break_force == 500.0f && loaded_rel->break_torque == 250.0f &&
                       loaded_rel->break_action == 1 && loaded_rel->max_force == 800.0f &&
                       loaded_rel->max_torque == 400.0f && near_f(loaded_rel->correction_scale, 0.65f) &&
                       !loaded_rel->auto_configure_offset && loaded_rel->linear_offset.x == 3.0f &&
                       loaded_rel->linear_offset.y == -2.0f && loaded_rel->angular_offset == 25.0f,
                   "45a: RelativeJoint2D deserializes all fields");
            expect(loaded_tgt && loaded_tgt->class_id == ClassID::TargetJoint2D &&
                       loaded_tgt->game_object == loaded_owner && loaded_tgt->connected_body_id == 0 &&
                       loaded_tgt->break_force == 999.0f && loaded_tgt->break_torque == 888.0f &&
                       loaded_tgt->anchor.x == 0.25f && loaded_tgt->anchor.y == 0.75f &&
                       loaded_tgt->target.x == 4.0f && loaded_tgt->target.y == -3.0f &&
                       !loaded_tgt->auto_configure_target && loaded_tgt->max_force == 600.0f &&
                       near_f(loaded_tgt->damping_ratio, 0.85f) && loaded_tgt->frequency == 4.5f,
                   "45a: TargetJoint2D deserializes all fields");
            expect(loaded_hinge && player::verify_native_ref_mask_for_test(loaded_hinge) &&
                       loaded_rel && player::verify_native_ref_mask_for_test(loaded_rel) &&
                       loaded_tgt && player::verify_native_ref_mask_for_test(loaded_tgt),
                   "45a: for_each_native_ref mask covers HingeJoint2D/RelativeJoint2D/TargetJoint2D connectedBody");
            if (loaded_owner) destroy(loaded_owner);
            if (loaded_other) destroy(loaded_other);
            il2cpp::il2cpp_class_from_name = prev_cls_from_name;
            flush_graveyard();
            fs::remove_all(tmp, ec);
        }

        // 45b. HingeJoint2D: limits enforcement, motor rotation, referenceAngle/jointAngle/jointSpeed/limitState/
        //      GetMotorTorque, useConnectedAnchor, and Unity 6 + Unity 2020 icalls.
        {
            begin();
            settings().gravity = {0, 0};

            struct JointMotor2DTest {
                float speed;
                float max_torque;
            };
            struct JointAngleLimits2DTest {
                float min;
                float max;
            };
            using GetBoolF = bool (*)(intptr_t);
            using SetBoolF = void (*)(intptr_t, bool);
            using GetFloatF = float (*)(intptr_t);
            using GetIntF = int32_t (*)(intptr_t);
            using GetMotorTorqueF = float (*)(intptr_t, float);
            using GetMotorF = void (*)(intptr_t, JointMotor2DTest*);
            using SetMotorF = void (*)(intptr_t, const JointMotor2DTest*);
            using GetLimitsF = void (*)(intptr_t, JointAngleLimits2DTest*);
            using SetLimitsF = void (*)(intptr_t, const JointAngleLimits2DTest*);
            using GetVec2F = void (*)(intptr_t, Vector2*);
            using SetVec2F = void (*)(intptr_t, const Vector2*);

            auto h_get_use_motor = reinterpret_cast<GetBoolF>(
                icalls::registered_for_test("UnityEngine.HingeJoint2D::get_useMotor_Injected(System.IntPtr)"));
            auto h_set_use_motor = reinterpret_cast<SetBoolF>(
                icalls::registered_for_test("UnityEngine.HingeJoint2D::set_useMotor_Injected(System.IntPtr,System.Boolean)"));
            auto h_get_use_limits = reinterpret_cast<GetBoolF>(
                icalls::registered_for_test("UnityEngine.HingeJoint2D::get_useLimits_Injected(System.IntPtr)"));
            auto h_set_use_limits = reinterpret_cast<SetBoolF>(
                icalls::registered_for_test("UnityEngine.HingeJoint2D::set_useLimits_Injected(System.IntPtr,System.Boolean)"));
            auto h_get_use_conn = reinterpret_cast<GetBoolF>(
                icalls::registered_for_test("UnityEngine.HingeJoint2D::get_useConnectedAnchor_Injected(System.IntPtr)"));
            auto h_set_use_conn = reinterpret_cast<SetBoolF>(
                icalls::registered_for_test("UnityEngine.HingeJoint2D::set_useConnectedAnchor_Injected(System.IntPtr,System.Boolean)"));
            auto h_get_motor = reinterpret_cast<GetMotorF>(
                icalls::registered_for_test("UnityEngine.HingeJoint2D::get_motor_Injected(System.IntPtr,UnityEngine.JointMotor2D&)"));
            auto h_set_motor = reinterpret_cast<SetMotorF>(
                icalls::registered_for_test("UnityEngine.HingeJoint2D::set_motor_Injected(System.IntPtr,UnityEngine.JointMotor2D&)"));
            auto h_get_limits = reinterpret_cast<GetLimitsF>(
                icalls::registered_for_test("UnityEngine.HingeJoint2D::get_limits_Injected(System.IntPtr,UnityEngine.JointAngleLimits2D&)"));
            auto h_set_limits = reinterpret_cast<SetLimitsF>(
                icalls::registered_for_test("UnityEngine.HingeJoint2D::set_limits_Injected(System.IntPtr,UnityEngine.JointAngleLimits2D&)"));
            auto h_limit_state = reinterpret_cast<GetIntF>(
                icalls::registered_for_test("UnityEngine.HingeJoint2D::get_limitState_Injected(System.IntPtr)"));
            auto h_ref_angle = reinterpret_cast<GetFloatF>(
                icalls::registered_for_test("UnityEngine.HingeJoint2D::get_referenceAngle_Injected(System.IntPtr)"));
            auto h_joint_angle = reinterpret_cast<GetFloatF>(
                icalls::registered_for_test("UnityEngine.HingeJoint2D::get_jointAngle_Injected(System.IntPtr)"));
            auto h_joint_speed = reinterpret_cast<GetFloatF>(
                icalls::registered_for_test("UnityEngine.HingeJoint2D::get_jointSpeed_Injected(System.IntPtr)"));
            auto h_motor_torque = reinterpret_cast<GetMotorTorqueF>(
                icalls::registered_for_test("UnityEngine.HingeJoint2D::GetMotorTorque_Injected(System.IntPtr,System.Single)"));
            auto a_get_anchor = reinterpret_cast<GetVec2F>(
                icalls::registered_for_test("UnityEngine.AnchoredJoint2D::get_anchor_Injected(System.IntPtr,UnityEngine.Vector2&)"));
            auto a_set_anchor = reinterpret_cast<SetVec2F>(
                icalls::registered_for_test("UnityEngine.AnchoredJoint2D::set_anchor_Injected(System.IntPtr,UnityEngine.Vector2&)"));

            expect(h_get_use_motor && h_set_use_motor && h_get_use_limits && h_set_use_limits && h_get_use_conn &&
                       h_set_use_conn && h_get_motor && h_set_motor && h_get_limits && h_set_limits && h_limit_state &&
                       h_ref_angle && h_joint_angle && h_joint_speed && h_motor_torque && a_get_anchor && a_set_anchor,
                   "45b: all HingeJoint2D Unity 6 _Injected icalls are registered");
            expect(icalls::registered_for_test("UnityEngine.HingeJoint2D::get_useMotor()") &&
                       icalls::registered_for_test("UnityEngine.HingeJoint2D::set_useMotor(System.Boolean)") &&
                       icalls::registered_for_test("UnityEngine.HingeJoint2D::get_useLimits()") &&
                       icalls::registered_for_test("UnityEngine.HingeJoint2D::set_useLimits(System.Boolean)") &&
                       icalls::registered_for_test("UnityEngine.HingeJoint2D::get_motor_Injected(UnityEngine.JointMotor2D&)") &&
                       icalls::registered_for_test("UnityEngine.HingeJoint2D::set_motor_Injected(UnityEngine.JointMotor2D&)") &&
                       icalls::registered_for_test("UnityEngine.HingeJoint2D::get_limits_Injected(UnityEngine.JointAngleLimits2D&)") &&
                       icalls::registered_for_test("UnityEngine.HingeJoint2D::set_limits_Injected(UnityEngine.JointAngleLimits2D&)") &&
                       icalls::registered_for_test("UnityEngine.HingeJoint2D::get_limitState()") &&
                       icalls::registered_for_test("UnityEngine.HingeJoint2D::get_referenceAngle()") &&
                       icalls::registered_for_test("UnityEngine.HingeJoint2D::get_jointAngle()") &&
                       icalls::registered_for_test("UnityEngine.HingeJoint2D::get_jointSpeed()") &&
                       icalls::registered_for_test("UnityEngine.HingeJoint2D::GetMotorTorque(System.Single)") &&
                       icalls::registered_for_test("UnityEngine.AnchoredJoint2D::get_anchor_Injected(UnityEngine.Vector2&)"),
                   "45b: all HingeJoint2D + AnchoredJoint2D Unity 2020 direct icalls are registered");

            GameObject* base_go = make_go("hinge_base", {500.0f, 500.0f, 0.0f});
            base_go->transform()->set_local_rotation(quat_z_deg(15.0f));
            Rigidbody2D* base_rb = add_body(base_go, 2);  // static
            GameObject* arm_go = make_go("hinge_arm", {500.0f, 500.0f, 0.0f});
            arm_go->transform()->set_local_rotation(quat_z_deg(-10.0f));
            add_box(arm_go, {2, 0.5f});
            Rigidbody2D* arm_rb = add_body(arm_go, 0);
            arm_rb->gravity_scale = 0.0f;
            arm_rb->angular_damping = 0.0f;
            auto* hinge = new Joint2D(ClassID::HingeJoint2D);
            hinge->connected_body_id = base_rb->instance_id;
            arm_go->add_component(hinge);
            const intptr_t hp = reinterpret_cast<intptr_t>(hinge);

            // AnchoredJoint2D icall roundtrip on HingeJoint2D.
            Vector2 anc{0.25f, 0.0f}, anc_out{0, 0};
            a_set_anchor(hp, &anc);
            a_get_anchor(hp, &anc_out);
            expect(near_f(anc_out.x, 0.25f) && near_f(anc_out.y, 0.0f),
                   "45b: AnchoredJoint2D anchor icalls work on HingeJoint2D");
            anc = {0, 0};
            a_set_anchor(hp, &anc);

            // Enable motor without limits: motorSpeed = +180 deg/s drives jointAngle up and jointSpeed to +180.
            JointMotor2DTest mot{180.0f, 500.0f}, mot_out{};
            h_set_motor(hp, &mot);
            h_get_motor(hp, &mot_out);
            h_set_use_motor(hp, true);
            expect(h_get_use_motor(hp) && mot_out.speed == 180.0f && mot_out.max_torque == 500.0f,
                   "45b: HingeJoint2D motor and useMotor icalls roundtrip");
            steps(20, 0.02f);
            // referenceAngle = connected(15) - attached(-10) = +25 deg.
            expect(near_f(h_ref_angle(hp), 25.0f, 0.2f),
                   "45b: HingeJoint2D referenceAngle matches initial connected - attached angle");
            expect(near_f(h_joint_speed(hp), 180.0f, 5.0f) && h_joint_angle(hp) > 30.0f &&
                       h_limit_state(hp) == 0,
                   ("45b: HingeJoint2D motor rotates body at target jointSpeed and advances jointAngle (spd=" +
                    std::to_string(h_joint_speed(hp)) + " ang=" + std::to_string(h_joint_angle(hp)) +
                    " lim=" + std::to_string(h_limit_state(hp)) + " w=" +
                    std::to_string(arm_rb->body ? arm_rb->body->GetAngularVelocity() : -999.0f) +
                    " I=" + std::to_string(arm_rb->body ? arm_rb->body->GetInertia() : -999.0f) + ")").c_str());

            // Enable limits [-30, +30] and drive into UpperLimit (+30), then reverse into LowerLimit (-30).
            JointAngleLimits2DTest lim{-30.0f, 30.0f}, lim_out{};
            h_set_limits(hp, &lim);
            h_get_limits(hp, &lim_out);
            h_set_use_limits(hp, true);
            expect(h_get_use_limits(hp) && lim_out.min == -30.0f && lim_out.max == 30.0f,
                   "45b: HingeJoint2D limits and useLimits icalls roundtrip");
            steps(30, 0.02f);
            expect(h_joint_angle(hp) <= 32.0f && h_joint_angle(hp) >= 27.0f && h_limit_state(hp) == 2 &&
                       std::fabs(h_motor_torque(hp, 0.02f)) > 1.0f,
                   ("45b: HingeJoint2D enforces upper limit (ang=" + std::to_string(h_joint_angle(hp)) +
                    " lim=" + std::to_string(h_limit_state(hp)) +
                    " trq=" + std::to_string(h_motor_torque(hp, 0.02f)) + ")").c_str());

            mot.speed = -180.0f;
            h_set_motor(hp, &mot);
            steps(40, 0.02f);
            expect(h_joint_angle(hp) >= -32.0f && h_joint_angle(hp) <= -27.0f && h_limit_state(hp) == 1,
                   ("45b: HingeJoint2D enforces lower limit (ang=" + std::to_string(h_joint_angle(hp)) +
                    " lim=" + std::to_string(h_limit_state(hp)) + ")").c_str());

            // EqualLimits (3) when min == max.
            lim = {0.0f, 0.0f};
            h_set_limits(hp, &lim);
            steps(20, 0.02f);
            expect(h_limit_state(hp) == 3, "45b: HingeJoint2D reports EqualLimits (3) when min == max");

            // useConnectedAnchor = false allows free translation while keeping hinge alive.
            expect(h_get_use_conn(hp), "45b: HingeJoint2D useConnectedAnchor defaults true");
            h_set_use_conn(hp, false);
            set_body_velocity(arm_rb, {5.0f, 0.0f});
            steps(10, 0.02f);
            expect(!h_get_use_conn(hp) && arm_go->transform()->position().x > 500.5f,
                   ("45b: HingeJoint2D useConnectedAnchor=false frees linear translation (x=" +
                    std::to_string(arm_go->transform()->position().x) + ")").c_str());

            // NaN limits, motor params, and anchors must not poison the Box2D solver.
            {
                const float nan_f = std::numeric_limits<float>::quiet_NaN();
                JointAngleLimits2DTest nan_lim{nan_f, 30.0f};
                h_set_limits(hp, &nan_lim);
                JointMotor2DTest nan_mot{nan_f, nan_f};
                h_set_motor(hp, &nan_mot);
                Vector2 nan_anc{nan_f, 0.0f};
                a_set_anchor(hp, &nan_anc);
                steps(5, 0.02f);
                const Vector3 p_nan = arm_go->transform()->position();
                const b2Vec2 v_nan = arm_rb->body ? arm_rb->body->GetLinearVelocity() : b2Vec2{0, 0};
                const float w_nan = arm_rb->body ? arm_rb->body->GetAngularVelocity() : 0.0f;
                expect(std::isfinite(p_nan.x) && std::isfinite(p_nan.y) && std::isfinite(v_nan.x) &&
                           std::isfinite(v_nan.y) && std::isfinite(w_nan) && std::isfinite(h_joint_angle(hp)),
                       "45b: HingeJoint2D with NaN limits/motor/anchor keeps body position and velocity finite");
                // Restore clean values before cloning check.
                lim = {0.0f, 0.0f};
                h_set_limits(hp, &lim);
                mot = {-180.0f, 500.0f};
                h_set_motor(hp, &mot);
                anc = {0, 0};
                a_set_anchor(hp, &anc);
            }

            // Instantiate cloning remaps connectedBody to cloned Rigidbody2D.
            GameObject* root = make_go("hinge_prefab", {500.0f, 500.0f, 0.0f});
            base_go->transform()->set_parent(root->transform(), true);
            arm_go->transform()->set_parent(root->transform(), true);
            GameObject* cloned_root = fast_object_cast<GameObject>(player::instantiate(root));
            expect(cloned_root != nullptr, "45b: Instantiate clones hierarchy containing HingeJoint2D");
            if (cloned_root) {
                Transform* c_base_tf = cloned_root->transform()->children[0];
                Transform* c_arm_tf = cloned_root->transform()->children[1];
                Rigidbody2D* c_base_rb = nullptr;
                Joint2D* c_hinge = nullptr;
                for (Component* comp : c_base_tf->game_object->components)
                    if (comp && comp->class_id == ClassID::Rigidbody2D) c_base_rb = static_cast<Rigidbody2D*>(comp);
                for (Component* comp : c_arm_tf->game_object->components)
                    if (comp && comp->class_id == ClassID::HingeJoint2D) c_hinge = static_cast<Joint2D*>(comp);
                expect(c_hinge && c_base_rb && c_hinge->connected_body_id == c_base_rb->instance_id &&
                           c_hinge->use_motor == hinge->use_motor && c_hinge->use_limits == hinge->use_limits &&
                           c_hinge->limits_min == hinge->limits_min && c_hinge->limits_max == hinge->limits_max &&
                           c_hinge->motor_speed == hinge->motor_speed &&
                           c_hinge->use_connected_anchor == hinge->use_connected_anchor,
                       "45b: cloned HingeJoint2D preserves properties and remaps connectedBody");
                destroy(cloned_root);
            }
            destroy(root);
            flush_graveyard();
        }

        // 45c. TargetJoint2D: pulls dynamic body toward target with autoConfigureTarget=false, updates target
        //      dynamically in place, autoConfigureTarget=true, and still collides with static world colliders.
        {
            begin();
            settings().gravity = {0, 0};

            using GetBoolF = bool (*)(intptr_t);
            using SetBoolF = void (*)(intptr_t, bool);
            using GetFloatF = float (*)(intptr_t);
            using SetFloatF = void (*)(intptr_t, float);
            using GetVec2F = void (*)(intptr_t, Vector2*);
            using SetVec2F = void (*)(intptr_t, const Vector2*);

            auto t_get_anchor = reinterpret_cast<GetVec2F>(
                icalls::registered_for_test("UnityEngine.TargetJoint2D::get_anchor_Injected(System.IntPtr,UnityEngine.Vector2&)"));
            auto t_set_anchor = reinterpret_cast<SetVec2F>(
                icalls::registered_for_test("UnityEngine.TargetJoint2D::set_anchor_Injected(System.IntPtr,UnityEngine.Vector2&)"));
            auto t_get_target = reinterpret_cast<GetVec2F>(
                icalls::registered_for_test("UnityEngine.TargetJoint2D::get_target_Injected(System.IntPtr,UnityEngine.Vector2&)"));
            auto t_set_target = reinterpret_cast<SetVec2F>(
                icalls::registered_for_test("UnityEngine.TargetJoint2D::set_target_Injected(System.IntPtr,UnityEngine.Vector2&)"));
            auto t_get_auto = reinterpret_cast<GetBoolF>(
                icalls::registered_for_test("UnityEngine.TargetJoint2D::get_autoConfigureTarget_Injected(System.IntPtr)"));
            auto t_set_auto = reinterpret_cast<SetBoolF>(
                icalls::registered_for_test("UnityEngine.TargetJoint2D::set_autoConfigureTarget_Injected(System.IntPtr,System.Boolean)"));
            auto t_get_maxf = reinterpret_cast<GetFloatF>(
                icalls::registered_for_test("UnityEngine.TargetJoint2D::get_maxForce_Injected(System.IntPtr)"));
            auto t_set_maxf = reinterpret_cast<SetFloatF>(
                icalls::registered_for_test("UnityEngine.TargetJoint2D::set_maxForce_Injected(System.IntPtr,System.Single)"));
            auto t_get_damp = reinterpret_cast<GetFloatF>(
                icalls::registered_for_test("UnityEngine.TargetJoint2D::get_dampingRatio_Injected(System.IntPtr)"));
            auto t_set_damp = reinterpret_cast<SetFloatF>(
                icalls::registered_for_test("UnityEngine.TargetJoint2D::set_dampingRatio_Injected(System.IntPtr,System.Single)"));
            auto t_get_freq = reinterpret_cast<GetFloatF>(
                icalls::registered_for_test("UnityEngine.TargetJoint2D::get_frequency_Injected(System.IntPtr)"));
            auto t_set_freq = reinterpret_cast<SetFloatF>(
                icalls::registered_for_test("UnityEngine.TargetJoint2D::set_frequency_Injected(System.IntPtr,System.Single)"));

            expect(t_get_anchor && t_set_anchor && t_get_target && t_set_target && t_get_auto && t_set_auto &&
                       t_get_maxf && t_set_maxf && t_get_damp && t_set_damp && t_get_freq && t_set_freq,
                   "45c: all TargetJoint2D Unity 6 _Injected icalls are registered");
            expect(icalls::registered_for_test("UnityEngine.TargetJoint2D::get_anchor_Injected(UnityEngine.Vector2&)") &&
                       icalls::registered_for_test("UnityEngine.TargetJoint2D::set_anchor_Injected(UnityEngine.Vector2&)") &&
                       icalls::registered_for_test("UnityEngine.TargetJoint2D::get_target_Injected(UnityEngine.Vector2&)") &&
                       icalls::registered_for_test("UnityEngine.TargetJoint2D::set_target_Injected(UnityEngine.Vector2&)") &&
                       icalls::registered_for_test("UnityEngine.TargetJoint2D::get_autoConfigureTarget()") &&
                       icalls::registered_for_test("UnityEngine.TargetJoint2D::set_autoConfigureTarget(System.Boolean)") &&
                       icalls::registered_for_test("UnityEngine.TargetJoint2D::get_maxForce()") &&
                       icalls::registered_for_test("UnityEngine.TargetJoint2D::set_maxForce(System.Single)") &&
                       icalls::registered_for_test("UnityEngine.TargetJoint2D::get_dampingRatio()") &&
                       icalls::registered_for_test("UnityEngine.TargetJoint2D::set_dampingRatio(System.Single)") &&
                       icalls::registered_for_test("UnityEngine.TargetJoint2D::get_frequency()") &&
                       icalls::registered_for_test("UnityEngine.TargetJoint2D::set_frequency(System.Single)"),
                   "45c: all TargetJoint2D Unity 2020 direct icalls are registered");

            GameObject* mover = make_go("target_mover", {0, 0, 0});
            add_box(mover, {1, 1});
            Rigidbody2D* rb = add_body(mover, 0);
            rb->gravity_scale = 0.0f;
            rb->constraints = 4;  // freeze rotation
            auto* tj = new Joint2D(ClassID::TargetJoint2D);
            mover->add_component(tj);
            const intptr_t tp = reinterpret_cast<intptr_t>(tj);

            t_set_auto(tp, false);
            Vector2 tgt{5.0f, 0.0f}, tgt_out{};
            t_set_target(tp, &tgt);
            t_set_maxf(tp, 1000.0f);
            t_set_damp(tp, 0.8f);
            t_set_freq(tp, 3.0f);
            t_get_target(tp, &tgt_out);
            expect(!t_get_auto(tp) && near_f(tgt_out.x, 5.0f) && near_f(t_get_maxf(tp), 1000.0f) &&
                       near_f(t_get_damp(tp), 0.8f) && near_f(t_get_freq(tp), 3.0f),
                   "45c: TargetJoint2D icalls roundtrip");
            steps(80, 0.02f);
            b2Joint* live_before = tj->joint;
            expect(live_before != nullptr && near_f(mover->transform()->position().x, 5.0f, 0.1f) &&
                       near_f(mover->transform()->position().y, 0.0f, 0.1f),
                   "45c: TargetJoint2D pulls dynamic body to target with autoConfigureTarget=false");

            // Update target dynamically in place.
            tgt = {5.0f, 4.0f};
            t_set_target(tp, &tgt);
            steps(80, 0.02f);
            expect(tj->joint == live_before && near_f(mover->transform()->position().x, 5.0f, 0.1f) &&
                       near_f(mover->transform()->position().y, 4.0f, 0.1f),
                   "45c: updating TargetJoint2D target moves body in place without recreating Box2D joint");

            // autoConfigureTarget=true snaps target to current anchor world position.
            Vector2 anc{0.5f, 0.0f};
            t_set_anchor(tp, &anc);
            t_set_auto(tp, true);
            t_get_target(tp, &tgt_out);
            expect(near_f(tgt_out.x, mover->transform()->position().x + 0.5f, 0.05f) &&
                       near_f(tgt_out.y, mover->transform()->position().y, 0.05f),
                   "45c: TargetJoint2D autoConfigureTarget=true configures target at anchor world point");

            // TargetJoint2D with default enableCollision=false must still collide with static world colliders.
            GameObject* wall = make_go("target_wall", {7.0f, 4.0f, 0.0f});
            add_box(wall, {1.0f, 4.0f});  // left face at x = 6.5
            t_set_auto(tp, false);
            anc = {0, 0};
            t_set_anchor(tp, &anc);
            tgt = {10.0f, 4.0f};
            t_set_target(tp, &tgt);
            steps(60, 0.02f);
            expect(mover->transform()->position().x < 6.2f,
                   "45c: TargetJoint2D does not disable collisions with static world colliders");

            destroy(wall);
            destroy(mover);

            // Rigid mode (frequency == 0) stiffly pulls body to target, and huge/+Inf/NaN frequency stays finite.
            GameObject* rigid_go = make_go("target_rigid", {0.0f, 0.0f, 0.0f});
            add_box(rigid_go, {1, 1});
            Rigidbody2D* rigid_rb = add_body(rigid_go, 0);
            rigid_rb->gravity_scale = 0.0f;
            rigid_rb->constraints = 4;  // freeze rotation
            auto* rtj = new Joint2D(ClassID::TargetJoint2D);
            rigid_go->add_component(rtj);
            const intptr_t rtp = reinterpret_cast<intptr_t>(rtj);
            t_set_auto(rtp, false);
            t_set_maxf(rtp, 1000.0f);
            t_set_damp(rtp, 0.0f);
            t_set_freq(rtp, 0.0f);
            tgt = {4.0f, -2.0f};
            t_set_target(rtp, &tgt);
            steps(40, 0.02f);
            expect(near_f(rigid_go->transform()->position().x, 4.0f, 0.05f) &&
                       near_f(rigid_go->transform()->position().y, -2.0f, 0.05f),
                   ("45c: TargetJoint2D with frequency == 0 stiffly pulls body to target (pos=" +
                    std::to_string(rigid_go->transform()->position().x) + "," +
                    std::to_string(rigid_go->transform()->position().y) + ")").c_str());

            const float inf_f = std::numeric_limits<float>::infinity();
            const float nan_f = std::numeric_limits<float>::quiet_NaN();
            for (const float test_freq : {1e20f, inf_f, nan_f}) {
                t_set_freq(rtp, test_freq);
                tgt = {6.0f, 1.0f};
                t_set_target(rtp, &tgt);
                steps(10, 0.02f);
                const Vector3 p = rigid_go->transform()->position();
                const b2Vec2 v = rigid_rb->body ? rigid_rb->body->GetLinearVelocity() : b2Vec2{0, 0};
                expect(std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(v.x) && std::isfinite(v.y),
                       "45c: TargetJoint2D with frequency = 1e20/+Inf/NaN keeps body position and velocity finite");
            }
            // Also verify non-finite target/dampingRatio/maxForce stay finite.
            t_set_damp(rtp, nan_f);
            t_set_maxf(rtp, inf_f);
            tgt = {nan_f, inf_f};
            t_set_target(rtp, &tgt);
            steps(5, 0.02f);
            {
                const Vector3 p = rigid_go->transform()->position();
                const b2Vec2 v = rigid_rb->body ? rigid_rb->body->GetLinearVelocity() : b2Vec2{0, 0};
                expect(std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(v.x) && std::isfinite(v.y),
                       "45c: TargetJoint2D with non-finite target/dampingRatio/maxForce keeps body finite");
            }

            destroy(rigid_go);
            flush_graveyard();
        }

        // 45d. RelativeJoint2D: maintains linearOffset and angularOffset (autoConfigureOffset and manual) between
        //      two bodies, updates target, and clones cleanly with connectedBody remapping.
        {
            begin();
            settings().gravity = {0, 0};

            using GetBoolF = bool (*)(intptr_t);
            using SetBoolF = void (*)(intptr_t, bool);
            using GetFloatF = float (*)(intptr_t);
            using SetFloatF = void (*)(intptr_t, float);
            using GetVec2F = void (*)(intptr_t, Vector2*);
            using SetVec2F = void (*)(intptr_t, const Vector2*);

            auto r_get_maxf = reinterpret_cast<GetFloatF>(
                icalls::registered_for_test("UnityEngine.RelativeJoint2D::get_maxForce_Injected(System.IntPtr)"));
            auto r_set_maxf = reinterpret_cast<SetFloatF>(
                icalls::registered_for_test("UnityEngine.RelativeJoint2D::set_maxForce_Injected(System.IntPtr,System.Single)"));
            auto r_get_maxt = reinterpret_cast<GetFloatF>(
                icalls::registered_for_test("UnityEngine.RelativeJoint2D::get_maxTorque_Injected(System.IntPtr)"));
            auto r_set_maxt = reinterpret_cast<SetFloatF>(
                icalls::registered_for_test("UnityEngine.RelativeJoint2D::set_maxTorque_Injected(System.IntPtr,System.Single)"));
            auto r_get_corr = reinterpret_cast<GetFloatF>(
                icalls::registered_for_test("UnityEngine.RelativeJoint2D::get_correctionScale_Injected(System.IntPtr)"));
            auto r_set_corr = reinterpret_cast<SetFloatF>(
                icalls::registered_for_test("UnityEngine.RelativeJoint2D::set_correctionScale_Injected(System.IntPtr,System.Single)"));
            auto r_get_auto = reinterpret_cast<GetBoolF>(
                icalls::registered_for_test("UnityEngine.RelativeJoint2D::get_autoConfigureOffset_Injected(System.IntPtr)"));
            auto r_set_auto = reinterpret_cast<SetBoolF>(
                icalls::registered_for_test("UnityEngine.RelativeJoint2D::set_autoConfigureOffset_Injected(System.IntPtr,System.Boolean)"));
            auto r_get_lin = reinterpret_cast<GetVec2F>(
                icalls::registered_for_test("UnityEngine.RelativeJoint2D::get_linearOffset_Injected(System.IntPtr,UnityEngine.Vector2&)"));
            auto r_set_lin = reinterpret_cast<SetVec2F>(
                icalls::registered_for_test("UnityEngine.RelativeJoint2D::set_linearOffset_Injected(System.IntPtr,UnityEngine.Vector2&)"));
            auto r_get_ang = reinterpret_cast<GetFloatF>(
                icalls::registered_for_test("UnityEngine.RelativeJoint2D::get_angularOffset_Injected(System.IntPtr)"));
            auto r_set_ang = reinterpret_cast<SetFloatF>(
                icalls::registered_for_test("UnityEngine.RelativeJoint2D::set_angularOffset_Injected(System.IntPtr,System.Single)"));
            auto r_get_tgt = reinterpret_cast<GetVec2F>(
                icalls::registered_for_test("UnityEngine.RelativeJoint2D::get_target_Injected(System.IntPtr,UnityEngine.Vector2&)"));

            expect(r_get_maxf && r_set_maxf && r_get_maxt && r_set_maxt && r_get_corr && r_set_corr &&
                       r_get_auto && r_set_auto && r_get_lin && r_set_lin && r_get_ang && r_set_ang && r_get_tgt,
                   "45d: all RelativeJoint2D Unity 6 _Injected icalls are registered");
            expect(icalls::registered_for_test("UnityEngine.RelativeJoint2D::get_maxForce()") &&
                       icalls::registered_for_test("UnityEngine.RelativeJoint2D::set_maxForce(System.Single)") &&
                       icalls::registered_for_test("UnityEngine.RelativeJoint2D::get_maxTorque()") &&
                       icalls::registered_for_test("UnityEngine.RelativeJoint2D::set_maxTorque(System.Single)") &&
                       icalls::registered_for_test("UnityEngine.RelativeJoint2D::get_correctionScale()") &&
                       icalls::registered_for_test("UnityEngine.RelativeJoint2D::set_correctionScale(System.Single)") &&
                       icalls::registered_for_test("UnityEngine.RelativeJoint2D::get_autoConfigureOffset()") &&
                       icalls::registered_for_test("UnityEngine.RelativeJoint2D::set_autoConfigureOffset(System.Boolean)") &&
                       icalls::registered_for_test("UnityEngine.RelativeJoint2D::get_linearOffset_Injected(UnityEngine.Vector2&)") &&
                       icalls::registered_for_test("UnityEngine.RelativeJoint2D::set_linearOffset_Injected(UnityEngine.Vector2&)") &&
                       icalls::registered_for_test("UnityEngine.RelativeJoint2D::get_angularOffset()") &&
                       icalls::registered_for_test("UnityEngine.RelativeJoint2D::set_angularOffset(System.Single)") &&
                       icalls::registered_for_test("UnityEngine.RelativeJoint2D::get_target_Injected(UnityEngine.Vector2&)"),
                   "45d: all RelativeJoint2D Unity 2020 direct icalls are registered");

            GameObject* leader = make_go("rel_leader", {2.0f, 1.0f, 0.0f});
            Rigidbody2D* leader_rb = add_body(leader, 1);  // kinematic
            GameObject* follower = make_go("rel_follower", {5.0f, 3.0f, 0.0f});
            follower->transform()->set_local_rotation(quat_z_deg(20.0f));
            add_box(follower, {1, 1});
            Rigidbody2D* follower_rb = add_body(follower, 0);  // dynamic
            follower_rb->gravity_scale = 0.0f;

            auto* rj = new Joint2D(ClassID::RelativeJoint2D);
            rj->connected_body_id = leader_rb->instance_id;
            rj->auto_configure_offset = true;
            follower->add_component(rj);
            const intptr_t rp = reinterpret_cast<intptr_t>(rj);

            steps(1, 0.02f);
            Vector2 lin_out{}, tgt_out{};
            r_get_lin(rp, &lin_out);
            r_get_tgt(rp, &tgt_out);
            expect(r_get_auto(rp) && near_f(lin_out.x, 3.0f, 1e-3f) && near_f(lin_out.y, 2.0f, 1e-3f) &&
                       near_f(r_get_ang(rp), 20.0f, 0.1f) && near_f(tgt_out.x, 5.0f, 1e-3f) &&
                       near_f(tgt_out.y, 3.0f, 1e-3f),
                   "45d: RelativeJoint2D autoConfigureOffset computes initial linearOffset, angularOffset, and target");

            // Move & rotate leader to (6, 1) rot 90 deg -> target = (6, 1) + R(90)*(3, 2) = (4, 4), angle = 110 deg.
            r_set_maxf(rp, 5000.0f);
            r_set_maxt(rp, 5000.0f);
            r_set_corr(rp, 0.5f);
            expect(r_get_maxf(rp) == 5000.0f && r_get_maxt(rp) == 5000.0f && near_f(r_get_corr(rp), 0.5f),
                   "45d: RelativeJoint2D maxForce/maxTorque/correctionScale icalls roundtrip");
            leader->transform()->set_position({6.0f, 1.0f, 0.0f});
            leader->transform()->set_local_rotation(quat_z_deg(90.0f));
            steps(40, 0.02f);
            r_get_tgt(rp, &tgt_out);
            const float follower_deg = transform_pose(follower->transform()).angle * (180.0f / 3.14159265359f);
            expect(near_f(tgt_out.x, 4.0f, 0.05f) && near_f(tgt_out.y, 4.0f, 0.05f) &&
                       near_f(follower->transform()->position().x, 4.0f, 0.1f) &&
                       near_f(follower->transform()->position().y, 4.0f, 0.1f) &&
                       near_f(follower_deg, 110.0f, 1.0f),
                   "45d: RelativeJoint2D maintains rotated linearOffset and angularOffset as connectedBody moves");

            // Manual offset change via icalls with autoConfigureOffset=false.
            r_set_auto(rp, false);
            Vector2 new_lin{0.0f, -2.0f};  // at leader rot 90 deg -> R(90)*(0, -2) = (2, 0) -> world (8, 1)
            r_set_lin(rp, &new_lin);
            r_set_ang(rp, -45.0f);  // target world angle = 90 - 45 = 45 deg
            steps(40, 0.02f);
            const float follower_deg2 = transform_pose(follower->transform()).angle * (180.0f / 3.14159265359f);
            expect(near_f(follower->transform()->position().x, 8.0f, 0.1f) &&
                       near_f(follower->transform()->position().y, 1.0f, 0.1f) &&
                       near_f(follower_deg2, 45.0f, 1.0f),
                   "45d: RelativeJoint2D tracks dynamically updated linearOffset and angularOffset");

            // NaN correctionScale and non-finite offsets/forces must not poison the Box2D solver.
            {
                const float nan_f = std::numeric_limits<float>::quiet_NaN();
                r_set_corr(rp, nan_f);
                Vector2 nan_lin{nan_f, 1.0f};
                r_set_lin(rp, &nan_lin);
                r_set_ang(rp, nan_f);
                r_set_maxf(rp, nan_f);
                r_set_maxt(rp, nan_f);
                steps(5, 0.02f);
                const Vector3 p = follower->transform()->position();
                const b2Vec2 v = follower_rb->body ? follower_rb->body->GetLinearVelocity() : b2Vec2{0, 0};
                const float w = follower_rb->body ? follower_rb->body->GetAngularVelocity() : 0.0f;
                expect(std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(v.x) && std::isfinite(v.y) &&
                           std::isfinite(w),
                       "45d: RelativeJoint2D with NaN correctionScale/offsets/forces keeps body finite");
                // Restore clean values before cloning check.
                r_set_corr(rp, 0.5f);
                r_set_lin(rp, &new_lin);
                r_set_ang(rp, -45.0f);
                r_set_maxf(rp, 5000.0f);
                r_set_maxt(rp, 5000.0f);
            }

            // Instantiate cloning remaps connectedBody to cloned Rigidbody2D.
            {
                GameObject* root = make_go("rel_prefab", {0.0f, 0.0f, 0.0f});
                leader->transform()->set_parent(root->transform(), true);
                follower->transform()->set_parent(root->transform(), true);
                GameObject* cloned_root = fast_object_cast<GameObject>(player::instantiate(root));
                expect(cloned_root != nullptr, "45d: Instantiate clones hierarchy containing RelativeJoint2D");
                if (cloned_root) {
                    Transform* c_leader_tf = cloned_root->transform()->children[0];
                    Transform* c_follower_tf = cloned_root->transform()->children[1];
                    Rigidbody2D* c_leader_rb = nullptr;
                    Joint2D* c_rel = nullptr;
                    for (Component* comp : c_leader_tf->game_object->components)
                        if (comp && comp->class_id == ClassID::Rigidbody2D)
                            c_leader_rb = static_cast<Rigidbody2D*>(comp);
                    for (Component* comp : c_follower_tf->game_object->components)
                        if (comp && comp->class_id == ClassID::RelativeJoint2D) c_rel = static_cast<Joint2D*>(comp);
                    expect(c_rel && c_leader_rb && c_rel->connected_body_id == c_leader_rb->instance_id &&
                               near_f(c_rel->max_force, rj->max_force) && near_f(c_rel->max_torque, rj->max_torque) &&
                               near_f(c_rel->correction_scale, rj->correction_scale) &&
                               c_rel->auto_configure_offset == rj->auto_configure_offset &&
                               near_f(c_rel->linear_offset.x, rj->linear_offset.x) &&
                               near_f(c_rel->linear_offset.y, rj->linear_offset.y) &&
                               near_f(c_rel->angular_offset, rj->angular_offset),
                           "45d: cloned RelativeJoint2D preserves properties and remaps connectedBody");
                    destroy(cloned_root);
                }
                destroy(root);
            }

            // RelativeJoint2D with null connectedBody anchors to world origin.
            {
                GameObject* solo = make_go("rel_solo", {1.0f, 1.0f, 0.0f});
                add_box(solo, {1, 1});
                Rigidbody2D* solo_rb = add_body(solo, 0);
                solo_rb->gravity_scale = 0.0f;
                auto* srj = new Joint2D(ClassID::RelativeJoint2D);
                srj->connected_body_id = 0;
                srj->auto_configure_offset = false;
                srj->linear_offset = {3.5f, -1.5f};
                srj->angular_offset = 30.0f;
                srj->max_force = 2000.0f;
                srj->max_torque = 2000.0f;
                srj->correction_scale = 0.5f;
                solo->add_component(srj);
                const intptr_t srp = reinterpret_cast<intptr_t>(srj);
                steps(40, 0.02f);
                Vector2 solo_tgt{};
                r_get_tgt(srp, &solo_tgt);
                const float solo_deg = transform_pose(solo->transform()).angle * (180.0f / 3.14159265359f);
                expect(near_f(solo_tgt.x, 3.5f, 0.05f) && near_f(solo_tgt.y, -1.5f, 0.05f) &&
                           near_f(solo->transform()->position().x, 3.5f, 0.1f) &&
                           near_f(solo->transform()->position().y, -1.5f, 0.1f) && near_f(solo_deg, 30.0f, 1.0f),
                       "45d: RelativeJoint2D with null connectedBody drives body to world-space offset and angle");
                destroy(solo);
            }

            flush_graveyard();
        }
    }

    // 46. write_pose single-mutation fast path, self-write physics_dirty suppression, stationary awake skip,
    //     and joint anchor sync fast path (bit-exact parity against RADICAL_PHYSICS2D_SUBSTEP_CACHE=0).
    {
        // Clean up any leaked scene GameObjects from earlier tests so counters measure only section 46's bodies.
        {
            std::vector<GameObject*> leftovers;
            {
                auto snap = objects_of_class_raw(ClassID::GameObject);
                for (Object* o : snap) {
                    if (o && !o->destroyed && !o->persistent_asset) leftovers.push_back(static_cast<GameObject*>(o));
                }
            }
            for (GameObject* go : leftovers) destroy(go);
            flush_graveyard();
        }
        auto quat_z_deg = [](float deg) -> Quaternion {
            const float half = deg * 0.5f * (3.14159265359f / 180.0f);
            return {0.0f, 0.0f, std::sin(half), std::cos(half)};
        };
        auto near_f = [](float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; };
        auto bits_eq = [](float a, float b) {
            uint32_t ba = 0, bb = 0;
            std::memcpy(&ba, &a, sizeof(ba));
            std::memcpy(&bb, &b, sizeof(bb));
            return ba == bb;
        };

        // 46a. Transform::set_local_pose single-mutation semantics and bit-exact parity across root, parented
        //      (translated, rotated, uniformly scaled, non-uniformly scaled, negatively scaled, deep), and
        //      nested Rigidbody2D hierarchies.
        {
            begin();
            // Direct unit check of Transform::set_local_pose vs set_position + set_rotation.
            GameObject* p_ref = make_go("slp_p_ref", {3.5f, -2.25f, 1.0f});
            p_ref->transform()->set_local_rotation(quat_z_deg(37.0f));
            set_scale(p_ref, {-2.0f, 2.0f, 1.0f});
            GameObject* c_ref = make_go("slp_c_ref", {1.0f, 0.5f, 0.25f});
            c_ref->transform()->set_parent(p_ref->transform(), false);
            add_box(c_ref, {1, 1});

            GameObject* p_fast = make_go("slp_p_fast", {3.5f, -2.25f, 1.0f});
            p_fast->transform()->set_local_rotation(quat_z_deg(37.0f));
            set_scale(p_fast, {-2.0f, 2.0f, 1.0f});
            GameObject* c_fast = make_go("slp_c_fast", {1.0f, 0.5f, 0.25f});
            c_fast->transform()->set_parent(p_fast->transform(), false);
            add_box(c_fast, {1, 1});

            sync_transforms();
            c_fast->transform()->set_has_changed(false);
            const uint64_t tgen0 = transform_change_generation();
            const uint64_t pgen0 = physics_transform_change_generation();
            const Vector3 target_wp{7.25f, -4.5f, 0.25f};
            const Quaternion target_wr = quat_z_deg(-63.0f);
            c_ref->transform()->set_position(target_wp);
            c_ref->transform()->set_rotation(target_wr);
            const uint64_t tgen1 = transform_change_generation();
            const uint64_t pgen1 = physics_transform_change_generation();
            const Vector3 fast_lp = p_fast->transform()->inverse_transform_point(target_wp);
            const Quaternion fast_lr = c_fast->transform()->local_rotation_from_world(target_wr);
            const bool did_change = c_fast->transform()->set_local_pose(true, fast_lp, true, fast_lr, true);
            const uint64_t tgen2 = transform_change_generation();
            const uint64_t pgen2 = physics_transform_change_generation();
            const Affine w_ref = world_affine(c_ref->transform());
            const Affine w_fast = world_affine(c_fast->transform());
            expect(did_change && (tgen1 - tgen0) == 2 && (tgen2 - tgen1) == 1 && (pgen1 > pgen0) && (pgen2 == pgen1) &&
                       !c_fast->transform()->physics_dirty() && c_fast->transform()->has_changed() &&
                       bits_eq(c_ref->transform()->local_position.x, c_fast->transform()->local_position.x) &&
                       bits_eq(c_ref->transform()->local_position.y, c_fast->transform()->local_position.y) &&
                       bits_eq(c_ref->transform()->local_position.z, c_fast->transform()->local_position.z) &&
                       bits_eq(c_ref->transform()->local_rotation.x, c_fast->transform()->local_rotation.x) &&
                       bits_eq(c_ref->transform()->local_rotation.y, c_fast->transform()->local_rotation.y) &&
                       bits_eq(c_ref->transform()->local_rotation.z, c_fast->transform()->local_rotation.z) &&
                       bits_eq(c_ref->transform()->local_rotation.w, c_fast->transform()->local_rotation.w) &&
                       bits_eq(w_ref.a, w_fast.a) && bits_eq(w_ref.b, w_fast.b) && bits_eq(w_ref.c, w_fast.c) &&
                       bits_eq(w_ref.d, w_fast.d) && bits_eq(w_ref.tx, w_fast.tx) && bits_eq(w_ref.ty, w_fast.ty),
                   "46a: Transform::set_local_pose matches set_position+set_rotation bit-for-bit in 1 mutation and suppresses physics_dirty");
            destroy(c_fast);
            destroy(p_fast);
            destroy(c_ref);
            destroy(p_ref);
            flush_graveyard();

            // Multi-hierarchy write_pose simulation parity: cache ON vs cache OFF must match bit-for-bit.
            struct BodySnap {
                Vector3 lp;
                Quaternion lr;
                Vector3 wp;
                Quaternion wr;
                Affine wa;
            };
            auto run_hierarchies = [&](bool cache_enabled) -> std::vector<BodySnap> {
                begin();
                set_substep_cache_enabled_for_test(cache_enabled);
                settings().gravity = {0.0f, -9.81f};
                settings().auto_sync_transforms = true;
                std::vector<GameObject*> all_gos;
                std::vector<GameObject*> tracked;
                auto add_tracked = [&](GameObject* go, int body_type, Vector2 vel, float ang_vel) {
                    auto* rb = add_body(go, body_type);
                    add_box(go, {1.0f, 1.0f});
                    set_body_velocity(rb, vel);
                    set_body_angular_velocity(rb, ang_vel);
                    tracked.push_back(go);
                    all_gos.push_back(go);
                    return rb;
                };

                // 1. Root dynamic body.
                add_tracked(make_go("root_dyn", {0.0f, 5.0f, 0.5f}), 0, {3.0f, 1.5f}, 120.0f);

                // 2. Translated + rotated + uniformly scaled parent.
                GameObject* p_uni = make_go("p_uni", {10.0f, 2.0f, 0.0f});
                p_uni->transform()->set_local_rotation(quat_z_deg(25.0f));
                set_scale(p_uni, {2.0f, 2.0f, 2.0f});
                all_gos.push_back(p_uni);
                GameObject* b_uni = make_go("b_uni", {1.0f, 0.5f, 0.0f});
                b_uni->transform()->set_parent(p_uni->transform(), false);
                add_tracked(b_uni, 0, {-2.0f, 3.0f}, -90.0f);

                // 3. Non-uniformly scaled parent (non-rigid: must NOT take rigid shortcut, still bit-exact).
                GameObject* p_nonuni = make_go("p_nonuni", {-10.0f, 4.0f, 0.0f});
                set_scale(p_nonuni, {2.0f, 1.0f, 1.0f});
                all_gos.push_back(p_nonuni);
                GameObject* b_nonuni = make_go("b_nonuni", {0.5f, 0.5f, 0.0f});
                b_nonuni->transform()->set_parent(p_nonuni->transform(), false);
                add_tracked(b_nonuni, 0, {1.5f, -1.0f}, 75.0f);

                // 4. Negatively scaled parent (-1, 1, 1) and (-2, -2, 1) in a 3-level chain.
                GameObject* p_neg1 = make_go("p_neg1", {20.0f, 0.0f, 0.0f});
                set_scale(p_neg1, {-1.0f, 1.0f, 1.0f});
                all_gos.push_back(p_neg1);
                GameObject* p_neg2 = make_go("p_neg2", {1.0f, 2.0f, 0.0f});
                p_neg2->transform()->set_local_rotation(quat_z_deg(-40.0f));
                set_scale(p_neg2, {-2.0f, -2.0f, 1.0f});
                p_neg2->transform()->set_parent(p_neg1->transform(), false);
                all_gos.push_back(p_neg2);
                GameObject* b_neg = make_go("b_neg", {0.25f, -0.5f, 0.0f});
                b_neg->transform()->set_parent(p_neg2->transform(), false);
                add_tracked(b_neg, 0, {2.5f, 2.0f}, 145.0f);

                // 5. Nested Rigidbody2Ds: Dynamic parent -> Kinematic child + Dynamic child.
                GameObject* nested_p = make_go("nested_p", {30.0f, 6.0f, 0.0f});
                add_tracked(nested_p, 0, {4.0f, 0.0f}, 60.0f);
                GameObject* nested_kin = make_go("nested_kin", {2.0f, 0.0f, 0.0f});
                nested_kin->transform()->set_parent(nested_p->transform(), false);
                add_tracked(nested_kin, 1, {0.0f, 0.0f}, 0.0f);
                GameObject* nested_dyn = make_go("nested_dyn", {0.0f, 2.0f, 0.0f});
                nested_dyn->transform()->set_parent(nested_p->transform(), false);
                add_tracked(nested_dyn, 0, {-1.0f, 2.0f}, -45.0f);

                std::vector<BodySnap> snaps;
                for (int s = 0; s < 8; s++) {
                    simulate(1.0f / 60.0f);
                    for (GameObject* g : tracked) {
                        Transform* t = g->transform();
                        snaps.push_back({t->local_position, t->local_rotation, t->position(), t->rotation(),
                                         world_affine(t)});
                    }
                }
                for (size_t i = all_gos.size(); i-- > 0;) destroy(all_gos[i]);
                flush_graveyard();
                return snaps;
            };
            const auto ref = run_hierarchies(false);
            const auto opt = run_hierarchies(true);
            bool exact = ref.size() == opt.size();
            for (size_t i = 0; exact && i < ref.size(); i++) {
                exact = bits_eq(ref[i].lp.x, opt[i].lp.x) && bits_eq(ref[i].lp.y, opt[i].lp.y) &&
                        bits_eq(ref[i].lp.z, opt[i].lp.z) && bits_eq(ref[i].lr.x, opt[i].lr.x) &&
                        bits_eq(ref[i].lr.y, opt[i].lr.y) && bits_eq(ref[i].lr.z, opt[i].lr.z) &&
                        bits_eq(ref[i].lr.w, opt[i].lr.w) && bits_eq(ref[i].wp.x, opt[i].wp.x) &&
                        bits_eq(ref[i].wp.y, opt[i].wp.y) && bits_eq(ref[i].wp.z, opt[i].wp.z) &&
                        bits_eq(ref[i].wr.x, opt[i].wr.x) && bits_eq(ref[i].wr.y, opt[i].wr.y) &&
                        bits_eq(ref[i].wr.z, opt[i].wr.z) && bits_eq(ref[i].wr.w, opt[i].wr.w) &&
                        bits_eq(ref[i].wa.a, opt[i].wa.a) && bits_eq(ref[i].wa.b, opt[i].wa.b) &&
                        bits_eq(ref[i].wa.c, opt[i].wa.c) && bits_eq(ref[i].wa.d, opt[i].wa.d) &&
                        bits_eq(ref[i].wa.tx, opt[i].wa.tx) && bits_eq(ref[i].wa.ty, opt[i].wa.ty);
            }
            expect(exact, "46a: write_pose fast path matches uncached Transforms and world_affine bit-for-bit across all hierarchies");
        }

        // 46b. write_pose() suppresses self-inflicted pose_sync() dirty storms for leaf & child-collider bodies,
        //      skips stationary awake bodies, and still picks up external edits, parent moves, child collider moves,
        //      child Rigidbody2Ds, and interpolation restore/external edits.
        {
            begin();
            set_substep_cache_enabled_for_test(true);
            settings().gravity = {0.0f, 0.0f};
            settings().auto_sync_transforms = true;
            const ContactFilter all_filter{};

            // 1. Leaf dynamic body + parented body with child Collider2D and visual child + stationary awake Kinematic.
            GameObject* leaf_go = make_go("leaf_dyn", {0.0f, 0.0f, 0.0f});
            Rigidbody2D* leaf_rb = add_body(leaf_go, 0);
            Collider2D* leaf_col = add_box(leaf_go, {1.0f, 1.0f});
            set_body_velocity(leaf_rb, {5.0f, 0.0f});
            set_body_angular_velocity(leaf_rb, 90.0f);

            GameObject* room = make_go("room_root", {20.0f, 0.0f, 0.0f});
            GameObject* host_go = make_go("host_dyn", {0.0f, 0.0f, 0.0f});
            host_go->transform()->set_parent(room->transform(), false);
            Rigidbody2D* host_rb = add_body(host_go, 0);
            Collider2D* host_col = add_box(host_go, {1.0f, 1.0f});
            GameObject* child_col_go = make_go("host_child_col", {2.0f, 0.0f, 0.0f});
            child_col_go->transform()->set_parent(host_go->transform(), false);
            Collider2D* child_col = add_box(child_col_go, {1.0f, 1.0f});
            GameObject* vis_child = make_go("host_visual_child", {0.0f, 1.0f, 0.0f});
            vis_child->transform()->set_parent(host_go->transform(), false);
            set_body_velocity(host_rb, {3.0f, 1.0f});
            set_body_angular_velocity(host_rb, 45.0f);

            // Stationary awake Kinematic body and NeverSleep stationary Dynamic body.
            GameObject* kin_still_go = make_go("kin_still", {-20.0f, 0.0f, 0.0f});
            Rigidbody2D* kin_still_rb = add_body(kin_still_go, 1);
            add_box(kin_still_go, {1.0f, 1.0f});
            GameObject* never_sleep_go = make_go("never_sleep", {-30.0f, 0.0f, 0.0f});
            Rigidbody2D* never_sleep_rb = add_body(never_sleep_go, 0);
            never_sleep_rb->sleep_mode = 0;  // NeverSleep
            add_box(never_sleep_go, {1.0f, 1.0f});

            // Initial step settles world + caches.
            simulate(1.0f / 60.0f);
            sync_transforms();
            const uint64_t walks0 = pose_sync_walks_for_test();
            const uint64_t visits0 = pose_sync_dirty_visits_for_test();
            const uint64_t writes0 = write_pose_calls_for_test();

            // Run 5 steps with repeated queries in between: ONLY the 2 moving bodies call write_pose (10 total,
            // NOT 20 — the 2 stationary awake bodies skip write_pose), and pose_sync performs ZERO walks/visits!
            for (int i = 0; i < 5; i++) {
                simulate(1.0f / 60.0f);
                const Vector3 lp = leaf_go->transform()->position();
                auto ov_leaf = overlap_point({lp.x, lp.y}, all_filter);
                expect(ov_leaf.size() == 1 && ov_leaf[0] == leaf_col,
                       "46b: moving leaf body query hits updated position without pose_sync walk");
                const Vector3 hp = host_go->transform()->position();
                auto ov_host = overlap_point({hp.x, hp.y}, all_filter);
                expect(ov_host.size() == 1 && ov_host[0] == host_col,
                       "46b: moving host body with child collider hits updated position without pose_sync walk");
                const Vector3 cp = child_col_go->transform()->position();
                auto ov_child = overlap_point({cp.x, cp.y}, all_filter);
                expect(ov_child.size() == 1 && ov_child[0] == child_col,
                       "46b: child collider riding suppressed host body hits updated rotated world position");
            }
            expect(pose_sync_walks_for_test() == walks0 && pose_sync_dirty_visits_for_test() == visits0,
                   "46b: moving leaf + child-collider bodies trigger 0 pose_sync walks and 0 dirty visits across steps & queries");
            const uint64_t writes_delta = write_pose_calls_for_test() - writes0;
            expect(writes_delta == 10 && kin_still_rb->body->IsAwake() && never_sleep_rb->body->IsAwake(),
                   ("46b: stationary awake Kinematic and NeverSleep Dynamic bodies skip write_pose() completely (writes=" +
                    std::to_string(writes_delta) + ", kin_awake=" + std::to_string(kin_still_rb->body->IsAwake()) +
                    ", ns_awake=" + std::to_string(never_sleep_rb->body->IsAwake()) + ")")
                       .c_str());

            // Giving the stationary Kinematic body velocity wakes write_pose immediately.
            set_body_velocity(kin_still_rb, {6.0f, 0.0f});
            simulate(1.0f / 60.0f);
            expect(kin_still_go->transform()->position().x > -19.95f,
                   "46b: stationary Kinematic body resumes write_pose immediately when velocity becomes non-zero");
            set_body_velocity(kin_still_rb, {0.0f, 0.0f});

            // External edit on leaf body after suppressed steps is picked up immediately.
            leaf_go->transform()->set_position({-50.0f, 10.0f, 0.0f});
            auto ov_ext = overlap_point({-50.0f, 10.0f}, all_filter);
            expect(ov_ext.size() == 1 && ov_ext[0] == leaf_col && near_f(body_pose(leaf_rb).x, -50.0f, 1e-4f),
                   "46b: external Transform edit after suppressed write_pose immediately moves body and query");

            // External edit on child_col_go after suppressed host steps immediately rebuilds child_col at new offset.
            child_col_go->transform()->set_local_position({0.0f, 4.0f, 0.0f});
            const Vector3 new_cp = child_col_go->transform()->position();
            auto ov_child_moved = overlap_point({new_cp.x, new_cp.y}, all_filter);
            expect(ov_child_moved.size() == 1 && ov_child_moved[0] == child_col,
                   "46b: moving child Collider2D after suppressed host write_pose rebuilds child fixtures accurately");

            // Moving room ancestor after suppressed host steps immediately moves host body + colliders.
            const Vector3 hp_before_room = host_go->transform()->position();
            room->transform()->set_position({60.0f, 0.0f, 0.0f});
            auto ov_room = overlap_point({hp_before_room.x + 40.0f, hp_before_room.y}, all_filter);
            expect(ov_room.size() == 1 && ov_room[0] == host_col,
                   "46b: moving ancestor after suppressed write_pose immediately updates descendant body");

            // Interpolated body: fixed_update -> frame_update -> queries -> reset_interpolation -> fixed_update
            // performs zero pose_sync walks in steady state and preserves external script edits during interpolation.
            leaf_rb->interpolation = 1;
            set_body_velocity(leaf_rb, {10.0f, 0.0f});
            set_body_angular_velocity(leaf_rb, 30.0f);
            set_body_velocity(host_rb, {0.0f, 0.0f});
            set_body_angular_velocity(host_rb, 0.0f);
            double sim_t = 0.0;
            reset_interpolation();
            fixed_update(0.02f, sim_t);
            sim_t += 0.02;
            sync_transforms();
            const uint64_t walks_interp0 = pose_sync_walks_for_test();
            for (int i = 0; i < 4; i++) {
                frame_update(0.01f, sim_t - 0.01);
                Hit h;
                (void)raycast_first({-60.0f, 10.0f}, {1.0f, 0.0f}, 30.0f, all_filter, h);
                reset_interpolation();
                fixed_update(0.02f, sim_t);
                sim_t += 0.02;
            }
            expect(pose_sync_walks_for_test() == walks_interp0,
                   "46b: interpolated body steady-state fixed_update/frame_update/query/reset_interpolation does 0 pose_sync walks");
            // External edit during displayed interpolation must NOT be clobbered by reset_interpolation.
            frame_update(0.01f, sim_t - 0.01);
            leaf_go->transform()->set_position({-80.0f, 15.0f, 0.0f});
            reset_interpolation();
            expect(near_f(leaf_go->transform()->position().x, -80.0f, 1e-4f) &&
                       near_f(leaf_go->transform()->position().y, 15.0f, 1e-4f),
                   "46b: external Transform edit during suppressed write_visual_pose is preserved across reset_interpolation");

            // Child Rigidbody2D under moving parent Rigidbody2D still dirties & updates accurately.
            GameObject* np_go = make_go("nested_parent_46b", {0.0f, 40.0f, 0.0f});
            Rigidbody2D* np_rb = add_body(np_go, 0);
            add_box(np_go, {1.0f, 1.0f});
            GameObject* nc_go = make_go("nested_child_46b", {2.0f, 0.0f, 0.0f});
            nc_go->transform()->set_parent(np_go->transform(), false);
            Rigidbody2D* nc_rb = add_body(nc_go, 1);  // Kinematic child rides awake Dynamic parent
            Collider2D* nc_col = add_box(nc_go, {1.0f, 1.0f});
            set_body_velocity(np_rb, {12.0f, 0.0f});
            simulate(1.0f / 60.0f);
            const Vector3 nc_pos0 = nc_go->transform()->position();
            simulate(1.0f / 60.0f);
            const Vector3 nc_pos1 = nc_go->transform()->position();
            auto ov_nc = overlap_point({nc_pos1.x, nc_pos1.y}, all_filter);
            expect(nc_pos1.x > nc_pos0.x + 0.1f && ov_nc.size() == 1 && ov_nc[0] == nc_col,
                   "46b: child Rigidbody2D under moving parent Rigidbody2D stays tracked and queryable");
            (void)nc_rb;

            destroy(nc_go);
            destroy(np_go);
            destroy(never_sleep_go);
            destroy(kin_still_go);
            destroy(vis_child);
            destroy(child_col_go);
            destroy(host_go);
            destroy(room);
            destroy(leaf_go);
            flush_graveyard();
        }

        // 46c. sync_joints() skips anchor recomputation on pure Box2D swinging/rotating HingeJoint2D / SpringJoint2D /
        //      TargetJoint2D steps (under both autoSyncTransforms=true and false, even when unrelated bodies move),
        //      and immediately updates anchors when scale, parent scale, or non-uniform parent shear changes.
        {
            begin();
            set_substep_cache_enabled_for_test(true);
            settings().gravity = {0.0f, -9.81f};
            settings().auto_sync_transforms = false;
            const ContactFilter all_filter{};

            // Swinging HingeJoint2D chain (2 links) + SpringJoint2D + TargetJoint2D + unrelated mover.
            GameObject* chain_parent = make_go("chain_parent", {0.0f, 0.0f, 0.0f});
            GameObject* link1_go = make_go("link1", {2.0f, 0.0f, 0.0f});
            link1_go->transform()->set_parent(chain_parent->transform(), false);
            Rigidbody2D* link1_rb = add_body(link1_go, 0);
            add_box(link1_go, {1.0f, 0.5f});
            auto* hinge1 = new Joint2D(ClassID::HingeJoint2D);
            hinge1->anchor = {-1.0f, 0.0f};
            hinge1->connected_anchor = {1.0f, 0.0f};
            hinge1->auto_configure_connected_anchor = false;
            link1_go->add_component(hinge1);

            GameObject* link2_go = make_go("link2", {4.0f, 0.0f, 0.0f});
            link2_go->transform()->set_parent(chain_parent->transform(), false);
            Rigidbody2D* link2_rb = add_body(link2_go, 0);
            add_box(link2_go, {1.0f, 0.5f});
            auto* hinge2 = new Joint2D(ClassID::HingeJoint2D);
            hinge2->connected_body_id = link1_rb->instance_id;
            hinge2->anchor = {-1.0f, 0.0f};
            hinge2->connected_anchor = {1.0f, 0.0f};
            hinge2->auto_configure_connected_anchor = false;
            link2_go->add_component(hinge2);

            GameObject* spring_go = make_go("swing_spring", {10.0f, 0.0f, 0.0f});
            Rigidbody2D* spring_rb = add_body(spring_go, 0);
            add_box(spring_go, {1.0f, 1.0f});
            Joint2D* spring = add_spring(spring_go, nullptr, {0.5f, 0.0f}, {9.0f, 2.0f}, 2.0f, 4.0f, true);
            spring->auto_configure_connected_anchor = false;
            spring->auto_configure_distance = false;

            GameObject* target_go = make_go("swing_target", {20.0f, 0.0f, 0.0f});
            Rigidbody2D* target_rb = add_body(target_go, 0);
            add_box(target_go, {1.0f, 1.0f});
            auto* tj = new Joint2D(ClassID::TargetJoint2D);
            tj->anchor = {0.4f, 0.0f};
            tj->target = {22.0f, 1.0f};
            tj->auto_configure_target = false;
            target_go->add_component(tj);

            GameObject* unrelated_go = make_go("unrelated_mover", {-20.0f, 0.0f, 0.0f});
            add_box(unrelated_go, {1.0f, 1.0f});

            // Initial step creates all joints and settles versions.
            simulate(1.0f / 60.0f);
            sync_transforms();
            const uint64_t jcalls0 = joint_sync_calls_for_test();
            const uint64_t walks0 = pose_sync_walks_for_test();

            // Simulate 8 swinging steps under autoSyncTransforms=false with raycasts AND unrelated Transform moves:
            // bodies actively translate and rotate, yet ZERO joint anchor recomputations occur!
            const float ang1_before = transform_pose(link1_go->transform()).angle;
            for (int i = 0; i < 8; i++) {
                simulate(1.0f / 60.0f);
                Hit h;
                (void)raycast_first({-5.0f, 0.0f}, {1.0f, 0.0f}, 30.0f, all_filter, h);
                if (i == 3) {
                    // External move of an unrelated physics Transform bumps physics_transform_change_generation():
                    // sync_joints still skips all 4 swinging joints via joint_effective_version!
                    unrelated_go->transform()->set_position({-21.0f, 0.0f, 0.0f});
                    (void)raycast_first({-25.0f, 0.0f}, {1.0f, 0.0f}, 10.0f, all_filter, h);
                }
            }
            const float ang1_after = transform_pose(link1_go->transform()).angle;
            expect(std::fabs(ang1_after - ang1_before) > 0.05f && joint_sync_calls_for_test() == jcalls0,
                   "46c: actively swinging Hinge/Spring/Target joints trigger 0 sync_joints anchor recomputations under autoSyncTransforms=false (even with unrelated moves)");

            // Same under autoSyncTransforms=true + pure external rotation on a rigid jointed body.
            settings().auto_sync_transforms = true;
            sync_transforms();
            const uint64_t jcalls_auto = joint_sync_calls_for_test();
            const uint64_t walks_auto = pose_sync_walks_for_test();
            for (int i = 0; i < 4; i++) {
                simulate(1.0f / 60.0f);
                Hit h;
                (void)raycast_first({-5.0f, 0.0f}, {1.0f, 0.0f}, 30.0f, all_filter, h);
            }
            expect(pose_sync_walks_for_test() == walks_auto && joint_sync_calls_for_test() == jcalls_auto,
                   ("46c: swinging joints under autoSyncTransforms=true trigger 0 pose_sync walks and 0 sync_joints calls (walks=" +
                    std::to_string(pose_sync_walks_for_test() - walks_auto) +
                    ", jcalls=" + std::to_string(joint_sync_calls_for_test() - jcalls_auto) + ")")
                       .c_str());

            // Pure external rotation on spring_go does NOT change unrotated joint basis -> 0 sync_joints calls.
            spring_go->transform()->set_rotation(quat_z_deg(33.0f));
            sync_transforms();
            expect(joint_sync_calls_for_test() == jcalls_auto,
                   "46c: pure external rotation of rigid jointed body skips redundant sync_joints");

            // Scaling spring_go 1x -> 2x under autoSyncTransforms=false + query, then back 2x -> 1x under
            // autoSyncTransforms=true + sync_transforms() must update anchors BOTH ways!
            settings().auto_sync_transforms = false;
            spring_rb->body->SetAwake(false);
            set_scale(spring_go, {2.0f, 2.0f, 1.0f});
            (void)overlap_point({10.0f, 0.0f}, all_filter);
            expect(near_f(spring->built_anchor_a.x, 1.0f, 1e-4f) && spring_rb->body->IsAwake(),
                   "46c: scaling SpringJoint2D under autoSyncTransforms=false updates anchor to 1.0 and wakes body");
            settings().auto_sync_transforms = true;
            set_scale(spring_go, {1.0f, 1.0f, 1.0f});
            sync_transforms();
            expect(near_f(spring->built_anchor_a.x, 0.5f, 1e-4f),
                   "46c: restoring SpringJoint2D scale back to 1.0 under autoSyncTransforms=true updates anchor back to 0.5");

            // Scaling chain_parent immediately updates both hinge1 and hinge2 anchors.
            set_scale(chain_parent, {2.0f, 2.0f, 1.0f});
            sync_transforms();
            expect(near_f(hinge1->built_anchor_a.x, -2.0f, 1e-3f) && near_f(hinge2->built_anchor_a.x, -2.0f, 1e-3f) &&
                       near_f(hinge2->built_anchor_b.x, 2.0f, 1e-3f),
                   "46c: scaling parent of HingeJoint2D chain immediately updates all child joint anchors");

            destroy(unrelated_go);
            destroy(target_go);
            destroy(spring_go);
            destroy(link2_go);
            destroy(link1_go);
            destroy(chain_parent);
            flush_graveyard();

            // Non-uniform parent scale (2, 1, 1): rotating jointed body shears body_anchor and matches uncached!
            auto run_sheared_hinge = [&](bool cache_enabled) -> Vector2 {
                begin();
                set_substep_cache_enabled_for_test(cache_enabled);
                settings().gravity = {0.0f, -9.81f};
                settings().auto_sync_transforms = true;
                GameObject* sp = make_go("shear_parent", {0.0f, 0.0f, 0.0f});
                set_scale(sp, {2.0f, 1.0f, 1.0f});
                GameObject* sb = make_go("shear_body", {1.0f, 0.0f, 0.0f});
                sb->transform()->set_parent(sp->transform(), false);
                add_body(sb, 0);
                add_box(sb, {1.0f, 0.5f});
                auto* sh = new Joint2D(ClassID::HingeJoint2D);
                sh->anchor = {-0.5f, 0.0f};
                sh->connected_anchor = {1.0f, 0.0f};
                sh->auto_configure_connected_anchor = false;
                sb->add_component(sh);
                for (int i = 0; i < 10; i++) simulate(1.0f / 60.0f);
                const Vector2 a = sh->built_anchor_a;
                destroy(sb);
                destroy(sp);
                flush_graveyard();
                return a;
            };
            const Vector2 shear_ref = run_sheared_hinge(false);
            const Vector2 shear_opt = run_sheared_hinge(true);
            expect(bits_eq(shear_ref.x, shear_opt.x) && bits_eq(shear_ref.y, shear_opt.y) &&
                       std::fabs(shear_opt.y) > 1e-3f,
                   "46c: swinging HingeJoint2D under non-uniform parent scale updates sheared anchors identically to uncached");
            (void)link2_rb;
            (void)target_rb;
            (void)walks0;
        }
    }

    // 47. Incremental shape-dirty / layer-dirty / pooled structural pose_sync(), non-physics reparent isolation,
    //     and parented write_pose() / write_visual_pose() ParentChainCache bit-exact parity.
    {
        auto quat_z_deg = [](float deg) -> Quaternion {
            const float half = deg * 0.5f * (3.14159265359f / 180.0f);
            return {0.0f, 0.0f, std::sin(half), std::cos(half)};
        };
        auto bits_eq = [](float a, float b) {
            uint32_t ba = 0, bb = 0;
            std::memcpy(&ba, &a, sizeof(ba));
            std::memcpy(&bb, &b, sizeof(bb));
            return ba == bb;
        };

        // 47a. Shape edits (deferred collider_changed, immediate collider_changed, direct c->changed) on 1 collider
        //      among 100 bodies+colliders run 0 full scans, visit only that 1 collider, and match uncached bit-for-bit.
        {
            begin();
            set_substep_cache_enabled_for_test(true);
            settings().gravity = {0.0f, 0.0f};
            settings().auto_sync_transforms = true;
            const ContactFilter all_filter{};

            std::vector<GameObject*> scene_gos;
            Collider2D* target_col = nullptr;
            GameObject* target_go = nullptr;
            for (int i = 0; i < 100; i++) {
                GameObject* go = make_go("bg_100", {float(i) * 5.0f, 0.0f, 0.0f});
                add_body(go, 2);  // Static Rigidbody2D
                Collider2D* col = add_box(go, {1.0f, 1.0f});
                scene_gos.push_back(go);
                if (i == 42) {
                    target_go = go;
                    target_col = col;
                }
            }
            simulate(1.0f / 60.0f);
            sync_transforms();

            const uint64_t full0 = pose_sync_full_walks_for_test();
            const uint64_t visits0 = pose_sync_dirty_visits_for_test();

            // (i) Deferred shape change (Animator path: collider_changed(c, false) -> apply_pending_shapes + pose_sync).
            target_col->size = {4.0f, 1.0f};
            collider_changed(target_col, false, true);
            sync_transforms();
            const uint64_t full1 = pose_sync_full_walks_for_test();
            const uint64_t visits1 = pose_sync_dirty_visits_for_test();
            auto ov_wide = overlap_point({42.0f * 5.0f + 1.5f, 0.0f}, all_filter);
            expect(full1 == full0 && (visits1 - visits0) == 1 && ov_wide.size() == 1 && ov_wide[0] == target_col,
                   ("47a: deferred collider_changed on 1/100 colliders runs 0 full scans and 1 visit (full=" +
                    std::to_string(full1 - full0) + ", visits=" + std::to_string(visits1 - visits0) + ")")
                       .c_str());

            // (ii) Immediate shape change (script path: collider_changed(c, true)).
            target_col->size = {1.0f, 1.0f};
            collider_changed(target_col, true);
            sync_transforms();
            const uint64_t full2 = pose_sync_full_walks_for_test();
            const uint64_t visits2 = pose_sync_dirty_visits_for_test();
            auto ov_narrow = overlap_point({42.0f * 5.0f + 1.5f, 0.0f}, all_filter);
            expect(full2 == full0 && (visits2 - visits1) == 1 && ov_narrow.empty(),
                   ("47a: immediate collider_changed on 1/100 colliders runs 0 full scans and 1 visit (full=" +
                    std::to_string(full2 - full0) + ", visits=" + std::to_string(visits2 - visits1) + ")")
                       .c_str());

            // (iii) Direct Collider2D::changed() without rebuild_shape (material/body_changed path).
            target_col->size = {6.0f, 1.0f};
            target_col->changed();
            sync_transforms();
            const uint64_t full3 = pose_sync_full_walks_for_test();
            const uint64_t visits3 = pose_sync_dirty_visits_for_test();
            auto ov_direct = overlap_point({42.0f * 5.0f + 2.5f, 0.0f}, all_filter);
            expect(full3 == full0 && (visits3 - visits2) == 1 && ov_direct.size() == 1 && ov_direct[0] == target_col,
                   ("47a: direct c->changed() on 1/100 colliders runs 0 full scans, 1 visit, and rebuilds shape (full=" +
                    std::to_string(full3 - full0) + ", visits=" + std::to_string(visits3 - visits2) + ")")
                       .c_str());

            // (iv) Deduplication when the same collider is both transform-dirty and shape-dirty in one sync.
            target_go->transform()->set_position({42.0f * 5.0f, 2.0f, 0.0f});
            target_col->size = {2.0f, 2.0f};
            target_col->changed();
            sync_transforms();
            const uint64_t full4 = pose_sync_full_walks_for_test();
            const uint64_t visits4 = pose_sync_dirty_visits_for_test();
            // 1 body + 1 collider = 2 visits (collider deduplicated, not visited twice).
            auto ov_both = overlap_point({42.0f * 5.0f + 0.75f, 2.5f}, all_filter);
            expect(full4 == full0 && (visits4 - visits3) == 2 && ov_both.size() == 1 && ov_both[0] == target_col,
                   ("47a: combined transform-dirty + shape-dirty deduplicates collider visit (full=" +
                    std::to_string(full4 - full0) + ", visits=" + std::to_string(visits4 - visits3) + ")")
                       .c_str());

            for (size_t i = scene_gos.size(); i-- > 0;) destroy(scene_gos[i]);
            flush_graveyard();

            // Parity check: cache ON vs cache OFF across shape edits + contacts matches bit-for-bit.
            struct ShapeParitySnap {
                Vector3 pos;
                int enters = 0;
                int exits = 0;
                size_t overlap_count = 0;
            };
            auto run_shape_parity = [&](bool cache_enabled) -> std::vector<ShapeParitySnap> {
                begin();
                set_substep_cache_enabled_for_test(cache_enabled);
                settings().gravity = {0.0f, -9.81f};
                settings().auto_sync_transforms = true;
                GameObject* floor = make_go("sp_floor", {0.0f, 0.0f, 0.0f});
                Collider2D* fcol = add_box(floor, {2.0f, 1.0f});
                GameObject* ball = make_go("sp_ball", {0.0f, 2.0f, 0.0f});
                add_body(ball, 0);
                add_circle(ball, 0.5f);
                GameObject* trig = make_go("sp_trig", {0.0f, 1.0f, 0.0f});
                Collider2D* tcol = add_box(trig, {0.5f, 0.5f}, true);
                std::vector<ShapeParitySnap> out;
                for (int s = 0; s < 15; s++) {
                    if (s == 3) {
                        tcol->size = {4.0f, 4.0f};
                        collider_changed(tcol, false, true);
                    } else if (s == 7) {
                        fcol->size = {6.0f, 1.5f};
                        fcol->changed();
                    } else if (s == 11) {
                        tcol->size = {0.2f, 0.2f};
                        collider_changed(tcol, true);
                    }
                    g_seen.clear();
                    simulate(1.0f / 60.0f);
                    int enters = 0, exits = 0;
                    for (const Event& e : g_seen) {
                        if (e.kind == EventKind::TriggerEnter || e.kind == EventKind::CollisionEnter) enters++;
                        if (e.kind == EventKind::TriggerExit || e.kind == EventKind::CollisionExit) exits++;
                    }
                    auto ov = overlap_point({0.0f, 1.0f}, all_filter);
                    out.push_back({ball->transform()->position(), enters, exits, ov.size()});
                }
                destroy(trig);
                destroy(ball);
                destroy(floor);
                flush_graveyard();
                return out;
            };
            const auto sp_ref = run_shape_parity(false);
            const auto sp_opt = run_shape_parity(true);
            bool sp_exact = sp_ref.size() == sp_opt.size();
            for (size_t i = 0; sp_exact && i < sp_ref.size(); i++) {
                sp_exact = bits_eq(sp_ref[i].pos.x, sp_opt[i].pos.x) && bits_eq(sp_ref[i].pos.y, sp_opt[i].pos.y) &&
                           sp_ref[i].enters == sp_opt[i].enters && sp_ref[i].exits == sp_opt[i].exits &&
                           sp_ref[i].overlap_count == sp_opt[i].overlap_count;
            }
            expect(sp_exact, "47a: incremental shape-dirty pose_sync matches uncached full scan bit-for-bit across contacts and queries");
        }

        // 47b. Retiring/destroying or disabling a collider while shape_dirty == true never dangles or crashes.
        {
            begin();
            set_substep_cache_enabled_for_test(true);
            settings().gravity = {0.0f, 0.0f};
            settings().auto_sync_transforms = true;

            GameObject* keep = make_go("keep_47b", {0.0f, 0.0f, 0.0f});
            add_box(keep, {1.0f, 1.0f});
            GameObject* doomed_go = make_go("doomed_47b", {5.0f, 0.0f, 0.0f});
            Collider2D* doomed_col = add_box(doomed_go, {1.0f, 1.0f});
            GameObject* dis_go = make_go("disabled_47b", {10.0f, 0.0f, 0.0f});
            Collider2D* dis_col = add_box(dis_go, {1.0f, 1.0f});
            simulate(1.0f / 60.0f);
            sync_transforms();
            const uint64_t full0 = pose_sync_full_walks_for_test();

            // Mark both shape-dirty, then retire+free doomed_go AND disable dis_col before pose_sync runs.
            doomed_col->size = {3.0f, 3.0f};
            doomed_col->changed();
            dis_col->size = {3.0f, 3.0f};
            dis_col->changed();
            expect(doomed_col->shape_dirty && dis_col->shape_dirty,
                   "47b: live colliders set shape_dirty on changed()");

            destroy(doomed_go);
            flush_graveyard();
            dis_col->enabled = false;
            behaviour_enabled_changed(dis_col);
            expect(!dis_col->shape_dirty, "47b: disabling collider clears shape_dirty cleanly");

            sync_transforms();
            simulate(1.0f / 60.0f);
            expect(pose_sync_full_walks_for_test() == full0,
                   "47b: retiring/destroying and disabling shape-dirty colliders runs safely with 0 full scans");

            destroy(dis_go);
            destroy(keep);
            flush_graveyard();
        }

        // 47c. Pooled collider/body enable/disable, targeted bump_layer_generation_for(go), and non-physics
        //      reparent/destroy trigger 0 pose_sync full scans while keeping queries & contacts accurate.
        {
            begin();
            set_substep_cache_enabled_for_test(true);
            settings().gravity = {0.0f, 0.0f};
            settings().auto_sync_transforms = true;
            const ContactFilter all_filter{};

            std::vector<GameObject*> pool_bg;
            for (int i = 0; i < 64; i++) {
                GameObject* go = make_go("pool_bg", {float(i) * 4.0f, -20.0f, 0.0f});
                add_body(go, 2);
                add_box(go, {1.0f, 1.0f});
                pool_bg.push_back(go);
            }
            GameObject* pooled_col_go = make_go("pooled_col", {0.0f, 5.0f, 0.0f});
            Collider2D* pooled_col = add_box(pooled_col_go, {1.0f, 1.0f});
            GameObject* pooled_enemy = make_go("pooled_enemy", {10.0f, 5.0f, 0.0f});
            Rigidbody2D* pooled_rb = add_body(pooled_enemy, 1);
            Collider2D* pooled_ecol = add_box(pooled_enemy, {1.0f, 1.0f});
            GameObject* layer_go = make_go("layer_col", {20.0f, 5.0f, 0.0f}, 0);
            Collider2D* layer_col = add_box(layer_go, {1.0f, 1.0f});
            GameObject* visual_parent = make_go("vis_parent", {0.0f, 0.0f, 0.0f});
            GameObject* visual_child = make_go("vis_child", {1.0f, 0.0f, 0.0f});
            visual_child->transform()->set_parent(visual_parent->transform(), false);

            simulate(1.0f / 60.0f);
            sync_transforms();
            const uint64_t full0 = pose_sync_full_walks_for_test();

            // 1. Disable and re-enable a pooled Collider2D -> 0 full scans.
            pooled_col->enabled = false;
            behaviour_enabled_changed(pooled_col);
            sync_transforms();
            auto ov_off = overlap_point({0.0f, 5.0f}, all_filter);
            pooled_col->enabled = true;
            behaviour_enabled_changed(pooled_col);
            sync_transforms();
            auto ov_on = overlap_point({0.0f, 5.0f}, all_filter);
            expect(pose_sync_full_walks_for_test() == full0 && ov_off.empty() && ov_on.size() == 1 &&
                       ov_on[0] == pooled_col,
                   "47c: disabling and re-enabling a pooled Collider2D runs 0 full scans and updates queries");

            // 2. Deactivate and reactivate a pooled Rigidbody2D+Collider2D enemy -> 0 full scans.
            pooled_enemy->set_active_self(false);
            colliders_leaving(pooled_enemy, false);
            mark_dirty(pooled_enemy);
            sync_transforms();
            auto ov_eoff = overlap_point({10.0f, 5.0f}, all_filter);
            pooled_enemy->set_active_self(true);
            mark_dirty(pooled_enemy);
            sync_transforms();
            auto ov_eon = overlap_point({10.0f, 5.0f}, all_filter);
            expect(pose_sync_full_walks_for_test() == full0 && ov_eoff.empty() && ov_eon.size() == 1 &&
                       ov_eon[0] == pooled_ecol && pooled_rb->body != nullptr,
                   "47c: deactivating and reactivating a pooled Rigidbody2D+Collider2D runs 0 full scans");

            // 3. Targeted layer change on a non-physics GameObject -> 0 pose_sync walks, 0 full scans, 0 step_cols rebuilds.
            simulate(1.0f / 60.0f);
            const uint64_t walks_vis0 = pose_sync_walks_for_test();
            const uint64_t sc_rebuilds0 = step_cols_full_rebuilds_for_test();
            visual_child->layer = 7;
            bump_layer_generation_for(visual_child);
            simulate(1.0f / 60.0f);
            expect(pose_sync_walks_for_test() == walks_vis0 && pose_sync_full_walks_for_test() == full0 &&
                       step_cols_full_rebuilds_for_test() == sc_rebuilds0,
                   "47c: changing layer on a non-physics GameObject triggers 0 pose_sync walks, 0 full scans, and 0 step_cols rebuilds");

            // 4. Targeted layer change on 1 live Collider2D GameObject -> 0 full scans, 1 visit, updates query mask.
            const uint64_t visits_lay0 = pose_sync_dirty_visits_for_test();
            layer_go->layer = 5;
            bump_layer_generation_for(layer_go);
            ContactFilter layer5_filter{};
            layer5_filter.use_layer_mask = true;
            layer5_filter.layer_mask = 1 << 5;
            auto ov_l5 = overlap_point({20.0f, 5.0f}, layer5_filter);
            sync_transforms();
            const uint64_t visits_lay1 = pose_sync_dirty_visits_for_test();
            expect(pose_sync_full_walks_for_test() == full0 && (visits_lay1 - visits_lay0) == 1 &&
                       ov_l5.size() == 1 && ov_l5[0] == layer_col && layer_col->built_layer == 5,
                   ("47c: targeted bump_layer_generation_for(go) on 1 collider runs 0 full scans, 1 visit, and updates query/built layer (visits=" +
                    std::to_string(visits_lay1 - visits_lay0) + ")")
                       .c_str());

            // 5. Reparenting and destroying non-physics visual Transforms triggers 0 pose_sync walks / full scans.
            const uint64_t walks_rep0 = pose_sync_walks_for_test();
            GameObject* visual_parent2 = make_go("vis_parent2", {5.0f, 0.0f, 0.0f});
            visual_child->transform()->set_parent(visual_parent2->transform(), true);
            destroy(visual_child);
            flush_graveyard();
            sync_transforms();
            expect(pose_sync_walks_for_test() == walks_rep0 && pose_sync_full_walks_for_test() == full0,
                   "47c: reparenting and destroying non-physics visual Transforms triggers 0 pose_sync walks and 0 full scans");

            destroy(visual_parent2);
            destroy(visual_parent);
            destroy(layer_go);
            destroy(pooled_enemy);
            destroy(pooled_col_go);
            for (size_t i = pool_bg.size(); i-- > 0;) destroy(pool_bg[i]);
            flush_graveyard();
        }

        // 47d. Parented write_pose() / write_visual_pose() ParentChainCache + g_write_order nested-body fast path
        //      matches uncached Transforms bit-for-bit across identity, translated, deep, rotated, scaled, moving
        //      parents, and interpolated bodies.
        {
            struct WriteSnap {
                Vector3 lp;
                Quaternion lr;
                Vector3 wp;
                Quaternion wr;
                Affine wa;
            };
            auto run_parented_writes = [&](bool cache_enabled) -> std::vector<WriteSnap> {
                begin();
                set_substep_cache_enabled_for_test(cache_enabled);
                settings().gravity = {0.0f, -9.81f};
                settings().auto_sync_transforms = true;
                std::vector<GameObject*> all_gos;
                std::vector<GameObject*> tracked;
                auto add_moving = [&](GameObject* go, Vector2 vel, float ang_vel, int interp = 0) {
                    Rigidbody2D* rb = add_body(go, 0);
                    rb->interpolation = interp;
                    add_box(go, {1.0f, 1.0f});
                    set_body_velocity(rb, vel);
                    set_body_angular_velocity(rb, ang_vel);
                    // Attach a visual child (non-RB2D) to exercise g_write_order non-nested child filtering.
                    GameObject* vis = make_go("vis_leaf", {0.2f, 0.3f, 0.0f});
                    vis->transform()->set_parent(go->transform(), false);
                    all_gos.push_back(vis);
                    all_gos.push_back(go);
                    tracked.push_back(go);
                    return rb;
                };

                // 1. Depth-1 origin identity parent.
                GameObject* p_origin = make_go("p_origin_47d", {0.0f, 0.0f, 0.0f});
                all_gos.push_back(p_origin);
                GameObject* b_origin = make_go("b_origin_47d", {1.0f, 2.0f, 0.5f});
                b_origin->transform()->set_parent(p_origin->transform(), false);
                add_moving(b_origin, {3.0f, 1.0f}, 90.0f);

                // 2. Depth-1 translated parent (moves mid-run to verify ParentChainCache invalidation).
                GameObject* p_trans = make_go("p_trans_47d", {25.0f, -12.5f, 1.0f});
                all_gos.push_back(p_trans);
                GameObject* b_trans = make_go("b_trans_47d", {-1.0f, 3.0f, -0.25f});
                b_trans->transform()->set_parent(p_trans->transform(), false);
                add_moving(b_trans, {-2.5f, 2.0f}, -60.0f, 1);

                // 3. Depth-3 pure-translation chain: origin -> translated -> origin (single non-zero translation).
                GameObject* d3_a = make_go("d3_a_47d", {0.0f, 0.0f, 0.0f});
                GameObject* d3_b = make_go("d3_b_47d", {-40.0f, 15.0f, 2.0f});
                GameObject* d3_c = make_go("d3_c_47d", {0.0f, 0.0f, 0.0f});
                d3_b->transform()->set_parent(d3_a->transform(), false);
                d3_c->transform()->set_parent(d3_b->transform(), false);
                all_gos.push_back(d3_a);
                all_gos.push_back(d3_b);
                all_gos.push_back(d3_c);
                GameObject* b_d3 = make_go("b_d3_47d", {0.5f, -0.5f, 0.0f});
                b_d3->transform()->set_parent(d3_c->transform(), false);
                add_moving(b_d3, {4.0f, -1.5f}, 110.0f, 1);

                // 4. Depth-2 chain with TWO non-zero translations (general path) + rotated/scaled parent.
                GameObject* d2_a = make_go("d2_a_47d", {10.0f, 5.0f, 0.0f});
                GameObject* d2_b = make_go("d2_b_47d", {3.0f, -2.0f, 0.0f});
                d2_b->transform()->set_parent(d2_a->transform(), false);
                all_gos.push_back(d2_a);
                all_gos.push_back(d2_b);
                GameObject* b_d2 = make_go("b_d2_47d", {0.25f, 0.75f, 0.0f});
                b_d2->transform()->set_parent(d2_b->transform(), false);
                add_moving(b_d2, {1.5f, 2.5f}, -45.0f);

                GameObject* p_rot = make_go("p_rot_47d", {-15.0f, 8.0f, 0.0f});
                p_rot->transform()->set_local_rotation(quat_z_deg(32.0f));
                set_scale(p_rot, {1.5f, 1.5f, 1.5f});
                all_gos.push_back(p_rot);
                GameObject* b_rot = make_go("b_rot_47d", {1.0f, 0.5f, 0.0f});
                b_rot->transform()->set_parent(p_rot->transform(), false);
                add_moving(b_rot, {-1.0f, 3.0f}, 75.0f);

                std::vector<WriteSnap> snaps;
                double t_sim = 0.0;
                for (int s = 0; s < 10; s++) {
                    if (s == 4) {
                        // Move depth-1 parent AND rotate depth-3 middle parent mid-simulation!
                        p_trans->transform()->set_local_position({32.0f, -8.0f, 1.0f});
                        d3_b->transform()->set_local_rotation(quat_z_deg(20.0f));
                    } else if (s == 7) {
                        // Scale depth-1 origin parent non-uniformly mid-simulation!
                        set_scale(p_origin, {2.0f, 1.0f, 1.0f});
                    }
                    reset_interpolation();
                    fixed_update(1.0f / 60.0f, t_sim);
                    t_sim += 1.0 / 60.0;
                    frame_update(0.5f / 60.0f, t_sim - 0.5 / 60.0);
                    for (GameObject* g : tracked) {
                        Transform* tr = g->transform();
                        snaps.push_back({tr->local_position, tr->local_rotation, tr->position(), tr->rotation(),
                                         world_affine(tr)});
                    }
                }
                for (size_t i = all_gos.size(); i-- > 0;) destroy(all_gos[i]);
                flush_graveyard();
                return snaps;
            };
            const auto wp_ref = run_parented_writes(false);
            const auto wp_opt = run_parented_writes(true);
            bool wp_exact = wp_ref.size() == wp_opt.size();
            for (size_t i = 0; wp_exact && i < wp_ref.size(); i++) {
                wp_exact = bits_eq(wp_ref[i].lp.x, wp_opt[i].lp.x) && bits_eq(wp_ref[i].lp.y, wp_opt[i].lp.y) &&
                           bits_eq(wp_ref[i].lp.z, wp_opt[i].lp.z) && bits_eq(wp_ref[i].lr.x, wp_opt[i].lr.x) &&
                           bits_eq(wp_ref[i].lr.y, wp_opt[i].lr.y) && bits_eq(wp_ref[i].lr.z, wp_opt[i].lr.z) &&
                           bits_eq(wp_ref[i].lr.w, wp_opt[i].lr.w) && bits_eq(wp_ref[i].wp.x, wp_opt[i].wp.x) &&
                           bits_eq(wp_ref[i].wp.y, wp_opt[i].wp.y) && bits_eq(wp_ref[i].wp.z, wp_opt[i].wp.z) &&
                           bits_eq(wp_ref[i].wr.x, wp_opt[i].wr.x) && bits_eq(wp_ref[i].wr.y, wp_opt[i].wr.y) &&
                           bits_eq(wp_ref[i].wr.z, wp_opt[i].wr.z) && bits_eq(wp_ref[i].wr.w, wp_opt[i].wr.w) &&
                           bits_eq(wp_ref[i].wa.a, wp_opt[i].wa.a) && bits_eq(wp_ref[i].wa.b, wp_opt[i].wa.b) &&
                           bits_eq(wp_ref[i].wa.c, wp_opt[i].wa.c) && bits_eq(wp_ref[i].wa.d, wp_opt[i].wa.d) &&
                           bits_eq(wp_ref[i].wa.tx, wp_opt[i].wa.tx) && bits_eq(wp_ref[i].wa.ty, wp_opt[i].wa.ty);
            }
            expect(wp_exact,
                   "47d: parented write_pose & write_visual_pose ParentChainCache matches uncached bit-for-bit across translated, rotated, scaled, and moving parents");
        }

        // 48a. sync_joints() / sync (structural) dirty scoping, kJoint2DWatched isolation, and joint-basis preservation.
        {
            begin();
            settings().gravity = {0.0f, 0.0f};
            settings().auto_sync_transforms = false;
            set_substep_cache_enabled_for_test(true);
            const ContactFilter all_filter{};

            std::vector<GameObject*> cleanup;
            std::vector<Joint2D*> joints;
            std::vector<Rigidbody2D*> j_bodies;
            for (int i = 0; i < 6; i++) {
                GameObject* g = make_go("j_48a", {float(i) * 4.0f, 0.0f, 0.0f});
                Rigidbody2D* rb = add_body(g, 0);
                add_box(g, {1.0f, 1.0f});
                Joint2D* j = add_spring(g, nullptr, {0.5f, 0.0f}, {float(i) * 4.0f + 0.5f, 2.0f}, 2.0f, 4.0f, true);
                j->auto_configure_connected_anchor = false;
                j->auto_configure_distance = false;
                cleanup.push_back(g);
                j_bodies.push_back(rb);
                joints.push_back(j);
            }
            GameObject* unrelated_col_go = make_go("unrel_col_48a", {50.0f, 0.0f, 0.0f});
            Collider2D* unrelated_col = add_box(unrelated_col_go, {1.0f, 1.0f});
            GameObject* unrelated_rb_go = make_go("unrel_rb_48a", {60.0f, 0.0f, 0.0f});
            add_body(unrelated_rb_go, 0);
            add_box(unrelated_rb_go, {1.0f, 1.0f});
            GameObject* vis_a = make_go("vis_a_48a", {0.0f, 0.0f, 0.0f});
            GameObject* vis_b = make_go("vis_b_48a", {5.0f, 0.0f, 0.0f});
            cleanup.push_back(unrelated_col_go);
            cleanup.push_back(unrelated_rb_go);
            cleanup.push_back(vis_a);
            cleanup.push_back(vis_b);

            simulate(1.0f / 60.0f);
            sync_transforms();
            const uint64_t jc0 = joint_sync_calls_for_test();
            const uint64_t jb0 = joint_basis_recomputes_for_test();

            // Reparenting a non-physics visual GameObject triggers 0 joint syncs and 0 basis recomputes.
            player::set_parent(vis_a->transform(), vis_b->transform(), false);
            (void)overlap_point({50.0f, 0.0f}, all_filter);
            expect(joint_sync_calls_for_test() == jc0 && joint_basis_recomputes_for_test() == jb0,
                   "48a: reparenting non-physics GameObject triggers 0 sync_joints calls and 0 basis recomputes");

            // Disabling/enabling an unrelated Collider2D and toggling a collider-only GameObject triggers 0 joint syncs.
            unrelated_col->enabled = false;
            behaviour_enabled_changed(unrelated_col);
            (void)overlap_point({50.0f, 0.0f}, all_filter);
            unrelated_col->enabled = true;
            behaviour_enabled_changed(unrelated_col);
            (void)overlap_point({50.0f, 0.0f}, all_filter);
            player::set_active(unrelated_col_go, false);
            (void)overlap_point({50.0f, 0.0f}, all_filter);
            player::set_active(unrelated_col_go, true);
            (void)overlap_point({50.0f, 0.0f}, all_filter);
            expect(joint_sync_calls_for_test() == jc0 && joint_basis_recomputes_for_test() == jb0,
                   "48a: toggling unrelated Collider2D or collider-only GameObject triggers 0 sync_joints calls");

            // Moving an unrelated physics Rigidbody2D under autoSyncTransforms=false triggers 0 sync_joints on query.
            unrelated_rb_go->transform()->set_position({65.0f, 0.0f, 0.0f});
            Hit h;
            (void)raycast_first({-5.0f, 0.0f}, {1.0f, 0.0f}, 20.0f, all_filter, h);
            expect(joint_sync_calls_for_test() == jc0 && joint_basis_recomputes_for_test() == jb0,
                   "48a: moving unrelated physics body under autoSyncTransforms=false triggers 0 sync_joints on query");

            // Disabling ONE joint forces g_joints_dirty=true, but preserves has_synced_joint_basis on the 5
            // unchanged jointed bodies (0 redundant record_joint_basis calls!).
            const uint64_t jb_before_toggle = joint_basis_recomputes_for_test();
            joints[0]->enabled = false;
            behaviour_enabled_changed(joints[0]);
            prepare_query();
            expect(joints[0]->joint == nullptr && !j_bodies[0]->has_live_joint && !j_bodies[0]->has_synced_joint_basis &&
                       j_bodies[1]->has_live_joint && j_bodies[1]->has_synced_joint_basis &&
                       joint_basis_recomputes_for_test() == jb_before_toggle,
                   "48a: disabling 1 joint clears only its body's basis and does 0 basis recomputes on 5 unchanged jointed bodies");

            // Re-enabling that 1 joint recomputes basis ONLY for j_bodies[0] (1 recompute, not 6).
            joints[0]->enabled = true;
            behaviour_enabled_changed(joints[0]);
            prepare_query();
            expect(joints[0]->joint != nullptr && j_bodies[0]->has_synced_joint_basis &&
                       joint_basis_recomputes_for_test() == jb_before_toggle + 1,
                   "48a: re-enabling 1 joint recomputes basis only for that 1 body");

            // Scaling a jointed body under autoSyncTransforms=false still updates its anchor and wakes it immediately.
            j_bodies[2]->body->SetAwake(false);
            set_scale(cleanup[2], {3.0f, 1.0f, 1.0f});
            (void)overlap_point({8.0f, 0.0f}, all_filter);
            expect(std::fabs(joints[2]->built_anchor_a.x - 1.5f) < 1e-4f && j_bodies[2]->body->IsAwake(),
                   "48a: scaling jointed body under autoSyncTransforms=false updates anchor and wakes sleeping body");

            // Scaling an ancestor of a jointed body under autoSyncTransforms=false also wakes and updates anchor.
            GameObject* j_anc = make_go("j_anc_48a", {0.0f, 0.0f, 0.0f});
            cleanup.push_back(j_anc);
            cleanup[3]->transform()->set_parent(j_anc->transform(), false);
            sync_transforms();
            j_bodies[3]->body->SetAwake(false);
            set_scale(j_anc, {2.0f, 2.0f, 1.0f});
            (void)overlap_point({0.0f, 0.0f}, all_filter);
            expect(std::fabs(joints[3]->built_anchor_a.x - 1.0f) < 1e-4f && j_bodies[3]->body->IsAwake(),
                   "48a: scaling ancestor of jointed body under autoSyncTransforms=false updates anchor and wakes body");

            for (size_t i = cleanup.size(); i-- > 0;) destroy(cleanup[i]);
            flush_graveyard();
        }

        // 48b. write_pose() rigid 2D rotation preserves has_synced_body_basis with zero drift, and nested
        //      parent->child Rigidbody2D hierarchies preserve child own/basis/joint caches across steps.
        {
            begin();
            settings().gravity = {0.0f, 0.0f};
            settings().auto_sync_transforms = true;
            set_substep_cache_enabled_for_test(true);
            const ContactFilter all_filter{};

            // 1. Unparented spinning dynamic body with child collider: preserves has_synced_body_basis, 0 pose_sync
            //    walks across 120 rotating steps, and < 1e-6 rad angle parity with Box2D (zero drift).
            GameObject* spinner = make_go("spinner_48b", {0.0f, 0.0f, 0.0f});
            Rigidbody2D* spin_rb = add_body(spinner, 0);
            spin_rb->angular_damping = 0.0f;
            spin_rb->linear_damping = 0.0f;
            GameObject* spin_child = make_go("spin_child_48b", {1.5f, 0.0f, 0.0f});
            spin_child->transform()->set_parent(spinner->transform(), false);
            Collider2D* spin_col = add_box(spin_child, {0.5f, 0.5f});
            sync_transforms();
            expect(spin_rb->has_synced_body_basis, "48b: spinner initial sync records synced_body_basis");
            set_body_velocity(spin_rb, {1.2f, -0.4f});
            set_body_angular_velocity(spin_rb, 217.0f);
            const uint64_t walks_spin0 = pose_sync_walks_for_test();
            const uint32_t build_spin0 = spin_col->build_seq;
            bool basis_kept = true;
            bool angle_exact = true;
            for (int s = 0; s < 120; s++) {
                simulate(1.0f / 60.0f);
                if (!spin_rb->has_synced_body_basis) basis_kept = false;
                const float t_ang = transform_pose(spinner->transform()).angle;
                const float b_ang = body_pose(spin_rb).angle;
                constexpr float kPiF = 3.14159265358979323846f;
                float diff = std::fmod(t_ang - b_ang + kPiF, 2.0f * kPiF);
                if (diff < 0.0f) diff += 2.0f * kPiF;
                diff -= kPiF;
                if (std::fabs(diff) > 1e-6f) angle_exact = false;
                (void)overlap_point({spin_rb->synced.x, spin_rb->synced.y}, all_filter);
            }
            expect(basis_kept && angle_exact && pose_sync_walks_for_test() == walks_spin0 &&
                       spin_col->build_seq == build_spin0,
                   "48b: 120 rotating steps preserve has_synced_body_basis, keep <1e-6 angle parity, and run 0 pose_sync walks");

            // External rotation back to 0 skips redundant collider rebuild because basis stayed valid.
            spinner->transform()->set_local_rotation({0.0f, 0.0f, 0.0f, 1.0f});
            sync_transforms();
            expect(spin_col->build_seq == build_spin0,
                   "48b: returning rigid spinner to angle 0 externally skips redundant child collider rebuild");

            // 2. Rotating child Rigidbody2D under an origin parent preserves has_synced_body_basis across steps.
            GameObject* origin_p = make_go("origin_p_48b", {0.0f, 0.0f, 0.0f});
            GameObject* origin_c = make_go("origin_c_48b", {1.0f, 0.5f, 0.0f});
            origin_c->transform()->set_parent(origin_p->transform(), false);
            Rigidbody2D* origin_rb = add_body(origin_c, 0);
            origin_rb->linear_damping = 0.0f;
            origin_rb->angular_damping = 0.0f;
            add_box(origin_c, {1.0f, 1.0f});
            sync_transforms();
            set_body_velocity(origin_rb, {2.5f, -1.0f});
            set_body_angular_velocity(origin_rb, 135.0f);
            bool origin_kept_basis = true;
            for (int s = 0; s < 10; s++) {
                simulate(1.0f / 60.0f);
                if (!origin_rb->has_synced_body_basis) origin_kept_basis = false;
            }
            expect(origin_kept_basis,
                   "48b: rotating child Rigidbody2D under identity parent preserves has_synced_body_basis");
            destroy(origin_c);
            destroy(origin_p);

            // 3. Nested parent Rigidbody2D -> child Rigidbody2D (with collider + joint):
            //    Both translating and rotating parents preserve child own write_pose state (written_version != 0,
            //    pose_written_version == synced_transform_version) so pose_sync skips child collider rebuilds and
            //    sync_joints skips redundant anchor recomputations across steps.
            GameObject* p_rb_go = make_go("p_rb_48b", {20.0f, 0.0f, 0.0f});
            Rigidbody2D* p_rb = add_body(p_rb_go, 0);
            p_rb->linear_damping = 0.0f;
            p_rb->angular_damping = 0.0f;
            add_box(p_rb_go, {1.0f, 1.0f});
            GameObject* c_rb_go = make_go("c_rb_48b", {2.0f, 0.0f, 0.0f});
            c_rb_go->transform()->set_parent(p_rb_go->transform(), false);
            Rigidbody2D* c_rb = add_body(c_rb_go, 0);
            c_rb->linear_damping = 0.0f;
            c_rb->angular_damping = 0.0f;
            Collider2D* c_col = add_box(c_rb_go, {1.0f, 1.0f});
            Joint2D* c_joint = add_spring(c_rb_go, p_rb, {0.25f, 0.0f}, {0.0f, 0.0f}, 2.0f, 6.0f, true);
            c_joint->auto_configure_connected_anchor = false;
            c_joint->auto_configure_distance = false;
            simulate(1.0f / 60.0f);
            sync_transforms();
            // (a) Translating parent + rotating child.
            set_body_velocity(p_rb, {3.0f, 1.0f});
            set_body_angular_velocity(p_rb, 0.0f);
            set_body_velocity(c_rb, {2.0f, -1.5f});
            set_body_angular_velocity(c_rb, -90.0f);
            simulate(1.0f / 60.0f);
            sync_transforms();
            const uint32_t c_build0 = c_col->build_seq;
            const uint64_t jcalls_nest0 = joint_sync_calls_for_test();
            bool child_kept_own_trans = true;
            for (int s = 0; s < 8; s++) {
                simulate(1.0f / 60.0f);
                if (c_rb->written_version == 0 || c_rb->pose_written_version != c_rb->synced_transform_version)
                    child_kept_own_trans = false;
                (void)overlap_point({c_rb->synced.x, c_rb->synced.y}, all_filter);
            }
            expect(child_kept_own_trans && c_col->build_seq == c_build0 &&
                       joint_sync_calls_for_test() == jcalls_nest0,
                   "48b: nested translating parent + rotating child Rigidbody2D preserves own write_pose with 0 rebuilds and 0 joint resyncs");

            // (b) Rotating parent + rotating child.
            set_body_angular_velocity(p_rb, 60.0f);
            simulate(1.0f / 60.0f);
            sync_transforms();
            const uint32_t c_build1 = c_col->build_seq;
            const uint64_t jcalls_nest1 = joint_sync_calls_for_test();
            bool child_kept_own_rot = true;
            for (int s = 0; s < 8; s++) {
                simulate(1.0f / 60.0f);
                if (c_rb->written_version == 0 || c_rb->pose_written_version != c_rb->synced_transform_version)
                    child_kept_own_rot = false;
                (void)overlap_point({c_rb->synced.x, c_rb->synced.y}, all_filter);
            }
            expect(child_kept_own_rot && c_col->build_seq == c_build1 &&
                       joint_sync_calls_for_test() == jcalls_nest1,
                   "48b: nested rotating parent + rotating child Rigidbody2D preserves own write_pose with 0 collider rebuilds and 0 joint resyncs");

            destroy(c_rb_go);
            destroy(p_rb_go);
            destroy(spin_child);
            destroy(spinner);
            flush_graveyard();
        }

        // 48c. queriesStartInColliders=false multi-fixture layer-mask skip/pruning AND raycast_limited /
        //      linecast_limited bounded clipping & tie-breaking parity against unbounded raycast/linecast.
        {
            begin();
            settings().gravity = {0.0f, 0.0f};
            settings().auto_sync_transforms = true;
            settings().queries_start_in_colliders = false;
            set_substep_cache_enabled_for_test(true);

            std::vector<GameObject*> gos;
            // Row of 10 single-fixture boxes on layer 0 + 3 exact-X tie boxes at different Z depths.
            for (int i = 0; i < 10; i++) {
                GameObject* g = make_go("box_48c", {float(i) * 3.0f, 0.0f, float(i) * 0.1f});
                add_box(g, {1.0f, 2.0f});
                gos.push_back(g);
            }
            for (int t = 0; t < 3; t++) {
                GameObject* g = make_go("tie_48c", {6.0f, 0.0f, 2.0f - float(t) * 1.5f});
                add_box(g, {1.0f, 2.0f});
                gos.push_back(g);
            }
            sync_transforms();

            // 1. With only single-fixture colliders, queriesStartInColliders=false skips start-in AABB walk (0 walks!).
            const uint64_t aabb0 = start_in_aabb_walks_for_test();
            ContactFilter layer0_filter{};
            layer0_filter.use_layer_mask = true;
            layer0_filter.layer_mask = 1 << 0;
            SmallBuf<Hit, 32> limited;
            Hit h1;
            raycast_limited({-5.0f, 0.0f}, {1.0f, 0.0f}, 50.0f, layer0_filter, 4, limited);
            (void)raycast_first({-5.0f, 0.0f}, {1.0f, 0.0f}, 50.0f, layer0_filter, h1);
            linecast_limited({-5.0f, 0.0f}, {45.0f, 0.0f}, layer0_filter, 4, limited);
            (void)shape_cast(0, {-5.0f, 0.0f}, {0.3f, 0.3f}, 0.0f, 0, {1.0f, 0.0f}, 50.0f, layer0_filter);
            expect(start_in_aabb_walks_for_test() == aabb0,
                   "48c: queriesStartInColliders=false skips start-in AABB walk when no multi-fixture colliders exist");

            // 2. Add a solid multi-fixture CapsuleCollider2D on layer 5 and a trigger multi-fixture capsule on layer 6.
            GameObject* cap_solid_go = make_go("cap_solid_48c", {0.0f, 10.0f, 0.0f});
            cap_solid_go->layer = 5;
            auto* cap_solid = new Collider2D(ClassID::CapsuleCollider2D);
            cap_solid->size = {2.0f, 6.0f};
            cap_solid->direction = 0;
            cap_solid_go->add_component(cap_solid);
            gos.push_back(cap_solid_go);

            GameObject* cap_trig_go = make_go("cap_trig_48c", {0.0f, 20.0f, 0.0f});
            cap_trig_go->layer = 6;
            auto* cap_trig = new Collider2D(ClassID::CapsuleCollider2D);
            cap_trig->size = {2.0f, 6.0f};
            cap_trig->direction = 0;
            cap_trig->is_trigger = true;
            cap_trig_go->add_component(cap_trig);
            gos.push_back(cap_trig_go);
            sync_transforms();
            expect(cap_solid->multi_fixture && cap_trig->multi_fixture, "48c: test capsules are multi_fixture");

            // Layer 0 query still skips start-in AABB walk; layer 6 query with use_triggers=false also skips it!
            const uint64_t aabb1 = start_in_aabb_walks_for_test();
            raycast_limited({-5.0f, 0.0f}, {1.0f, 0.0f}, 50.0f, layer0_filter, 4, limited);
            ContactFilter layer6_no_trig{};
            layer6_no_trig.use_layer_mask = true;
            layer6_no_trig.layer_mask = 1 << 6;
            layer6_no_trig.use_triggers = false;
            raycast_limited({0.0f, 20.0f}, {0.0f, 1.0f}, 10.0f, layer6_no_trig, 4, limited);
            expect(start_in_aabb_walks_for_test() == aabb1,
                   "48c: start-in AABB walk skipped when multi-fixture colliders are outside queried layer/trigger mask");

            // Querying layer 5 starting INSIDE cap_solid runs the pruned AABB walk and excludes cap_solid's internal seam!
            ContactFilter layer5_filter{};
            layer5_filter.use_layer_mask = true;
            layer5_filter.layer_mask = 1 << 5;
            raycast_limited({0.0f, 10.0f}, {0.0f, 1.0f}, 10.0f, layer5_filter, 4, limited);
            expect(start_in_aabb_walks_for_test() == aabb1 + 1 && limited.empty(),
                   "48c: start-in raycast inside multi-fixture capsule runs pruned AABB walk and ignores internal seam");

            // Moving cap_solid from layer 5 -> layer 7 updates the multi-fixture mask immediately.
            cap_solid_go->layer = 7;
            bump_layer_generation_for(cap_solid_go);
            const uint64_t aabb2 = start_in_aabb_walks_for_test();
            raycast_limited({0.0f, 10.0f}, {0.0f, 1.0f}, 10.0f, layer5_filter, 4, limited);
            expect(start_in_aabb_walks_for_test() == aabb2,
                   "48c: moving multi-fixture collider off layer 5 lets layer 5 queries skip start-in AABB walk");
            ContactFilter layer7_filter{};
            layer7_filter.use_layer_mask = true;
            layer7_filter.layer_mask = 1 << 7;
            raycast_limited({0.0f, 10.0f}, {0.0f, 1.0f}, 10.0f, layer7_filter, 4, limited);
            expect(start_in_aabb_walks_for_test() == aabb2 + 1 && limited.empty(),
                   "48c: layer 7 query now excludes cap_solid's internal seam after layer change");

            // 3. raycast_limited & linecast_limited exact parity with unbounded raycast/linecast across all counts
            //    and start_in modes (including exact-fraction Z-depth ties and max_hits == 0).
            auto hits_equal = [&](const Hit& a, const Hit& b) {
                return a.collider == b.collider && bits_eq(a.distance, b.distance) &&
                       bits_eq(a.fraction, b.fraction) && bits_eq(a.point.x, b.point.x) &&
                       bits_eq(a.point.y, b.point.y) && bits_eq(a.normal.x, b.normal.x) &&
                       bits_eq(a.normal.y, b.normal.y);
            };
            bool limited_exact = true;
            for (int start_in = 0; start_in <= 1; start_in++) {
                settings().queries_start_in_colliders = (start_in != 0);
                // Test both outside origin (-5, 0) and overlapping-ties origin (6.0, 0) (inside 4 boxes at x=6).
                const Vector2 origins[2] = {{-5.0f, 0.0f}, {6.0f, 0.0f}};
                for (const Vector2& org : origins) {
                    SmallBuf<Hit, 32> full_ray, full_line;
                    raycast(org, {1.0f, 0.0f}, 50.0f, layer0_filter, full_ray);
                    linecast(org, {org.x + 50.0f, 0.0f}, layer0_filter, full_line);
                    for (size_t k : {size_t(0), size_t(1), size_t(2), size_t(3), size_t(4), size_t(5), size_t(8),
                                     size_t(16)}) {
                        SmallBuf<Hit, 32> lim_ray, lim_line;
                        raycast_limited(org, {1.0f, 0.0f}, 50.0f, layer0_filter, k, lim_ray);
                        linecast_limited(org, {org.x + 50.0f, 0.0f}, layer0_filter, k, lim_line);
                        const size_t want_r = std::min(k, full_ray.size());
                        const size_t want_l = std::min(k, full_line.size());
                        if (lim_ray.size() != want_r || lim_line.size() != want_l) limited_exact = false;
                        for (size_t i = 0; limited_exact && i < want_r; i++)
                            if (!hits_equal(lim_ray[i], full_ray[i])) limited_exact = false;
                        for (size_t i = 0; limited_exact && i < want_l; i++)
                            if (!hits_equal(lim_line[i], full_line[i])) limited_exact = false;
                    }
                }
            }
            expect(limited_exact,
                   "48c: raycast_limited & linecast_limited match unbounded raycast/linecast bit-for-bit across all counts, Z-ties, and start-in modes");

            for (size_t i = gos.size(); i-- > 0;) destroy(gos[i]);
            flush_graveyard();
        }

        // 48d. Replace either a jointed body's Transform or its parent, then edit the replacement
        // after the swap itself has been synced. Each case starts with a fresh joint and hierarchy.
        for (bool swap_body : {true, false}) {
            begin();
            settings().gravity = {0.0f, 0.0f};
            settings().auto_sync_transforms = false;
            set_substep_cache_enabled_for_test(true);
            GameObject* root = make_go("root_48d", {});
            GameObject* parent = make_go("parent_48d", {});
            GameObject* body = make_go("body_48d", {});
            parent->transform()->set_parent(root->transform(), false);
            body->transform()->set_parent(parent->transform(), false);
            Rigidbody2D* rb = add_body(body);
            add_box(body, {1.0f, 1.0f});
            Joint2D* joint = add_spring(body, nullptr, {0.5f, 0.0f}, {0.5f, 2.0f}, 2.0f, 4.0f, true);
            sync_transforms();

            // Supply just the managed type checks used by AddComponent and its RequireComponent lookup.
            static int component_cls, rect_cls;
            const auto prev_component = managed::classes.component;
            const auto prev_rect = managed::classes.rect_transform;
            const auto prev_subclass = il2cpp::il2cpp_class_is_subclass_of;
            const auto prev_lookup = il2cpp::il2cpp_class_from_name;
            managed::classes.component = reinterpret_cast<Il2CppClass*>(&component_cls);
            managed::classes.rect_transform = reinterpret_cast<Il2CppClass*>(&rect_cls);
            il2cpp::il2cpp_class_is_subclass_of = [](Il2CppClass* k, Il2CppClass* base, bool) {
                return k == managed::classes.rect_transform && base == managed::classes.component;
            };
            il2cpp::il2cpp_class_from_name = [](const Il2CppImage*, const char*, const char*) -> Il2CppClass* {
                return nullptr;
            };
            GameObject* target = swap_body ? body : parent;
            const uint64_t before_swap = joint2d_transform_generation();
            auto* rt = fast_object_cast<RectTransform>(player::add_component(target, managed::classes.rect_transform));
            managed::classes.component = prev_component;
            managed::classes.rect_transform = prev_rect;
            il2cpp::il2cpp_class_is_subclass_of = prev_subclass;
            il2cpp::il2cpp_class_from_name = prev_lookup;

            const auto anchor_is = [joint](float x) {
                return std::fabs(joint->built_anchor_a.x - x) < 1e-4f && std::fabs(joint->built_anchor_a.y) < 1e-4f;
            };
            const auto watched = [](GameObject* go) {
                return (go->transform()->has_changed_flags_ & Transform::kJoint2DWatched) != 0;
            };
            expect(rt && target->transform() == rt && watched(body) && watched(parent) && watched(root) &&
                       joint2d_transform_generation() > before_swap,
                   swap_body ? "48d: swapping the body preserves the joint watch chain and bumps generation"
                             : "48d: swapping the parent preserves the joint watch chain and bumps generation");
            sync_transforms();
            rb->body->SetAwake(false);
            const uint64_t before_edit = joint2d_transform_generation();
            set_scale(target, {3.0f, 3.0f, 1.0f});
            expect(joint2d_transform_generation() > before_edit,
                   "48d: editing the replacement increments the joint transform generation");
            (void)overlap_point({}, ContactFilter{});
            expect(anchor_is(1.5f) && rb->body->IsAwake(),
                   "48d: query with autoSyncTransforms=false updates the anchor and wakes the body");

            set_scale(target, {2.0f, 2.0f, 1.0f});
            simulate(1.0f / 60.0f);
            expect(anchor_is(1.0f), "48d: Simulate updates the anchor");
            set_scale(target, {4.0f, 4.0f, 1.0f});
            sync_transforms();
            expect(anchor_is(2.0f), "48d: SyncTransforms updates the anchor");

            // Simulate a missed watch notification. The pose pass still sees the changed basis.
            target->transform()->has_changed_flags_ &= uint8_t(~Transform::kJoint2DWatched);
            const uint64_t before_missed_edit = joint2d_transform_generation();
            set_scale(target, {6.0f, 6.0f, 1.0f});
            sync_transforms();
            expect(joint2d_transform_generation() == before_missed_edit && anchor_is(3.0f),
                   "48d: a detected basis change updates the anchor even with unchanged generation");

            destroy(body);
            destroy(parent);
            destroy(root);
        }
    }

    if (g_failures) {
        std::printf("%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("physics2d: all passed\n");
    return 0;
}
