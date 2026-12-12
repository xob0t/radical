// ParticleSystem simulation against the engine with no managed runtime and no GPU: native GameObjects with a
// ParticleSystem, stepped as the player's PreLateUpdate does.
// - rate over time, bursts (with cycles), max particles, start delay, lifetimes and the end of a non-looping system;
// - Stop (emitting only, or clearing), Clear, Pause, Emit, Simulate, prewarm, the time setter;
// - MinMaxCurve and MinMaxGradient modes, curve evaluation;
// - shapes: circle edge, sphere, hemisphere, box, edge, cone, rectangle, arc;
// - gravity, velocity over lifetime, limit velocity, simulation space local and world, rate over distance;
// - death sub-emitters; Play On Awake and deactivation; deterministic seeding (auto seed and a fixed seed), the same
//   particles whatever order systems were made in, and distinct streams for clones of one prefab;
// - a stop action is dropped when the system plays again; world-space emission spreads along the emitter's path;
//   birth sub-emitters emit over time along their particle; a death sub-emitter's bursts wait for their time; the
//   start frame is a fraction of the sheet; inherited velocity over sub-stepped frames; gravity random per particle;
//   update() looks only at systems on active GameObjects;
// - BakeMesh: a disabled renderer's quads, in world or local space as the options say.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "assets/assets.h"
#include "core/job_system.h"
#include "core/object.h"
#include "gfx/device.h"
#include "particles/internal.h"
#include "particles/particles.h"
#include "player/active.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/material.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/shader.h"
#include "render/sprite.h"
#include "serialize/asset_db.h"
#include "serialize/serialized_file.h"
#include "test_assert.h"

using namespace radical;
using namespace radical::particles;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

void expect_count(const ParticleSystem* ps, int32_t want, const char* what) {
    const bool ok = ps->particle_count() == want;
    std::printf("%s: %s (%d, want %d)\n", ok ? "PASS" : "FAIL", what, ps->particle_count(), want);
    if (!ok) g_failures++;
}

bool near(float a, float b, float eps = 1e-3f) { return std::fabs(a - b) <= eps; }

GameObject* make_go(const char* name, Vector3 pos = {0, 0, 0}) {
    GameObject* go = player::create_game_object(name);
    go->transform()->local_position = pos;
    go->scene_handle = 1;
    return go;
}

// A system that doesn't play on its own, emitting nothing unless told: tests set what they need.
ParticleSystem* make_system(const char* name, Vector3 pos = {0, 0, 0}) {
    GameObject* go = make_go(name, pos);
    auto* ps = new ParticleSystem();
    go->add_component(ps);
    SystemConfig& c = ps->edit();
    c.main.play_on_awake = false;
    c.main.start_speed = MinMaxCurve(0.0f);
    c.emission.rate_over_time = MinMaxCurve(0.0f);
    c.shape.enabled = false;
    reconcile(ps);
    return ps;
}

void run(ParticleSystem* ps, float seconds, float dt = 0.02f) {
    int n = int(std::lround(seconds / dt));
    for (int i = 0; i < n; i++) step(ps, dt);
}

Curve linear01() {
    Curve c;
    c.set_keys({{0, 0, 1, 1, 0, 0, 0}, {1, 1, 1, 1, 0, 0, 0}});
    return c;
}


// A scene of particle systems of many kinds (looping and finite, local and world space, bursts, gravity, noise-free
// curves, sub-emitters, a stop action, moving emitters), stepped by update() for `frames` frames. Returns one digest
// a frame of every system's particles and the order of the systems with particles (by name), so two runs can be
// compared frame by frame.
std::vector<uint64_t> job_scene_digests(int frames) {
    reset_auto_seed();
    std::vector<ParticleSystem*> systems;
    std::vector<GameObject*> gos;
    for (int i = 0; i < 40; i++) {
        char name[32];
        std::snprintf(name, sizeof name, "job-%02d", i);
        ParticleSystem* ps = make_system(name, {float(i % 7), float(i / 7), 0});
        SystemConfig& c = ps->edit();
        c.main.start_lifetime = MinMaxCurve(0.3f + 0.05f * float(i % 9));
        c.main.start_speed = MinMaxCurve(1.0f + float(i % 3));
        c.main.max_particles = 20 + (i % 5) * 30;
        c.main.simulation_space = (i % 4 == 1) ? 1 : 0;
        c.main.looping = (i % 6) != 5;
        c.main.duration = 0.5f + 0.25f * float(i % 4);
        c.main.gravity_modifier = MinMaxCurve((i % 3 == 0) ? 0.5f : 0.0f);
        if (!c.main.looping) c.main.stop_action = 1;  // Disable: the stop-action list, in order
        c.emission.rate_over_time = MinMaxCurve(float(5 + (i * 7) % 40));
        if (i % 5 == 2) {
            Burst b;
            b.count = MinMaxCurve(float(3 + i % 4));
            b.cycles = 0;
            b.interval = 0.3f;
            c.emission.bursts.push_back(b);
        }
        if (i % 2 == 0) {
            c.shape.enabled = true;
            c.shape.type = (i % 4 == 0) ? kCone : kSphere;
        }
        systems.push_back(ps);
        gos.push_back(ps->game_object);
    }
    // Two parent/child pairs with death sub-emitters (stepped on the main thread).
    for (int k = 0; k < 2; k++) {
        ParticleSystem* parent = systems[size_t(10 + k)];
        char name[32];
        std::snprintf(name, sizeof name, "job-sub-%d", k);
        ParticleSystem* child = make_system(name);
        child->game_object->transform()->set_parent(parent->game_object->transform(), false);
        Burst cb;
        cb.count = MinMaxCurve(2.0f);
        child->edit().emission.bursts.push_back(cb);
        child->edit().main.start_lifetime = MinMaxCurve(0.2f);
        SystemConfig& pc = parent->edit();
        pc.sub_emitters.ensure().enabled = true;
        SubEmitter se;
        se.system_id = child->instance_id;
        se.type = 2;
        pc.sub_emitters.ensure().emitters.push_back(se);
        child->reconciled = false;
        reconcile(child);
        systems.push_back(child);
        gos.push_back(child->game_object);
    }
    for (ParticleSystem* ps : systems)
        if (!ps->sub_emitter) play(ps);

    std::vector<uint64_t> out;
    for (int f = 0; f < frames; f++) {
        for (size_t i = 0; i < 6; i++) {  // a few emitters move
            Transform* t = systems[i * 5]->game_object->transform();
            t->local_position = {t->local_position.x + 0.03f * float(i + 1), t->local_position.y, 0};
            t->mark_transform_changed();
        }
        update(0.02f, 0.02f, 0.02f);
        uint64_t h = 1469598103934665603ull;
        auto mix = [&](const void* p, size_t n) {
            const unsigned char* b = static_cast<const unsigned char*>(p);
            for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
        };
        for (const ParticleSystem* ps : nonempty_systems()) {
            // Earlier tests' systems are on the list too: only this scene's count.
            if (std::find(systems.begin(), systems.end(), ps) == systems.end()) continue;
            mix(ps->game_object->name.view().data(), ps->game_object->name.view().size());
            for (const Particle& q : ps->particles) {
                mix(&q.position, sizeof q.position);
                mix(&q.velocity, sizeof q.velocity);
                mix(&q.lifetime, sizeof q.lifetime);
                mix(&q.seed, sizeof q.seed);
            }
        }
        for (const ParticleSystem* ps : systems) {
            mix(&ps->playing, sizeof ps->playing);
            mix(&ps->time, sizeof ps->time);
            const bool active = player::active_in_hierarchy(ps->game_object);
            mix(&active, sizeof active);
        }
        out.push_back(h);
    }
    for (size_t i = gos.size(); i-- > 0;) {  // the sub-emitters (children) first
        GameObject* g = gos[i];
        for (Component* c : g->components) retire_object(c);
        retire_object(g);
    }
    flush_graveyard();
    return out;
}
}  // namespace

int main() {
    reset_auto_seed();

    // --- Curves and gradients ---------------------------------------------------------------------------------------
    {
        Curve c = linear01();
        expect(near(c.eval(0.5f), 0.5f) && near(c.eval(0.25f), 0.25f), "a linear curve evaluates linearly");
        expect(near(c.eval(-1), 0) && near(c.eval(2), 1), "a curve holds its end values outside its keys");
        Curve ease;
        ease.set_keys({{0, 0, 0, 0, 0, 0, 0}, {1, 1, 0, 0, 0, 0, 0}});
        expect(near(ease.eval(0.5f), 0.5f) && ease.eval(0.25f) < 0.25f, "flat tangents ease in and out");
        Curve step_curve;
        step_curve.set_keys({{0, 2, 0, INFINITY, 0, 0, 0}, {1, 5, INFINITY, 0, 0, 0, 0}});
        expect(near(step_curve.eval(0.9f), 2), "a stepped key holds its value");

        MinMaxCurve k(3.0f);
        expect(near(k.eval(0.7f, 0.3f), 3), "constant mode");
        MinMaxCurve two;
        two.mode = kTwoConstants;
        two.min_scalar = 2;
        two.scalar = 4;
        expect(near(two.eval(0, 0), 2) && near(two.eval(0, 0.5f), 3), "random between two constants");
        MinMaxCurve cur;
        cur.mode = kCurve;
        cur.scalar = 10;
        cur.edit_max_curve() = linear01();
        expect(near(cur.eval(0.5f, 0.9f), 5), "curve mode times its multiplier");
        MinMaxCurve tc;
        tc.mode = kTwoCurves;
        tc.scalar = 1;
        tc.edit_max_curve() = linear01();
        tc.edit_min_curve().set_keys({{0, 0, 0, 0, 0, 0, 0}, {1, 0, 0, 0, 0, 0, 0}});
        expect(near(tc.eval(1, 0.5f), 0.5f), "random between two curves");
        expect(sizeof(MinMaxCurve) <= 32 && sizeof(MinMaxGradient) <= 56 && sizeof(SystemConfig) <= 1024,
               "SystemConfig, MinMaxCurve, and MinMaxGradient stay compact");

        Gradient g;
        g.colors[0] = {1, 0, 0, 1};
        g.colors[1] = {0, 0, 1, 1};
        g.alphas[0] = 1;
        g.alphas[1] = 0;
        Color mid = g.eval(0.5f);
        expect(near(mid.r, 0.5f) && near(mid.b, 0.5f) && near(mid.a, 0.5f), "a gradient blends colour and alpha");
        g.mode = 1;
        expect(near(g.eval(0.5f).b, 1), "a fixed gradient takes the next key's colour");
        MinMaxGradient mg;
        mg.mode = kTwoColors;
        mg.min_color = {0, 0, 0, 0};
        mg.max_color = {1, 1, 1, 1};
        expect(near(mg.eval(0, 0.25f).g, 0.25f), "random between two colours");
    }

    // --- Emission -------------------------------------------------------------------------------------------------
    {
        ParticleSystem* ps = make_system("rate");
        ps->edit().emission.rate_over_time = MinMaxCurve(10.0f);
        play(ps);
        expect(ps->playing && ps->emitting, "Play starts the system");
        run(ps, 1.0f);
        expect_count(ps, 10, "rate over time: 10 per second for one second");
        run(ps, 1.0f);
        expect_count(ps, 20, "rate over time keeps emitting");
    }
    {
        ParticleSystem* ps = make_system("bursts");
        SystemConfig& c = ps->edit();
        Burst b;
        b.time = 0;
        b.count = MinMaxCurve(30.0f);
        b.cycles = 3;
        b.interval = 0.5f;
        c.emission.bursts.push_back(b);
        c.main.duration = 5;
        play(ps);
        step(ps, 0.02f);
        expect_count(ps, 30, "a burst at time 0 emits on the first step");
        run(ps, 0.5f);
        expect_count(ps, 60, "the burst's second cycle");
        run(ps, 1.0f);
        expect_count(ps, 90, "three cycles and no more");
    }
    {
        ParticleSystem* ps = make_system("max");
        SystemConfig& c = ps->edit();
        c.emission.rate_over_time = MinMaxCurve(1000.0f);
        c.main.max_particles = 50;
        play(ps);
        run(ps, 1.0f);
        expect_count(ps, 50, "max particles caps the count");
        expect(ps->particles.capacity() <= 50, "the pool never grows past max particles");
    }
    {
        ParticleSystem* ps = make_system("delay");
        SystemConfig& c = ps->edit();
        c.emission.rate_over_time = MinMaxCurve(10.0f);
        c.main.start_delay = MinMaxCurve(0.5f);
        play(ps);
        run(ps, 0.48f);
        expect_count(ps, 0, "nothing before the start delay");
        run(ps, 0.52f);
        expect_count(ps, 5, "emission after the start delay");
    }
    {
        // Non-looping, one burst of 5 with a 1 s lifetime: alive until the particles die, then stopped.
        ParticleSystem* ps = make_system("lifetime");
        SystemConfig& c = ps->edit();
        c.main.looping = false;
        c.main.duration = 0.5f;
        c.main.start_lifetime = MinMaxCurve(1.0f);
        Burst b;
        b.count = MinMaxCurve(5.0f);
        c.emission.bursts.push_back(b);
        play(ps);
        run(ps, 0.96f);
        expect_count(ps, 5, "particles live their lifetime");
        expect(!ps->emitting && ps->playing && is_alive(ps), "past its duration: not emitting, still alive");
        run(ps, 0.1f);
        expect_count(ps, 0, "particles die at the end of their lifetime");
        expect(!ps->playing && !is_alive(ps), "a finished non-looping system stops");
    }
    {
        ParticleSystem* ps = make_system("lifetime-range");
        SystemConfig& c = ps->edit();
        c.main.start_lifetime.mode = kTwoConstants;
        c.main.start_lifetime.min_scalar = 1;
        c.main.start_lifetime.scalar = 2;
        play(ps);
        emit(ps, 200);
        bool in_range = true;
        float lo = 9, hi = 0;
        for (const Particle& p : ps->particles) {
            in_range = in_range && p.start_lifetime >= 1 && p.start_lifetime <= 2;
            lo = std::fmin(lo, p.start_lifetime);
            hi = std::fmax(hi, p.start_lifetime);
        }
        expect(in_range && lo < 1.2f && hi > 1.8f, "start lifetime random between two constants spans the range");
    }

    // --- Playback ---------------------------------------------------------------------------------------------------
    {
        ParticleSystem* ps = make_system("stop");
        ps->edit().emission.rate_over_time = MinMaxCurve(10.0f);
        play(ps);
        run(ps, 1.0f);
        stop(ps, 1);
        run(ps, 0.5f);
        expect_count(ps, 10, "Stop(StopEmitting) keeps live particles and emits no more");
        expect(!ps->emitting && is_alive(ps), "stopped emitting, still alive");
        stop(ps, 0);
        expect_count(ps, 0, "Stop(StopEmittingAndClear) clears");
        expect(!ps->playing, "stopped");
        play(ps);
        run(ps, 0.5f);
        expect_count(ps, 5, "Play again restarts");
        pause(ps);
        expect(ps->paused, "Pause");
        play(ps);
        expect(!ps->paused && ps->playing, "Play resumes a paused system");
        clear(ps);
        expect_count(ps, 0, "Clear");
        emit(ps, 7);
        expect_count(ps, 7, "Emit(7)");
    }
    {
        ParticleSystem* ps = make_system("simulate");
        ps->edit().emission.rate_over_time = MinMaxCurve(20.0f);
        simulate(ps, 0.5f, true, false);
        expect_count(ps, 10, "Simulate(0.5) from the start");
        expect(ps->paused, "Simulate leaves the system paused");
        simulate(ps, 0.5f, false, false);
        expect_count(ps, 20, "Simulate continues without restart");
    }
    {
        ParticleSystem* ps = make_system("prewarm");
        SystemConfig& c = ps->edit();
        c.emission.rate_over_time = MinMaxCurve(10.0f);
        c.main.prewarm = true;
        c.main.duration = 2;
        c.main.start_lifetime = MinMaxCurve(1.0f);
        play(ps);
        expect(ps->particle_count() == 0, "prewarm defers until first update");
        update(1.0f / 60.0f, 1.0f / 60.0f, 1.0f / 30.0f);
        expect(ps->particle_count() >= 9 && ps->particle_count() <= 11, "prewarm fills a looping system on first update");
        stop(ps, 0);
    }
    {
        // Pooled world-space prewarmed system: SetActive(true) runs Play On Awake at the old position,
        // then the pool moves transform.position before the first update(). Prewarm must happen at the new position.
        ParticleSystem* ps = make_system("prewarm-pooled-world");
        SystemConfig& c = ps->edit();
        c.emission.rate_over_time = MinMaxCurve(20.0f);
        c.main.prewarm = true;
        c.main.looping = true;
        c.main.play_on_awake = true;
        c.main.duration = 1.0f;
        c.main.start_lifetime = MinMaxCurve(0.5f);
        c.main.start_speed = MinMaxCurve(0.0f);
        c.main.simulation_space = 1;  // World
        c.shape.enabled = false;
        GameObject* go = ps->game_object;
        Transform* tr = go->transform();
        tr->local_position = {0, 0, 0};
        go->set_active_self(false);
        reconcile(ps);
        // Simulate ObjectPool.SpawnFromPool: activate first (triggers play_on_awake), then move.
        go->set_active_self(true);
        reconcile(ps);
        expect(ps->particle_count() == 0, "pooled prewarm: no particles emitted before move/update");
        tr->local_position = {100.0f, 200.0f, 0.0f};
        update(1.0f / 60.0f, 1.0f / 60.0f, 1.0f / 30.0f);
        bool all_at_new_pos = !ps->particles.empty();
        for (const Particle& p : ps->particles) {
            if (std::fabs(p.position.x - 100.0f) > 1e-3f || std::fabs(p.position.y - 200.0f) > 1e-3f)
                all_at_new_pos = false;
        }
        expect(all_at_new_pos && ps->particle_count() >= 9 && ps->particle_count() <= 11,
               "pooled prewarm: world-space particles prewarm at moved position (100, 200), not old (0, 0)");
        stop(ps, 0);
    }
    {
        ParticleSystem* ps = make_system("time");
        SystemConfig& c = ps->edit();
        Burst b;
        b.time = 1;
        b.count = MinMaxCurve(4.0f);
        c.emission.bursts.push_back(b);
        play(ps);
        set_time(ps, 2);
        run(ps, 0.1f);
        expect_count(ps, 0, "a burst before the time set is skipped");
    }

    // --- Shapes ---------------------------------------------------------------------------------------------------
    auto shaped = [](const char* name, int32_t type) {
        ParticleSystem* ps = make_system(name);
        SystemConfig& c = ps->edit();
        c.shape.enabled = true;
        c.shape.type = type;
        c.shape.radius.value = 2;
        c.shape.arc.value = 360;
        c.main.start_speed = MinMaxCurve(1.0f);
        play(ps);
        emit(ps, 200);
        return ps;
    };
    {
        ParticleSystem* ps = make_system("circle-edge");
        SystemConfig& c = ps->edit();
        c.shape.enabled = true;
        c.shape.type = kCircle;
        c.shape.radius.value = 2;
        c.shape.radius_thickness = 0;
        c.main.start_speed = MinMaxCurve(1.0f);
        play(ps);
        emit(ps, 100);
        bool ok = true;
        for (const Particle& p : ps->particles)
            ok = ok && near(std::hypot(p.position.x, p.position.y), 2, 1e-3f) && near(p.position.z, 0) &&
                 near(std::hypot(p.velocity.x, p.velocity.y), 1, 1e-3f);
        expect(ok, "circle with thickness 0: on the edge, moving outwards");
    }
    {
        ParticleSystem* ps = shaped("sphere", kSphere);
        bool ok = true;
        float far = 0;
        for (const Particle& p : ps->particles) {
            const float r = std::sqrt(p.position.x * p.position.x + p.position.y * p.position.y +
                                      p.position.z * p.position.z);
            ok = ok && r <= 2.0001f;
            far = std::fmax(far, r);
        }
        expect(ok && far > 1.8f, "sphere: inside its radius, filling it");
    }
    {
        ParticleSystem* ps = shaped("hemisphere", kHemisphere);
        bool ok = true;
        for (const Particle& p : ps->particles) ok = ok && p.position.z >= -1e-5f;
        expect(ok, "hemisphere: the +Z half");
    }
    {
        ParticleSystem* ps = make_system("box");
        SystemConfig& c = ps->edit();
        c.shape.enabled = true;
        c.shape.type = kBox;
        c.shape.scale = {2, 4, 0};
        play(ps);
        emit(ps, 200);
        bool ok = true;
        for (const Particle& p : ps->particles)
            ok = ok && std::fabs(p.position.x) <= 1.0001f && std::fabs(p.position.y) <= 2.0001f &&
                 near(p.position.z, 0);
        expect(ok, "box: inside its scale");
    }
    {
        ParticleSystem* ps = shaped("edge", kSingleSidedEdge);
        bool ok = true;
        for (const Particle& p : ps->particles)
            ok = ok && near(p.position.y, 0) && std::fabs(p.position.x) <= 2.0001f && near(p.velocity.y, 1);
        expect(ok, "edge: along X within its radius, emitting along +Y");
    }
    {
        ParticleSystem* ps = make_system("cone");
        SystemConfig& c = ps->edit();
        c.shape.enabled = true;
        c.shape.type = kCone;
        c.shape.angle = 0;
        c.shape.radius.value = 0.0f;
        c.main.start_speed = MinMaxCurve(3.0f);
        play(ps);
        emit(ps, 20);
        bool ok = true;
        for (const Particle& p : ps->particles) ok = ok && near(p.velocity.z, 3) && near(p.velocity.x, 0);
        expect(ok, "cone with angle 0: straight along +Z");
        // The shape's rotation turns the cone (2D games point it with -90 about X).
        ps->edit().shape.rotation = {-90, 0, 0};
        clear(ps);
        emit(ps, 20);
        ok = true;
        for (const Particle& p : ps->particles) ok = ok && near(p.velocity.y, 3, 1e-2f);
        expect(ok, "shape rotation -90 about X points the cone up +Y");
    }
    {
        ParticleSystem* ps = make_system("arc");
        SystemConfig& c = ps->edit();
        c.shape.enabled = true;
        c.shape.type = kCircle;
        c.shape.radius.value = 1;
        c.shape.radius_thickness = 0;
        c.shape.arc.value = 90;
        play(ps);
        emit(ps, 100);
        bool ok = true;
        for (const Particle& p : ps->particles) ok = ok && p.position.x >= -1e-4f && p.position.y >= -1e-4f;
        expect(ok, "a 90 degree arc stays in its quadrant");
    }

    // --- Motion ---------------------------------------------------------------------------------------------------
    {
        ParticleSystem* ps = make_system("gravity");
        ps->edit().main.gravity_modifier = MinMaxCurve(1.0f);
        play(ps);
        emit(ps, 1);
        run(ps, 1.0f);
        const Particle& p = ps->particles[0];
        expect(near(p.velocity.y, -9.81f, 0.01f) && near(p.position.y, -9.81f * 0.5f, 0.2f),
               "gravity modifier 1: falls at 9.81");
    }
    {
        ParticleSystem* ps = make_system("velocity");
        SystemConfig& c = ps->edit();
        c.velocity.ensure().enabled = true;
        c.velocity.ensure().x = MinMaxCurve(2.0f);
        play(ps);
        emit(ps, 1);
        run(ps, 1.0f);
        expect(near(ps->particles[0].position.x, 2, 0.05f), "velocity over lifetime moves the particle");
    }
    {
        ParticleSystem* ps = make_system("limit");
        SystemConfig& c = ps->edit();
        c.limit_velocity.ensure().enabled = true;
        c.limit_velocity.ensure().magnitude = MinMaxCurve(1.0f);
        c.limit_velocity.ensure().dampen = 1;
        c.main.start_speed = MinMaxCurve(10.0f);
        c.shape.enabled = true;
        c.shape.type = kCone;
        c.shape.angle = 0;
        c.shape.radius.value = 0;
        play(ps);
        emit(ps, 1);
        step(ps, 0.1f);
        expect(near(ps->particles[0].velocity.z, 1, 1e-3f), "limit velocity with dampen 1 clamps the speed");
    }
    {
        // Local space: particles follow the emitter; world space: they stay where they were born.
        ParticleSystem* local = make_system("local", {0, 0, 0});
        ParticleSystem* world = make_system("world", {0, 0, 0});
        world->edit().main.simulation_space = 1;
        play(local);
        play(world);
        emit(local, 1);
        emit(world, 1);
        local->game_object->transform()->local_position = {5, 0, 0};
        world->game_object->transform()->local_position = {5, 0, 0};
        step(local, 0.02f);
        step(world, 0.02f);
        expect(near(local->particles[0].position.x, 0), "local space: the particle keeps its local position");
        expect(near(world->particles[0].position.x, 0), "world space: the particle keeps its world position");
        emit(world, 1);
        expect(near(world->particles[1].position.x, 5), "world space: a new particle starts at the emitter");
    }
    {
        ParticleSystem* ps = make_system("distance", {0, 0, 0});
        ps->edit().emission.rate_over_distance = MinMaxCurve(2.0f);
        ps->edit().main.simulation_space = 1;
        play(ps);
        step(ps, 0.02f);
        for (int i = 1; i <= 10; i++) {
            ps->game_object->transform()->local_position = {float(i) * 0.5f, 0, 0};
            step(ps, 0.02f);
        }
        expect_count(ps, 10, "rate over distance: 2 per unit over 5 units");
    }

    // --- Sub-emitters -----------------------------------------------------------------------------------------------
    {
        ParticleSystem* parent = make_system("parent");
        ParticleSystem* child = make_system("child");
        child->game_object->transform()->set_parent(parent->game_object->transform(), false);
        Burst cb;
        cb.count = MinMaxCurve(2.0f);
        child->edit().emission.bursts.push_back(cb);
        child->edit().emission.rate_over_time = MinMaxCurve(0.0f);
        SystemConfig& c = parent->edit();
        c.main.start_lifetime = MinMaxCurve(0.1f);
        c.main.looping = false;
        Burst pb;
        pb.count = MinMaxCurve(3.0f);
        c.emission.bursts.push_back(pb);
        c.sub_emitters.ensure().enabled = true;
        SubEmitter se;
        se.system_id = child->instance_id;
        se.type = 2;  // Death
        c.sub_emitters.ensure().emitters.push_back(se);
        child->reconciled = false;
        reconcile(child);
        expect(child->sub_emitter, "a system listed as its parent's sub-emitter is driven by it");
        play(parent);
        run(parent, 0.2f);
        expect_count(child, 6, "death sub-emitter: 2 per dying parent particle");
    }

    // --- Play On Awake and activation -------------------------------------------------------------------------------
    {
        GameObject* go = make_go("awake");
        go->set_active_self(false);
        auto* ps = new ParticleSystem();
        go->add_component(ps);
        ps->edit().emission.rate_over_time = MinMaxCurve(10.0f);
        reconcile(ps);
        expect(!ps->playing, "inactive: Play On Awake waits");
        player::set_active(go, true);
        expect(ps->playing, "activation plays a Play On Awake system");
        run(ps, 0.5f);
        player::set_active(go, false);
        expect(!ps->playing && ps->particle_count() == 0, "deactivation stops and clears");
    }

    // --- Determinism -----------------------------------------------------------------------------------------------
    {
        auto positions = [](uint32_t auto_seed, bool fixed, uint32_t seed) {
            reset_auto_seed(auto_seed);
            ParticleSystem* ps = make_system("det");
            SystemConfig& c = ps->edit();
            c.shape.enabled = true;
            c.shape.type = kSphere;
            c.main.start_speed.mode = kTwoConstants;
            c.main.start_speed.min_scalar = 1;
            c.main.start_speed.scalar = 5;
            c.emission.rate_over_time = MinMaxCurve(50.0f);
            c.main.auto_random_seed = !fixed;
            c.main.random_seed = seed;
            play(ps);
            run(ps, 0.5f);
            std::string s;
            char buf[64];
            for (const Particle& p : ps->particles) {
                std::snprintf(buf, sizeof buf, "%.5f,%.5f,%.5f;", p.position.x, p.position.y, p.position.z);
                s += buf;
            }
            return s;
        };
        expect(positions(7, false, 0) == positions(7, false, 0), "auto random seed: same run order, same particles");
        expect(positions(7, false, 0) != positions(8, false, 0), "auto random seed: another seed, other particles");
        expect(positions(1, true, 42) == positions(2, true, 42), "a fixed random seed ignores the auto seed");
    }

    // --- Seeds from stable identities, never load order ----------------------------------------------------------------
    {
        auto dump = [](const ParticleSystem* ps) {
            std::string s = std::to_string(ps->particle_count()) + ":";
            char buf[64];
            for (const Particle& p : ps->particles) {
                std::snprintf(buf, sizeof buf, "%.4f,%.4f,%.4f;", p.position.x, p.position.y, p.position.z);
                s += buf;
            }
            return s;
        };
        auto random_sphere = [](SystemConfig& c) {
            c.main.auto_random_seed = true;
            c.shape.enabled = true;
            c.shape.type = kSphere;
            c.main.start_speed.mode = kTwoConstants;
            c.main.start_speed.min_scalar = 1;
            c.main.start_speed.scalar = 5;
        };
        auto drop = [](std::initializer_list<GameObject*> gos) {
            for (GameObject* g : gos) player::set_active(g, false);
            for (GameObject* g : gos) {
                for (Component* c : g->components) retire_object(c);
                retire_object(g);
            }
            flush_graveyard();
        };
        // A door whose particles die into a death sub-emitter that emits 1/s over 0.1 s: whether a death emits one
        // particle or none is the schedule's phase, which comes from the seed (Mother Russia Bleeds' SubExplosionDoor).
        // A scene load makes the systems in its data's order and plays them (Play On Awake) at the next update.
        auto door = [&](bool sub_first, bool other_first) {
            reset_auto_seed(77);
            GameObject* other_go = nullptr;
            if (other_first) {  // another system loads and plays before: the old process-wide stream moved on
                other_go = make_go("Other");
                auto* o = new ParticleSystem();
                other_go->add_component(o);
                random_sphere(o->edit());
                o->edit().emission.rate_over_time = MinMaxCurve(20.0f);
            }
            GameObject* door_go = make_go("Door");
            GameObject* sub_go = make_go("SubExplosionDoor");
            sub_go->transform()->set_parent(door_go->transform(), false);
            ParticleSystem *door_ps = nullptr, *sub_ps = nullptr;
            for (int k = 0; k < 2; k++) {
                auto* ps = new ParticleSystem();
                if ((k == 0) == sub_first) {
                    sub_go->add_component(ps);
                    sub_ps = ps;
                } else {
                    door_go->add_component(ps);
                    door_ps = ps;
                }
            }
            SystemConfig& sc = sub_ps->edit();
            random_sphere(sc);
            sc.main.duration = 0.1f;
            sc.main.looping = false;
            sc.main.start_lifetime = MinMaxCurve(5.0f);
            sc.emission.rate_over_time = MinMaxCurve(1.0f);
            SystemConfig& dc = door_ps->edit();
            random_sphere(dc);
            dc.main.start_lifetime.mode = kTwoConstants;
            dc.main.start_lifetime.min_scalar = 0.05f;
            dc.main.start_lifetime.scalar = 0.3f;
            dc.emission.rate_over_time = MinMaxCurve(100.0f);
            dc.sub_emitters.ensure().enabled = true;
            SubEmitter se;
            se.system_id = sub_ps->instance_id;
            se.type = 2;  // Death
            dc.sub_emitters.ensure().emitters.push_back(se);
            for (int f = 0; f < 50; f++) update(0.02f, 0.02f, 0.03f);
            const std::string out = dump(door_ps) + "|" + dump(sub_ps);
            drop({door_go, sub_go});
            if (other_go) drop({other_go});
            return out;
        };
        const std::string base = door(false, false);
        expect(base.find("|0:") == std::string::npos, "stable seeds: the door's death sub-emitter emits");
        expect(door(false, false) == base, "stable seeds: the same load replays the same particles");
        expect(door(true, false) == base, "stable seeds: a sub-system made before its parent plays the same particles");
        expect(door(false, true) == base, "stable seeds: another system loading first doesn't move these particles");
        expect(door(true, true) == base, "stable seeds: both orders changed at once, the same particles");

        // Clones of one prefab: each Play gets its own stream (the same place in the hierarchy, counted per play), and
        // what else plays in between, or what was made before, doesn't move them.
        auto clones = [&](bool noise) {
            reset_auto_seed(91);
            std::vector<GameObject*> made;
            if (noise) {  // unrelated systems made and played first
                for (int i = 0; i < 3; i++) {
                    ParticleSystem* o = make_system("Noise");
                    random_sphere(o->edit());
                    play(o);
                    made.push_back(o->game_object);
                }
            }
            ParticleSystem* prefab = make_system("Spark");
            random_sphere(prefab->edit());
            prefab->edit().emission.rate_over_time = MinMaxCurve(50.0f);
            made.push_back(prefab->game_object);
            std::string out;
            for (int i = 0; i < 2; i++) {
                // Instantiate's clone: a GameObject named after the prefab, its system sharing the prefab's config.
                GameObject* go = make_go("Spark(Clone)");
                auto* ps = static_cast<ParticleSystem*>(clone_component(prefab));
                go->add_component(ps);
                reconcile(ps);
                made.push_back(go);
                if (noise) {
                    ParticleSystem* o = make_system("Between");
                    random_sphere(o->edit());
                    play(o);
                    made.push_back(o->game_object);
                }
                play(ps);
                run(ps, 0.3f);
                out += dump(ps) + "|";
            }
            for (GameObject* g : made) drop({g});
            return out;
        };
        const std::string quiet = clones(false);
        const size_t bar = quiet.find('|');
        expect(quiet != "no clone" && bar != std::string::npos && quiet.substr(0, bar) != quiet.substr(bar + 1),
               "stable seeds: two clones of one prefab play different particles");
        expect(clones(true) == quiet, "stable seeds: clones' particles don't move with what else plays");
        expect(clones(false) == quiet, "stable seeds: clones replay the same particles");
    }

    // --- Review fixes ------------------------------------------------------------------------------------------------
    {
        // Stop (clear) then Play in one frame: the Disable stop action Stop queued must not run.
        ParticleSystem* ps = make_system("stop-restart");
        SystemConfig& c = ps->edit();
        c.emission.rate_over_time = MinMaxCurve(10.0f);
        c.main.stop_action = 1;  // Disable
        play(ps);
        update(0.02f, 0.02f, 0.03f);
        stop(ps, 0);
        play(ps);
        update(0.02f, 0.02f, 0.03f);
        expect(player::active_in_hierarchy(ps->game_object), "a stop action is dropped when the system plays again");
        stop(ps, 0);
        update(0.02f, 0.02f, 0.03f);
        expect(!player::active_in_hierarchy(ps->game_object), "a stop action still runs for a stopped system");
    }
    {
        ParticleSystem* ps = make_system("distance-spread");
        ps->edit().main.simulation_space = 1;
        ps->edit().emission.rate_over_distance = MinMaxCurve(1.0f);
        play(ps);
        step(ps, 0.02f);
        ps->game_object->transform()->local_position = {10, 0, 0};
        step(ps, 0.02f);
        float lo = 1e9f, hi = -1e9f;
        for (const Particle& p : ps->particles) {
            lo = std::fmin(lo, p.position.x);
            hi = std::fmax(hi, p.position.x);
        }
        expect(ps->particle_count() == 10 && hi - lo > 8,
               "world space: one frame's particles spread along the emitter's path");
    }
    {
        // A birth sub-emitter like the ones in the survey: rate 100/s, duration 5, looping, behind a moving particle.
        ParticleSystem* parent = make_system("birth-parent");
        ParticleSystem* child = make_system("birth-child");
        child->game_object->transform()->set_parent(parent->game_object->transform(), false);
        SystemConfig& cc = child->edit();
        cc.main.simulation_space = 1;
        cc.emission.rate_over_time = MinMaxCurve(100.0f);
        cc.main.start_lifetime = MinMaxCurve(0.35f);
        cc.main.duration = 5;
        SystemConfig& c = parent->edit();
        c.main.start_lifetime = MinMaxCurve(1.0f);
        c.main.start_speed = MinMaxCurve(5.0f);
        c.shape.enabled = true;
        c.shape.type = kSingleSidedEdge;
        c.shape.radius.value = 0;
        Burst pb;
        pb.count = MinMaxCurve(1.0f);
        c.emission.bursts.push_back(pb);
        c.sub_emitters.ensure().enabled = true;
        SubEmitter se;
        se.system_id = child->instance_id;
        se.type = 0;  // Birth
        c.sub_emitters.ensure().emitters.push_back(se);
        child->reconciled = false;
        reconcile(child);
        play(parent);
        step(parent, 0.02f);
        step(parent, 0.02f);
        expect(child->particle_count() >= 1 && child->particle_count() <= 5,
               "birth sub-emitter: about rate x dt per step, not its whole duration at once");
        for (int i = 0; i < 8; i++) step(parent, 0.02f);
        float lo = 1e9f, hi = -1e9f;
        for (const Particle& p : child->particles) {
            lo = std::fmin(lo, p.position.y);
            hi = std::fmax(hi, p.position.y);
        }
        expect(child->particle_count() >= 18 && child->particle_count() <= 22 && hi - lo > 0.6f,
               "birth sub-emitter: 100/s for 0.2 s, laid along the parent's path");
    }
    {
        ParticleSystem* parent = make_system("death-parent");
        ParticleSystem* child = make_system("death-child");
        child->game_object->transform()->set_parent(parent->game_object->transform(), false);
        Burst late;
        late.time = 0.5f;
        late.count = MinMaxCurve(4.0f);
        child->edit().emission.bursts.push_back(late);
        child->edit().main.duration = 1;
        SystemConfig& d = parent->edit();
        d.main.start_lifetime = MinMaxCurve(0.03f);
        Burst pb;
        pb.count = MinMaxCurve(1.0f);
        d.emission.bursts.push_back(pb);
        d.sub_emitters.ensure().enabled = true;
        SubEmitter se;
        se.system_id = child->instance_id;
        se.type = 2;  // Death
        d.sub_emitters.ensure().emitters.push_back(se);
        child->reconciled = false;
        reconcile(child);
        play(parent);
        step(parent, 0.02f);
        step(parent, 0.02f);
        expect(child->particle_count() == 0 && child->sub_instances.size() == 1,
               "death sub-emitter: a burst at 0.5 s doesn't fire at the death");
        run(child, 0.6f);
        expect_count(child, 4, "death sub-emitter: the burst fires 0.5 s after the death");
        run(child, 0.6f);
        expect(child->sub_instances.empty(), "death sub-emitter: done after its duration");
    }
    {
        TextureSheetModule ts;
        ts.enabled = true;
        ts.tiles_x = ts.tiles_y = 3;
        ts.frame_over_time = MinMaxCurve(0.0f);
        ts.start_frame.mode = kTwoConstants;
        ts.start_frame.min_scalar = 0;
        ts.start_frame.scalar = 0.9999f;
        int seen[9] = {};
        Particle p{};
        p.start_lifetime = p.lifetime = 1;
        for (uint32_t i = 0; i < 400; i++) {
            p.seed = i * 2654435761u;
            seen[sheet_frame(ts, p, 0, 0, 9)]++;
        }
        int used = 0;
        for (int n : seen) used += n > 0;
        expect(used == 9, "a random start frame (a fraction of the sheet) reaches every tile");
        ts.start_frame = MinMaxCurve(0.5f);
        expect(sheet_frame(ts, p, 0, 0, 9) == 4, "start frame 0.5 of a 3x3 sheet is tile 4");
    }
    {
        // 30 fps with a 0.03 s particle step: two sub-steps a frame share the frame's emitter velocity.
        ParticleSystem* ps = make_system("inherit");
        SystemConfig& c = ps->edit();
        c.main.simulation_space = 1;
        c.emission.rate_over_time = MinMaxCurve(300.0f);
        c.inherit_velocity.ensure().enabled = true;
        c.inherit_velocity.ensure().curve = MinMaxCurve(1.0f);
        play(ps);
        const float dt = 1.0f / 30.0f;
        update(dt, dt, 0.03f);  // first update establishes baseline position at {0, 0, 0}
        clear(ps);
        for (int i = 1; i <= 10; i++) {
            ps->game_object->transform()->local_position = {float(i), 0, 0};
            update(dt, dt, 0.03f);
        }
        float lo = 1e9f, hi = -1e9f;
        for (const Particle& p : ps->particles) {
            lo = std::fmin(lo, p.velocity.x);
            hi = std::fmax(hi, p.velocity.x);
        }
        expect(!ps->particles.empty() && std::fabs(lo - 30) < 1 && std::fabs(hi - 30) < 1,
               "inherited velocity over sub-stepped frames");
        stop(ps, 0);
    }
    {
        // Pooled Play-On-Awake reactivation: SetActive(true) at the previous pooled position, then
        // transform.position = newPos before the first ParticleSystem update (as Unity object pools do).
        // Burst at t=0 must spawn at newPos (not the old pooled position), with zero phantom distance
        // emission or inherited velocity — at both 50 fps (1 step) and 18 fps (2 sub-steps).
        GameObject* go = make_go("pooled-burst", {2, 0, 0});
        go->set_active_self(false);
        auto* ps = new ParticleSystem();
        go->add_component(ps);
        SystemConfig& c = ps->edit();
        c.main.play_on_awake = true;
        c.main.looping = false;
        c.main.duration = 0.5f;
        c.main.start_lifetime = MinMaxCurve(0.5f);
        c.main.start_speed = MinMaxCurve(0.0f);
        c.main.simulation_space = 1;  // World
        c.shape.enabled = false;
        c.emission.rate_over_time = MinMaxCurve(0.0f);
        c.emission.rate_over_distance = MinMaxCurve(5.0f);
        Burst b;
        b.time = 0.0f;
        b.count = MinMaxCurve(4.0f);
        c.emission.bursts.push_back(b);
        c.inherit_velocity.ensure().enabled = true;
        c.inherit_velocity.ensure().curve = MinMaxCurve(1.0f);
        reconcile(ps);

        // First spawn at (2, 0, 0).
        player::set_active(go, true);
        update(0.02f, 0.02f, 0.03f);
        bool first_ok = ps->particle_count() == 4;
        for (const Particle& p : ps->particles)
            first_ok = first_ok && near(p.position.x, 2.0f) && near(p.velocity.x, 0.0f);
        expect(first_ok, "pooled Play-On-Awake first spawn emits burst at current position");

        // Return to pool (still sitting at (2, 0, 0)), then recycle at (10, 0, 0) with SetActive BEFORE move (50 fps).
        player::set_active(go, false);
        player::set_active(go, true);
        go->transform()->local_position = {10, 0, 0};
        update(0.02f, 0.02f, 0.03f);
        bool recycle50_ok = ps->particle_count() == 4;
        for (const Particle& p : ps->particles)
            recycle50_ok = recycle50_ok && near(p.position.x, 10.0f) && near(p.velocity.x, 0.0f);
        expect(recycle50_ok, "pooled Play-On-Awake SetActive-before-move emits at new position (50 fps)");

        // Recycle again from (10, 0, 0) to (25, 0, 0) at 18 fps (two sub-steps per frame).
        player::set_active(go, false);
        player::set_active(go, true);
        go->transform()->local_position = {25, 0, 0};
        update(1.0f / 18.0f, 1.0f / 18.0f, 0.03f);
        bool recycle18_ok = ps->particle_count() == 4;
        for (const Particle& p : ps->particles)
            recycle18_ok = recycle18_ok && near(p.position.x, 25.0f) && near(p.velocity.x, 0.0f);
        expect(recycle18_ok, "pooled Play-On-Awake SetActive-before-move emits at new position (18 fps)");
        player::set_active(go, false);
    }
    {
        // Explicit Play() followed by transform move before the first update must not treat placement as motion.
        ParticleSystem* ps = make_system("play-before-move", {1, 0, 0});
        SystemConfig& c = ps->edit();
        c.main.simulation_space = 1;
        c.main.looping = false;
        c.emission.rate_over_distance = MinMaxCurve(4.0f);
        Burst b;
        b.time = 0.0f;
        b.count = MinMaxCurve(3.0f);
        c.emission.bursts.push_back(b);
        play(ps);
        ps->game_object->transform()->local_position = {12, 0, 0};
        update(0.02f, 0.02f, 0.03f);
        bool ok = ps->particle_count() == 3;
        for (const Particle& p : ps->particles) ok = ok && near(p.position.x, 12.0f);
        expect(ok, "explicit Play() before transform move emits burst at moved position without teleport trail");
        stop(ps, 0);
    }
    {
        // Moving emitter under sub-stepping (18 fps, max_step 0.03 -> 2 sub-steps/frame) vs 54 fps (1 step/frame):
        // sub-steps must interpolate emitter position across the frame rather than teleporting on sub-step 0 and
        // clumping sub-step 1 at the frame end.
        auto run_moving = [](float dt, float max_step, float rate_time, float rate_dist) {
            ParticleSystem* ps = make_system("substep-move", {0, 0, 0});
            SystemConfig& c = ps->edit();
            c.main.simulation_space = 1;
            c.main.start_lifetime = MinMaxCurve(5.0f);
            c.emission.rate_over_time = MinMaxCurve(rate_time);
            c.emission.rate_over_distance = MinMaxCurve(rate_dist);
            play(ps);
            update(dt, dt, max_step);
            clear(ps);
            // Move steadily at 18 units/s for one 18-fps frame (1.0 unit total).
            const int frames = int(std::lround((1.0f / 18.0f) / dt));
            for (int i = 1; i <= frames; i++) {
                ps->game_object->transform()->local_position = {float(i) / float(frames), 0, 0};
                update(dt, dt, max_step);
            }
            std::vector<float> xs;
            for (const Particle& p : ps->particles) xs.push_back(p.position.x);
            stop(ps, 0);
            return xs;
        };
        const std::vector<float> low_time = run_moving(1.0f / 18.0f, 0.03f, 360.0f, 0.0f);
        const std::vector<float> hi_time = run_moving(1.0f / 54.0f, 0.03f, 360.0f, 0.0f);
        int lo_first_half = 0, lo_second_half = 0;
        float lo_max = -1e9f;
        for (float x : low_time) {
            if (x < 0.5f) lo_first_half++;
            else lo_second_half++;
            lo_max = std::fmax(lo_max, x);
        }
        // Without sub-step interpolation, sub-step 1 would clump all 10 of its particles at x == 1.0.
        int clumped_at_end = 0;
        for (float x : low_time)
            if (x > 0.99f) clumped_at_end++;
        expect(low_time.size() == hi_time.size() && lo_first_half == 10 && lo_second_half == 10 &&
                   clumped_at_end == 0 && lo_max > 0.9f && lo_max < 0.99f,
               "sub-stepped 18 fps rate-over-time spreads evenly across both halves of a frame's motion");

        const std::vector<float> low_dist = run_moving(1.0f / 18.0f, 0.03f, 0.0f, 20.0f);
        const std::vector<float> hi_dist = run_moving(1.0f / 54.0f, 0.03f, 0.0f, 20.0f);
        int dist_first = 0, dist_second = 0;
        for (float x : low_dist) {
            if (x < 0.5f) dist_first++;
            else dist_second++;
        }
        expect(low_dist.size() == hi_dist.size() && dist_first == 10 && dist_second == 10,
               "sub-stepped 18 fps rate-over-distance matches 54 fps count and spreads across both halves");
    }
    {
        ParticleSystem* ps = make_system("gravity-random");
        MinMaxCurve& g = ps->edit().main.gravity_modifier;
        g.mode = kTwoConstants;
        g.min_scalar = 0;
        g.scalar = 2;
        play(ps);
        emit(ps, 50);
        run(ps, 0.5f);
        float lo = 1e9f, hi = -1e9f;
        bool straight = true;
        for (const Particle& p : ps->particles) {
            lo = std::fmin(lo, p.velocity.y);
            hi = std::fmax(hi, p.velocity.y);
            // Constant acceleration from rest: position = velocity * t / 2 (plus half a step, Euler).
            straight = straight && near(p.position.y, p.velocity.y * 0.26f, 0.15f);
        }
        expect(lo < -7 && hi > -3 && straight, "gravity random between two constants: per particle, fixed for life");
    }
    {
        const size_t before = active_system_count();
        for (int i = 0; i < 20; i++) {
            GameObject* go = make_go("inactive");
            go->set_active_self(false);
            go->add_component(new ParticleSystem());
        }
        update(0.02f, 0.02f, 0.03f);
        expect(active_system_count() == before, "systems on inactive GameObjects stay out of the update list");
        GameObject* go = make_go("activated");
        go->set_active_self(false);
        auto* ps = new ParticleSystem();
        go->add_component(ps);
        update(0.02f, 0.02f, 0.03f);
        player::set_active(go, true);
        expect(active_system_count() == before + 1 && ps->playing, "activation adds a system to the update list");
        player::set_active(go, false);
        expect(active_system_count() == before, "deactivation removes it");
    }
    {
        // BakeMesh: one 2-unit particle at an emitter at (10, 0, 0), its renderer off (as UI particle components
        // leave it); a null camera faces down +z.
        ParticleSystem* ps = make_system("bake", {10, 0, 0});
        ps->edit().main.start_size = MinMaxCurve(2.0f);
        auto* r = new ParticleSystemRenderer();
        ps->game_object->add_component(r);
        r->enabled = false;
        play(ps);
        emit(ps, 1);
        auto* mesh = new render::Mesh();
        auto positions = [&] {
            std::vector<uint8_t> raw;
            mesh->get_channel(0, gfx::AttribFormat::Float32, 3, raw);
            std::vector<Vector3> v(raw.size() / sizeof(Vector3));
            if (!v.empty()) std::memcpy(v.data(), raw.data(), raw.size());
            return v;
        };
        bake_mesh(r, nullptr, 3, mesh);
        std::vector<Vector3> v = positions();
        std::vector<uint32_t> idx;
        mesh->get_indices(0, false, idx);
        expect(v.size() == 4 && idx.size() == 6 && mesh->has_channel(3) && mesh->has_channel(4),
               "BakeMesh: a quad (4 vertices, colours, uvs, 2 triangles) per particle, renderer disabled or not");
        expect(v.size() == 4 && near(v[0].x, 9) && near(v[0].y, -1) && near(v[2].x, 11) && near(v[2].y, 1),
               "BakeMesh with BakePosition | BakeRotationAndScale: world space");
        bake_mesh(r, nullptr, 0, mesh);
        v = positions();
        expect(v.size() == 4 && near(v[0].x, -1) && near(v[2].x, 1), "BakeMesh with Default: the transform's local space");
        // Hierarchy scaling on a transform scaled (3, 1.5): the quad stretches on each axis without 3D start size.
        ps->edit().main.scaling_mode = 0;
        reconcile(ps);
        ps->game_object->transform()->local_scale = {3, 1.5f, 1};
        const float max_size = r->max_particle_size;
        r->max_particle_size = 0;  // no viewport cap
        bake_mesh(r, nullptr, 3, mesh);
        v = positions();
        expect(v.size() == 4 && near(v[2].x - v[0].x, 6) && near(v[2].y - v[0].y, 3),
               "a billboard on a non-uniformly scaled emitter: the transform's x and y scale its width and height");
        // BakePosition without BakeRotationAndScale: emitter at x=10, scale 2, particle at local x=1 -> world x=12,
        // so without rotation/scale (which divides by scale 2) the quad center must bake at x=6 (not 11).
        ps->edit().main.scaling_mode = 0;
        reconcile(ps);
        ps->game_object->transform()->local_position = {10, 0, 0};
        ps->game_object->transform()->local_scale = {2, 2, 2};
        ps->particles[0].position = {1, 0, 0};
        bake_mesh(r, nullptr, 2, mesh);
        v = positions();
        expect(v.size() == 4 && near(0.5f * (v[0].x + v[2].x), 6.0f),
               "BakeMesh with BakePosition only (scale 2, pos 10, local 1) bakes center at x=6");
        ps->particles[0].position = {0, 0, 0};
        ps->game_object->transform()->local_scale = {1, 1, 1};
        r->max_particle_size = max_size;
        r->render_mode = 5;
        bake_mesh(r, nullptr, 3, mesh);
        expect(mesh->vertex_count() == 0, "BakeMesh with render mode None: an empty mesh");
    }

    // --- nonempty_systems() & renderer_of() -----------------------------------------------------------------------
    {
        auto* go = new GameObject();
        go->add_component(new Transform());
        auto* ps = new ParticleSystem();
        auto* r = new ParticleSystemRenderer();
        go->add_component(ps);
        go->add_component(r);
        ps->edit().main.start_lifetime = MinMaxCurve(0.1f);
        auto in_nonempty = [&](ParticleSystem* target) {
            for (ParticleSystem* p : nonempty_systems())
                if (p == target) return true;
            return false;
        };
        expect(renderer_of(ps) == r, "renderer_of finds sibling ParticleSystemRenderer");
        expect(!in_nonempty(ps), "empty ParticleSystem is not in nonempty_systems()");
        emit(ps, 3);
        expect(in_nonempty(ps), "emit() adds ParticleSystem to nonempty_systems()");
        step(ps, 0.2f);
        expect(ps->particles.empty() && !in_nonempty(ps), "dying particles remove system from nonempty_systems()");
        emit(ps, 2);
        expect(in_nonempty(ps), "second emit() re-adds system to nonempty_systems()");
        clear(ps);
        expect(!in_nonempty(ps), "clear() removes system from nonempty_systems()");
        emit(ps, 1);
        expect(in_nonempty(ps), "third emit() re-adds system before retire");
        retire_object(ps);
        expect(!in_nonempty(ps), "retire_object() removes system from nonempty_systems()");
        expect(r->cached_system == nullptr, "retiring ParticleSystem clears sibling cached_system");
        retire_object(r);
        retire_object(go);
        flush_graveyard();
    }

    // --- Death sub-emitter stays in nonempty_systems() after sub_instances empties while particles live -----------
    {
        GameObject* pgo = make_go("sub_nonempty_parent");
        GameObject* cgo = make_go("sub_nonempty_child");
        auto* parent = new ParticleSystem();
        auto* child = new ParticleSystem();
        auto* cr = new ParticleSystemRenderer();
        pgo->add_component(parent);
        cgo->add_component(child);
        cgo->add_component(cr);
        auto in_nonempty = [&](ParticleSystem* target) {
            for (ParticleSystem* p : nonempty_systems())
                if (p == target) return true;
            return false;
        };
        SystemConfig& cc = child->edit();
        cc.main.looping = false;
        cc.main.duration = 0.2f;
        cc.main.start_lifetime = MinMaxCurve(5.0f);
        cc.emission.rate_over_time = MinMaxCurve(0.0f);
        Burst cb;
        cb.time = 0.0f;
        cb.count = MinMaxCurve(4.0f);
        cc.emission.bursts.push_back(cb);

        SystemConfig& pc = parent->edit();
        pc.main.looping = false;
        pc.main.duration = 0.5f;
        pc.main.start_lifetime = MinMaxCurve(0.03f);
        pc.emission.rate_over_time = MinMaxCurve(0.0f);
        Burst pb;
        pb.time = 0.0f;
        pb.count = MinMaxCurve(1.0f);
        pc.emission.bursts.push_back(pb);
        pc.sub_emitters.ensure().enabled = true;
        SubEmitter se;
        se.system_id = child->instance_id;
        se.type = 2;  // Death
        pc.sub_emitters.ensure().emitters.push_back(se);
        child->reconciled = false;
        reconcile(child);
        play(parent);
        step(parent, 0.02f);
        step(parent, 0.02f);  // parent particle dies, triggers death sub-emitter burst of 4 particles
        run(child, 0.3f);     // exceeds sub-emitter duration (0.2s), so sub_instances empties while 4 particles live
        expect(child->particle_count() == 4 && child->sub_instances.empty(),
               "death sub-emitter: 4 particles remain after sub_instances empties");
        expect(in_nonempty(child),
               "death sub-emitter: stays in nonempty_systems() when sub_instances empties with live particles");
        // Also verify retiring the renderer clears sibling cached_renderer cleanly before graveyard flush.
        expect(renderer_of(child) == cr && child->cached_renderer == cr, "renderer_of caches reciprocal link");
        retire_object(cr);
        expect(child->cached_renderer == nullptr, "retiring ParticleSystemRenderer clears sibling cached_renderer");
        run(child, 5.0f);
        expect(child->particles.empty() && !in_nonempty(child),
               "death sub-emitter: leaves nonempty_systems() once all 4 particles die");
        retire_object(child);
        retire_object(parent);
        retire_object(cgo);
        retire_object(pgo);
        flush_graveyard();
    }

    // --- Particle world culling bounds (renderer pivot, sprite pivot/aspect, frame cache) ---------------------------
    {
        GameObject* go = make_go("bounds_pivot");
        auto* ps = new ParticleSystem();
        auto* pr = new ParticleSystemRenderer();
        go->add_component(ps);
        go->add_component(pr);
        ps->edit().main.simulation_space = 1;  // World
        Particle p{};
        p.position = {10, 0, 0};
        p.start_size = {2, 2, 2};
        p.lifetime = 1.0f;
        p.start_lifetime = 1.0f;
        ps->particles.push_back(p);

        Vector3 c0{}, e0{};
        expect(renderer_world_bounds(pr, c0, e0), "renderer_world_bounds succeeds for basic billboard");
        expect(std::fabs(c0.x - 10.0f) < 1e-3f && e0.x >= 1.41f, "default pivot bounds cover rotated diagonal");

        pr->pivot = {2.0f, 0.0f, 0.0f};
        Vector3 c1{}, e1{};
        expect(renderer_world_bounds(pr, c1, e1) && e1.x >= 5.0f,
               "renderer_world_bounds expands for non-zero renderer pivot");

        // Sprite-sheet pivot offset (pivot at left edge -> quad extends 1.0 * sx + pivot away from wp).
        pr->pivot = {0.0f, 0.0f, 0.0f};
        auto* sp = new render::Sprite();
        sp->rect = {0, 0, 64, 32};
        sp->pivot_norm = {0.0f, 0.5f};
        ps->edit().texture_sheet.ensure().enabled = true;
        ps->edit().texture_sheet.ensure().mode = 1;
        ps->edit().texture_sheet.ensure().sprite_ids.push_back(sp->instance_id);
        Vector3 c2{}, e2{};
        expect(renderer_world_bounds(pr, c2, e2) && e2.x >= 2.0f,
               "renderer_world_bounds expands for off-center texture-sheet sprite pivot");

        // Frame-stamped cache returns identical bounds on second camera call within same frame.
        Vector3 c3{}, e3{};
        expect(renderer_world_bounds(pr, c3, e3, 42) && renderer_world_bounds(pr, c2, e2, 42) &&
                   std::fabs(c3.x - c2.x) < 1e-5f && std::fabs(e3.x - e2.x) < 1e-5f,
               "renderer_world_bounds frame-stamped cache matches fresh result");

        // Uncached Camera.Render() path (stamp = -1) before a transform move must not poison render_frame's stamp,
        // and a new render_frame stamp recomputes moved local-space bounds even with the same particle count.
        ps->edit().main.simulation_space = 0;  // Local
        ps->particles[0].position = {0, 0, 0};
        go->transform()->local_position = {5, 0, 0};
        Vector3 cm0{}, em0{};
        expect(renderer_world_bounds(pr, cm0, em0, -1) && std::fabs(cm0.x - 5.0f) < 1e-3f,
               "uncached Camera.Render() call computes current local-space bounds");
        go->transform()->local_position = {25, 0, 0};
        Vector3 cm1{}, em1{};
        expect(renderer_world_bounds(pr, cm1, em1, 43) && std::fabs(cm1.x - 25.0f) < 1e-3f,
               "new render_frame stamp recomputes bounds after local-space move (not poisoned by Camera.Render)");
        go->transform()->local_position = {50, 0, 0};
        Vector3 cm2{}, em2{};
        expect(renderer_world_bounds(pr, cm2, em2, -1) && std::fabs(cm2.x - 50.0f) < 1e-3f,
               "uncached Camera.Render() call ignores prior render_frame cache");
        Vector3 cm3{}, em3{};
        expect(renderer_world_bounds(pr, cm3, em3, 44) && std::fabs(cm3.x - 50.0f) < 1e-3f,
               "subsequent render_frame stamp sees moved local-space bounds");
        retire_object(sp);
        retire_object(pr);
        retire_object(ps);
        retire_object(go);
        flush_graveyard();
    }

    // --- Loader regression: gradient-mode MinMaxGradient omitting maxGradient/minGradient keeps default white ------
    {
        auto push_be32 = [](std::vector<uint8_t>& v, uint32_t x) {
            v.push_back(uint8_t(x >> 24));
            v.push_back(uint8_t(x >> 16));
            v.push_back(uint8_t(x >> 8));
            v.push_back(uint8_t(x));
        };
        auto push_le16 = [](std::vector<uint8_t>& v, uint16_t x) {
            v.push_back(uint8_t(x));
            v.push_back(uint8_t(x >> 8));
        };
        auto push_le32 = [](std::vector<uint8_t>& v, uint32_t x) {
            v.push_back(uint8_t(x));
            v.push_back(uint8_t(x >> 8));
            v.push_back(uint8_t(x >> 16));
            v.push_back(uint8_t(x >> 24));
        };
        auto push_le64 = [&](std::vector<uint8_t>& v, uint64_t x) {
            push_le32(v, uint32_t(x));
            push_le32(v, uint32_t(x >> 32));
        };
        auto push_f32 = [&](std::vector<uint8_t>& v, float f) {
            uint32_t u = 0;
            std::memcpy(&u, &f, 4);
            push_le32(v, u);
        };
        struct TTNode {
            uint8_t level;
            const char* type;
            const char* name;
            int32_t size;
            uint32_t flags;
        };
        auto write_tree = [&](std::vector<uint8_t>& meta, const std::vector<TTNode>& nodes) {
            std::string strs;
            auto intern = [&](const char* s) -> uint32_t {
                uint32_t off = uint32_t(strs.size());
                strs.append(s);
                strs.push_back('\0');
                return off;
            };
            std::vector<std::pair<uint32_t, uint32_t>> offs;
            offs.reserve(nodes.size());
            for (const TTNode& n : nodes) offs.push_back({intern(n.type), intern(n.name)});
            push_le32(meta, uint32_t(nodes.size()));
            push_le32(meta, uint32_t(strs.size()));
            for (size_t i = 0; i < nodes.size(); i++) {
                push_le16(meta, 1);  // version
                meta.push_back(nodes[i].level);
                meta.push_back(0);  // type_flags
                push_le32(meta, offs[i].first);
                push_le32(meta, offs[i].second);
                push_le32(meta, uint32_t(nodes[i].size));
                push_le32(meta, uint32_t(i));
                push_le32(meta, nodes[i].flags);
            }
            meta.insert(meta.end(), strs.begin(), strs.end());
        };

        // Type 0: ParticleSystem whose InitialModule.startColor has ONLY minMaxState (no maxGradient/minGradient).
        const std::vector<TTNode> tree_missing_grad = {
            {0, "ParticleSystem", "Base", -1, 0},
            {1, "InitialModule", "InitialModule", -1, 0},
            {2, "MinMaxGradient", "startColor", -1, 0},
            {3, "UInt16", "minMaxState", 2, 0x4000},
        };
        // Type 1: ParticleSystem with an explicit maxGradient (2 color keys + 2 alpha keys + mode).
        const std::vector<TTNode> tree_explicit_grad = {
            {0, "ParticleSystem", "Base", -1, 0},
            {1, "InitialModule", "InitialModule", -1, 0},
            {2, "MinMaxGradient", "startColor", -1, 0},
            {3, "UInt16", "minMaxState", 2, 0x4000},
            {3, "Gradient", "maxGradient", -1, 0},
            {4, "ColorRGBA", "key0", 16, 0},
            {5, "float", "r", 4, 0},
            {5, "float", "g", 4, 0},
            {5, "float", "b", 4, 0},
            {5, "float", "a", 4, 0},
            {4, "ColorRGBA", "key1", 16, 0},
            {5, "float", "r", 4, 0},
            {5, "float", "g", 4, 0},
            {5, "float", "b", 4, 0},
            {5, "float", "a", 4, 0},
            {4, "UInt16", "ctime0", 2, 0},
            {4, "UInt16", "ctime1", 2, 0},
            {4, "UInt16", "atime0", 2, 0},
            {4, "UInt16", "atime1", 2, 0},
            {4, "int", "m_Mode", 4, 0},
            {4, "UInt8", "m_NumColorKeys", 1, 0},
            {4, "UInt8", "m_NumAlphaKeys", 1, 0x4000},
        };

        // Payloads for 3 objects:
        //   obj 1 (type 0): minMaxState = kGradient (1), omitted maxGradient
        //   obj 2 (type 0): minMaxState = kTwoGradients (3), omitted maxGradient & minGradient
        //   obj 3 (type 1): minMaxState = kGradient (1), explicit red -> blue maxGradient
        std::vector<uint8_t> pay1, pay2, pay3;
        push_le16(pay1, uint16_t(kGradient));
        push_le16(pay1, 0);  // align4
        push_le16(pay2, uint16_t(kTwoGradients));
        push_le16(pay2, 0);  // align4
        push_le16(pay3, uint16_t(kGradient));
        push_le16(pay3, 0);  // align4
        push_f32(pay3, 1.0f); push_f32(pay3, 0.0f); push_f32(pay3, 0.0f); push_f32(pay3, 1.0f);  // key0 = red
        push_f32(pay3, 0.0f); push_f32(pay3, 0.0f); push_f32(pay3, 1.0f); push_f32(pay3, 1.0f);  // key1 = blue
        push_le16(pay3, 0); push_le16(pay3, 65535);  // ctime0, ctime1
        push_le16(pay3, 0); push_le16(pay3, 65535);  // atime0, atime1
        push_le32(pay3, 0);                          // m_Mode = Blend
        pay3.push_back(2);                           // m_NumColorKeys
        pay3.push_back(2);                           // m_NumAlphaKeys
        pay3.push_back(0); pay3.push_back(0);        // align4

        std::vector<uint8_t> meta;
        const char* ver = "6000.0.60f1";
        meta.insert(meta.end(), ver, ver + std::strlen(ver) + 1);
        push_le32(meta, 5);   // platform
        meta.push_back(1);    // enable_type_tree = true
        push_le32(meta, 2);   // 2 types
        for (int ti = 0; ti < 2; ti++) {
            push_le32(meta, int32_t(ClassID::ParticleSystem));
            meta.push_back(0);              // stripped
            push_le16(meta, 0xFFFF);        // script_type_index = -1
            for (int i = 0; i < 16; i++) meta.push_back(0);  // old_type_hash
            write_tree(meta, ti == 0 ? tree_missing_grad : tree_explicit_grad);
        }
        push_le32(meta, 3);  // 3 objects
        auto push_obj = [&](int64_t pid, uint32_t off, uint32_t sz, uint32_t type_idx) {
            while (meta.size() % 4) meta.push_back(0);
            push_le64(meta, uint64_t(pid));
            push_le32(meta, off);
            push_le32(meta, sz);
            push_le32(meta, type_idx);
        };
        const uint32_t off1 = 0;
        const uint32_t off2 = uint32_t(pay1.size());
        const uint32_t off3 = off2 + uint32_t(pay2.size());
        push_obj(101, off1, uint32_t(pay1.size()), 0);
        push_obj(102, off2, uint32_t(pay2.size()), 0);
        push_obj(103, off3, uint32_t(pay3.size()), 1);
        push_le32(meta, 0);  // scripts
        push_le32(meta, 0);  // externals
        meta.push_back(0);   // user_info

        const uint32_t header_size = 20;
        const uint32_t data_offset = (header_size + uint32_t(meta.size()) + 15u) & ~15u;
        const uint32_t file_size = data_offset + off3 + uint32_t(pay3.size());
        std::vector<uint8_t> file_bytes;
        file_bytes.reserve(file_size);
        push_be32(file_bytes, uint32_t(meta.size()));
        push_be32(file_bytes, file_size);
        push_be32(file_bytes, 17);
        push_be32(file_bytes, data_offset);
        file_bytes.push_back(0); file_bytes.push_back(0); file_bytes.push_back(0); file_bytes.push_back(0);
        file_bytes.insert(file_bytes.end(), meta.begin(), meta.end());
        file_bytes.resize(data_offset, 0);
        file_bytes.insert(file_bytes.end(), pay1.begin(), pay1.end());
        file_bytes.insert(file_bytes.end(), pay2.begin(), pay2.end());
        file_bytes.insert(file_bytes.end(), pay3.begin(), pay3.end());

        radical::test::TempDir tmp("radical_particles_gradient_default_test_");
        const std::filesystem::path tmp_dir = tmp.path();
        {
            std::ofstream out(tmp_dir / "globalgamemanagers", std::ios::binary);
            out.write(reinterpret_cast<const char*>(file_bytes.data()), std::streamsize(file_bytes.size()));
        }
        const bool opened = assets::open(tmp_dir.string(), std::string());
        expect(opened, "opened synthetic SerializedFile for ParticleSystem gradient-default load test");
        if (opened) {
            serialize::SerializedFile* ggm = assets::db().file("globalgamemanagers");
            auto load_ps = [&](int64_t pid) -> ParticleSystem* {
                const serialize::ObjectInfo* oi = ggm ? ggm->find(pid) : nullptr;
                return oi ? dynamic_cast<ParticleSystem*>(assets::load(serialize::ObjectHandle{ggm, oi})) : nullptr;
            };
            ParticleSystem* ps1 = load_ps(101);
            expect(ps1 != nullptr && ps1->cfg().main.start_color.mode == kGradient,
                   "loaded kGradient ParticleSystem with omitted maxGradient");
            if (ps1) {
                Color c = ps1->cfg().main.start_color.eval(0.5f, 0.5f);
                expect(near(c.r, 1.0f) && near(c.g, 1.0f) && near(c.b, 1.0f) && near(c.a, 1.0f),
                       "omitted maxGradient preserves solid-white Gradient default (not all-zero)");
            }
            ParticleSystem* ps2 = load_ps(102);
            expect(ps2 != nullptr && ps2->cfg().main.start_color.mode == kTwoGradients,
                   "loaded kTwoGradients ParticleSystem with omitted maxGradient/minGradient");
            if (ps2) {
                Color c_lo = ps2->cfg().main.start_color.eval(0.5f, 0.0f);
                Color c_hi = ps2->cfg().main.start_color.eval(0.5f, 1.0f);
                expect(near(c_lo.r, 1.0f) && near(c_lo.a, 1.0f) && near(c_hi.r, 1.0f) && near(c_hi.a, 1.0f),
                       "omitted maxGradient/minGradient preserve solid-white defaults in kTwoGradients");
            }
            ParticleSystem* ps3 = load_ps(103);
            expect(ps3 != nullptr && ps3->cfg().main.start_color.mode == kGradient,
                   "loaded kGradient ParticleSystem with explicit maxGradient");
            if (ps3) {
                Color c0 = ps3->cfg().main.start_color.eval(0.0f, 0.5f);
                Color c1 = ps3->cfg().main.start_color.eval(1.0f, 0.5f);
                expect(near(c0.r, 1.0f) && near(c0.b, 0.0f) && near(c1.r, 0.0f) && near(c1.b, 1.0f),
                       "explicit maxGradient keys still load red-to-blue accurately");
            }
        }
    }

    // --- Fast render/update paths: PreparedGradient, Sprites-mode sheet, stretched billboard, velocity/noise/bounds ---
    {
        // 1. PreparedGradient (Blend, Fixed, constant-RGB alpha fade) parity with Gradient::eval via BakeMesh.
        GameObject* go = make_go("fast_grad_ps");
        auto* ps = new ParticleSystem();
        auto* pr = new ParticleSystemRenderer();
        go->add_component(ps);
        go->add_component(pr);
        pr->max_particle_size = 0.0f;
        SystemConfig& cfg = ps->edit();
        cfg.main.simulation_space = 1;  // World
        ColorModule& cm = cfg.color.ensure();
        cm.enabled = true;
        cm.gradient.mode = kGradient;
        Gradient& g = cm.gradient.edit_max_gradient();
        g.mode = 0;  // Blend
        g.color_count = 3;
        g.color_times[0] = 0.0f; g.color_times[1] = 0.4f; g.color_times[2] = 1.0f;
        g.colors[0] = {1.0f, 0.0f, 0.0f, 1.0f};
        g.colors[1] = {0.0f, 1.0f, 0.0f, 1.0f};
        g.colors[2] = {0.0f, 0.0f, 1.0f, 1.0f};
        g.alpha_count = 2;
        g.alpha_times[0] = 0.0f; g.alpha_times[1] = 1.0f;
        g.alphas[0] = 1.0f; g.alphas[1] = 0.2f;

        auto make_p = [](Vector3 pos, float age, float rot, Vector3 vel) {
            Particle p{};
            p.position = pos;
            p.velocity = vel;
            p.start_size = {2.0f, 2.0f, 2.0f};
            p.start_color = 0xffffffffu;
            p.rotation = rot;
            p.start_lifetime = 1.0f;
            p.lifetime = 1.0f - age;
            p.seed = 42u;
            return p;
        };
        ps->particles = {make_p({0, 0, 0}, 0.2f, 0.0f, {0, 0, 0}),
                         make_p({5, 0, 0}, 0.7f, 1.5707963f, {0, 0, 0})};

        auto* mesh = new render::Mesh();
        expect(bake_mesh(pr, nullptr, 3, mesh) && mesh->vertex_count() == 8,
               "BakeMesh emits 2 quads for multi-key kGradient");
        const auto* cblob = mesh->channel(3);
        const auto* pblob = mesh->channel(0);
        if (cblob && pblob) {
            const uint8_t* cb = cblob->data();
            const Color e0 = g.eval(0.2f);
            const Color e1 = g.eval(0.7f);
            auto eq8 = [](uint8_t got, float want) {
                return std::abs(int(got) - int(std::lround(std::clamp(want, 0.0f, 1.0f) * 255.0f))) <= 1;
            };
            expect(eq8(cb[0], e0.r) && eq8(cb[1], e0.g) && eq8(cb[2], e0.b) && eq8(cb[3], e0.a),
                   "PreparedGradient Blend t=0.2 matches Gradient::eval");
            expect(eq8(cb[16], e1.r) && eq8(cb[17], e1.g) && eq8(cb[18], e1.b) && eq8(cb[19], e1.a),
                   "PreparedGradient Blend t=0.7 matches Gradient::eval");
            // Zero rotation quad at (0,0,0) has corners (-1,-1) to (+1,+1); rotated pi/2 quad at (5,0,0) has v0=(4,+1).
            const auto* vp = reinterpret_cast<const Vector3*>(pblob->data());
            expect(near(vp[0].x, -1.0f) && near(vp[0].y, -1.0f) && near(vp[2].x, 1.0f) && near(vp[2].y, 1.0f),
                   "zero-rotation fast path produces exact quad corners");
            expect(near(vp[4].x, 4.0f) && near(vp[4].y, 1.0f) && near(vp[6].x, 6.0f) && near(vp[6].y, -1.0f),
                   "nonzero-rotation path rotates quad corners by -rotation");
        }

        // Fixed-mode gradient parity.
        g.mode = 1;  // Fixed
        expect(bake_mesh(pr, nullptr, 3, mesh) && mesh->vertex_count() == 8, "BakeMesh Fixed-mode gradient succeeds");
        if (const auto* cblob2 = mesh->channel(3)) {
            const uint8_t* cb = cblob2->data();
            const Color e0 = g.eval(0.2f);
            const Color e1 = g.eval(0.7f);
            auto eq8 = [](uint8_t got, float want) {
                return std::abs(int(got) - int(std::lround(std::clamp(want, 0.0f, 1.0f) * 255.0f))) <= 1;
            };
            expect(eq8(cb[0], e0.r) && eq8(cb[1], e0.g) && eq8(cb[2], e0.b) && eq8(cb[3], e0.a) &&
                       eq8(cb[16], e1.r) && eq8(cb[17], e1.g) && eq8(cb[18], e1.b) && eq8(cb[19], e1.a),
                   "PreparedGradient Fixed mode matches Gradient::eval");
        }

        // Sprites-mode TextureSheetModule pre-resolution (2 distinct sprites with different aspect ratios & UVs).
        auto* tex = new render::Texture2D();
        tex->width = 64;
        tex->height = 64;
        auto* sp0 = new render::Sprite();
        sp0->texture = tex;
        sp0->rect = {0, 0, 64, 32};  // aspect_y = 0.5
        sp0->texture_rect = {0, 0, 64, 32};
        sp0->pivot_norm = {0.5f, 0.5f};
        auto* sp1 = new render::Sprite();
        sp1->texture = tex;
        sp1->rect = {0, 32, 32, 64};  // aspect_x = 0.5
        sp1->texture_rect = {0, 32, 32, 64};
        sp1->pivot_norm = {0.5f, 0.5f};
        TextureSheetModule& ts = cfg.texture_sheet.ensure();
        ts.enabled = true;
        ts.mode = 1;  // Sprites
        ts.time_mode = 0;
        ts.cycles = 1.0f;
        ts.frame_over_time = MinMaxCurve(1.0f);
        ts.frame_over_time.mode = kCurve;
        ts.frame_over_time.edit_max_curve().set_keys({{0.0f, 0.0f, 1.0f, 1.0f}, {1.0f, 1.0f, 1.0f, 1.0f}});
        ts.sprite_ids = {sp0->instance_id, sp1->instance_id};
        ps->particles = {make_p({0, 0, 0}, 0.1f, 0.0f, {0, 0, 0}),
                         make_p({10, 0, 0}, 0.8f, 0.0f, {0, 0, 0})};
        expect(bake_mesh(pr, nullptr, 3, mesh) && mesh->vertex_count() == 8,
               "Sprites-mode TextureSheet pre-resolution bakes 2 quads");
        if (const auto* pblob2 = mesh->channel(0)) {
            const auto* vp = reinterpret_cast<const Vector3*>(pblob2->data());
            expect(near(vp[2].x - vp[0].x, 2.0f) && near(vp[2].y - vp[0].y, 1.0f),
                   "Sprites-mode frame 0 applies wide sprite aspect (2x1)");
            expect(near(vp[6].x - vp[4].x, 1.0f) && near(vp[6].y - vp[4].y, 2.0f),
                   "Sprites-mode frame 1 applies tall sprite aspect (1x2)");
        }

        // Stretched billboard computes wvel lazily even when col_speed and size_speed are disabled.
        ts.enabled = false;
        pr->render_mode = 1;  // Stretched
        pr->length_scale = 2.0f;
        pr->velocity_scale = 0.5f;
        ps->particles = {make_p({0, 0, 0}, 0.1f, 0.0f, {4, 0, 0})};  // len = 2*2 + 4*0.5 = 6 along +x
        expect(bake_mesh(pr, nullptr, 3, mesh) && mesh->vertex_count() == 4,
               "stretched billboard bakes 1 quad");
        if (const auto* pblob3 = mesh->channel(0)) {
            const auto* vp = reinterpret_cast<const Vector3*>(pblob3->data());
            expect(near(vp[2].x - vp[0].x, 6.0f) && near(vp[2].y - vp[0].y, 2.0f),
                   "stretched billboard computes world velocity lazily and stretches to length 6");
        }

        // renderer_world_bounds: uniform non-stretched fast path matches non-uniform emitter scale.
        pr->render_mode = 0;
        go->transform()->local_scale = {3.0f, 1.5f, 1.0f};
        cfg.main.scaling_mode = 1;  // Local
        ps->particles = {make_p({10, 0, 0}, 0.0f, 0.0f, {0, 0, 0})};  // sx=sy=2 -> hx=3, hy=1.5 -> rad=sqrt(11.25)*1.001
        Vector3 bc{}, be{};
        expect(renderer_world_bounds(pr, bc, be), "renderer_world_bounds uniform fast path succeeds");
        const float want_rad = std::sqrt(3.0f * 3.0f + 1.5f * 1.5f) * 1.001f;
        expect(near(bc.x, 10.0f) && near(be.x, want_rad, 1e-3f) && near(be.y, want_rad, 1e-3f),
               "renderer_world_bounds uniform diag_factor matches non-uniform emitter scale");

        // update_particles: VelocityModule constant linear fast path vs orbital+radial+speed_modifier + NoiseModule.
        GameObject* ugo = make_go("fast_update_ps");
        auto* ups = new ParticleSystem();
        ugo->add_component(ups);
        SystemConfig& uc = ups->edit();
        uc.main.simulation_space = 1;
        uc.emission.enabled = false;
        VelocityModule& vm = uc.velocity.ensure();
        vm.enabled = true;
        vm.world_space = true;
        vm.x = MinMaxCurve(3.0f);
        vm.y = MinMaxCurve(-2.0f);
        vm.z = MinMaxCurve(0.0f);
        vm.speed_modifier = MinMaxCurve(0.5f);
        ups->particles = {make_p({1, 2, 0}, 0.0f, 0.0f, {1, 0, 0})};
        step(ups, 0.2f);  // (vel + av) * (0.5 * 0.2) = ({1,0,0} + {3,-2,0}) * 0.1 = {0.4, -0.2, 0}
        expect(ups->particle_count() == 1 && near(ups->particles[0].position.x, 1.4f) &&
                   near(ups->particles[0].position.y, 1.8f),
               "update_particles hoisted constant linear VelocityModule + speed_modifier");

        // Orbital + radial + offset path.
        vm.x = MinMaxCurve(0.0f);
        vm.y = MinMaxCurve(0.0f);
        vm.speed_modifier = MinMaxCurve(1.0f);
        vm.orbital_z = MinMaxCurve(3.14159265f);  // 180 deg/s around Z
        vm.radial = MinMaxCurve(2.0f);
        ups->particles = {make_p({1, 0, 0}, 0.0f, 0.0f, {0, 0, 0})};
        step(ups, 0.5f);  // orbital turns (1,0) -> (0,1), then radial along (0,1) adds av=(0,2), pos += (0,1) -> (0,2)
        expect(ups->particle_count() == 1 && near(ups->particles[0].position.x, 0.0f, 1e-2f) &&
                   near(ups->particles[0].position.y, 2.0f, 1e-2f),
               "update_particles orbital + radial VelocityModule moves accurately");

        // NoiseModule 1-octave vs 3-octave precomputed fbm.
        vm.enabled = false;
        NoiseModule& nm = uc.noise.ensure();
        nm.enabled = true;
        nm.frequency = 1.0f;
        nm.strength = MinMaxCurve(0.0f);
        nm.position_amount = MinMaxCurve(1.0f);
        nm.octaves = 1;
        ups->particles = {make_p({1.25f, 2.5f, 0.0f}, 0.0f, 0.0f, {0, 0, 0})};
        step(ups, 0.1f);
        expect(near(ups->particles[0].position.x, 1.25f) && near(ups->particles[0].position.y, 2.5f),
               "NoiseModule zero strength skips displacement");
        nm.strength = MinMaxCurve(2.0f);
        nm.octaves = 3;
        nm.octave_multiplier = 0.5f;
        nm.octave_scale = 2.0f;
        ups->particles = {make_p({1.25f, 2.5f, 0.0f}, 0.0f, 0.0f, {0, 0, 0})};
        step(ups, 0.1f);
        expect(ups->particles[0].animated_velocity.x != 0.0f || ups->particles[0].animated_velocity.y != 0.0f,
               "NoiseModule 3-octave precomputed fbm produces non-zero animated velocity");

        retire_object(ups);
        retire_object(ugo);
        retire_object(sp1);
        retire_object(sp0);
        retire_object(tex);
        retire_object(mesh);
        retire_object(pr);
        retire_object(ps);
        retire_object(go);
        flush_graveyard();
    }

    // --- ParticleSystemRenderer batching, interleaved single stream, and shared static quad IB --------------------
    {
        struct MockBuffer final : gfx::Buffer {
            std::vector<uint8_t> data;
        };
        struct MockDevice final : gfx::Device {
            int draw_calls = 0;
            int index_writes = 0;
            int vertex_writes = 0;
            std::vector<uint32_t> draw_index_counts;
            std::vector<int> draw_stream_counts;
            std::vector<uint32_t> draw_strides;
            std::vector<gfx::AttribFormat> draw_color_formats;
            std::vector<gfx::Buffer*> draw_index_buffers;

            std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& d, const void*, size_t) override {
                auto t = std::make_unique<gfx::Texture>();
                t->desc = d;
                return t;
            }
            void update_texture(gfx::Texture*, int, const void*, size_t) override {}
            void generate_mips(gfx::Texture*) override {}
            std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind kind, size_t size, const void* data,
                                                       gfx::BufferUsage usage) override {
                auto b = std::make_unique<MockBuffer>();
                b->kind = kind;
                b->usage = usage;
                b->size = (std::max<size_t>(size, 16) + 15) & ~size_t(15);
                b->data.assign(b->size, 0);
                if (data && size) std::memcpy(b->data.data(), data, size);
                return b;
            }
            bool update_buffer(gfx::Buffer* buf, const void* data, size_t size) override {
                if (!buf || !data || !size || size > buf->size) return false;
                std::memcpy(static_cast<MockBuffer*>(buf)->data.data(), data, size);
                return true;
            }
            bool write_buffer(gfx::Buffer* buf, size_t offset, const void* data, size_t size) override {
                if (!buf || !data || !size || offset >= buf->size || size > buf->size - offset) return false;
                if (buf->kind == gfx::BufferKind::Index) index_writes++;
                else vertex_writes++;
                std::memcpy(static_cast<MockBuffer*>(buf)->data.data() + offset, data, size);
                return true;
            }
            uint64_t insert_fence() override { return 1; }
            bool fence_done(uint64_t) override { return true; }
            std::unique_ptr<gfx::Program> create_program(gfx::Stage stage, const void*, size_t,
                                                         const gfx::ProgramLayout*) override {
                auto p = std::make_unique<gfx::Program>();
                p->stage = stage;
                return p;
            }
            void set_render_target(gfx::Texture*, gfx::Texture*) override {}
            void target_size(int& w, int& h) const override { w = 64; h = 64; }
            void set_viewport(const gfx::Viewport&) override {}
            void set_scissor(const gfx::Viewport&) override {}
            void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
            void set_constants(gfx::Stage, int, const void*, size_t) override {}
            void set_texture(gfx::Stage, int, gfx::Texture*) override {}
            void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
            void draw(const gfx::DrawCall& call) override {
                draw_calls++;
                draw_index_counts.push_back(call.index_count);
                draw_stream_counts.push_back(call.stream_count);
                draw_strides.push_back(call.stream_count > 0 ? call.streams[0].stride : 0u);
                gfx::AttribFormat cf = gfx::AttribFormat::Float32;
                for (int i = 0; i < call.attrib_count; ++i) {
                    if (call.attribs[i].semantic == gfx::Semantic::Color) cf = call.attribs[i].format;
                }
                draw_color_formats.push_back(cf);
                draw_index_buffers.push_back(call.index_buffer);
            }
            void backbuffer_size(int& w, int& h) const override { w = 64; h = 64; }
            void resize(int, int) override {}
            void present(int) override {}
            bool pump_events() override { return true; }
            bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
            void copy_texture(gfx::Texture*, gfx::Texture*) override {}
        };

        MockDevice dev;
        render::set_device_for_test(&dev);

        auto* sh = new render::Shader();
        sh->data = std::make_shared<render::ShaderData>();
        {
            render::SubShader sub;
            render::ShaderPass pass;
            pass.type = 0;
            render::ProgramVariant vs;
            vs.materialized = true;
            vs.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
            render::ProgramVariant ps_v;
            ps_v.materialized = true;
            ps_v.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
            pass.vs.variants.push_back(std::move(vs));
            pass.ps.variants.push_back(std::move(ps_v));
            sub.passes.push_back(std::move(pass));
            sh->data->subshaders.push_back(std::move(sub));
        }
        auto* mat_a = new render::Material();
        mat_a->shader = sh;
        auto* mat_b = new render::Material();
        mat_b->shader = sh;

        GameObject* cam_go = make_go("batch_cam", {0, 0, -10});
        auto* cam = new Camera();
        cam->orthographic = true;
        cam->orthographic_size = 20.0f;
        cam->culling_mask = 0xffffffffu;
        cam_go->add_component(cam);

        auto make_ps_obj = [&](const char* name, render::Material* mat, int count, int order) {
            GameObject* g = make_go(name, {0, 0, 0});
            auto* ps = new ParticleSystem();
            auto* pr = new ParticleSystemRenderer();
            g->add_component(ps);
            g->add_component(pr);
            ps->edit().main.simulation_space = 1;
            pr->set_shared_material(0, mat);
            pr->sorting_order = order;
            for (int i = 0; i < count; i++) {
                Particle p{};
                p.position = {float(i), 0, 0};
                p.start_size = {1, 1, 1};
                p.start_color = 0xffffffffu;
                p.start_lifetime = 5.0f;
                p.lifetime = 4.0f;
                ps->particles.push_back(p);
            }
            sync_nonempty(ps);
            return std::pair<GameObject*, ParticleSystemRenderer*>{g, pr};
        };

        auto [g1, r1] = make_ps_obj("batch_p1", mat_a, 3, 1);
        auto [g2, r2] = make_ps_obj("batch_p2", mat_a, 4, 2);
        auto [g3, r3] = make_ps_obj("batch_p3", mat_a, 5, 3);

        const ParticleBatchKey k1 = particle_batch_key(r1);
        const ParticleBatchKey k2 = particle_batch_key(r2);
        expect(k1.ok && k2.ok && k1.mat == k2.mat && k1.override_tex == k2.override_tex,
               "matching ParticleSystemRenderers produce identical ParticleBatchKey");

        // Mask interaction is part of the batch key; MPB and Mesh mode reject batching.
        r3->mask_interaction = 1;
        const ParticleBatchKey km = particle_batch_key(r3);
        expect(km.ok && km.mask_interaction == 1 && km.mask_interaction != k1.mask_interaction,
               "masked ParticleSystemRenderer records mask_interaction in ParticleBatchKey");
        r3->mask_interaction = 0;
        r3->edit_property_block().set_float(render::property_id("_Custom"), 1.0f);
        expect(!particle_batch_key(r3).ok, "non-empty MaterialPropertyBlock rejects batching");
        r3->clear_property_block();
        r3->render_mode = 4;
        expect(!particle_batch_key(r3).ok, "Mesh render mode rejects batching");
        r3->render_mode = 0;

        // 3 consecutive compatible systems merge into 1 single-stream draw call of (3+4+5)*6 = 72 indices,
        // using compact 24-byte UNorm8 vertices when no color-over-lifetime/speed multiplier is active.
        render::set_render_matrices(render::camera_world_to_camera(cam), render::camera_projection(cam),
                                    render::Matrix4::identity());
        render::render_camera_scene_components(cam, 100);
        expect(dev.draw_calls == 1 && dev.draw_index_counts.size() == 1 && dev.draw_index_counts[0] == 72u &&
                   dev.draw_stream_counts[0] == 1 && dev.draw_strides[0] == 24u &&
                   dev.draw_color_formats[0] == gfx::AttribFormat::UNorm8,
               "3 consecutive compatible ParticleSystemRenderers merge into 1 compact 24B UNorm8 draw call");

        // Enabling ColorModule on one system in the batch selects 36-byte Float32 vertices for exact precision.
        system_of(r2)->edit().color.ensure().enabled = true;
        dev.draw_calls = 0;
        dev.draw_strides.clear();
        dev.draw_color_formats.clear();
        render::render_camera_scene_components(cam, 1001);
        expect(dev.draw_calls == 1 && dev.draw_strides[0] == 36u &&
                   dev.draw_color_formats[0] == gfx::AttribFormat::Float32,
               "ColorModule active in batch uses exact 36B Float32 color stream");
        system_of(r2)->edit().color.ensure().enabled = false;

        // Matching mask_interaction (VisibleOutsideMask=2) batches into 1 draw call; mismatched mask_interaction splits.
        r1->mask_interaction = 2;
        r2->mask_interaction = 2;
        r3->mask_interaction = 2;
        dev.draw_calls = 0;
        dev.draw_index_counts.clear();
        render::render_camera_scene_components(cam, 1002);
        expect(dev.draw_calls == 1 && dev.draw_index_counts.size() == 1 && dev.draw_index_counts[0] == 72u,
               "consecutive masked ParticleSystemRenderers with identical stencil merge into 1 draw call");
        r2->mask_interaction = 0;
        dev.draw_calls = 0;
        dev.draw_index_counts.clear();
        render::render_camera_scene_components(cam, 1003);
        expect(dev.draw_calls == 3 && dev.draw_index_counts.size() == 3 && dev.draw_index_counts[0] == 18u &&
                   dev.draw_index_counts[1] == 24u && dev.draw_index_counts[2] == 30u,
               "mismatched mask_interaction in middle splits particle batch into 3 draw calls");
        r1->mask_interaction = 0;
        r3->mask_interaction = 0;

        // Repeat render reuses the shared static quad index buffer (0 extra index buffer writes).
        dev.draw_calls = 0;
        dev.draw_index_buffers.clear();
        render::render_camera_scene_components(cam, 1004);
        const int ib_writes_after_first = dev.index_writes;
        gfx::Buffer* ib0 = dev.draw_index_buffers[0];
        render::render_camera_scene_components(cam, 101);
        expect(dev.draw_calls == 2 && dev.index_writes == ib_writes_after_first && dev.draw_index_buffers[1] == ib0,
               "repeat particle draw reuses shared static quad index buffer with 0 index uploads");

        // Undrawable shader (GrabPass on non-grab device + no compiled VS/PS) skips CPU build and vertex uploads.
        auto* sh_nodraw = new render::Shader();
        sh_nodraw->data = std::make_shared<render::ShaderData>();
        {
            render::SubShader sub;
            render::ShaderPass grab_pass;
            grab_pass.type = 2;
            render::ShaderPass draw_pass;
            draw_pass.type = 0;
            render::ProgramVariant vs_empty;
            vs_empty.materialized = true;
            render::ProgramVariant ps_empty;
            ps_empty.materialized = true;
            draw_pass.vs.variants.push_back(std::move(vs_empty));
            draw_pass.ps.variants.push_back(std::move(ps_empty));
            sub.passes.push_back(std::move(grab_pass));
            sub.passes.push_back(std::move(draw_pass));
            sh_nodraw->data->subshaders.push_back(std::move(sub));
        }
        auto* mat_nodraw = new render::Material();
        mat_nodraw->shader = sh_nodraw;
        expect(!render::material_has_drawable_pass(mat_nodraw, true),
               "material_has_drawable_pass returns false for GrabPass+uncompiled shader on non-grab device");
        r1->set_shared_material(0, mat_nodraw);
        r2->set_shared_material(0, mat_nodraw);
        r3->set_shared_material(0, mat_nodraw);
        const int vw_before_nodraw = dev.vertex_writes;
        dev.draw_calls = 0;
        render::render_camera_scene_components(cam, 1005);
        expect(dev.draw_calls == 0 && dev.vertex_writes == vw_before_nodraw,
               "undrawable particle shader performs 0 draws and 0 vertex ring uploads");
        r1->set_shared_material(0, mat_a);
        r2->set_shared_material(0, mat_a);
        r3->set_shared_material(0, mat_a);
        retire_object(mat_nodraw);
        retire_object(sh_nodraw);

        // Changing the middle system's material splits into 3 separate draw calls (18, 24, 30 indices).
        r2->set_shared_material(0, mat_b);
        dev.draw_calls = 0;
        dev.draw_index_counts.clear();
        render::render_camera_scene_components(cam, 102);
        expect(dev.draw_calls == 3 && dev.draw_index_counts.size() == 3 && dev.draw_index_counts[0] == 18u &&
                   dev.draw_index_counts[1] == 24u && dev.draw_index_counts[2] == 30u,
               "material change in middle splits particle batch into 3 draw calls");

        // Overflow (>16,383 combined quads) splits cleanly across 2 draw calls without dropping quads.
        r2->set_shared_material(0, mat_a);
        ParticleSystem* ps1 = system_of(r1);
        ParticleSystem* ps2 = system_of(r2);
        Particle base_p = ps1->particles[0];
        ps1->particles.assign(10000, base_p);
        ps2->particles.assign(10000, base_p);
        dev.draw_calls = 0;
        dev.draw_index_counts.clear();
        const ParticleSystemRenderer* big_run[2] = {r1, r2};
        draw_renderer_batch(big_run, 2);
        expect(dev.draw_calls == 2 && dev.draw_index_counts.size() == 2 && dev.draw_index_counts[0] == 60000u &&
                   dev.draw_index_counts[1] == 60000u,
               "draw_renderer_batch splits >16,383 quads cleanly into 2 draw calls without dropping particles");

        render::set_device_for_test(nullptr);
        for (GameObject* g : {g1, g2, g3, cam_go}) {
            for (Component* c : g->components) retire_object(c);
            retire_object(g);
        }
        retire_object(mat_a);
        retire_object(mat_b);
        retire_object(sh);
        flush_graveyard();
    }

    // --- Hoisted prewarm bit-for-bit parity against step-by-step prewarm --------------------------------------------
    {
        auto mem_eq = [](const void* a, const void* b, size_t n) { return n == 0 || std::memcmp(a, b, n) == 0; };
        auto systems_bit_identical = [&](const ParticleSystem* a, const ParticleSystem* b) {
            if (a->particles.size() != b->particles.size()) return false;
            if (!mem_eq(a->particles.data(), b->particles.data(), a->particles.size() * sizeof(Particle))) return false;
            if (a->rng.x != b->rng.x || a->rng.y != b->rng.y || a->rng.z != b->rng.z || a->rng.w != b->rng.w)
                return false;
            if (!mem_eq(&a->time, &b->time, sizeof(float)) || !mem_eq(&a->total_time, &b->total_time, sizeof(float)))
                return false;
            if (!mem_eq(&a->rate_accum, &b->rate_accum, sizeof(double)) ||
                !mem_eq(&a->distance_accum, &b->distance_accum, sizeof(double)))
                return false;
            if (a->emitted_total != b->emitted_total || a->burst_cycles_done != b->burst_cycles_done) return false;
            if (a->playing != b->playing || a->emitting != b->emitting || a->has_last_pos != b->has_last_pos ||
                a->has_frame_last_pos != b->has_frame_last_pos)
                return false;
            if (!mem_eq(&a->last_world_pos, &b->last_world_pos, sizeof(Vector3)) ||
                !mem_eq(&a->emitter_velocity, &b->emitter_velocity, sizeof(Vector3)))
                return false;
            if (a->sub_instances.size() != b->sub_instances.size()) return false;
            if (!mem_eq(a->sub_instances.data(), b->sub_instances.data(),
                        a->sub_instances.size() * sizeof(SubInstance)))
                return false;
            return true;
        };

        auto run_prewarm_parity = [&](const char* label, const Vector3& parent_pos, const Quaternion& parent_rot,
                                      const Vector3& parent_scale, const Vector3& local_pos, const Vector3& local_scale,
                                      auto configure) {
            GameObject* p_pre = make_go("prewarm_parent_a", parent_pos);
            p_pre->transform()->local_rotation = parent_rot;
            p_pre->transform()->local_scale = parent_scale;
            GameObject* p_ref = make_go("prewarm_parent_b", parent_pos);
            p_ref->transform()->local_rotation = parent_rot;
            p_ref->transform()->local_scale = parent_scale;

            ParticleSystem* ps_pre = make_system("prewarm_a", local_pos);
            ParticleSystem* ps_ref = make_system("prewarm_b", local_pos);
            ps_pre->game_object->transform()->set_parent(p_pre->transform(), false);
            ps_ref->game_object->transform()->set_parent(p_ref->transform(), false);
            ps_pre->game_object->transform()->local_scale = local_scale;
            ps_ref->game_object->transform()->local_scale = local_scale;

            configure(ps_pre->edit());
            configure(ps_ref->edit());
            ps_pre->edit().main.auto_random_seed = false;
            ps_pre->edit().main.random_seed = 0x13572468u;
            ps_pre->edit().main.looping = true;
            ps_pre->edit().main.prewarm = true;

            ps_ref->edit().main.auto_random_seed = false;
            ps_ref->edit().main.random_seed = 0x13572468u;
            ps_ref->edit().main.looping = true;
            ps_ref->edit().main.prewarm = false;

            const float dur = std::max(ps_ref->cfg().main.duration, 1e-4f);
            const int steps = std::clamp(int(std::ceil(dur * 20)), 1, 200);
            const float d = dur / float(steps);

            // Hoisted prewarm triggered on first step().
            play(ps_pre);
            step(ps_pre, 0.02f);

            // Reference: explicit unhoisted step() loop matching pre-PR prewarm().
            play(ps_ref);
            ps_ref->delay_left = 0;
            for (int i = 0; i < steps; i++) step(ps_ref, d);
            ps_ref->has_last_pos = false;
            ps_ref->has_frame_last_pos = false;
            step(ps_ref, 0.02f);

            bool ok = !ps_pre->particles.empty() && systems_bit_identical(ps_pre, ps_ref);
            // Also step once more after moving the emitter to verify post-prewarm baseline state matches.
            ps_pre->game_object->transform()->local_position = {local_pos.x + 1.5f, local_pos.y - 0.5f, local_pos.z};
            ps_ref->game_object->transform()->local_position = {local_pos.x + 1.5f, local_pos.y - 0.5f, local_pos.z};
            step(ps_pre, 0.02f);
            step(ps_ref, 0.02f);
            ok = ok && systems_bit_identical(ps_pre, ps_ref);
            expect(ok, label);

            for (GameObject* g : {ps_pre->game_object, ps_ref->game_object, p_pre, p_ref}) {
                for (Component* c : g->components) retire_object(c);
                retire_object(g);
            }
            flush_graveyard();
        };

        const Quaternion rot_z30{0.0f, 0.0f, std::sin(0.2617994f), std::cos(0.2617994f)};

        // 1. 200-step ballistic fast path + rotated Cone + bursts + start_delay ignored + Hierarchy scaling.
        run_prewarm_parity(
            "prewarm bit-identical: 200-step ballistic cone + bursts + hierarchy scale",
            {3.0f, -2.0f, 0.5f}, rot_z30, {1.5f, 0.75f, 1.0f}, {1.0f, 2.0f, 0.0f}, {2.0f, 1.0f, 1.0f},
            [](SystemConfig& c) {
                c.main.duration = 10.0f;  // hits 200-step cap
                c.main.scaling_mode = 0;  // Hierarchy
                c.main.simulation_space = 0;  // Local
                c.main.start_delay = MinMaxCurve(2.5f);
                c.main.start_lifetime = MinMaxCurve(1.8f);
                c.main.start_speed = MinMaxCurve(4.0f);
                c.main.start_size = MinMaxCurve(0.6f);
                c.main.gravity_modifier = MinMaxCurve(0.5f);
                c.main.max_particles = 500;
                c.emission.enabled = true;
                c.emission.rate_over_time = MinMaxCurve(35.0f);
                Burst b;
                b.time = 0.5f;
                b.count = MinMaxCurve(8.0f);
                b.cycles = 3;
                b.interval = 1.2f;
                b.probability = 0.8f;
                c.emission.bursts.push_back(b);
                c.shape.enabled = true;
                c.shape.type = kCone;
                c.shape.angle = 35.0f;
                c.shape.radius.value = 1.2f;
                c.shape.radius_thickness = 0.4f;
                c.shape.arc.value = 360.0f;
                c.shape.rotation = {-90.0f, 25.0f, 15.0f};
                c.shape.scale = {1.2f, 0.8f, 1.0f};
                c.shape.position = {0.2f, -0.3f, 0.0f};
                c.rotation.ensure().enabled = true;
                c.rotation.ensure().z = MinMaxCurve(1.25f);
            });

        // 2. World space + Sphere (thickness 0) + max_particles saturation + kTwoColors + size3d + flip_rotation.
        run_prewarm_parity(
            "prewarm bit-identical: world-space sphere + max_particles saturation + random start values",
            {-4.0f, 5.0f, 0.0f}, rot_z30, {1.0f, 1.0f, 1.0f}, {0.5f, -1.0f, 0.0f}, {1.2f, 1.5f, 1.0f},
            [](SystemConfig& c) {
                c.main.duration = 5.0f;
                c.main.simulation_space = 1;  // World
                c.main.scaling_mode = 2;      // Shape
                c.main.max_particles = 40;
                c.main.start_lifetime.mode = kTwoConstants;
                c.main.start_lifetime.min_scalar = 0.8f;
                c.main.start_lifetime.scalar = 2.2f;
                c.main.start_speed.mode = kTwoConstants;
                c.main.start_speed.min_scalar = 1.0f;
                c.main.start_speed.scalar = 3.5f;
                c.main.size3d = true;
                c.main.start_size = MinMaxCurve(0.5f);
                c.main.start_size_y = MinMaxCurve(0.8f);
                c.main.start_size_z = MinMaxCurve(1.0f);
                c.main.start_color.mode = kTwoColors;
                c.main.start_color.min_color = {0.2f, 0.4f, 0.6f, 0.8f};
                c.main.start_color.max_color = {1.0f, 0.9f, 0.3f, 1.0f};
                c.main.flip_rotation = 0.5f;
                c.emission.enabled = true;
                c.emission.rate_over_time = MinMaxCurve(80.0f);
                c.shape.enabled = true;
                c.shape.type = kSphere;
                c.shape.radius.value = 2.0f;
                c.shape.radius_thickness = 0.0f;
                c.shape.align_to_direction = true;
                c.shape.random_direction = 0.3f;
                c.shape.spherical_direction = 0.25f;
                c.shape.random_position = 0.15f;
            });

        // 3. Custom space + Sprite shape + constant orbital/radial/offset/force + inherit_velocity custom velocity.
        {
            GameObject* custom_go = make_go("prewarm_custom_space", {7.0f, -3.0f, 0.0f});
            custom_go->transform()->local_rotation = rot_z30;
            auto* sp_tex = new render::Texture2D();
            sp_tex->width = 64;
            sp_tex->height = 32;
            auto* shape_sp = new render::Sprite();
            shape_sp->texture = sp_tex;
            shape_sp->rect = {0, 0, 64, 32};
            shape_sp->pixels_per_unit = 32.0f;
            shape_sp->pivot_norm = {0.25f, 0.75f};

            run_prewarm_parity(
                "prewarm bit-identical: custom space + sprite shape + constant orbital/radial/force + inherit_vel",
                {1.0f, 1.0f, 0.0f}, Quaternion{0, 0, 0, 1}, {1.0f, 1.0f, 1.0f}, {2.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 1.0f},
                [&](SystemConfig& c) {
                    c.main.duration = 4.0f;
                    c.main.simulation_space = 2;  // Custom
                    c.main.custom_space_id = custom_go->transform()->instance_id;
                    c.main.emitter_velocity_mode = 2;  // Custom
                    c.main.custom_emitter_velocity = {2.0f, -1.0f, 0.0f};
                    c.main.start_lifetime = MinMaxCurve(1.5f);
                    c.main.start_speed = MinMaxCurve(1.5f);
                    c.emission.enabled = true;
                    c.emission.rate_over_time = MinMaxCurve(25.0f);
                    c.shape.enabled = true;
                    c.shape.type = kSprite;
                    c.shape.sprite_id = shape_sp->instance_id;
                    c.shape.rotation = {0.0f, 0.0f, 45.0f};
                    c.inherit_velocity.ensure().enabled = true;
                    c.inherit_velocity.ensure().curve = MinMaxCurve(0.5f);
                    ForceModule& fm = c.force.ensure();
                    fm.enabled = true;
                    fm.world_space = true;
                    fm.x = MinMaxCurve(1.5f);
                    fm.y = MinMaxCurve(-0.5f);
                    VelocityModule& vm = c.velocity.ensure();
                    vm.enabled = true;
                    vm.x = MinMaxCurve(0.5f);
                    vm.orbital_z = MinMaxCurve(2.0f);
                    vm.radial = MinMaxCurve(-1.2f);
                    vm.offset_x = MinMaxCurve(0.3f);
                    vm.speed_modifier = MinMaxCurve(0.8f);
                });

            retire_object(shape_sp);
            retire_object(sp_tex);
            for (Component* c : custom_go->components) retire_object(c);
            retire_object(custom_go);
            flush_graveyard();
        }

        // 4. General dynamic path: curves + 3-octave Noise + scroll_speed + LimitVelocity + RotationBySpeed + curve gravity.
        run_prewarm_parity(
            "prewarm bit-identical: dynamic curves + 3-octave noise + limit_velocity + rbs + curve gravity",
            {0.0f, 0.0f, 0.0f}, Quaternion{0, 0, 0, 1}, {1.0f, 1.0f, 1.0f}, {0.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 1.0f},
            [](SystemConfig& c) {
                c.main.duration = 3.0f;
                c.main.simulation_space = 1;  // World
                c.main.start_lifetime = MinMaxCurve(1.2f);
                c.main.start_speed = MinMaxCurve(5.0f);
                c.main.gravity_modifier.mode = kCurve;
                c.main.gravity_modifier.scalar = 0.6f;
                c.main.gravity_modifier.edit_max_curve() = linear01();
                c.emission.enabled = true;
                c.emission.rate_over_time = MinMaxCurve(30.0f);
                c.shape.enabled = true;
                c.shape.type = kCircle;
                c.shape.radius.value = 1.5f;
                c.shape.radius_thickness = 0.7f;
                c.shape.arc.value = 360.0f;
                c.shape.arc.mode = 1;  // Loop
                VelocityModule& vm = c.velocity.ensure();
                vm.enabled = true;
                vm.radial.mode = kCurve;
                vm.radial.scalar = -2.0f;
                vm.radial.edit_max_curve() = linear01();
                LimitVelocityModule& lm = c.limit_velocity.ensure();
                lm.enabled = true;
                lm.magnitude = MinMaxCurve(2.0f);
                lm.dampen = 0.4f;
                lm.drag = MinMaxCurve(0.25f);
                lm.multiply_drag_by_size = true;
                lm.multiply_drag_by_velocity = true;
                NoiseModule& nm = c.noise.ensure();
                nm.enabled = true;
                nm.separate_axes = true;
                nm.strength = MinMaxCurve(1.5f);
                nm.strength_y.mode = kCurve;
                nm.strength_y.scalar = 2.0f;
                nm.strength_y.edit_max_curve() = linear01();
                nm.frequency = 0.8f;
                nm.octaves = 3;
                nm.scroll_speed = MinMaxCurve(0.5f);
                RotationBySpeedModule& rbs = c.rotation_by_speed.ensure();
                rbs.enabled = true;
                rbs.range = {0.5f, 4.0f};
                rbs.z = MinMaxCurve(3.0f);
            });

        // 5. Birth + Death SubEmitters during prewarm: reuse the same parent/child objects so instance_id matches.
        {
            ParticleSystem* parent = make_system("sub_pre", {2.0f, 3.0f, 0.0f});
            ParticleSystem* child = make_system("sub_child", {0.0f, 0.0f, 0.0f});
            child->game_object->transform()->set_parent(parent->game_object->transform(), false);
            SystemConfig& cc = child->edit();
            cc.main.auto_random_seed = false;
            cc.main.random_seed = 0x99887766u;
            cc.main.simulation_space = 1;
            cc.main.start_lifetime = MinMaxCurve(0.4f);
            cc.main.start_speed = MinMaxCurve(1.0f);
            cc.emission.enabled = true;
            cc.emission.rate_over_time = MinMaxCurve(15.0f);
            Burst cb;
            cb.time = 0.0f;
            cb.count = MinMaxCurve(2.0f);
            cc.emission.bursts.push_back(cb);
            cc.shape.enabled = true;
            cc.shape.type = kCircle;
            cc.shape.radius.value = 0.5f;
            cc.shape.rotation = {0, 0, 30.0f};
            child->reconciled = false;
            reconcile(child);

            SystemConfig& pc = parent->edit();
            pc.main.auto_random_seed = false;
            pc.main.random_seed = 0x11223344u;
            pc.main.duration = 2.0f;
            pc.main.looping = true;
            pc.main.prewarm = true;
            pc.main.start_lifetime = MinMaxCurve(0.5f);
            pc.main.start_speed = MinMaxCurve(2.0f);
            pc.emission.enabled = true;
            pc.emission.rate_over_time = MinMaxCurve(20.0f);
            pc.sub_emitters.ensure().enabled = true;
            SubEmitter sb;
            sb.system_id = child->instance_id;
            sb.type = 0;  // Birth
            sb.properties = 3;
            SubEmitter sd;
            sd.system_id = child->instance_id;
            sd.type = 2;  // Death
            sd.properties = 1;
            pc.sub_emitters.ensure().emitters.push_back(sb);
            pc.sub_emitters.ensure().emitters.push_back(sd);

            // Run 1: hoisted prewarm.
            play(parent);
            step(parent, 0.02f);
            const std::vector<Particle> snap_parent_p = parent->particles;
            const std::vector<Particle> snap_child_p = child->particles;
            const std::vector<SubInstance> snap_child_sub = child->sub_instances;
            const Rand snap_parent_rng = parent->rng;
            const Rand snap_child_rng = child->rng;

            // Reset both systems cleanly and run the unhoisted step-by-step reference.
            stop(parent, 0);
            parent->sub_instances.clear();
            child->particles.clear();
            child->sub_instances.clear();
            sync_nonempty(child);
            child->rng = Rand{};
            child->emitted_total = 0;

            parent->edit().main.prewarm = false;
            const float dur = 2.0f;
            const int steps = std::clamp(int(std::ceil(dur * 20)), 1, 200);
            const float d = dur / float(steps);
            play(parent);
            parent->delay_left = 0;
            for (int i = 0; i < steps; i++) step(parent, d);
            parent->has_last_pos = false;
            parent->has_frame_last_pos = false;
            step(parent, 0.02f);

            const bool ok =
                !snap_parent_p.empty() && !snap_child_p.empty() &&
                snap_parent_p.size() == parent->particles.size() &&
                mem_eq(snap_parent_p.data(), parent->particles.data(), snap_parent_p.size() * sizeof(Particle)) &&
                snap_child_p.size() == child->particles.size() &&
                mem_eq(snap_child_p.data(), child->particles.data(), snap_child_p.size() * sizeof(Particle)) &&
                snap_child_sub.size() == child->sub_instances.size() &&
                mem_eq(snap_child_sub.data(), child->sub_instances.data(),
                       snap_child_sub.size() * sizeof(SubInstance)) &&
                snap_parent_rng.x == parent->rng.x && snap_parent_rng.y == parent->rng.y &&
                snap_parent_rng.z == parent->rng.z && snap_parent_rng.w == parent->rng.w &&
                snap_child_rng.x == child->rng.x && snap_child_rng.y == child->rng.y &&
                snap_child_rng.z == child->rng.z && snap_child_rng.w == child->rng.w;
            expect(ok, "prewarm bit-identical: birth + death sub-emitters match parent and child buffers");

            for (ParticleSystem* s : {child, parent}) {
                GameObject* g = s->game_object;
                for (Component* c : g->components) retire_object(c);
                retire_object(g);
            }
            flush_graveyard();
        }
    }

    // --- Fast-path parity: simple_no_mods step, NoiseModule negative floor, sprite-sheet cache invalidation ---------
    {
        // 1. simple_no_mods non-spawning step matches full path (same RNG progression, accum, and particle positions).
        GameObject* ga = make_go("fast_step_a", {1.5f, -2.5f, 0.0f});
        auto* psa = new ParticleSystem();
        ga->add_component(psa);
        psa->edit().main.auto_random_seed = false;
        psa->edit().main.random_seed = 4242u;
        psa->edit().main.duration = 5.0f;
        psa->edit().main.start_lifetime = MinMaxCurve(2.0f);
        psa->edit().main.start_speed = MinMaxCurve(3.0f);
        psa->edit().emission.rate_over_time = MinMaxCurve(4.0f);  // spawns every ~12.5 steps at dt=0.02

        GameObject* gb = make_go("fast_step_b", {1.5f, -2.5f, 0.0f});
        auto* psb = new ParticleSystem();
        gb->add_component(psb);
        psb->edit() = psa->cfg();
        // Force gb onto the general path via an enabled no-op VelocityModule (linear 0, speed_mod 1).
        psb->edit().velocity.ensure().enabled = true;

        play(psa);
        play(psb);
        for (int i = 0; i < 60; ++i) {
            step(psa, 0.02f);
            step(psb, 0.02f);
        }
        const bool fast_eq =
            psa->particles.size() == psb->particles.size() && !psa->particles.empty() &&
            std::memcmp(psa->particles.data(), psb->particles.data(), psa->particles.size() * sizeof(Particle)) == 0 &&
            psa->rng.x == psb->rng.x && psa->rng.y == psb->rng.y && psa->rng.z == psb->rng.z &&
            psa->rng.w == psb->rng.w && psa->time == psb->time && psa->rate_accum == psb->rate_accum;
        expect(fast_eq, "simple_no_mods step_impl fast path matches general path bit-for-bit across non-spawning steps");

        // 2. NoiseModule fast_floor_i32 on negative, integer, and fractional coordinates.
        GameObject* gn = make_go("noise_neg", {0, 0, 0});
        auto* psn = new ParticleSystem();
        gn->add_component(psn);
        psn->edit().emission.enabled = false;
        NoiseModule& nm = psn->edit().noise.ensure();
        nm.enabled = true;
        nm.frequency = 1.0f;
        nm.octaves = 1;
        nm.strength = MinMaxCurve(2.5f);
        nm.position_amount = MinMaxCurve(1.0f);
        const Vector3 neg_pts[4] = {{-1.0f, -1.0f, 0}, {-0.5f, -2.3f, 0}, {0.0f, -0.001f, 0}, {3.7f, -4.0f, 0}};
        for (const Vector3& pt : neg_pts) {
            Particle p{};
            p.position = pt;
            p.start_lifetime = 5.0f;
            p.lifetime = 5.0f;
            p.start_size = {1, 1, 1};
            psn->particles.push_back(p);
        }
        sync_nonempty(psn);
        step(psn, 0.02f);
        bool noise_ok = psn->particles.size() == 4;
        for (const Particle& p : psn->particles) {
            if (!std::isfinite(p.animated_velocity.x) || !std::isfinite(p.animated_velocity.y) ||
                (p.animated_velocity.x == 0.0f && p.animated_velocity.y == 0.0f))
                noise_ok = false;
        }
        expect(noise_ok, "NoiseModule fast floor evaluates finite non-zero noise across negative and integer coords");

        // 3. TextureSheetModule sprite-sheet cache invalidates on sprite_ids mutation and sprite retirement.
        auto* tex = new render::Texture2D();
        tex->width = 64;
        tex->height = 64;
        auto* sp_wide = new render::Sprite();
        sp_wide->texture = tex;
        sp_wide->rect = {0, 0, 64, 32};  // aspect (1, 0.5)
        sp_wide->pivot_norm = {0.5f, 0.5f};
        auto* sp_tall = new render::Sprite();
        sp_tall->texture = tex;
        sp_tall->rect = {0, 0, 32, 64};  // aspect (0.5, 1)
        sp_tall->pivot_norm = {0.5f, 0.5f};
        GameObject* gs = make_go("sheet_cache", {0, 0, 0});
        auto* pss = new ParticleSystem();
        auto* prs = new ParticleSystemRenderer();
        gs->add_component(pss);
        gs->add_component(prs);
        pss->edit().main.simulation_space = 1;
        TextureSheetModule& ts = pss->edit().texture_sheet.ensure();
        ts.enabled = true;
        ts.mode = 1;
        ts.sprite_ids = {sp_wide->instance_id};
        Particle sp_p{};
        sp_p.position = {0, 0, 0};
        sp_p.start_size = {2.0f, 2.0f, 2.0f};
        sp_p.start_color = 0xffffffffu;
        sp_p.start_lifetime = 5.0f;
        sp_p.lifetime = 4.0f;
        pss->particles.push_back(sp_p);
        sync_nonempty(pss);
        auto* mesh_cache = new render::Mesh();
        bake_mesh(prs, nullptr, 3, mesh_cache);
        std::vector<uint8_t> raw_pos;
        mesh_cache->get_channel(0, gfx::AttribFormat::Float32, 3, raw_pos);
        auto quad_span = [&](float& w, float& h) {
            const auto* v = reinterpret_cast<const Vector3*>(raw_pos.data());
            w = v[2].x - v[0].x;
            h = v[2].y - v[0].y;
        };
        float w1 = 0, h1 = 0, w2 = 0, h2 = 0, w3 = 0, h3 = 0;
        quad_span(w1, h1);
        pss->edit().texture_sheet.ensure().sprite_ids = {sp_tall->instance_id};
        bake_mesh(prs, nullptr, 3, mesh_cache);
        raw_pos.clear();
        mesh_cache->get_channel(0, gfx::AttribFormat::Float32, 3, raw_pos);
        quad_span(w2, h2);
        retire_object(sp_tall);
        bake_mesh(prs, nullptr, 3, mesh_cache);
        raw_pos.clear();
        mesh_cache->get_channel(0, gfx::AttribFormat::Float32, 3, raw_pos);
        quad_span(w3, h3);
        expect(near(w1, 2.0f) && near(h1, 1.0f) && near(w2, 1.0f) && near(h2, 2.0f) && near(w3, 2.0f) && near(h3, 2.0f),
               "TextureSheetModule sprite cache invalidates on sprite_ids edit and sprite retirement");

        for (GameObject* g : {ga, gb, gn, gs}) {
            for (Component* c : g->components) retire_object(c);
            retire_object(g);
        }
        retire_object(mesh_cache);
        retire_object(sp_wide);
        retire_object(tex);
        flush_graveyard();
    }

    // --- Worker jobs (core/job_system.h): the same particles and lists with any worker count --------------------------
    {
        // The earlier tests' systems leave the lists, so each run of the scene starts from the same lists.
        for (Object* o : objects_of_class_raw(ClassID::ParticleSystem)) {
            auto* ps = static_cast<ParticleSystem*>(o);
            if (ps && !ps->is_destroyed() && ps->game_object && !ps->game_object->is_destroyed())
                player::set_active(ps->game_object, false);
        }
        update(0.02f, 0.02f, 0.02f);
        jobs::set_worker_count_for_tests(0);
        const std::vector<uint64_t> one = job_scene_digests(300);
        expect(job_scene_digests(300) == one, "the worker-jobs scene replays (0 workers twice)");
        bool same = true;
        for (int workers : {1, 3}) {
            jobs::set_worker_count_for_tests(workers);
            for (int rep = 0; rep < 3; rep++) same = same && job_scene_digests(300) == one;
        }
        jobs::set_worker_count_for_tests(0);
        expect(same && one.size() == 300, "update() with 1 or 3 workers gives the particles and lists 0 workers give");
        expect(jobs::stats().worker_chunks > 0, "workers stepped some of the systems");
    }

    std::printf("%s (%d failure%s)\n", g_failures ? "FAILED" : "ok", g_failures, g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
