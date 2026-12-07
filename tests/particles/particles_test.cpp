// ParticleSystem simulation against the engine with no managed runtime and no GPU: native GameObjects with a
// ParticleSystem, stepped as the player's PreLateUpdate does.
// - rate over time, bursts (with cycles), max particles, start delay, lifetimes and the end of a non-looping system;
// - Stop (emitting only, or clearing), Clear, Pause, Emit, Simulate, prewarm, the time setter;
// - MinMaxCurve and MinMaxGradient modes, curve evaluation;
// - shapes: circle edge, sphere, hemisphere, box, edge, cone, rectangle, arc;
// - gravity, velocity over lifetime, limit velocity, simulation space local and world, rate over distance;
// - death sub-emitters; Play On Awake and deactivation; deterministic seeding (auto seed and a fixed seed);
// - a stop action is dropped when the system plays again; world-space emission spreads along the emitter's path;
//   birth sub-emitters emit over time along their particle; a death sub-emitter's bursts wait for their time; the
//   start frame is a fraction of the sheet; inherited velocity over sub-stepped frames; gravity random per particle;
//   update() looks only at systems on active GameObjects;
// - BakeMesh: a disabled renderer's quads, in world or local space as the options say.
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
#include "particles/internal.h"
#include "particles/particles.h"
#include "player/player.h"
#include "render/objects.h"
#include "serialize/serialized_file.h"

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

}  // namespace

int main() {
    // --- Parallel worker-job determinism: 32 systems x 30 steps match single-threaded bit-for-bit ----------------
    // Runs first while g_active / g_nonempty contain no leftover systems from earlier tests.
    {
        auto run_batch = [&](int workers) {
            jobs::configure_for_tests(workers);
            reset_auto_seed(0x12345678u);
            std::vector<GameObject*> gos;
            std::vector<ParticleSystem*> pss;
            for (int i = 0; i < 32; i++) {
                GameObject* go = make_go("par_ps");
                go->transform()->local_position = {float(i) * 0.5f, float(i % 5), 0.0f};
                auto* ps = new ParticleSystem();
                go->add_component(ps);
                SystemConfig& c = ps->edit();
                c.main.looping = true;
                c.main.duration = 0.6f;
                c.main.auto_random_seed = false;
                c.main.random_seed = uint32_t(1000 + i * 37);
                c.main.start_lifetime.mode = kTwoConstants;
                c.main.start_lifetime.min_scalar = 0.25f;
                c.main.start_lifetime.scalar = 0.55f;
                c.main.start_speed.mode = kTwoConstants;
                c.main.start_speed.min_scalar = 1.0f;
                c.main.start_speed.scalar = 3.5f;
                c.main.gravity_modifier = MinMaxCurve(0.5f);
                c.main.simulation_space = (i & 1) ? 1 : 0;
                c.emission.rate_over_time = MinMaxCurve(25.0f);
                c.noise.ensure().enabled = (i % 3 == 0);
                c.noise.ensure().strength = MinMaxCurve(0.8f);
                c.noise.ensure().frequency = 1.5f;
                play(ps);
                gos.push_back(go);
                pss.push_back(ps);
            }
            for (int f = 0; f < 30; f++) {
                for (size_t i = 0; i < gos.size(); i++)
                    gos[i]->transform()->local_position.x += 0.05f * float((i & 3) + 1);
                particles::update(0.02f, 0.02f, 0.01f);
            }
            std::vector<uint8_t> bytes;
            auto push_bytes = [&](const void* p, size_t n) {
                const auto* b = static_cast<const uint8_t*>(p);
                bytes.insert(bytes.end(), b, b + n);
            };
            for (ParticleSystem* ps : pss) {
                const size_t cnt = ps->particles.size();
                push_bytes(&cnt, sizeof cnt);
                for (const Particle& pt : ps->particles) {
                    push_bytes(&pt.position, sizeof pt.position);
                    push_bytes(&pt.velocity, sizeof pt.velocity);
                    push_bytes(&pt.lifetime, sizeof pt.lifetime);
                    push_bytes(&pt.seed, sizeof pt.seed);
                    push_bytes(&pt.start_color, sizeof pt.start_color);
                }
            }
            const size_t ne_cnt = nonempty_systems().size();
            push_bytes(&ne_cnt, sizeof ne_cnt);
            for (ParticleSystem* ps : nonempty_systems()) {
                int idx = -1;
                for (size_t i = 0; i < pss.size(); i++)
                    if (pss[i] == ps) idx = int(i);
                push_bytes(&idx, sizeof idx);
            }
            for (ParticleSystem* ps : pss) retire_object(ps);
            for (GameObject* go : gos) retire_object(go);
            flush_graveyard();
            return bytes;
        };
        const std::vector<uint8_t> ref = run_batch(0);
        const std::vector<uint8_t> par1 = run_batch(1);
        const std::vector<uint8_t> par4 = run_batch(4);
        jobs::configure_for_tests(-1);
        expect(!ref.empty() && ref == par1 && ref == par4,
               "parallel particles::update (1 and 4 workers) is bit-for-bit identical to single-threaded");
    }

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
        expect(ps->particle_count() >= 9 && ps->particle_count() <= 11, "prewarm fills a looping system at Play");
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

        const std::filesystem::path tmp_dir =
            std::filesystem::temp_directory_path() / "radical_particles_gradient_default_test";
        std::error_code ec;
        std::filesystem::remove_all(tmp_dir, ec);
        std::filesystem::create_directories(tmp_dir, ec);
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
        std::filesystem::remove_all(tmp_dir, ec);
    }

    std::printf("%s (%d failure%s)\n", g_failures ? "FAILED" : "ok", g_failures, g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
