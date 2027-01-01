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
// - BakeMesh: a disabled renderer's quads, in world or local space as the options say; Mesh render mode's mesh per
//   particle.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <tuple>
#include <vector>

#include "animation/animation.h"
#include "animation/objects.h"
#include "assets/assets.h"
#include "bindings/marshal.h"
#include "core/frame_workers.h"
#include "core/gradient.h"
#include "core/object.h"
#include "gfx/device.h"
#include "particles/internal.h"
#include "particles/particles.h"
#include "physics2d/physics2d.h"
#include "player/active.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/geometry_pool.h"
#include "render/material.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/shader.h"
#include "render/sprite.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "serialize/asset_db.h"
#include "serialize/serialized_file.h"
#include "test_assert.h"
#include "test_runner.h"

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

void test_direct_arrays() {
    using Obj = Il2CppObject*;
    auto simulate = test::test_icall<void (*)(Obj, float, bool, bool, bool)>(
        "UnityEngine.ParticleSystem::Simulate(System.Single,System.Boolean,System.Boolean,System.Boolean)");
    auto read = test::test_icall<int32_t (*)(Obj, Il2CppArray*, int32_t, int32_t)>(
        "UnityEngine.ParticleSystem::GetParticles(UnityEngine.ParticleSystem/Particle[],System.Int32,System.Int32)");
    auto write = test::test_icall<void (*)(Obj, Il2CppArray*, int32_t, int32_t)>(
        "UnityEngine.ParticleSystem::SetParticles(UnityEngine.ParticleSystem/Particle[],System.Int32,System.Int32)");
    auto seed = test::test_icall<uint32_t (*)(Obj)>("UnityEngine.ParticleSystem::get_randomSeed()");
    auto set_seed = test::test_icall<void (*)(Obj, uint32_t)>("UnityEngine.ParticleSystem::set_randomSeed(System.UInt32)");
    auto automatic = test::test_icall<bool (*)(Obj)>("UnityEngine.ParticleSystem::get_useAutoRandomSeed()");
    auto set_auto = test::test_icall<void (*)(Obj, bool)>("UnityEngine.ParticleSystem::set_useAutoRandomSeed(System.Boolean)");
    auto limit = test::test_icall<int32_t (*)(Obj*)>(
        "UnityEngine.ParticleSystem/MainModule::get_maxParticles_Injected(UnityEngine.ParticleSystem/MainModule&)");
    auto set_limit = test::test_icall<void (*)(Obj*, int32_t)>(
        "UnityEngine.ParticleSystem/MainModule::set_maxParticles_Injected(UnityEngine.ParticleSystem/MainModule&,System.Int32)");
    if (!(simulate && read && write && seed && set_seed && automatic && set_auto && limit && set_limit)) {
        expect(false, "Unity 2020 managed particle array calls registered");
        return;
    }

    auto* ps = make_system("particle array");
    intptr_t cached = reinterpret_cast<intptr_t>(ps);
    auto* self = reinterpret_cast<Obj>(&cached);
    set_limit(&self, 4);
    set_auto(self, true);
    set_seed(self, 12345);
    expect(limit(&self) == 4 && seed(self) == 12345 && !automatic(self), "manual seed disables automatic seeding");
    simulate(self, 0.25f, false, true, false);
    expect(ps->paused && near(ps->time, 0.25f), "direct simulation advances and pauses");

    // Unity 2020 Particle has eight Vector3s, Color32 and two seeds before the lifetimes.
    struct Record {
        Vector3 position, other[7];
        uint32_t color, seed, parent;
        float remaining, lifetime;
        uint32_t tail[4];
    };
    static_assert(sizeof(Record) == 132);
    Record records[3]{};
    for (int i = 0; i < 3; ++i) {
        records[i].position.x = float(i + 1);
        records[i].seed = 110u + i;
        records[i].lifetime = records[i].remaining = 5;
    }
    struct Array { void* data; uint32_t length; } array{records, 3};
    auto* a = reinterpret_cast<Il2CppArray*>(&array);
    auto old_data = il2cpp::il2cpp_array_data_ptr;
    auto old_length = il2cpp::il2cpp_array_length;
    il2cpp::il2cpp_array_data_ptr = [](Il2CppArray* p) { return reinterpret_cast<Array*>(p)->data; };
    il2cpp::il2cpp_array_length = [](Il2CppArray* p) { return reinterpret_cast<Array*>(p)->length; };
    write(self, a, 6, 0);
    expect_count(ps, 3, "write is bounded by the managed array");
    expect(read(self, a, 1, 1) == 1 && records[0].position.x == 2 && records[0].seed == 111 &&
           records[2].position.x == 3, "live offset reads into the beginning of the array");
    records[0].position.x = 7;
    write(self, a, 1, 1);
    expect(read(self, a, -1, 0) == 2 && records[0].position.x == 1 && records[1].position.x == 7,
           "partial write preserves prefix and replaces tail");
    write(self, a, 0, 0);
    expect_count(ps, 0, "zero-size write clears particles");
    il2cpp::il2cpp_array_data_ptr = old_data;
    il2cpp::il2cpp_array_length = old_length;
}

void test_direct_playback() {
    using Control = void (*)(Il2CppObject*, bool);
    using Flag = bool (*)(Il2CppObject*);
    const auto start = test::test_icall<Control>("UnityEngine.ParticleSystem::Play(System.Boolean)");
    const auto pause = test::test_icall<Control>("UnityEngine.ParticleSystem::Pause(System.Boolean)");
    const auto clear = test::test_icall<Control>("UnityEngine.ParticleSystem::Clear(System.Boolean)");
    const auto stop = test::test_icall<void (*)(Il2CppObject*, bool, int32_t)>(
        "UnityEngine.ParticleSystem::Stop(System.Boolean,UnityEngine.ParticleSystemStopBehavior)");
    const auto alive = test::test_icall<bool (*)(Il2CppObject*, bool)>("UnityEngine.ParticleSystem::IsAlive(System.Boolean)");
    const auto playing = test::test_icall<Flag>("UnityEngine.ParticleSystem::get_isPlaying()");
    const auto emitting = test::test_icall<Flag>("UnityEngine.ParticleSystem::get_isEmitting()");
    const auto paused = test::test_icall<Flag>("UnityEngine.ParticleSystem::get_isPaused()");
    const auto stopped = test::test_icall<Flag>("UnityEngine.ParticleSystem::get_isStopped()");
    const auto count = test::test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.ParticleSystem::get_particleCount()");
    const auto time = test::test_icall<float (*)(Il2CppObject*)>("UnityEngine.ParticleSystem::get_time()");
    const auto seek = test::test_icall<void (*)(Il2CppObject*, float)>("UnityEngine.ParticleSystem::set_time(System.Single)");
    const auto awake = test::test_icall<bool (*)(Il2CppObject**)>(
        "UnityEngine.ParticleSystem/MainModule::get_playOnAwake_Injected(UnityEngine.ParticleSystem/MainModule&)");
    const auto set_awake = test::test_icall<void (*)(Il2CppObject**, bool)>(
        "UnityEngine.ParticleSystem/MainModule::set_playOnAwake_Injected(UnityEngine.ParticleSystem/MainModule&,System.Boolean)");
    const auto space = test::test_icall<int32_t (*)(Il2CppObject**)>(
        "UnityEngine.ParticleSystem/MainModule::get_simulationSpace_Injected(UnityEngine.ParticleSystem/MainModule&)");
    const auto set_space = test::test_icall<void (*)(Il2CppObject**, int32_t)>(
        "UnityEngine.ParticleSystem/MainModule::set_simulationSpace_Injected(UnityEngine.ParticleSystem/MainModule&,UnityEngine.ParticleSystemSimulationSpace)");
    if (!(start && pause && clear && stop && alive && playing && emitting && paused && stopped && count && time &&
          seek && awake && set_awake && space && set_space)) {
        expect(false, "Unity 2020 playback and main module registrations");
        return;
    }

    auto* root = make_system("direct");
    auto* child = make_system("child");
    player::set_parent(child->game_object->transform(), root->game_object->transform(), false);
    // Without managed::init the wrapper's cached pointer is at offset zero. MainModule holds the wrapper.
    intptr_t cached = reinterpret_cast<intptr_t>(root);
    auto* self = reinterpret_cast<Il2CppObject*>(&cached);
    set_awake(&self, true);
    set_space(&self, 1);
    expect(awake(&self) && root->cfg().main.play_on_awake && space(&self) == 1 &&
               root->cfg().main.simulation_space == 1 && !child->cfg().main.play_on_awake,
           "Unity 2020: ref MainModule updates the wrapped system");
    set_awake(&self, false);
    start(self, false);
    seek(self, 1.25f);
    expect(playing(self) && emitting(self) && !child->playing && time(self) == 1.25f && root->time == 1.25f,
           "Unity 2020: Play(false) and time use the managed receiver");
    pause(self, false);
    expect(paused(self) && !playing(self) && alive(self, false), "Unity 2020: paused system stays alive");
    start(self, true);
    emit(root, 2);
    emit(child, 1);
    expect(playing(self) && child->playing && count(self) == 2, "Unity 2020: Play(true) also starts children");
    stop(self, true, 1);
    clear(self, false);
    expect(count(self) == 0 && !alive(self, false) && alive(self, true) && child->particle_count() == 1,
           "Unity 2020: Clear(false) leaves a live child visible to IsAlive(true)");
    clear(self, true);
    expect(!alive(self, true) && child->particle_count() == 0, "Unity 2020: Clear(true) reaches children");
    stop(self, true, 0);
    expect(stopped(self) && !child->playing, "Unity 2020: Stop reaches both systems");

    cached = 0;
    start(self, true);
    set_awake(&self, true);
    expect(!alive(self, true) && !awake(&self) && space(&self) == 0 && !root->cfg().main.play_on_awake,
           "Unity 2020: detached wrappers read defaults and ignore writes");
}

}  // namespace

RADICAL_TEST_MAIN() {
    // Pending mutex fast-path (run before other tests create detached/unattached systems):
    // pre-reconciled systems still drain from g_pending via g_pending_nonempty, steady-state frames skip
    // locking g_pending_mutex, and systems created afterwards still reconcile and trigger Play On Awake.
    {
        GameObject* go1 = make_go("pending_prerec");
        auto* ps1 = new ParticleSystem();
        go1->add_component(ps1);
        ps1->edit().main.play_on_awake = true;
        reconcile(ps1);  // decrements g_pending_unreconciled to 0 while ps1->pending is still true
        expect(ps1->pending && !ps1->pending_unreconciled && !has_unreconciled(),
               "pre-reconciled system has pending=true and unreconciled=0");
        update(0.016f, 0.016f, 0.05f);  // must still drain g_pending via g_pending_nonempty
        expect(!ps1->pending && !has_unreconciled(), "update() drains pre-reconciled system from g_pending");
        update(0.016f, 0.016f, 0.05f);  // steady-state frame takes lock-free g_pending_nonempty==false path

        // Creating a fresh system afterwards must still be discovered and started by update().
        GameObject* go2 = make_go("pending_after_fast");
        auto* ps2 = new ParticleSystem();
        go2->add_component(ps2);
        ps2->edit().main.play_on_awake = true;
        expect(has_unreconciled() && !ps2->reconciled, "newly created system after steady-state frame is pending");
        update(0.016f, 0.016f, 0.05f);
        expect(ps2->reconciled && ps2->playing && !ps2->pending && !has_unreconciled(),
               "update() reconciles and starts system created after lock-free steady-state frames");
        player::set_active(go1, false);
        player::set_active(go2, false);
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
        play(ps);
        step(ps, 0.02f);
        expect_count(ps, 120, "Play with live particles schedules the initial burst again");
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
        ParticleSystem* ps = make_system("replay");
        auto& c = ps->edit();
        c.main.auto_random_seed = false;
        c.main.random_seed = 12345;
        c.emission.rate_over_time = MinMaxCurve(10.0f);
        constexpr float dt = 1.0f / 64.0f;
        play(ps);
        run(ps, 11 * dt, dt);
        expect_count(ps, 1, "one live particle before replay");
        const uint32_t first = ps->particles.empty() ? 0 : ps->particles.front().seed;
        play(ps);
        expect(ps->time == 0 && ps->particle_count() == 1, "Play rewinds a live emitter without clearing it");
        run(ps, 2 * dt, dt);
        expect_count(ps, 2, "Play with live particles preserves the partial emission interval");
        set_time(ps, 0);
        clear(ps);
        play(ps);
        run(ps, 6 * dt, dt);
        expect_count(ps, 0, "Play after Clear restarts the emission interval");
        step(ps, dt);
        expect(ps->particle_count() == 1 && ps->particles.front().seed == first,
               "Play after Clear restarts the fixed seed sequence");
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

    test_direct_playback();
    test_direct_arrays();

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
        // Same-named roots share a seed identity. Reading the second in Awake must leave the first update
        // to start both in creation order. A clone can also change its hierarchy before the first Play.
        auto sample = [&](ParticleSystem* ps) {
            expect(!ps->particles.empty(), "Awake: system emitted");
            return std::make_tuple(ps->seed_identity, ps->particles.empty() ? 0u : ps->particles.front().seed,
                                   dump(ps));
        };
        auto awake_pair = [&](auto before_update) {
            reset_auto_seed(83);
            auto make = [&]() {
                auto* ps = new ParticleSystem();
                make_go("Twin")->add_component(ps);
                random_sphere(ps->edit());
                ps->edit().shape.radius.value = 1;
                ps->edit().emission.rate_over_time = MinMaxCurve(100.0f);
                return ps;
            };
            auto* a = make();
            auto* b = make();
            before_update(reinterpret_cast<intptr_t>(b));
            update(0.02f, 0.02f, 0.03f);
            auto result = std::make_pair(sample(a), sample(b));
            drop({a->game_object, b->game_object});
            return result;
        };
        // An active clone runs Awake before its caller parents it. SetParent starts it at the pooled path,
        // and a later reactivation uses that same identity with the next play index.
        auto pooled_clone = [&](auto awake) {
            reset_auto_seed(83);
            auto* source = make_system("Source");
            random_sphere(source->edit());
            source->edit().shape.radius.value = 1;
            source->edit().main.play_on_awake = true;
            source->edit().emission.rate_over_time = MinMaxCurve(100.0f);
            auto* pool = make_go("Pool");
            auto* go = make_go("Source(Clone)");
            auto* clone = static_cast<ParticleSystem*>(clone_component(source));
            go->add_component(clone);
            awake(reinterpret_cast<intptr_t>(clone));
            expect(!clone->seed_identity, "Awake: no seed identity before parenting");
            player::set_parent(go->transform(), pool->transform(), false);
            expect(clone->playing && clone->seed_identity, "SetParent starts the active clone");
            update(0.02f, 0.02f, 0.03f);
            auto first = sample(clone);
            player::set_active(go, false);
            player::set_active(go, true);
            update(0.02f, 0.02f, 0.03f);
            auto result = std::make_pair(first, sample(clone));
            drop({go, pool, source->game_object});
            return result;
        };
        auto no_read = [](intptr_t) {};
        const auto untouched = awake_pair(no_read);
        const auto parented = pooled_clone(no_read);
        expect(std::get<0>(parented.first) == std::get<0>(parented.second) &&
                   std::get<1>(parented.first) != std::get<1>(parented.second),
               "Reactivation keeps the clone identity and advances the seed");
        expect(untouched.first != untouched.second, "Awake: same-named roots get distinct streams");
        using ModuleFlag = bool (*)(Il2CppObject**);
        for (const char* name : {"UnityEngine.ParticleSystem/TextureSheetAnimationModule::get_enabled()",
                                 "UnityEngine.ParticleSystem/MainModule::get_playOnAwake()",
                                 "UnityEngine.ParticleSystem/EmissionModule::get_enabled()",
                                 "UnityEngine.ParticleSystem/ShapeModule::get_enabled()"}) {
            const auto get = test::test_icall<ModuleFlag>(name);
            auto read = [&](intptr_t self) {
                // Module's only field is a wrapper. Without managed::init its cached pointer is at offset zero.
                auto* wrapper = reinterpret_cast<Il2CppObject*>(&self);
                get(&wrapper);
            };
            expect(get && awake_pair(read) == untouched, name);
            expect(get && pooled_clone(read) == parented, "Awake: module read preserves both pooled plays");
        }
        for (const char* name : {"UnityEngine.ParticleSystem::get_useAutoRandomSeed_Injected(System.IntPtr)",
                                 "UnityEngine.ParticleSystem::get_isPlaying_Injected(System.IntPtr)",
                                 "UnityEngine.ParticleSystem::get_isEmitting_Injected(System.IntPtr)",
                                 "UnityEngine.ParticleSystem::get_isStopped_Injected(System.IntPtr)",
                                 "UnityEngine.ParticleSystem::get_isPaused_Injected(System.IntPtr)"}) {
            const auto get = test::test_icall<bool (*)(intptr_t)>(name);
            expect(get && awake_pair(get) == untouched && pooled_clone(get) == parented, name);
        }
        const auto seed = test::test_icall<uint32_t (*)(intptr_t)>(
            "UnityEngine.ParticleSystem::get_randomSeed_Injected(System.IntPtr)");
        expect(seed && awake_pair(seed) == untouched, "Awake: randomSeed preserves both streams");
        const auto alive = test::test_icall<bool (*)(intptr_t, bool)>(
            "UnityEngine.ParticleSystem::IsAlive_Injected(System.IntPtr,System.Boolean)");
        auto read_alive = [&](intptr_t self) {
            expect(alive(self, false) && alive(self, true), "Awake: pending Play On Awake is alive");
        };
        expect(alive && awake_pair(read_alive) == untouched && pooled_clone(read_alive) == parented,
               "Awake: IsAlive preserves both streams and the pooled identity");
        // Query the pending flags directly, including a child that has never been reconciled.
        using Flag = bool (*)(intptr_t);
        const auto playing = test::test_icall<Flag>("UnityEngine.ParticleSystem::get_isPlaying_Injected(System.IntPtr)");
        const auto emitting = test::test_icall<Flag>("UnityEngine.ParticleSystem::get_isEmitting_Injected(System.IntPtr)");
        const auto stopped = test::test_icall<Flag>("UnityEngine.ParticleSystem::get_isStopped_Injected(System.IntPtr)");
        const auto paused = test::test_icall<Flag>("UnityEngine.ParticleSystem::get_isPaused_Injected(System.IntPtr)");
        auto check_flags = [&](ParticleSystem* ps, bool pending, bool with_children, const char* label) {
            const auto self = reinterpret_cast<intptr_t>(ps);
            expect(playing && emitting && stopped && paused && alive &&
                       playing(self) == pending && emitting(self) == pending && stopped(self) == !pending &&
                       !paused(self) && alive(self, false) == pending && alive(self, true) == with_children,
                   label);
        };
        auto* parent = make_go("Parent");
        auto* child = make_go("Child");
        auto* inactive = make_go("Inactive");
        player::set_parent(child->transform(), parent->transform(), false);
        player::set_active(inactive, false);
        auto pending_system = [](GameObject* go, bool play) {
            auto* ps = new ParticleSystem();
            go->add_component(ps);
            ps->edit().main.play_on_awake = play;
            return ps;
        };
        auto* root_ps = pending_system(parent, false);
        auto* child_ps = pending_system(child, true);
        auto* inactive_ps = pending_system(inactive, true);
        check_flags(nullptr, false, false, "Awake: null system is stopped");
        check_flags(inactive_ps, false, false, "Awake: inactive system is stopped");
        check_flags(root_ps, false, true, "Awake: stopped parent sees a pending child only with children");
        check_flags(child_ps, true, true, "Awake: active pending system reports playing and emitting");
        expect(!root_ps->reconciled && !child_ps->reconciled && !inactive_ps->reconciled &&
                   !root_ps->seed_identity && !child_ps->seed_identity && !inactive_ps->seed_identity,
               "Awake: playback queries leave the entire hierarchy untouched");
        retire_object(inactive_ps);
        check_flags(inactive_ps, false, false, "Awake: retired system is stopped");
        drop({child, parent, inactive});
        const auto reversed = std::make_pair(untouched.second, untouched.first);
        const auto start = test::test_icall<void (*)(intptr_t, bool)>(
            "UnityEngine.ParticleSystem::Play_Injected(System.IntPtr,System.Boolean)");
        expect(start && awake_pair([&](intptr_t self) { start(self, false); }) == reversed,
               "Awake: explicitly playing the second system first still reverses the streams");
        const auto set = test::test_icall<void (*)(Il2CppObject**, bool)>(
            "UnityEngine.ParticleSystem/MainModule::set_playOnAwake(System.Boolean)");
        expect(set && awake_pair([&](intptr_t self) {
            auto* wrapper = reinterpret_cast<Il2CppObject*>(&self);
            set(&wrapper, false);
        }) == reversed, "Awake: a setter still reconciles before changing the configuration");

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
        // Mesh render mode: the renderer's mesh per particle in the billboard's basis, a vertex at x = 0.5 where the
        // billboard's right edge is (here 2 units, so 1 unit right of the particle), its UVs as they are (no sheet).
        // A quad cropped to u 0.4..0.6, v 0.5..1, as Rubinite's Switch build gives its flames.
        {
            auto* quad = new render::Mesh();
            const Vector3 qp[4] = {{-0.1f, 0, 0}, {0.1f, 0, 0}, {-0.1f, 0.5f, 0}, {0.1f, 0.5f, 0}};
            const Vector2 quv[4] = {{0.4f, 0.5f}, {0.6f, 0.5f}, {0.4f, 1}, {0.6f, 1}};
            const uint32_t qi[6] = {0, 2, 1, 2, 3, 1};
            quad->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(qp), 4, true);
            quad->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(quv), 4);
            quad->set_indices(-1, 0, qi, 6, true, 0);
            r->render_mode = 4;
            r->mesh_id = 0;
            bake_mesh(r, nullptr, 3, mesh);
            expect(mesh->vertex_count() == 0, "BakeMesh in Mesh mode without a mesh: an empty mesh");
            r->mesh_id = quad->instance_id;
            emit(ps, 1);
            ps->particles[1].position = {1, 0, 0};
            bake_mesh(r, nullptr, 3, mesh);
            v = positions();
            std::vector<uint8_t> raw_uv;
            mesh->get_channel(4, gfx::AttribFormat::Float32, 2, raw_uv);
            std::vector<Vector2> uvs(raw_uv.size() / sizeof(Vector2));
            if (!uvs.empty()) std::memcpy(uvs.data(), raw_uv.data(), raw_uv.size());
            mesh->get_indices(0, false, idx);
            expect(v.size() == 8 && idx.size() == 12 && idx[6] == 4 && idx[7] == 6 && idx[11] == 5,
                   "BakeMesh in Mesh mode: the mesh's vertices and triangles once per particle");
            expect(v.size() == 8 && near(v[0].x, 9.8f) && near(v[0].y, 0) && near(v[3].x, 10.2f) && near(v[3].y, 1) &&
                       near(v[4].x, 10.8f) && near(v[7].x, 11.2f),
                   "BakeMesh in Mesh mode: vertex x 0.1 lands 0.2 units out for a 2-unit particle, y 0.5 one unit up");
            expect(uvs.size() == 8 && near(uvs[0].x, 0.4f) && near(uvs[0].y, 0.5f) && near(uvs[3].x, 0.6f) &&
                       near(uvs[3].y, 1.0f),
                   "BakeMesh in Mesh mode: the mesh's UVs");
            ps->particles.resize(1);
            r->mesh_id = 0;
        }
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
            p.rotation = {0.0f, 0.0f, rot};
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

        // Enabling an LDR ColorModule keeps compact 24-byte UNorm8 vertices; HDR (> 1.0) selects 36-byte Float32.
        system_of(r2)->edit().color.ensure().enabled = true;
        system_of(r2)->edit().color.ensure().gradient.mode = kColor;
        system_of(r2)->edit().color.ensure().gradient.max_color = {0.5f, 0.75f, 1.0f, 0.5f};
        dev.draw_calls = 0;
        dev.draw_strides.clear();
        dev.draw_color_formats.clear();
        render::render_camera_scene_components(cam, 1001);
        expect(dev.draw_calls == 1 && dev.draw_strides[0] == 24u &&
                   dev.draw_color_formats[0] == gfx::AttribFormat::UNorm8,
               "LDR ColorModule active in batch keeps compact 24B UNorm8 color stream");
        system_of(r2)->edit().color.ensure().gradient.max_color = {2.0f, 1.0f, 1.0f, 1.0f};
        dev.draw_calls = 0;
        dev.draw_strides.clear();
        dev.draw_color_formats.clear();
        render::render_camera_scene_components(cam, 10010);
        expect(dev.draw_calls == 1 && dev.draw_strides[0] == 36u &&
                   dev.draw_color_formats[0] == gfx::AttribFormat::Float32,
               "HDR ColorModule active in batch uses exact 36B Float32 color stream");
        system_of(r2)->edit().color.ensure().gradient.max_color = {1.0f, 1.0f, 1.0f, 1.0f};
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
        sp_tall->rect = {0, 0, 32, 64};  // Unity normalizes Sprites mode by first sprite's width: aspect (1, 2)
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
        expect(near(w1, 2.0f) && near(h1, 1.0f) && near(w2, 2.0f) && near(h2, 4.0f) && near(w3, 2.0f) && near(h3, 2.0f),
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

    // --- Same-frame multi-camera particle geometry cache ------------------------------------------------------------
    {
        struct McMockBuffer final : gfx::Buffer {
            std::vector<uint8_t> data;
            int* live_counter = nullptr;
            ~McMockBuffer() override {
                if (live_counter) --(*live_counter);
            }
        };
        struct RecordedDraw {
            gfx::Buffer* vb = nullptr;
            uint32_t vb_off = 0;
            uint32_t stride = 0;
            gfx::AttribFormat color_fmt = gfx::AttribFormat::Float32;
            gfx::Buffer* ib = nullptr;
            uint32_t first_index = 0;
            uint32_t index_count = 0;
            std::vector<uint8_t> vert_bytes;
            std::vector<uint16_t> indices;
        };
        struct McMockDevice final : gfx::Device {
            int vertex_writes = 0;
            int index_writes = 0;
            int static_index_creates = 0;
            int live_static_index_buffers = 0;
            bool fail_static_index_create = false;
            std::vector<RecordedDraw> draws;

            std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& d, const void*, size_t) override {
                auto t = std::make_unique<gfx::Texture>();
                t->desc = d;
                return t;
            }
            void update_texture(gfx::Texture*, int, const void*, size_t) override {}
            void generate_mips(gfx::Texture*) override {}
            std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind kind, size_t size, const void* data,
                                                       gfx::BufferUsage usage) override {
                if (kind == gfx::BufferKind::Index && usage == gfx::BufferUsage::Static && data != nullptr &&
                    fail_static_index_create)
                    return nullptr;
                auto b = std::make_unique<McMockBuffer>();
                b->kind = kind;
                b->usage = usage;
                b->size = (std::max<size_t>(size, 16) + 15) & ~size_t(15);
                b->data.assign(b->size, 0);
                if (data && size) std::memcpy(b->data.data(), data, size);
                if (kind == gfx::BufferKind::Index && usage == gfx::BufferUsage::Static && data != nullptr) {
                    ++static_index_creates;
                    ++live_static_index_buffers;
                    b->live_counter = &live_static_index_buffers;
                }
                return b;
            }
            bool update_buffer(gfx::Buffer* buf, const void* data, size_t size) override {
                if (!buf || !data || !size || size > buf->size) return false;
                std::memcpy(static_cast<McMockBuffer*>(buf)->data.data(), data, size);
                return true;
            }
            bool write_buffer(gfx::Buffer* buf, size_t offset, const void* data, size_t size) override {
                if (!buf || !data || !size || offset >= buf->size || size > buf->size - offset) return false;
                if (buf->kind == gfx::BufferKind::Index) index_writes++;
                else vertex_writes++;
                std::memcpy(static_cast<McMockBuffer*>(buf)->data.data() + offset, data, size);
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
            void target_size(int& w, int& h) const override { w = 128; h = 128; }
            void set_viewport(const gfx::Viewport&) override {}
            void set_scissor(const gfx::Viewport&) override {}
            void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
            void set_constants(gfx::Stage, int, const void*, size_t) override {}
            void set_texture(gfx::Stage, int, gfx::Texture*) override {}
            void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
            void draw(const gfx::DrawCall& call) override {
                RecordedDraw rd;
                if (call.stream_count > 0) {
                    rd.vb = call.streams[0].buffer;
                    rd.vb_off = call.streams[0].offset;
                    rd.stride = call.streams[0].stride;
                }
                for (int i = 0; i < call.attrib_count; ++i) {
                    if (call.attribs[i].semantic == gfx::Semantic::Color) rd.color_fmt = call.attribs[i].format;
                }
                rd.ib = call.index_buffer;
                rd.first_index = call.first_index;
                rd.index_count = call.index_count;
                if (rd.ib && rd.index_count > 0 && !call.index32) {
                    const auto* mb = static_cast<const McMockBuffer*>(rd.ib);
                    const size_t ib_byte_off = size_t(rd.first_index) * sizeof(uint16_t);
                    const size_t ib_bytes = size_t(rd.index_count) * sizeof(uint16_t);
                    if (ib_byte_off + ib_bytes <= mb->data.size()) {
                        rd.indices.resize(rd.index_count);
                        std::memcpy(rd.indices.data(), mb->data.data() + ib_byte_off, ib_bytes);
                    }
                }
                if (rd.vb && rd.stride > 0 && rd.index_count > 0) {
                    const auto* mb = static_cast<const McMockBuffer*>(rd.vb);
                    size_t verts = (rd.index_count / 6u) * 4u;
                    if (!rd.indices.empty()) {
                        uint16_t max_ix = 0;
                        for (uint16_t ix : rd.indices) max_ix = std::max(max_ix, ix);
                        verts = size_t(max_ix) + 1u;
                    }
                    const size_t bytes = verts * rd.stride;
                    if (rd.vb_off + bytes <= mb->data.size()) {
                        rd.vert_bytes.assign(mb->data.data() + rd.vb_off, mb->data.data() + rd.vb_off + bytes);
                    }
                }
                draws.push_back(std::move(rd));
            }
            void backbuffer_size(int& w, int& h) const override { w = 128; h = 128; }
            void resize(int, int) override {}
            void present(int) override {}
            bool pump_events() override { return true; }
            bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
            void copy_texture(gfx::Texture*, gfx::Texture*) override {}
        };

        McMockDevice dev;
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
        auto* mat = new render::Material();
        mat->shader = sh;

        auto make_cam = [&](const char* name, Vector3 pos, bool ortho, float ortho_size, uint32_t mask = 0xffffffffu) {
            GameObject* g = make_go(name, pos);
            auto* c = new Camera();
            c->orthographic = ortho;
            c->orthographic_size = ortho_size;
            c->field_of_view = 60.0f;
            c->culling_mask = mask;
            g->add_component(c);
            return std::pair<GameObject*, Camera*>{g, c};
        };

        auto [cam1_go, cam1] = make_cam("mc_cam1", {0, 0, -10}, true, 10.0f);
        auto [cam2_go, cam2] = make_cam("mc_cam2", {0, 0, -10}, true, 10.0f);

        auto make_p = [](Vector3 pos, float size, Vector3 vel = {1, 0, 0}, uint32_t seed = 42u) {
            Particle p{};
            p.position = pos;
            p.velocity = vel;
            p.start_size = {size, size, size};
            p.start_color = 0xffcc8844u;
            p.start_lifetime = 5.0f;
            p.lifetime = 3.0f;
            p.seed = seed;
            return p;
        };

        auto make_ps_r = [&](const char* name, int count, int order, int layer = 0, int sim_space = 1) {
            GameObject* g = make_go(name, {0, 0, 0});
            g->layer = layer;
            auto* ps = new ParticleSystem();
            auto* pr = new ParticleSystemRenderer();
            g->add_component(ps);
            g->add_component(pr);
            ps->edit().main.simulation_space = sim_space;
            ps->edit().main.play_on_awake = false;
            ps->edit().emission.rate_over_time = MinMaxCurve(0.0f);
            ps->edit().shape.enabled = false;
            reconcile(ps);
            pr->set_shared_material(0, mat);
            pr->sorting_order = order;
            pr->max_particle_size = 0.5f;
            pr->min_particle_size = 0.0f;
            for (int i = 0; i < count; ++i) ps->particles.push_back(make_p({float(i) * 0.5f, 0.25f, 0.0f}, 1.0f, {1, 0, 0}, uint32_t(i + 1)));
            sync_nonempty(ps);
            return std::tuple<GameObject*, ParticleSystem*, ParticleSystemRenderer*>{g, ps, pr};
        };

        auto [go_a, ps_a, pr_a] = make_ps_r("mc_a", 6, 1, 0, 0);  // Local space
        // Isolate standalone draws with a custom property block first (tests draw_renderer path directly).
        pr_a->edit_property_block().set_float(render::property_id("_McSolo"), 1.0f);

        // 1. Same-frame reuse across two cameras with identical basis (ParticleVert24).
        render::end_transient_ring_frame_for_test();
        reset_multicam_cache_stats();
        dev.draws.clear();
        dev.vertex_writes = 0;
        render::render_camera_scene(cam1);
        const int vw_after_c1 = dev.vertex_writes;
        render::render_camera_scene(cam2);
        const MulticamCacheStats st1 = multicam_cache_stats();
        expect(dev.draws.size() == 2 && vw_after_c1 == 1 && dev.vertex_writes == 1 &&
                   dev.draws[0].vb == dev.draws[1].vb && dev.draws[0].vb_off == dev.draws[1].vb_off &&
                   dev.draws[0].stride == 24u && dev.draws[1].stride == 24u &&
                   dev.draws[0].vert_bytes == dev.draws[1].vert_bytes && st1.misses == 1 && st1.hits == 1 &&
                   st1.quads_saved == 6u,
               "multicam cache reuses ParticleVert24 GPU span across 2 cameras with 0 extra vertex writes");

        // 2. Float32 ParticleVert (HDR ColorModule enabled) also reuses GPU span across cameras.
        ps_a->edit().color.ensure().enabled = true;
        ps_a->edit().color.ensure().gradient.mode = kColor;
        ps_a->edit().color.ensure().gradient.max_color = {2.0f, 1.0f, 1.0f, 1.0f};
        dev.draws.clear();
        dev.vertex_writes = 0;
        render::render_camera_scene(cam1);
        render::render_camera_scene(cam2);
        expect(dev.draws.size() == 2 && dev.vertex_writes == 1 && dev.draws[0].stride == 36u &&
                   dev.draws[0].color_fmt == gfx::AttribFormat::Float32 && dev.draws[0].vb == dev.draws[1].vb &&
                   dev.draws[0].vb_off == dev.draws[1].vb_off,
               "multicam cache reuses 36B Float32 ParticleVert GPU span across 2 cameras");
        ps_a->edit().color.ensure().gradient.max_color = {1.0f, 1.0f, 1.0f, 1.0f};
        ps_a->edit().color.ensure().enabled = false;

        // 3. New frame boundary invalidates the cache.
        render::render_camera_scene(cam1);
        const int vw_before_frame = dev.vertex_writes;
        render::end_transient_ring_frame_for_test();
        render::render_camera_scene(cam2);
        expect(dev.vertex_writes == vw_before_frame + 1,
               "multicam cache invalidates on new frame (end_transient_ring_frame)");

        // 4. Particle mutations invalidate: step/simulate, emit, sync_nonempty (SetParticles), clear.
        render::render_camera_scene(cam1);
        int vw = dev.vertex_writes;
        step(ps_a, 0.02f);
        render::render_camera_scene(cam2);
        expect(dev.vertex_writes == vw + 1, "multicam cache invalidates after step()");

        vw = dev.vertex_writes;
        emit(ps_a, 2);
        render::render_camera_scene(cam1);
        expect(dev.vertex_writes == vw + 1, "multicam cache invalidates after emit()");

        vw = dev.vertex_writes;
        ps_a->particles[0].position.x += 1.0f;
        sync_nonempty(ps_a);
        render::render_camera_scene(cam2);
        expect(dev.vertex_writes == vw + 1, "multicam cache invalidates after SetParticles/sync_nonempty()");

        vw = dev.vertex_writes;
        simulate(ps_a, 0.04f, false, true);
        render::render_camera_scene(cam1);
        expect(dev.vertex_writes == vw + 1, "multicam cache invalidates after simulate()");

        clear(ps_a);
        dev.draws.clear();
        render::render_camera_scene(cam2);
        expect(dev.draws.empty(), "multicam cache draws nothing after clear()");
        for (int i = 0; i < 6; ++i) ps_a->particles.push_back(make_p({float(i) * 0.5f, 0.25f, 0.0f}, 1.0f, {2, 1, 0}, uint32_t(i + 10)));
        sync_nonempty(ps_a);

        // 5. Transform move: local-space invalidates; world-space with Shape scaling still hits.
        render::render_camera_scene(cam1);
        vw = dev.vertex_writes;
        go_a->transform()->set_local_position({3.0f, 0.0f, 0.0f});
        render::render_camera_scene(cam2);
        expect(dev.vertex_writes == vw + 1, "multicam cache invalidates when local-space emitter transform moves");

        ps_a->edit().main.simulation_space = 1;  // World space
        ps_a->edit().main.scaling_mode = 2;      // Shape scaling (render scale is fixed {1,1,1})
        render::render_camera_scene(cam1);
        vw = dev.vertex_writes;
        go_a->transform()->set_local_position({9.0f, 4.0f, 0.0f});
        render::render_camera_scene(cam2);
        expect(dev.vertex_writes == vw,
               "multicam cache hits when world-space emitter moves without affecting particle render frame");
        ps_a->edit().main.scaling_mode = 1;

        // 6. Camera position change: ortho View billboard hits, ByDistance / Depth / perspective Facing invalidate.
        cam2_go->transform()->set_local_position({5.0f, -3.0f, -20.0f});
        render::render_camera_scene(cam1);
        vw = dev.vertex_writes;
        render::render_camera_scene(cam2);
        expect(dev.vertex_writes == vw, "ortho View billboard hits cache even when camera position differs");

        pr_a->sort_mode = 1;  // ByDistance
        render::render_camera_scene(cam1);
        vw = dev.vertex_writes;
        render::render_camera_scene(cam2);
        expect(dev.vertex_writes == vw + 1, "ByDistance sort invalidates when camera position differs");

        pr_a->sort_mode = 4;  // Depth
        render::render_camera_scene(cam1);
        vw = dev.vertex_writes;
        render::render_camera_scene(cam2);
        expect(dev.vertex_writes == vw + 1, "Depth sort invalidates when camera position differs");
        pr_a->sort_mode = 0;

        // Perspective Facing invalidates on camera position change.
        cam1->orthographic = false;
        cam2->orthographic = false;
        pr_a->render_alignment = 3;  // Facing
        pr_a->max_particle_size = 0.0f;
        render::render_camera_scene(cam1);
        vw = dev.vertex_writes;
        render::render_camera_scene(cam2);
        expect(dev.vertex_writes == vw + 1, "perspective Facing alignment invalidates when camera position differs");
        pr_a->render_alignment = 0;
        pr_a->max_particle_size = 0.5f;

        // Perspective max_particle_size invalidates on FOV or position change.
        cam2_go->transform()->set_local_position(cam1_go->transform()->local_position);
        cam2->field_of_view = 90.0f;
        render::render_camera_scene(cam1);
        vw = dev.vertex_writes;
        render::render_camera_scene(cam2);
        expect(dev.vertex_writes == vw + 1, "perspective min/max particle size invalidates on FOV change");
        cam2->field_of_view = cam1->field_of_view;
        cam2->orthographic = true;
        render::render_camera_scene(cam1);
        vw = dev.vertex_writes;
        render::render_camera_scene(cam2);
        expect(dev.vertex_writes == vw + 1, "ortho vs perspective switch invalidates when max_particle_size > 0");
        cam1->orthographic = true;

        // Ortho min/max particle size: different ortho_size hits when unclamped, invalidates when clamped.
        cam1->orthographic_size = 10.0f;  // ortho_hi = 10.0, particle size = 1.0 (unclamped)
        cam2->orthographic_size = 8.0f;   // ortho_hi = 8.0, particle size = 1.0 (still unclamped)
        render::render_camera_scene(cam1);
        vw = dev.vertex_writes;
        render::render_camera_scene(cam2);
        expect(dev.vertex_writes == vw,
               "ortho cameras with different ortho_size still hit cache when no particle is clamped");
        cam2->orthographic_size = 0.5f;  // ortho_hi = 0.5 < 1.0 -> must clamp!
        render::render_camera_scene(cam1);
        vw = dev.vertex_writes;
        render::render_camera_scene(cam2);
        expect(dev.vertex_writes == vw + 1,
               "ortho camera with smaller ortho_size invalidates cache when particles would be clamped");
        cam2->orthographic_size = 10.0f;

        // 7. Camera rotation change: View billboard invalidates; World-aligned hits; Stretched checks forward/up.
        cam2_go->transform()->local_rotation = {0.0f, 0.0f, 0.70710678f, 0.70710678f};  // 90 deg around Z
        cam2_go->transform()->mark_transform_changed();
        render::render_camera_scene(cam1);
        vw = dev.vertex_writes;
        render::render_camera_scene(cam2);
        expect(dev.vertex_writes == vw + 1, "View billboard invalidates on camera rotation change");

        pr_a->render_alignment = 1;  // World aligned
        render::render_camera_scene(cam1);
        vw = dev.vertex_writes;
        render::render_camera_scene(cam2);
        expect(dev.vertex_writes == vw, "World-aligned billboard hits cache despite camera rotation change");
        pr_a->render_alignment = 0;

        pr_a->render_mode = 1;  // Stretched billboard
        cam2_go->transform()->local_rotation = {0.0f, 0.70710678f, 0.0f, 0.70710678f};  // 90 deg around Y (changes forward)
        cam2_go->transform()->mark_transform_changed();
        render::render_camera_scene(cam1);
        vw = dev.vertex_writes;
        render::render_camera_scene(cam2);
        expect(dev.vertex_writes == vw + 1, "Stretched billboard invalidates when camera forward changes");
        cam2_go->transform()->local_rotation = {0, 0, 0, 1};
        cam2_go->transform()->mark_transform_changed();
        render::render_camera_scene(cam1);
        vw = dev.vertex_writes;
        cam2_go->transform()->set_local_position({12.0f, -4.0f, -30.0f});
        render::render_camera_scene(cam2);
        expect(dev.vertex_writes == vw, "Stretched billboard hits cache when camera position changes but basis matches");
        cam2_go->transform()->set_local_position({0, 0, -10});
        pr_a->render_mode = 0;

        // 8. Renderer property changes invalidate (flip, pivot, render_mode, velocity_scale, length_scale).
        render::render_camera_scene(cam1);
        vw = dev.vertex_writes;
        pr_a->pivot = {0.25f, 0.0f, 0.0f};
        render::render_camera_scene(cam2);
        expect(dev.vertex_writes == vw + 1, "renderer pivot change invalidates cache");

        vw = dev.vertex_writes;
        pr_a->flip = {1.0f, 0.0f, 0.0f};
        render::render_camera_scene(cam1);
        expect(dev.vertex_writes == vw + 1, "renderer flip change invalidates cache");

        vw = dev.vertex_writes;
        pr_a->render_mode = 2;  // HorizontalBillboard
        render::render_camera_scene(cam2);
        expect(dev.vertex_writes == vw + 1, "renderer render_mode change invalidates cache");
        pr_a->render_mode = 0;
        pr_a->pivot = {0, 0, 0};
        pr_a->flip = {0, 0, 0};

        // 9. Transient ring overflow/recreation (epoch change) invalidates safely.
        render::render_camera_scene(cam1);
        vw = dev.vertex_writes;
        const uint64_t vb_ep_before = render::transient_ring_epoch(gfx::BufferKind::Vertex);
        {
            std::vector<uint8_t> big(1024 * 1024, 0);
            gfx::Buffer* tmp_b = nullptr;
            uint32_t tmp_off = 0;
            for (int k = 0; k < 6 && render::transient_ring_epoch(gfx::BufferKind::Vertex) == vb_ep_before; ++k) {
                render::upload_transient_bytes(gfx::BufferKind::Vertex, big.data(), big.size(), tmp_b, tmp_off);
            }
        }
        const uint64_t vb_ep_after = render::transient_ring_epoch(gfx::BufferKind::Vertex);
        const int vw_after_overflow = dev.vertex_writes;
        render::render_camera_scene(cam2);
        expect(vb_ep_after > vb_ep_before && dev.vertex_writes == vw_after_overflow + 1,
               "transient vertex ring overflow bumps epoch and invalidates particle cache");

        // 10. Mesh render mode (render_mode == 4): cached static IB reuse across cameras & frames,
        //     growth, invalidation on mesh revision, fallback transient IB ring wrap, and LDR/HDR vert formats.
        auto* pmesh = new render::Mesh();
        const Vector3 tri_pos[3] = {{-0.5f, -0.5f, 0}, {0.5f, -0.5f, 0}, {0.0f, 0.5f, 0}};
        const Vector2 tri_uv[3] = {{0, 0}, {1, 0}, {0.5f, 1}};
        const uint32_t tri_idx[3] = {0, 1, 2};
        pmesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(tri_pos), 3, true);
        pmesh->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(tri_uv), 3, true);
        pmesh->set_indices(-1, 0, tri_idx, 3, true, 0);
        pr_a->render_mode = 4;
        pr_a->mesh_id = pmesh->instance_id;
        render::end_transient_ring_frame_for_test();
        reset_multicam_cache_stats();
        dev.draws.clear();
        dev.vertex_writes = 0;
        dev.index_writes = 0;
        dev.static_index_creates = 0;
        render::render_camera_scene(cam1);
        const int mesh_vw1 = dev.vertex_writes;
        const int mesh_iw1 = dev.index_writes;
        const int mesh_sib1 = dev.static_index_creates;
        render::render_camera_scene(cam2);
        const MulticamCacheStats st_mesh = multicam_cache_stats();
        bool mesh_idx_ok = dev.draws.size() == 2 && dev.draws[0].indices.size() == 18u;
        for (size_t k = 0; mesh_idx_ok && k < 18u; ++k) {
            if (dev.draws[0].indices[k] != uint16_t(k)) mesh_idx_ok = false;
        }
        expect(mesh_idx_ok && mesh_vw1 == 1 && mesh_iw1 == 0 && mesh_sib1 == 1 && dev.vertex_writes == 1 &&
                   dev.index_writes == 0 && dev.static_index_creates == 1 && dev.live_static_index_buffers == 1 &&
                   dev.draws[0].vb == dev.draws[1].vb && dev.draws[0].vb_off == dev.draws[1].vb_off &&
                   dev.draws[0].ib == dev.draws[1].ib && dev.draws[0].first_index == 0u &&
                   dev.draws[1].first_index == 0u && dev.draws[0].index_count == 18u &&
                   st_mesh.hits == 1 && st_mesh.mesh_particles_saved == 6u,
               "Mesh render mode uses cached static IB (0 transient IB writes) and reuses VB+IB across 2 cameras");

        // Across frame boundary: static IB is still reused with 0 new static IB creates and 0 transient IB writes.
        gfx::Buffer* cached_mesh_ib = dev.draws[0].ib;
        render::end_transient_ring_frame_for_test();
        render::render_camera_scene(cam1);
        expect(dev.vertex_writes == 2 && dev.index_writes == 0 && dev.static_index_creates == 1 &&
                   dev.draws.back().ib == cached_mesh_ib && dev.draws.back().first_index == 0u &&
                   dev.draws.back().index_count == 18u,
               "Mesh render mode reuses cached static IB across frames with 0 IB allocations or ring writes");

        // Growing particle count past initial capacity (16 -> 32 -> 64) grows the cached static IB cleanly.
        {
            const std::vector<Particle> saved_particles = ps_a->particles;
            ps_a->particles.clear();
            for (int i = 0; i < 40; ++i)
                ps_a->particles.push_back(make_p({float(i) * 0.1f, 0, 0}, 1.0f, {1, 0, 0}, uint32_t(i + 200)));
            sync_nonempty(ps_a);
            render::end_transient_ring_frame_for_test();
            dev.draws.clear();
            render::render_camera_scene(cam1);
            bool grown_idx_ok = dev.draws.size() == 1 && dev.draws[0].indices.size() == 120u;
            for (size_t k = 0; grown_idx_ok && k < 120u; ++k) {
                if (dev.draws[0].indices[k] != uint16_t(k)) grown_idx_ok = false;
            }
            gfx::Buffer* grown_ib = dev.draws.empty() ? nullptr : dev.draws[0].ib;
            // Subsequent frame with 30 particles (<= 64 cap) reuses grown static IB without reallocating.
            ps_a->particles.resize(30);
            sync_nonempty(ps_a);
            render::end_transient_ring_frame_for_test();
            render::render_camera_scene(cam1);
            expect(grown_idx_ok && dev.static_index_creates == 2 && dev.live_static_index_buffers == 1 &&
                       dev.index_writes == 0 && dev.draws.size() == 2 && dev.draws[1].ib == grown_ib &&
                       dev.draws[1].index_count == 90u,
                   "Mesh cached static IB grows cleanly on larger particle counts and releases previous buffer");
            ps_a->particles = saved_particles;
            sync_nonempty(ps_a);
        }

        // LDR ColorOverLifetime (fade-out & RGB gradient) + ColorBySpeed on Mesh render mode use ParticleVert24
        // and produce accurate packed UNorm8 vertex colors; HDR stops upgrade to Float32 ParticleVert while
        // keeping the same cached static IB.
        {
            const int sib_before_col = dev.static_index_creates;
            auto& cm = ps_a->edit().color.ensure();
            cm.enabled = true;
            cm.gradient.mode = kGradient;
            Gradient& g = cm.gradient.edit_max_gradient();
            g.color_count = 2;
            g.colors[0] = {1.0f, 1.0f, 1.0f, 1.0f};
            g.colors[1] = {1.0f, 1.0f, 1.0f, 1.0f};
            g.color_times[0] = 0.0f;
            g.color_times[1] = 1.0f;
            g.alpha_count = 2;
            g.alphas[0] = 1.0f;
            g.alphas[1] = 0.0f;
            g.alpha_times[0] = 0.0f;
            g.alpha_times[1] = 1.0f;
            // Each particle has start_lifetime=5, lifetime=3 -> t = 0.4 -> alpha multiplier = 0.6.
            // start_color = 0xffcc8844 (R=0x44, G=0x88, B=0xcc, A=0xff -> 255 * 0.6 = 153 = 0x99).
            render::end_transient_ring_frame_for_test();
            dev.draws.clear();
            render::render_camera_scene(cam1);
            uint32_t col_u8_fade = 0;
            if (!dev.draws.empty() && dev.draws[0].vert_bytes.size() >= 24u) {
                std::memcpy(&col_u8_fade, dev.draws[0].vert_bytes.data() + 12u, sizeof(uint32_t));
            }
            expect(dev.draws.size() == 1 && dev.draws[0].stride == 24u &&
                       dev.draws[0].color_fmt == gfx::AttribFormat::UNorm8 && col_u8_fade == 0x99cc8844u &&
                       dev.static_index_creates == sib_before_col && dev.index_writes == 0,
                   "Mesh particles with LDR white-RGB alpha-fade ColorOverLifetime use ParticleVert24 with exact packed color");

            // Non-white LDR RGB ColorOverLifetime gradient (R=0.5, G=0.5, B=0.5 at t=0.4) -> R=0x22, G=0x44, B=0x66, A=0x99.
            g.colors[0] = {0.5f, 0.5f, 0.5f, 1.0f};
            g.colors[1] = {0.5f, 0.5f, 0.5f, 1.0f};
            render::end_transient_ring_frame_for_test();
            dev.draws.clear();
            render::render_camera_scene(cam1);
            uint32_t col_u8_rgb = 0;
            if (!dev.draws.empty() && dev.draws[0].vert_bytes.size() >= 24u) {
                std::memcpy(&col_u8_rgb, dev.draws[0].vert_bytes.data() + 12u, sizeof(uint32_t));
            }
            expect(dev.draws.size() == 1 && dev.draws[0].stride == 24u &&
                       dev.draws[0].color_fmt == gfx::AttribFormat::UNorm8 && col_u8_rgb == 0x99664422u &&
                       dev.static_index_creates == sib_before_col && dev.index_writes == 0,
                   "Mesh particles with LDR RGB ColorOverLifetime use ParticleVert24 with accurate modulated UNorm8 color");

            // HDR ColorOverLifetime stop (> 1.0) switches to 36B Float32 ParticleVert and preserves HDR values.
            g.colors[0] = {3.0f, 1.0f, 1.0f, 1.0f};
            g.colors[1] = {3.0f, 1.0f, 1.0f, 1.0f};
            render::end_transient_ring_frame_for_test();
            dev.draws.clear();
            render::render_camera_scene(cam1);
            Color col_hdr{};
            if (!dev.draws.empty() && dev.draws[0].vert_bytes.size() >= 36u) {
                std::memcpy(&col_hdr, dev.draws[0].vert_bytes.data() + 12u, sizeof(Color));
            }
            expect(dev.draws.size() == 1 && dev.draws[0].stride == 36u &&
                       dev.draws[0].color_fmt == gfx::AttribFormat::Float32 &&
                       near(col_hdr.r, (float(0x44) / 255.0f) * 3.0f, 1e-3f) &&
                       near(col_hdr.a, 0.6f, 1e-3f) && dev.static_index_creates == sib_before_col &&
                       dev.index_writes == 0,
                   "Mesh particles with HDR ColorOverLifetime use Float32 ParticleVert and reuse cached static IB");
            ps_a->edit().color.ensure().enabled = false;
        }

        // Mesh revision change invalidates multicam cache and rebuilds cached static IB (releasing previous one).
        render::end_transient_ring_frame_for_test();
        render::render_camera_scene(cam1);
        const int vw_before_rev = dev.vertex_writes;
        const int sib_before_rev = dev.static_index_creates;
        const Vector3 tri_pos2[3] = {{-1.0f, -1.0f, 0}, {1.0f, -1.0f, 0}, {0.0f, 1.0f, 0}};
        pmesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(tri_pos2), 3, true);
        render::render_camera_scene(cam2);
        expect(dev.vertex_writes == vw_before_rev + 1 && dev.static_index_creates == sib_before_rev + 1 &&
                   dev.live_static_index_buffers == 1 && dev.index_writes == 0,
               "Mesh render mode invalidates cache and rebuilds static IB when Mesh revision changes");

        // Unrelated transient index ring overflow does NOT invalidate Mesh cache when backed by static IB.
        {
            const uint64_t ib_ep_before = render::transient_ring_epoch(gfx::BufferKind::Index);
            std::vector<uint8_t> big_ib(512 * 1024, 0);
            gfx::Buffer* tmp_b = nullptr;
            uint32_t tmp_off = 0;
            for (int k = 0; k < 4 && render::transient_ring_epoch(gfx::BufferKind::Index) == ib_ep_before; ++k) {
                render::upload_transient_bytes(gfx::BufferKind::Index, big_ib.data(), big_ib.size(), tmp_b, tmp_off);
            }
            const uint64_t ib_ep_after = render::transient_ring_epoch(gfx::BufferKind::Index);
            const int vw_before_ib_recheck = dev.vertex_writes;
            render::render_camera_scene(cam1);
            expect(ib_ep_after > ib_ep_before && dev.vertex_writes == vw_before_ib_recheck,
                   "unrelated transient index ring overflow does not invalidate static-IB Mesh cache");
        }

        // Static IB allocation failure falls back to transient IB, and transient IB overflow then invalidates cache.
        {
            auto* pmesh_fb = new render::Mesh();
            pmesh_fb->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(tri_pos2), 3, true);
            pmesh_fb->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(tri_uv), 3, true);
            pmesh_fb->set_indices(-1, 0, tri_idx, 3, true, 0);
            pr_a->mesh_id = pmesh_fb->instance_id;
            dev.fail_static_index_create = true;
            render::end_transient_ring_frame_for_test();
            const int iw_before_fb = dev.index_writes;
            render::render_camera_scene(cam1);
            const int iw_after_fb = dev.index_writes;
            const uint64_t ib_ep_before = render::transient_ring_epoch(gfx::BufferKind::Index);
            std::vector<uint8_t> big_ib(512 * 1024, 0);
            gfx::Buffer* tmp_b = nullptr;
            uint32_t tmp_off = 0;
            for (int k = 0; k < 4 && render::transient_ring_epoch(gfx::BufferKind::Index) == ib_ep_before; ++k) {
                render::upload_transient_bytes(gfx::BufferKind::Index, big_ib.data(), big_ib.size(), tmp_b, tmp_off);
            }
            const int vw_before_fb_ovf = dev.vertex_writes;
            render::render_camera_scene(cam2);
            dev.fail_static_index_create = false;
            expect(iw_after_fb == iw_before_fb + 1 && dev.vertex_writes == vw_before_fb_ovf + 1,
                   "transient IB fallback works on static create failure and invalidates on IB ring overflow");
            retire_object(pmesh_fb);
            pr_a->mesh_id = pmesh->instance_id;
        }

        // Retiring a Mesh releases its cached static GPU index buffer immediately with zero leaks.
        {
            auto* pmesh_tmp = new render::Mesh();
            pmesh_tmp->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(tri_pos2), 3, true);
            pmesh_tmp->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(tri_uv), 3, true);
            pmesh_tmp->set_indices(-1, 0, tri_idx, 3, true, 0);
            pr_a->mesh_id = pmesh_tmp->instance_id;
            render::end_transient_ring_frame_for_test();
            render::render_camera_scene(cam1);
            const int live_with_tmp = dev.live_static_index_buffers;
            retire_object(pmesh_tmp);
            expect(live_with_tmp == 2 && dev.live_static_index_buffers == 1,
                   "retiring a Mesh releases its cached MeshTemplate static GPU index buffer immediately");
            pr_a->mesh_id = pmesh->instance_id;
        }

        // 11. Batched draws: exact batch reuse, batch->single sub-span reuse, and large cached renderer inside batch.
        pr_a->render_mode = 0;
        pr_a->mesh_id = 0;
        pr_a->clear_property_block();
        auto [go_b, ps_b, pr_b] = make_ps_r("mc_b", 8, 2, 1, 1);   // layer 1
        auto [go_c, ps_c, pr_c] = make_ps_r("mc_c", 10, 3, 0, 1);  // layer 0
        render::end_transient_ring_frame_for_test();
        reset_multicam_cache_stats();
        dev.draws.clear();
        dev.vertex_writes = 0;
        render::render_camera_scene(cam1);  // draws batch [a, b, c] = 24 quads
        const int b_vw1 = dev.vertex_writes;
        render::render_camera_scene(cam2);  // identical batch [a, b, c] -> 1 draw, 0 uploads!
        const MulticamCacheStats st_batch = multicam_cache_stats();
        expect(dev.draws.size() == 2 && b_vw1 == 1 && dev.vertex_writes == 1 &&
                   dev.draws[0].index_count == 144u && dev.draws[1].index_count == 144u &&
                   dev.draws[0].vb == dev.draws[1].vb && dev.draws[0].vb_off == dev.draws[1].vb_off &&
                   st_batch.batch_hits == 1 && st_batch.hits == 3 && st_batch.quads_saved == 24u,
               "draw_renderer_batch reuses contiguous GPU span across 2 cameras in 1 draw call with 0 uploads");

        // Batch -> single sub-span reuse: cam2 only sees layer 1 (pr_b alone via draw_renderer).
        cam2->culling_mask = 1u << 1;
        dev.draws.clear();
        render::render_camera_scene(cam2);
        expect(dev.draws.size() == 1 && dev.vertex_writes == 1 && dev.draws[0].index_count == 48u,
               "single draw_renderer reuses sub-span uploaded by earlier draw_renderer_batch with 0 uploads");
        cam2->culling_mask = 0xffffffffu;

        // Single (large >=32 quads) -> mixed batch: LightMaskCamera draws layer-1 large renderer alone, then Main Camera
        // draws [pr_a, pr_b, pr_c] -> pr_b reuses its GPU span while preserving exact draw order [a, b, c].
        for (int i = 0; i < 40; ++i) ps_b->particles.push_back(make_p({float(i) * 0.1f, 0, 0}, 1.0f, {1, 0, 0}, uint32_t(i + 100)));
        sync_nonempty(ps_b);  // now 48 quads
        render::end_transient_ring_frame_for_test();
        reset_multicam_cache_stats();
        cam1->culling_mask = 1u << 1;  // only pr_b (48 quads)
        cam2->culling_mask = 0xffffffffu;  // [pr_a (6), pr_b (48), pr_c (10)]
        dev.draws.clear();
        dev.vertex_writes = 0;
        render::render_camera_scene(cam1);
        const int solo_vw = dev.vertex_writes;
        gfx::Buffer* solo_vb = dev.draws[0].vb;
        const uint32_t solo_vb_off = dev.draws[0].vb_off;
        render::render_camera_scene(cam2);
        const MulticamCacheStats st_mixed = multicam_cache_stats();
        expect(solo_vw == 1 && dev.draws.size() == 4 && dev.draws[1].index_count == 36u &&
                   dev.draws[2].index_count == 288u && dev.draws[2].vb == solo_vb &&
                   dev.draws[2].vb_off == solo_vb_off && dev.draws[3].index_count == 60u &&
                   st_mixed.hits == 1 && st_mixed.quads_saved == 48u,
               "large cached renderer inside mixed batch reuses GPU span in exact draw order");

        // 12. Unrelated texture_state_generation bumps between cameras do NOT falsely invalidate either plain
        // systems or Sprites-mode TextureSheetModule systems whose resolved sprite frames are unchanged;
        // actually changing/retiring the referenced sprite DOES invalidate.
        {
            auto* stex = new render::Texture2D();
            stex->width = 64;
            stex->height = 64;
            auto* sp1 = new render::Sprite();
            sp1->texture = stex;
            sp1->rect = {0, 0, 64, 32};
            sp1->pivot_norm = {0.5f, 0.5f};
            auto* sp2 = new render::Sprite();
            sp2->texture = stex;
            sp2->rect = {0, 0, 32, 64};
            sp2->pivot_norm = {0.5f, 0.5f};
            TextureSheetModule& ts = ps_a->edit().texture_sheet.ensure();
            ts.enabled = true;
            ts.mode = 1;
            ts.sprite_ids = {sp1->instance_id};
            cam1->culling_mask = 1u << 0;
            cam2->culling_mask = 1u << 0;
            pr_a->edit_property_block().set_float(render::property_id("_McSheet"), 1.0f);
            render::end_transient_ring_frame_for_test();
            dev.vertex_writes = 0;
            render::render_camera_scene(cam1);
            const int vw_s1 = dev.vertex_writes;
            render::bump_texture_state_generation();  // unrelated texture/RT creation between cameras
            render::render_camera_scene(cam2);
            expect(dev.vertex_writes == vw_s1,
                   "unrelated texture_state_generation bump does not falsely invalidate Sprites-mode sheet cache");
            ps_a->edit().texture_sheet.ensure().sprite_ids = {sp2->instance_id};
            render::render_camera_scene(cam2);
            expect(dev.vertex_writes == vw_s1 + 1,
                   "changing Sprites-mode TextureSheetModule sprite_ids invalidates cache");
            retire_object(sp2);
            render::render_camera_scene(cam1);
            expect(dev.vertex_writes == vw_s1 + 2,
                   "retiring a referenced Sprites-mode TextureSheetModule sprite invalidates cache");
            ps_a->edit().texture_sheet.ensure().enabled = false;
            pr_a->clear_property_block();
            retire_object(sp1);
            retire_object(stex);
        }

        // --- Per-particle frustum culling (world/local, stretched, edge-straddling, sorted, mesh, multicam) --------
        {
            set_particle_frustum_cull_for_test(1);
            cam1->orthographic = true;
            cam1->orthographic_size = 5.0f;
            cam1->aspect = 1.0f;  // world x,y in [-5, 5], z in [-9.7, 90]
            cam1->near_clip = 0.3f;
            cam1->far_clip = 100.0f;
            cam1_go->transform()->set_local_position({0, 0, -10});
            cam1_go->transform()->local_rotation = {0, 0, 0, 1};
            cam1_go->transform()->mark_transform_changed();
            cam1->culling_mask = 1u << 2;

            cam2->orthographic = true;
            cam2->orthographic_size = 5.0f;
            cam2->aspect = 1.0f;  // world x in [15, 25], y in [-5, 5]
            cam2->near_clip = 0.3f;
            cam2->far_clip = 100.0f;
            cam2_go->transform()->set_local_position({20, 0, -10});  // world x in [15, 25]
            cam2_go->transform()->local_rotation = {0, 0, 0, 1};
            cam2_go->transform()->mark_transform_changed();
            cam2->culling_mask = 1u << 2;

            auto [go_fc, ps_fc, pr_fc] = make_ps_r("fc_world", 0, 1, 2, 1);  // layer 2, World space
            pr_fc->max_particle_size = 0.0f;
            pr_fc->min_particle_size = 0.0f;
            pr_fc->edit_property_block().set_float(render::property_id("_FcSolo"), 1.0f);

            // 1. World-space culling: 2 inside, 1 edge-straddling (center at x=5.3, size=1.0 -> reaches 4.8 <= 5.0),
            //    1 rotated edge-straddling (center at x=5.6, size=1.0, pivot=(0.25,0) -> reaches 4.85),
            //    and 3 far outside (x=-20, x=20, x=21).
            ps_fc->particles.clear();
            ps_fc->particles.push_back(make_p({0.0f, 0.0f, 0.0f}, 1.0f, {0, 0, 0}, 1));    // inside cam1
            ps_fc->particles.push_back(make_p({-4.0f, 2.0f, 0.0f}, 1.0f, {0, 0, 0}, 2));   // inside cam1
            ps_fc->particles.push_back(make_p({5.3f, 0.0f, 0.0f}, 1.0f, {0, 0, 0}, 3));    // straddles cam1 right edge
            Particle p_rot = make_p({5.6f, 0.0f, 0.0f}, 1.0f, {0, 0, 0}, 4);
            p_rot.rotation = {0.0f, 0.0f, 0.78539816f};  // 45 deg
            ps_fc->particles.push_back(p_rot);                                             // straddles with 45 deg rot
            ps_fc->particles.push_back(make_p({-20.0f, 0.0f, 0.0f}, 1.0f, {0, 0, 0}, 5));  // outside both
            ps_fc->particles.push_back(make_p({20.0f, 0.0f, 0.0f}, 1.0f, {0, 0, 0}, 6));   // inside cam2 only
            ps_fc->particles.push_back(make_p({21.0f, 1.0f, 0.0f}, 1.0f, {0, 0, 0}, 7));   // inside cam2 only
            sync_nonempty(ps_fc);

            render::end_transient_ring_frame_for_test();
            reset_particle_cull_stats();
            reset_multicam_cache_stats();
            dev.draws.clear();
            dev.vertex_writes = 0;
            render::render_camera_scene(cam1);
            const ParticleCullStats cs1 = particle_cull_stats();
            expect(dev.draws.size() == 1 && dev.draws[0].index_count == 24u && cs1.tested == 7u && cs1.culled == 3u,
                   "world-space per-particle cull keeps inside + edge-straddling particles and drops far off-screen");

            // 2. Multi-camera cache interaction: cam1 culled particles, so cam2 (shifted frustum) MUST miss cache
            //    and draw cam2's own 2 visible particles instead of reusing cam1's culled buffer!
            render::render_camera_scene(cam2);
            const MulticamCacheStats mcs_diff = multicam_cache_stats();
            expect(dev.draws.size() == 2 && dev.draws[1].index_count == 12u && dev.vertex_writes == 2 &&
                       mcs_diff.hits == 0 && mcs_diff.misses == 2,
                   "multicam cache misses when cached geometry was culled for a different camera frustum");

            // Same frustum as cam2 still hits the cache with 0 extra vertex writes even when culled_any == true!
            cam1_go->transform()->set_local_position({20, 0, -10});
            render::render_camera_scene(cam1);
            const MulticamCacheStats mcs_same = multicam_cache_stats();
            expect(dev.draws.size() == 3 && dev.draws[2].index_count == 12u && dev.vertex_writes == 2 &&
                       mcs_same.hits == 1,
                   "multicam cache still hits when a second camera has the exact same frustum as the culled entry");
            cam1_go->transform()->set_local_position({0, 0, -10});

            // Disabling culling via test hook emits all 7 particles and invalidates the culled cache entry.
            set_particle_frustum_cull_for_test(0);
            dev.draws.clear();
            render::render_camera_scene(cam1);
            expect(dev.draws.size() == 1 && dev.draws[0].index_count == 42u,
                   "RADICAL_PARTICLE_FRUSTUM_CULL=0 disables per-particle culling and emits all particles");
            set_particle_frustum_cull_for_test(1);

            // 3. Sorted system (ByDistance): culls BEFORE sorting and emits only the 4 visible particles.
            pr_fc->sort_mode = 1;  // ByDistance
            render::end_transient_ring_frame_for_test();
            reset_particle_cull_stats();
            dev.draws.clear();
            render::render_camera_scene(cam1);
            const ParticleCullStats cs_sort = particle_cull_stats();
            expect(dev.draws.size() == 1 && dev.draws[0].index_count == 24u && cs_sort.tested == 7u &&
                       cs_sort.culled == 3u,
                   "sorted particle system culls off-screen particles before sorting");
            pr_fc->sort_mode = 0;

            // 4. Local-space culling: emitter placed at x=20; particle at local (-20,0,0) lands at world (0,0,0) (visible),
            //    particle at local (0,0,0) lands at world (20,0,0) (culled for cam1).
            ps_fc->edit().main.simulation_space = 0;  // Local
            go_fc->transform()->set_local_position({20.0f, 0.0f, 0.0f});
            ps_fc->particles.clear();
            ps_fc->particles.push_back(make_p({-20.0f, 0.0f, 0.0f}, 1.0f, {0, 0, 0}, 10));  // world (0,0,0) -> kept
            ps_fc->particles.push_back(make_p({0.0f, 0.0f, 0.0f}, 1.0f, {0, 0, 0}, 11));    // world (20,0,0) -> culled
            sync_nonempty(ps_fc);
            render::end_transient_ring_frame_for_test();
            reset_particle_cull_stats();
            dev.draws.clear();
            render::render_camera_scene(cam1);
            expect(dev.draws.size() == 1 && dev.draws[0].index_count == 6u && particle_cull_stats().culled == 1u,
                   "local-space per-particle cull transforms particle positions to world space before testing");

            // 5. Stretched billboard: particle at x=7.5 (2.5 units past edge x=5.0) with velocity_scale=1.0,
            //    speed=6.0 -> half-length = 0.5*(1*1 + 6*1) = 3.5 -> reaches x=4.0 inside frustum -> MUST NOT cull!
            //    Second stretched particle at x=12.0 with same speed=6.0 -> reaches x=8.5 > 5.0 -> MUST cull!
            ps_fc->edit().main.simulation_space = 1;  // World
            go_fc->transform()->set_local_position({0.0f, 0.0f, 0.0f});
            pr_fc->render_mode = 1;  // StretchedBillboard
            pr_fc->length_scale = 1.0f;
            pr_fc->velocity_scale = 1.0f;
            ps_fc->particles.clear();
            ps_fc->particles.push_back(make_p({7.5f, 0.0f, 0.0f}, 1.0f, {6.0f, 0.0f, 0.0f}, 20));   // reaches inside
            ps_fc->particles.push_back(make_p({12.0f, 0.0f, 0.0f}, 1.0f, {6.0f, 0.0f, 0.0f}, 21));  // fully outside
            sync_nonempty(ps_fc);
            render::end_transient_ring_frame_for_test();
            reset_particle_cull_stats();
            dev.draws.clear();
            render::render_camera_scene(cam1);
            expect(dev.draws.size() == 1 && dev.draws[0].index_count == 6u && particle_cull_stats().culled == 1u,
                   "stretched billboard keeps off-center particle whose velocity stretch enters frustum and culls far one");
            pr_fc->render_mode = 0;

            // 6. Perspective camera frustum culling (general 6-plane path): particle at (0,0,0) visible,
            //    particle at (50,0,0) outside, particle behind camera at (0,0,-20) outside.
            cam1->orthographic = false;
            cam1->field_of_view = 60.0f;
            ps_fc->particles.clear();
            ps_fc->particles.push_back(make_p({0.0f, 0.0f, 0.0f}, 1.0f, {0, 0, 0}, 30));    // visible
            ps_fc->particles.push_back(make_p({50.0f, 0.0f, 0.0f}, 1.0f, {0, 0, 0}, 31));   // outside right
            ps_fc->particles.push_back(make_p({0.0f, 0.0f, -20.0f}, 1.0f, {0, 0, 0}, 32));  // behind camera
            sync_nonempty(ps_fc);
            render::end_transient_ring_frame_for_test();
            reset_particle_cull_stats();
            dev.draws.clear();
            render::render_camera_scene(cam1);
            expect(dev.draws.size() == 1 && dev.draws[0].index_count == 6u && particle_cull_stats().culled == 2u,
                   "perspective camera culls off-frustum and behind-camera particles via general 6-plane test");

            // 7. Mesh render mode (render_mode == 4): respects mesh vertex extents ([-1, 1] -> reach 1.0*size).
            cam1->orthographic = true;
            pr_fc->render_mode = 4;
            pr_fc->mesh_id = pmesh->instance_id;  // tri_pos2 spans [-1, 1]
            ps_fc->particles.clear();
            ps_fc->particles.push_back(make_p({5.8f, 0.0f, 0.0f}, 1.0f, {0, 0, 0}, 40));   // reaches 4.8 <= 5.0 -> kept
            ps_fc->particles.push_back(make_p({8.0f, 0.0f, 0.0f}, 1.0f, {0, 0, 0}, 41));   // reaches 6.0 > 5.0 -> culled
            sync_nonempty(ps_fc);
            render::end_transient_ring_frame_for_test();
            reset_particle_cull_stats();
            dev.draws.clear();
            render::render_camera_scene(cam1);
            expect(dev.draws.size() == 1 && dev.draws[0].index_count == 3u && particle_cull_stats().culled == 1u,
                   "Mesh render mode per-particle cull accounts for mesh vertex extents");
            pr_fc->render_mode = 0;
            pr_fc->mesh_id = 0;

            // 8. BakeMesh never culls off-screen particles even when given a camera.
            auto* baked = new render::Mesh();
            bake_mesh(pr_fc, cam1, 3, baked);
            expect(baked->vertex_count() == 8, "bake_mesh emits all particles without per-particle frustum culling");
            retire_object(baked);

            // 9. Ortho fast-path & per-camera frustum caching across multiple emitters in one camera pass,
            //    plus invalidation on camera move, ortho_size change, and rotated ortho camera (6-plane path).
            {
                auto [go_fc2, ps_fc2, pr_fc2] = make_ps_r("fc_cache_2", 0, 1, 2, 1);
                pr_fc2->edit_property_block().set_float(render::property_id("_FcSolo2"), 1.0f);
                ps_fc->particles.clear();
                ps_fc->particles.push_back(make_p({0.0f, 0.0f, 0.0f}, 1.0f, {0, 0, 0}, 50));
                ps_fc->particles.push_back(make_p({25.0f, 0.0f, 0.0f}, 1.0f, {0, 0, 0}, 51));
                ps_fc2->particles.clear();
                ps_fc2->particles.push_back(make_p({1.0f, 0.0f, 0.0f}, 1.0f, {0, 0, 0}, 52));
                ps_fc2->particles.push_back(make_p({-25.0f, 0.0f, 0.0f}, 1.0f, {0, 0, 0}, 53));
                sync_nonempty(ps_fc);
                sync_nonempty(ps_fc2);

                cam1->orthographic = true;
                cam1->orthographic_size = 5.0f;
                cam1->aspect = 1.0f;
                cam1_go->transform()->set_local_position({0, 0, -10});
                cam1_go->transform()->local_rotation = {0, 0, 0, 1};
                cam1_go->transform()->mark_transform_changed();

                render::end_transient_ring_frame_for_test();
                reset_particle_cull_stats();
                dev.draws.clear();
                render::render_camera_scene(cam1);
                const ParticleCullStats cs_multi = particle_cull_stats();
                expect(dev.draws.size() == 2 && cs_multi.frustum_rebuilds == 1u &&
                           cs_multi.frustum_ortho_fast == 1u && cs_multi.frustum_cache_hits == 1u &&
                           cs_multi.culled == 2u,
                       "axis-aligned ortho camera takes ortho fast-path once and caches frustum across emitters");

                // Enlarging orthographic_size invalidates cached frustum immediately and reveals x=25/-25 particles.
                cam1->orthographic_size = 30.0f;
                render::end_transient_ring_frame_for_test();
                dev.draws.clear();
                render::render_camera_scene(cam1);
                const ParticleCullStats cs_big = particle_cull_stats();
                expect(cs_big.frustum_rebuilds == 2u && cs_big.frustum_ortho_fast == 2u &&
                           cs_big.frustum_cache_hits == 2u && cs_big.culled == 2u,
                       "changing orthographic_size invalidates per-camera frustum cache immediately");
                cam1->orthographic_size = 5.0f;

                // Translating the same camera invalidates cached frustum without resetting stats.
                cam1_go->transform()->set_local_position({25.0f, 0, -10});
                render::end_transient_ring_frame_for_test();
                dev.draws.clear();
                render::render_camera_scene(cam1);
                const ParticleCullStats cs_moved = particle_cull_stats();
                expect(cs_moved.frustum_rebuilds == 3u && cs_moved.frustum_ortho_fast == 3u &&
                           dev.draws.size() == 1u && dev.draws[0].index_count == 6u,
                       "translating same camera invalidates per-camera frustum cache immediately");
                cam1_go->transform()->set_local_position({0, 0, -10});

                // Rotated 45 deg around Z orthographic camera: falls back cleanly to 6-plane path (not ortho_fast)
                // without calling reset_particle_cull_stats() first, and keeps a particle at (6, 0, 0)
                // (rotated into diamond corner sqrt(2)*5 = 7.07 -> visible!) while culling one at (12, 0, 0).
                const float half45 = 0.38268343f;  // sin(22.5 deg)
                const float cos45h = 0.92387953f;  // cos(22.5 deg)
                cam1_go->transform()->local_rotation = {0, 0, half45, cos45h};
                cam1_go->transform()->mark_transform_changed();
                ps_fc->particles.clear();
                ps_fc->particles.push_back(make_p({6.0f, 0.0f, 0.0f}, 0.5f, {0, 0, 0}, 60));   // inside rotated corner
                ps_fc->particles.push_back(make_p({12.0f, 0.0f, 0.0f}, 0.5f, {0, 0, 0}, 61));  // outside
                ps_fc2->particles.clear();
                sync_nonempty(ps_fc);
                sync_nonempty(ps_fc2);
                render::end_transient_ring_frame_for_test();
                dev.draws.clear();
                render::render_camera_scene(cam1);
                const ParticleCullStats cs_rot = particle_cull_stats();
                expect(dev.draws.size() == 1 && dev.draws[0].index_count == 6u && cs_rot.frustum_rebuilds == 4u &&
                           cs_rot.frustum_ortho_fast == 3u && cs_rot.culled == cs_moved.culled + 1u,
                       "rotated ortho camera invalidates cache, falls through to 6-plane frustum path, and culls accurately");
                cam1_go->transform()->local_rotation = {0, 0, 0, 1};
                cam1_go->transform()->mark_transform_changed();

                // 10. Sorted emitter with size_mod + size_speed + min/max_particle_size (single-pass prep):
                //     culls off-screen particle while keeping surviving particles with matching size/sort order.
                pr_fc->sort_mode = 1;  // ByDistance
                pr_fc->min_particle_size = 0.05f;
                pr_fc->max_particle_size = 0.5f;
                ps_fc->edit().size.ensure().enabled = true;
                ps_fc->edit().size.ensure().x.mode = kConstant;
                ps_fc->edit().size.ensure().x.scalar = 2.0f;
                ps_fc->edit().size_by_speed.ensure().enabled = true;
                ps_fc->edit().size_by_speed.ensure().range = {0.0f, 10.0f};
                ps_fc->edit().size_by_speed.ensure().x.mode = kConstant;
                ps_fc->edit().size_by_speed.ensure().x.scalar = 1.5f;
                ps_fc->particles.clear();
                ps_fc->particles.push_back(make_p({0.0f, 0.0f, 0.0f}, 1.0f, {2.0f, 0, 0}, 70));   // kept
                ps_fc->particles.push_back(make_p({1.0f, 0.0f, 2.0f}, 1.0f, {3.0f, 0, 0}, 71));   // kept
                ps_fc->particles.push_back(make_p({30.0f, 0.0f, 0.0f}, 1.0f, {1.0f, 0, 0}, 72));  // culled
                sync_nonempty(ps_fc);
                render::end_transient_ring_frame_for_test();
                reset_particle_cull_stats();
                dev.draws.clear();
                render::render_camera_scene(cam1);
                expect(dev.draws.size() == 1 && dev.draws[0].index_count == 12u &&
                           particle_cull_stats().tested == 3u && particle_cull_stats().culled == 1u,
                       "sorted emitter with size_mod + size_speed + min/max size culls and draws in single prep pass");

                // Compare the emitted vertices to an explicitly ordered, unsorted draw. Leave an
                // offscreen particle between survivors so the prep indices differ from the input indices.
                auto draw_order = [&](int mode) {
                    pr_fc->sort_mode = mode;
                    sync_nonempty(ps_fc);
                    render::end_transient_ring_frame_for_test();
                    dev.draws.clear();
                    render::render_camera_scene(cam1);
                    if (dev.draws.size() != 1 || dev.draws[0].index_count != 18u) return std::vector<uint8_t>{};
                    return dev.draws[0].vert_bytes;
                };
                Particle a = make_p({-1, 0, 0}, 1);
                Particle b = make_p({0, 0, 0}, 1);
                Particle c = make_p({1, 0, 0}, 1);
                Particle outside = make_p({30, 0, 0}, 1);
                ps_fc->particles = {a, outside, b, c};
                const auto tied = draw_order(0);
                expect(!tied.empty() && draw_order(2) == tied, "equal particle ages preserve emission order");
                c.lifetime = 4.0f;  // youngest comes last in the input
                ps_fc->particles = {c, outside, a, b};
                const auto youngest_first = draw_order(0);
                expect(!youngest_first.empty() && draw_order(2) == youngest_first,
                       "ascending particle ages preserve the order of ties");
                ps_fc->particles = {a, outside, b, c};
                expect(draw_order(2) == youngest_first, "late inversion sorts the entire visible particle range");
                const auto oldest_first = draw_order(0);
                ps_fc->particles = {c, outside, a, b};
                expect(!oldest_first.empty() && oldest_first != youngest_first && draw_order(3) == oldest_first,
                       "youngest-in-front sorts in reverse age order with stable ties");

                pr_fc->sort_mode = 0;
                pr_fc->min_particle_size = 0.0f;
                pr_fc->max_particle_size = 0.0f;
                ps_fc->edit().size.ensure().enabled = false;
                ps_fc->edit().size_by_speed.ensure().enabled = false;
                for (Component* c : go_fc2->components) retire_object(c);
                retire_object(go_fc2);
            }

            // Cleanup
            cam1->aspect = 0.0f;
            cam2->aspect = 0.0f;
            set_particle_frustum_cull_for_test(-1);
            for (Component* c : go_fc->components) retire_object(c);
            retire_object(go_fc);
        }

        // Shared particle quad index buffer survives geometry::reset_for_device_change() on the same device
        // and device switch without stale aliasing.
        {
            auto [go_qib, ps_qib, pr_qib] = make_ps_r("qib_reset", 4, 1, 7, 0);
            (void)ps_qib;
            (void)pr_qib;
            cam1->culling_mask = 1u << 7;

            render::end_transient_ring_frame_for_test();
            dev.draws.clear();
            render::render_camera_scene(cam1);
            expect(!dev.draws.empty(), "quad IB reset: initial particle draw emits on dev");

            render::geometry::reset_for_device_change();
            const uint16_t ib_sentinel[8] = {99, 99, 99, 99, 99, 99, 99, 99};
            render::geometry::Span pre_ib;
            expect(render::geometry::alloc(gfx::BufferKind::Index, ib_sentinel, sizeof(ib_sentinel), pre_ib) &&
                       pre_ib.page == 0 && pre_ib.offset == 0,
                   "quad IB reset: sentinel occupies index page 0 offset 0 after reset");

            render::end_transient_ring_frame_for_test();
            dev.draws.clear();
            render::render_camera_scene(cam1);
            gfx::Buffer* live_ib = render::geometry::buffer(gfx::BufferKind::Index, pre_ib);
            bool found_valid_quad = false;
            for (const auto& d : dev.draws) {
                if (d.ib == live_ib && d.first_index >= 8u && d.indices.size() >= 6 &&
                    d.indices[0] == 0 && d.indices[1] == 1 && d.indices[2] == 2 &&
                    d.indices[3] == 0 && d.indices[4] == 2 && d.indices[5] == 3) {
                    found_valid_quad = true;
                    break;
                }
            }
            expect(found_valid_quad,
                   "quad IB reset: get_quad_index_buffer re-allocates cleanly after pool reset without stale aliasing");

            // Device switch also clears g_quad_ib via particles::release_gpu_resources() and re-allocates on dev2.
            McMockDevice dev2;
            render::set_device_for_test(&dev2);
            render::geometry::Span pre_ib2;
            expect(render::geometry::alloc(gfx::BufferKind::Index, ib_sentinel, sizeof(ib_sentinel), pre_ib2) &&
                       pre_ib2.page == 0 && pre_ib2.offset == 0,
                   "quad IB device switch: sentinel occupies index page 0 offset 0 on dev2");
            render::end_transient_ring_frame_for_test();
            dev2.draws.clear();
            render::render_camera_scene(cam1);
            gfx::Buffer* live_ib2 = render::geometry::buffer(gfx::BufferKind::Index, pre_ib2);
            bool found_valid_quad2 = false;
            for (const auto& d : dev2.draws) {
                if (d.ib == live_ib2 && d.first_index >= 8u && d.indices.size() >= 6 &&
                    d.indices[0] == 0 && d.indices[1] == 1 && d.indices[2] == 2 &&
                    d.indices[3] == 0 && d.indices[4] == 2 && d.indices[5] == 3) {
                    found_valid_quad2 = true;
                    break;
                }
            }
            expect(found_valid_quad2,
                   "quad IB device switch: get_quad_index_buffer re-allocates cleanly on new device without stale aliasing");
            render::set_device_for_test(nullptr);
            for (Component* c : go_qib->components) retire_object(c);
            retire_object(go_qib);
        }

        render::set_device_for_test(nullptr);
        expect(dev.live_static_index_buffers == 0,
               "set_device_for_test(nullptr) releases all cached MeshTemplate static GPU index buffers");
        for (GameObject* g : {go_a, go_b, go_c, cam1_go, cam2_go}) {
            for (Component* c : g->components) retire_object(c);
            retire_object(g);
        }
        retire_object(pmesh);
        retire_object(mat);
        retire_object(sh);
        flush_graveyard();
    }

    // --- Cross-frame persistent particle VB cache (steady-state promotion, LitParticleVert, camera-independent
    //     Mesh resilience, intermittent update, sustained-motion demotion, LRU budget, idle eviction, parity) --------
    {
        struct PvbMockBuffer final : gfx::Buffer {
            std::vector<uint8_t> data;
            int* live_counter = nullptr;
            ~PvbMockBuffer() override {
                if (live_counter) --(*live_counter);
            }
        };
        struct PvbRecordedDraw {
            gfx::Buffer* vb = nullptr;
            uint32_t vb_off = 0;
            uint32_t stride = 0;
            gfx::Buffer* ib = nullptr;
            uint32_t first_index = 0;
            uint32_t index_count = 0;
            std::vector<uint8_t> vert_bytes;
            std::vector<uint16_t> indices;
        };
        struct PvbMockDevice final : gfx::Device {
            int vertex_writes = 0;
            int dynamic_vb_creates = 0;
            int live_dynamic_vbs = 0;
            int live_static_ibs = 0;
            int update_buffer_calls = 0;
            gfx::Buffer* last_written_buf = nullptr;
            size_t last_written_offset = SIZE_MAX;
            std::vector<PvbRecordedDraw> draws;

            std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& d, const void*, size_t) override {
                auto t = std::make_unique<gfx::Texture>();
                t->desc = d;
                return t;
            }
            void update_texture(gfx::Texture*, int, const void*, size_t) override {}
            void generate_mips(gfx::Texture*) override {}
            std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind kind, size_t size, const void* data,
                                                       gfx::BufferUsage usage) override {
                auto b = std::make_unique<PvbMockBuffer>();
                b->kind = kind;
                b->usage = usage;
                b->size = (std::max<size_t>(size, 16) + 15) & ~size_t(15);
                b->data.assign(b->size, 0);
                if (data && size) std::memcpy(b->data.data(), data, size);
                if (kind == gfx::BufferKind::Vertex && usage == gfx::BufferUsage::Dynamic && data != nullptr) {
                    // Persistent particle VBs are created with initial vertex data (unlike empty transient ring).
                    ++dynamic_vb_creates;
                    ++live_dynamic_vbs;
                    b->live_counter = &live_dynamic_vbs;
                } else if (kind == gfx::BufferKind::Index && usage == gfx::BufferUsage::Static) {
                    ++live_static_ibs;
                    b->live_counter = &live_static_ibs;
                }
                return b;
            }
            bool update_buffer(gfx::Buffer* buf, const void* data, size_t size) override {
                ++update_buffer_calls;
                if (!buf || !data || !size || size > buf->size) return false;
                std::memcpy(static_cast<PvbMockBuffer*>(buf)->data.data(), data, size);
                return true;
            }
            bool write_buffer(gfx::Buffer* buf, size_t offset, const void* data, size_t size) override {
                if (!buf || !data || !size || offset >= buf->size || size > buf->size - offset) return false;
                if (buf->kind == gfx::BufferKind::Vertex) {
                    ++vertex_writes;
                    last_written_buf = buf;
                    last_written_offset = offset;
                }
                std::memcpy(static_cast<PvbMockBuffer*>(buf)->data.data() + offset, data, size);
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
            void target_size(int& w, int& h) const override { w = 128; h = 128; }
            void set_viewport(const gfx::Viewport&) override {}
            void set_scissor(const gfx::Viewport&) override {}
            void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
            void set_constants(gfx::Stage, int, const void*, size_t) override {}
            void set_texture(gfx::Stage, int, gfx::Texture*) override {}
            void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
            void draw(const gfx::DrawCall& call) override {
                PvbRecordedDraw rd;
                if (call.stream_count > 0) {
                    rd.vb = call.streams[0].buffer;
                    rd.vb_off = call.streams[0].offset;
                    rd.stride = call.streams[0].stride;
                }
                rd.ib = call.index_buffer;
                rd.first_index = call.first_index;
                rd.index_count = call.index_count;
                if (rd.ib && rd.index_count > 0 && !call.index32) {
                    const auto* mb = static_cast<const PvbMockBuffer*>(rd.ib);
                    const size_t ib_byte_off = size_t(rd.first_index) * sizeof(uint16_t);
                    const size_t ib_bytes = size_t(rd.index_count) * sizeof(uint16_t);
                    if (ib_byte_off + ib_bytes <= mb->data.size()) {
                        rd.indices.resize(rd.index_count);
                        std::memcpy(rd.indices.data(), mb->data.data() + ib_byte_off, ib_bytes);
                    }
                }
                if (rd.vb && rd.stride > 0 && rd.index_count > 0) {
                    const auto* mb = static_cast<const PvbMockBuffer*>(rd.vb);
                    size_t verts = (rd.index_count / 6u) * 4u;
                    if (!rd.indices.empty()) {
                        uint16_t max_ix = 0;
                        for (uint16_t ix : rd.indices) max_ix = std::max(max_ix, ix);
                        verts = size_t(max_ix) + 1u;
                    }
                    const size_t bytes = verts * rd.stride;
                    if (rd.vb_off + bytes <= mb->data.size()) {
                        rd.vert_bytes.assign(mb->data.data() + rd.vb_off, mb->data.data() + rd.vb_off + bytes);
                    }
                }
                draws.push_back(std::move(rd));
            }
            void backbuffer_size(int& w, int& h) const override { w = 128; h = 128; }
            void resize(int, int) override {}
            void present(int) override {}
            bool pump_events() override { return true; }
            bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
            void copy_texture(gfx::Texture*, gfx::Texture*) override {}
        };

        PvbMockDevice dev;
        render::set_device_for_test(&dev);
        set_particle_vb_cache_for_test(1);
        set_particle_vb_cache_budget_for_test(0);

        auto make_fwd_shader = [&]() {
            auto* sh = new render::Shader();
            sh->data = std::make_shared<render::ShaderData>();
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
            return sh;
        };
        auto make_deferred_shader = [&]() {
            auto* sh = new render::Shader();
            sh->data = std::make_shared<render::ShaderData>();
            sh->data->ok = true;
            render::SubShader sub;
            for (const char* mode : {"PrePassBase", "PrePassFinal"}) {
                render::ShaderPass pass;
                pass.type = 0;
                pass.tags["LightMode"] = mode;
                pass.state.zwrite.value = 1.0f;
                pass.state.ztest.value = 4.0f;
                render::ProgramVariant vs;
                vs.materialized = true;
                vs.program =
                    std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
                render::ProgramVariant ps_v;
                ps_v.materialized = true;
                ps_v.program =
                    std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
                pass.vs.variants.push_back(std::move(vs));
                pass.ps.variants.push_back(std::move(ps_v));
                sub.passes.push_back(std::move(pass));
            }
            sh->data->subshaders.push_back(std::move(sub));
            return sh;
        };

        auto* fwd_sh = make_fwd_shader();
        auto* fwd_mat = new render::Material();
        fwd_mat->shader = fwd_sh;

        auto* lit_sh = make_deferred_shader();
        auto* lit_mat = new render::Material();
        lit_mat->shader = lit_sh;

        auto* mesh = new render::Mesh();
        const Vector3 tri_pos[3] = {{-0.5f, -0.5f, 0.0f}, {0.5f, -0.5f, 0.0f}, {0.0f, 0.5f, 0.25f}};
        const Vector3 tri_nrm[3] = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
        const Vector2 tri_uv[3] = {{0, 0}, {1, 0}, {0.5f, 1}};
        const uint32_t tri_idx[3] = {0, 1, 2};
        mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(tri_pos), 3, true);
        mesh->set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(tri_nrm), 3, true);
        mesh->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(tri_uv), 3, true);
        mesh->set_indices(-1, 0, tri_idx, 3, true, 0);

        auto make_pvb_p = [](Vector3 pos, float size, Vector3 vel = {1, 0.5f, 0}, uint32_t seed = 7u) {
            Particle p{};
            p.position = pos;
            p.velocity = vel;
            p.start_size = {size, size, size};
            p.start_color = 0xffbb7733u;
            p.start_lifetime = 5.0f;
            p.lifetime = 3.0f;
            p.seed = seed;
            return p;
        };

        auto make_pvb_ps = [&](const char* name, int count, render::Material* m, int render_mode, int alignment,
                               int sim_space = 1, int layer = 0) {
            GameObject* g = make_go(name, {0, 0, 0});
            g->layer = layer;
            auto* ps = new ParticleSystem();
            auto* pr = new ParticleSystemRenderer();
            g->add_component(ps);
            g->add_component(pr);
            ps->edit().main.simulation_space = sim_space;
            ps->edit().main.play_on_awake = false;
            ps->edit().emission.rate_over_time = MinMaxCurve(0.0f);
            ps->edit().shape.enabled = false;
            reconcile(ps);
            pr->set_shared_material(0, m);
            pr->render_mode = render_mode;
            pr->render_alignment = alignment;
            pr->mesh_id = (render_mode == 4) ? mesh->instance_id : 0;
            pr->max_particle_size = 0.0f;
            pr->min_particle_size = 0.0f;
            for (int i = 0; i < count; ++i) {
                ps->particles.push_back(
                    make_pvb_p({float(i % 5) * 0.4f - 0.8f, float(i / 5) * 0.3f, 0.0f}, 0.5f, {1, 0, 0}, uint32_t(i + 1)));
            }
            sync_nonempty(ps);
            return std::tuple<GameObject*, ParticleSystem*, ParticleSystemRenderer*>{g, ps, pr};
        };

        GameObject* dcam_go = make_go("pvb_dcam", {0, 0, -10});
        auto* dcam = new Camera();
        dcam->orthographic = false;
        dcam->field_of_view = 60.0f;
        dcam->near_clip = 0.1f;
        dcam->far_clip = 100.0f;
        dcam->rendering_path = Camera::DeferredLighting;
        dcam->culling_mask = 1u << 0;
        dcam_go->add_component(dcam);

        GameObject* dcam2_go = make_go("pvb_dcam2", {0, 0, -10});
        auto* dcam2 = new Camera();
        dcam2->orthographic = false;
        dcam2->field_of_view = 60.0f;
        dcam2->near_clip = 0.1f;
        dcam2->far_clip = 100.0f;
        dcam2->rendering_path = Camera::DeferredLighting;
        dcam2->culling_mask = 1u << 0;
        dcam2_go->add_component(dcam2);

        // Compare both constant and curve modules against the general update, including sorted draw bytes.
        set_particle_frustum_cull_for_test(1);
        for (int mode : {0, 1, 4}) {
            const int space = mode == 1 ? 1 : 0;
            auto [go, ps, pr] = make_pvb_ps("particle crowd", 1024, fwd_mat, mode, 0, space);
            go->transform()->set_local_position({0.25f, -0.125f, 0});
            pr->sort_mode = mode == 1 ? 1 : 0;
            pr->velocity_scale = 1;
            auto& cfg = ps->edit();
            cfg.main.max_particles = 1024;
            auto& velocity = cfg.velocity.ensure();
            velocity.enabled = true;
            velocity.y = MinMaxCurve(0.125f);
            auto& spin = cfg.rotation_by_speed.ensure();
            spin.enabled = true;
            spin.z = MinMaxCurve(0.25f);
            auto& size = cfg.size.ensure();
            size.enabled = true;
            size.x = MinMaxCurve(0.75f);
            auto& by_speed = cfg.size_by_speed.ensure();
            by_speed.enabled = by_speed.separate_axes = true;
            by_speed.x = MinMaxCurve(0.5f);
            by_speed.y = MinMaxCurve(0.875f);
            auto& tint = cfg.color_by_speed.ensure();
            tint.enabled = true;
            tint.gradient.min_color = tint.gradient.max_color = {0.5f, 1, 0.25f, 1};
            for (size_t i = 0; i < ps->particles.size(); ++i) {
                Particle& p = ps->particles[i];
                p.position = {float(i % 32) / 8 - 2, float(i / 32) / 8 - 2, 0};
                p.velocity.x = float(i % 16) / 32;
            }
            const auto initial = ps->particles;
            auto frame = [&] {
                step(ps, 1.0f / 128);
                render::present_frame();
                dev.draws.clear();
                render::render_camera_scene(dcam);
            };
            // Randomize-per-frame on a zero force selects the general loop without changing motion.
            auto& force = cfg.force.ensure();
            force.enabled = force.randomize_per_frame = true;
            frame();
            force.enabled = false;
            const auto state = ps->particles;
            const auto ref = dev.draws;
            if (mode == 1) {
                // Compare the large distance sort with an independently ordered draw, including tied distances.
                const auto distance2 = [](const Particle& p) {
                    const auto& v = p.position;
                    return v.x * v.x + v.y * v.y + (v.z + 10) * (v.z + 10);
                };
                std::stable_sort(ps->particles.begin(), ps->particles.end(), [&](const Particle& a, const Particle& b) {
                    return distance2(a) > distance2(b);
                });
                pr->sort_mode = 0;
                ++ps->geometry_version;
                render::present_frame();
                dev.draws.clear();
                render::render_camera_scene(dcam);
                expect(ref.size() == 1 && dev.draws.size() == 1 && dev.draws[0].vert_bytes == ref[0].vert_bytes,
                       "1024 distance-sorted particles match stable far-to-near vertex order");
                pr->sort_mode = 1;
            }
            expect(ref.size() == 1 && !ref[0].vert_bytes.empty() &&
                       ref[0].index_count == 1024u * (mode == 4 ? 3u : 6u),
                   "all 1024 particles submitted");
            for (int curves : {0, 1}) {
                if (curves) {
                    for (auto* cv : {&spin.z, &size.x, &by_speed.x, &by_speed.y}) {
                        cv->mode = kCurve;
                        cv->edit_max_curve().set_keys({{0, 1}, {1, 1}});
                    }
                    tint.gradient.mode = kTwoColors;
                }
                ps->particles = initial;
                frame();
                bool same = state.size() == 1024 && ps->particles.size() == state.size();
                for (size_t i = 0; same && i < state.size(); ++i) {
                    const Particle& a = state[i];
                    const Particle& b = ps->particles[i];
                    same = !std::memcmp(&a, &b, offsetof(Particle, fresh)) && a.fresh == b.fresh &&
                           a.angular_velocity.z == 0.25f && a.rotation.z == 0.25f / 128;
                }
                expect(same && ref.size() == 1 && dev.draws.size() == 1 &&
                           dev.draws[0].vert_bytes == ref[0].vert_bytes && dev.draws[0].indices == ref[0].indices,
                       "constant and curve particle states, vertices and indices match exactly");
                if (std::getenv("RADICAL_HOTPATH_BENCH")) {
                    using Clock = std::chrono::steady_clock;
                    constexpr int frames = 128;
                    const auto start = Clock::now();
                    for (int i = 0; i < frames; ++i) frame();
                    const auto us = std::chrono::duration<double, std::micro>(Clock::now() - start).count();
                    std::printf("BENCH particles mode=%d space=%d curves=%d %.2f us/frame\n",
                                mode, space, curves, us / frames);
                }
            }
            for (Component* c : go->components) retire_object(c);
            retire_object(go);
        }
        set_particle_frustum_cull_for_test(-1);

        // 1. LitParticleVert (48B) Mesh particles: steady-state promotion, 0-upload hits across frames,
        //    camera rotation resilience (Local alignment => cam_deps == 0), and same-frame multicam cache!
        {
            auto [go_lit, ps_lit, pr_lit] = make_pvb_ps("pvb_lit_mesh", 10, lit_mat, 4, 2, 1, 0);  // Mesh, Local align
            render::present_frame();
            reset_particle_vb_cache_stats();
            reset_multicam_cache_stats();
            dev.draws.clear();
            dev.vertex_writes = 0;
            dev.dynamic_vb_creates = 0;

            // Frame 0: builds into transient ring (0 persistent buffers created yet).
            render::render_camera_scene(dcam);
            const ParticleVBCacheStats s0 = particle_vb_cache_stats();
            expect(dev.draws.size() >= 1 && dev.draws[0].stride == 48u && dev.vertex_writes == 1 &&
                       dev.dynamic_vb_creates == 0 && s0.resident_buffers == 0 && s0.promotions == 0,
                   "LitParticleVert Mesh frame 0 uses transient ring with 48B stride and 0 persistent VB creates");

            // Frame 0 second camera: hits same-frame multicam cache even for LitParticleVert!
            render::render_camera_scene(dcam2);
            const MulticamCacheStats mc_lit = multicam_cache_stats();
            expect(dev.vertex_writes == 1 && mc_lit.hits == 1 && mc_lit.mesh_particles_saved == 10u,
                   "same-frame multicam cache hits for LitParticleVert Mesh particles with 0 extra uploads");

            // Frame 1 (unchanged): promotes once into a persistent Dynamic VB!
            render::present_frame();
            dev.draws.clear();
            render::render_camera_scene(dcam);
            const ParticleVBCacheStats s1 = particle_vb_cache_stats();
            gfx::Buffer* promoted_vb = dev.draws.empty() ? nullptr : dev.draws[0].vb;
            expect(dev.draws.size() >= 1 && dev.draws[0].stride == 48u && dev.draws[0].vb_off == 0u &&
                       dev.dynamic_vb_creates == 1 && dev.live_dynamic_vbs == 1 && dev.vertex_writes == 1 &&
                       s1.promotions == 1 && s1.resident_buffers == 1 && s1.resident_bytes >= 10u * 3u * 48u,
                   "LitParticleVert Mesh frame 1 promotes to persistent Dynamic VB with 0 ring writes");

            // Frames 2..6: rotate AND translate camera every frame -> camera-independent Mesh stays 100% cache hit!
            const int writes_before_rot = dev.vertex_writes;
            const int creates_before_rot = dev.dynamic_vb_creates;
            for (int f = 0; f < 5; ++f) {
                render::present_frame();
                const float ang = 0.08f * float(f + 1);
                dcam_go->transform()->set_local_position({float(f) * 0.25f, float(f) * 0.1f, -10.0f});
                dcam_go->transform()->local_rotation = {0.0f, std::sin(ang * 0.5f), 0.0f, std::cos(ang * 0.5f)};
                dcam_go->transform()->mark_transform_changed();
                dev.draws.clear();
                render::render_camera_scene(dcam);
                expect(dev.draws.size() >= 1 && dev.draws[0].vb == promoted_vb && dev.draws[0].vb_off == 0u,
                       "LitParticleVert camera-independent Mesh reuses persistent VB while camera rotates/moves");
            }
            const ParticleVBCacheStats s_rot = particle_vb_cache_stats();
            expect(dev.vertex_writes == writes_before_rot && dev.dynamic_vb_creates == creates_before_rot &&
                       s_rot.hits == 5 && s_rot.verts_saved == 5u * 30u && s_rot.bytes_saved == 5u * 30u * 48u,
                   "LitParticleVert camera-independent Mesh achieves 0 writes and 0 creates across 5 rotating frames");
            dcam_go->transform()->set_local_position({0, 0, -10});
            dcam_go->transform()->local_rotation = {0, 0, 0, 1};
            dcam_go->transform()->mark_transform_changed();

            // Intermittent slow-mo step(): updates persistent VB in-place via write_buffer(0), then next frame hits!
            render::present_frame();
            step(ps_lit, 0.02f);
            dev.draws.clear();
            const int writes_before_step = dev.vertex_writes;
            const int creates_before_step = dev.dynamic_vb_creates;
            render::render_camera_scene(dcam);
            const ParticleVBCacheStats s_upd = particle_vb_cache_stats();
            const std::vector<uint8_t> cached_bytes_after_step = dev.draws.empty() ? std::vector<uint8_t>{}
                                                                                   : dev.draws[0].vert_bytes;
            expect(dev.draws.size() >= 1 && !cached_bytes_after_step.empty() && dev.draws[0].vb == promoted_vb &&
                       dev.draws[0].vb_off == 0u && dev.vertex_writes == writes_before_step + 1 &&
                       dev.dynamic_vb_creates == creates_before_step && dev.last_written_buf == promoted_vb &&
                       dev.last_written_offset == 0u && s_upd.updates == 1 && s_upd.resident_buffers == 1,
                   "intermittent slow-mo step() updates persistent VB in-place via write_buffer(0) with 0 reallocs");

            // Next unchanged frame immediately hits updated persistent VB with 0 writes!
            render::present_frame();
            dev.draws.clear();
            render::render_camera_scene(dcam);
            expect(dev.vertex_writes == writes_before_step + 1 && particle_vb_cache_stats().hits == 6 &&
                       dev.draws.size() >= 1 && dev.draws[0].vert_bytes == cached_bytes_after_step,
                   "frame after intermittent step() immediately hits updated persistent VB with 0 writes");

            // Bit-exact parity against RADICAL_PARTICLE_VB_CACHE=0!
            set_particle_vb_cache_for_test(0);
            expect(particle_vb_cache_stats().resident_buffers == 0 && dev.live_dynamic_vbs == 0,
                   "disabling persistent VB cache immediately releases all resident buffers");
            render::present_frame();
            dev.draws.clear();
            render::render_camera_scene(dcam);
            expect(dev.draws.size() >= 1 && !cached_bytes_after_step.empty() &&
                       dev.draws[0].vert_bytes == cached_bytes_after_step,
                   "LitParticleVert Mesh persistent VB bytes are 100% bit-exact vs RADICAL_PARTICLE_VB_CACHE=0");
            set_particle_vb_cache_for_test(1);

            // Sustained per-frame motion (4 consecutive changing frames) demotes persistent VB back to transient ring!
            render::present_frame();
            render::render_camera_scene(dcam);  // frame A: transient
            render::present_frame();
            render::render_camera_scene(dcam);  // frame B: promote
            expect(particle_vb_cache_stats().resident_buffers == 1, "re-promoted before sustained motion test");
            for (int f = 0; f < 4; ++f) {
                render::present_frame();
                step(ps_lit, 0.016f);
                render::render_camera_scene(dcam);
            }
            const ParticleVBCacheStats s_dem = particle_vb_cache_stats();
            expect(s_dem.demotions >= 1 && s_dem.resident_buffers == 0 && dev.live_dynamic_vbs == 0,
                   "sustained per-frame motion demotes persistent VB back to transient ring");

            // Cleanup via retire releases immediately.
            render::present_frame();
            render::render_camera_scene(dcam);
            render::present_frame();
            render::render_camera_scene(dcam);
            expect(dev.live_dynamic_vbs == 1, "resident before renderer retire");
            for (Component* c : go_lit->components) retire_object(c);
            retire_object(go_lit);
            expect(dev.live_dynamic_vbs == 0 && particle_vb_cache_stats().resident_buffers == 0 &&
                       particle_vb_cache_stats().resident_bytes == 0,
                   "retiring ParticleSystemRenderer immediately frees its persistent VB with 0 leaks");
        }

        // 2. LitParticleVert Billboard: promotion, hits, normal_direction invalidation, and camera rotation
        //    invalidation (View-aligned) + same-frame dual-camera mismatch safety (camera 2 must not clobber camera 1)!
        {
            auto [go_lb, ps_lb, pr_lb] = make_pvb_ps("pvb_lit_bb", 6, lit_mat, 0, 0, 1, 0);  // Billboard, View align
            pr_lb->normal_direction = 1.0f;
            render::present_frame();
            reset_particle_vb_cache_stats();
            dev.draws.clear();
            dev.vertex_writes = 0;
            dev.dynamic_vb_creates = 0;

            render::render_camera_scene(dcam);  // frame 0: transient
            render::present_frame();
            render::render_camera_scene(dcam);  // frame 1: promote
            expect(particle_vb_cache_stats().promotions == 1 && dev.live_dynamic_vbs == 1,
                   "LitParticleVert Billboard promotes to persistent VB on frame 1");

            // Frame 2: camera 1 hits persistent VB; camera 2 (rotated 90 deg around Z) misses and uses transient ring
            // WITHOUT clobbering or demoting camera 1's persistent VB!
            render::present_frame();
            const int vw_before_dual = dev.vertex_writes;
            render::render_camera_scene(dcam);  // hit!
            expect(particle_vb_cache_stats().hits == 1 && dev.vertex_writes == vw_before_dual,
                   "LitParticleVert Billboard hits persistent VB on frame 2 for camera 1");
            dcam2_go->transform()->local_rotation = {0, 0, 0.70710678f, 0.70710678f};
            dcam2_go->transform()->mark_transform_changed();
            render::render_camera_scene(dcam2);  // misses (View-aligned + rotated), uses ring without demoting!
            expect(dev.vertex_writes == vw_before_dual + 1 && particle_vb_cache_stats().resident_buffers == 1 &&
                       particle_vb_cache_stats().demotions == 0,
                   "same-frame rotated camera 2 uses ring without clobbering or demoting camera 1's persistent VB");
            dcam2_go->transform()->local_rotation = {0, 0, 0, 1};
            dcam2_go->transform()->mark_transform_changed();

            // Frame 3: camera 1 STILL hits its persistent VB with 0 writes!
            render::present_frame();
            const int vw_f3 = dev.vertex_writes;
            render::render_camera_scene(dcam);
            expect(dev.vertex_writes == vw_f3 && particle_vb_cache_stats().hits == 2,
                   "camera 1 still hits persistent VB on next frame after dual-camera mismatch");

            // Changing normal_direction invalidates LitParticleVert Billboard and updates bytes accurately!
            render::present_frame();
            pr_lb->normal_direction = 0.25f;
            dev.draws.clear();
            const int vw_nd = dev.vertex_writes;
            render::render_camera_scene(dcam);
            const std::vector<uint8_t> nd_cached = dev.draws.empty() ? std::vector<uint8_t>{} : dev.draws[0].vert_bytes;
            expect(dev.vertex_writes == vw_nd + 1 && particle_vb_cache_stats().updates == 1,
                   "changing normal_direction invalidates LitParticleVert Billboard persistent VB");
            set_particle_vb_cache_for_test(0);
            render::present_frame();
            dev.draws.clear();
            render::render_camera_scene(dcam);
            expect(dev.draws.size() >= 1 && !nd_cached.empty() && dev.draws[0].vert_bytes == nd_cached,
                   "LitParticleVert Billboard bytes after normal_direction update are bit-exact vs cache off");
            set_particle_vb_cache_for_test(1);

            for (Component* c : go_lb->components) retire_object(c);
            retire_object(go_lb);
        }

        // 3. Partially-culled camera-independent Mesh promotes unculled when camera rotates, then hits 100%!
        {
            auto [go_pc, ps_pc, pr_pc] = make_pvb_ps("pvb_part_cull", 0, lit_mat, 4, 2, 1, 0);
            for (int i = 0; i < 4; ++i)
                ps_pc->particles.push_back(make_pvb_p({float(i) * 0.3f, 0.0f, 0.0f}, 0.5f, {0, 0, 0}, uint32_t(i + 1)));
            // 1 off-screen particle to the far right (4 of 5 = 80% >= 50% visible).
            ps_pc->particles.push_back(make_pvb_p({40.0f, 0.0f, 0.0f}, 0.5f, {0, 0, 0}, 99u));
            sync_nonempty(ps_pc);
            set_particle_frustum_cull_for_test(1);
            render::present_frame();
            reset_particle_vb_cache_stats();
            dev.draws.clear();
            render::render_camera_scene(dcam);  // frame 0: culled_any == true (4 drawn)
            expect(dev.draws.size() >= 1 && dev.draws[0].index_count == 12u,
                   "partially culled Mesh culls off-screen particle on frame 0");
            // Frame 1: camera rotates slightly while particles stay steady -> promotes unculled (all 5)!
            render::present_frame();
            dcam_go->transform()->local_rotation = {0, 0.05f, 0, std::sqrt(1.0f - 0.0025f)};
            dcam_go->transform()->mark_transform_changed();
            dev.draws.clear();
            render::render_camera_scene(dcam);
            expect(particle_vb_cache_stats().promotions == 1 && dev.draws.size() >= 1 &&
                       dev.draws[0].index_count == 15u,
                   "partially culled steady camera-independent Mesh promotes unculled on camera rotation");
            // Frame 2: camera rotates again -> 100% persistent VB hit with 0 writes!
            render::present_frame();
            dcam_go->transform()->local_rotation = {0, 0.10f, 0, std::sqrt(1.0f - 0.01f)};
            dcam_go->transform()->mark_transform_changed();
            const int vw_c2 = dev.vertex_writes;
            render::render_camera_scene(dcam);
            expect(dev.vertex_writes == vw_c2 && particle_vb_cache_stats().hits == 1,
                   "subsequent camera rotations hit promoted unculled Mesh VB with 0 writes");
            dcam_go->transform()->local_rotation = {0, 0, 0, 1};
            dcam_go->transform()->mark_transform_changed();
            set_particle_frustum_cull_for_test(-1);
            for (Component* c : go_pc->components) retire_object(c);
            retire_object(go_pc);
        }

        // 4. Forward invalidations (emit, SetParticles/sync_nonempty, clear, local transform move, forget_mesh)
        //    + large batched billboard (>= 32 quads) promotion & draw-order preservation!
        {
            GameObject* fcam_go = make_go("pvb_fcam", {0, 0, -10});
            auto* fcam = new Camera();
            fcam->orthographic = true;
            fcam->orthographic_size = 10.0f;
            fcam->culling_mask = 1u << 3;
            fcam_go->add_component(fcam);

            auto [go_f, ps_f, pr_f] = make_pvb_ps("pvb_fwd_mesh", 6, fwd_mat, 4, 2, 0, 3);  // Local space, Mesh
            render::present_frame();
            reset_particle_vb_cache_stats();
            dev.vertex_writes = 0;
            render::render_camera_scene(fcam);  // frame 0
            render::present_frame();
            render::render_camera_scene(fcam);  // frame 1: promote
            expect(particle_vb_cache_stats().promotions == 1 && dev.live_dynamic_vbs == 1,
                   "forward ParticleVert24 Mesh promotes on frame 1");

            // Local-space transform move invalidates and updates persistent VB.
            render::present_frame();
            go_f->transform()->set_local_position({2.0f, 1.0f, 0.0f});
            const int vw_mv = dev.vertex_writes;
            render::render_camera_scene(fcam);
            expect(dev.vertex_writes == vw_mv + 1 && particle_vb_cache_stats().updates == 1,
                   "local-space emitter move invalidates persistent VB");

            // SetParticles / sync_nonempty invalidates.
            render::present_frame();
            ps_f->particles[0].position.x += 0.5f;
            sync_nonempty(ps_f);
            render::render_camera_scene(fcam);
            expect(particle_vb_cache_stats().updates == 2, "SetParticles/sync_nonempty invalidates persistent VB");

            // emit() grows particle count past current vb_cap_bytes -> demotes and rebuilds cleanly!
            render::present_frame();
            emit(ps_f, 4);
            render::render_camera_scene(fcam);
            expect(particle_vb_cache_stats().demotions >= 1 && ps_f->particle_count() == 10,
                   "emit() growth past persistent VB capacity demotes cleanly without corruption");

            // Re-promote and verify clear() stops drawing; retire Mesh (forget_mesh) frees persistent VB!
            render::present_frame();
            render::render_camera_scene(fcam);  // promote at 10 particles
            expect(particle_vb_cache_stats().resident_buffers == 1, "re-promoted at 10 particles");
            auto* tmp_mesh = new render::Mesh();
            tmp_mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(tri_pos), 3, true);
            tmp_mesh->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(tri_uv), 3, true);
            tmp_mesh->set_indices(-1, 0, tri_idx, 3, true, 0);
            pr_f->mesh_id = tmp_mesh->instance_id;
            render::present_frame();
            render::render_camera_scene(fcam);  // updates to tmp_mesh
            expect(particle_vb_cache_stats().resident_buffers == 1, "resident with tmp_mesh");
            retire_object(tmp_mesh);
            expect(particle_vb_cache_stats().resident_buffers == 0 && dev.live_dynamic_vbs == 0,
                   "retiring referenced Mesh (forget_mesh) immediately releases Mesh persistent VB");
            pr_f->mesh_id = mesh->instance_id;
            clear(ps_f);
            dev.draws.clear();
            render::render_camera_scene(fcam);
            expect(dev.draws.empty(), "clear() draws nothing");

            for (Component* c : go_f->components) retire_object(c);
            retire_object(go_f);

            // Large (>= 32 quads) batched billboard promotes cleanly while small neighbors stay unsplit,
            // preserving exact draw order [small_a (6), large_b (40), small_c (8)]!
            auto [go_sa, ps_sa, pr_sa] = make_pvb_ps("pvb_ba", 6, fwd_mat, 0, 0, 1, 3);
            auto [go_lb2, ps_lb2, pr_lb2] = make_pvb_ps("pvb_bb", 40, fwd_mat, 0, 0, 1, 3);
            auto [go_sc, ps_sc, pr_sc] = make_pvb_ps("pvb_bc", 8, fwd_mat, 0, 0, 1, 3);
            pr_sa->sorting_order = 1;
            pr_lb2->sorting_order = 2;
            pr_sc->sorting_order = 3;
            render::present_frame();
            reset_particle_vb_cache_stats();
            dev.draws.clear();
            render::render_camera_scene(fcam);  // frame 0: single merged batch of 54 quads (324 indices)
            expect(dev.draws.size() == 1 && dev.draws[0].index_count == 324u &&
                       particle_vb_cache_stats().resident_buffers == 0,
                   "batched billboards merge into 1 draw on frame 0 before steady promotion");
            render::present_frame();
            dev.draws.clear();
            render::render_camera_scene(fcam);  // frame 1: large_b (40 quads) promotes; exact order [6, 40, 8]
            expect(dev.draws.size() == 3 && dev.draws[0].index_count == 36u && dev.draws[1].index_count == 240u &&
                       dev.draws[2].index_count == 48u && particle_vb_cache_stats().promotions == 1 &&
                       particle_vb_cache_stats().resident_buffers == 1,
                   "large (>=32 quads) batched billboard promotes on frame 1 preserving exact draw order");
            gfx::Buffer* batch_pvb = dev.draws[1].vb;
            render::present_frame();
            dev.draws.clear();
            render::render_camera_scene(fcam);  // frame 2: large_b hits persistent VB!
            expect(dev.draws.size() == 3 && dev.draws[1].vb == batch_pvb && dev.draws[1].vb_off == 0u &&
                       particle_vb_cache_stats().hits == 1,
                   "large batched billboard hits persistent VB on frame 2 in exact draw order");

            for (GameObject* g : {go_sa, go_lb2, go_sc, fcam_go}) {
                for (Component* c : g->components) retire_object(c);
                retire_object(g);
            }
        }

        // 5. Idle-frame eviction (> 48 unseen frames) and strict LRU total byte budget enforcement!
        {
            auto [go_e1, ps_e1, pr_e1] = make_pvb_ps("pvb_lru1", 10, lit_mat, 4, 2, 1, 0);  // 10*3*48 = 1440 B
            auto [go_e2, ps_e2, pr_e2] = make_pvb_ps("pvb_lru2", 10, lit_mat, 4, 2, 1, 0);  // 1440 B
            auto [go_e3, ps_e3, pr_e3] = make_pvb_ps("pvb_lru3", 10, lit_mat, 4, 2, 1, 0);  // 1440 B
            pr_e2->enabled = false;
            pr_e3->enabled = false;
            // Tight budget: fits at most 2 buffers (2 * 1440 = 2880 <= 3200 < 3 * 1440 = 4320).
            set_particle_vb_cache_budget_for_test(3200);
            reset_particle_vb_cache_stats();

            // Promote e1 on frames N, N+1.
            render::present_frame();
            render::render_camera_scene(dcam);
            render::present_frame();
            render::render_camera_scene(dcam);
            expect(particle_vb_cache_stats().resident_buffers == 1, "LRU test: e1 promoted");

            // Promote e2 on frames N+2, N+3 (e1 unseen on N+2, N+3 -> older LRU timestamp).
            pr_e1->enabled = false;
            pr_e2->enabled = true;
            render::present_frame();
            render::render_camera_scene(dcam);
            render::present_frame();
            render::render_camera_scene(dcam);
            expect(particle_vb_cache_stats().resident_buffers == 2 && particle_vb_cache_stats().resident_bytes <= 3200,
                   "LRU test: e1 and e2 both fit inside 3200B budget");

            // Promote e3 on frames N+4, N+5 -> must evict oldest (e1) and stay <= 3200B!
            pr_e2->enabled = false;
            pr_e3->enabled = true;
            render::present_frame();
            render::render_camera_scene(dcam);
            render::present_frame();
            render::render_camera_scene(dcam);
            const ParticleVBCacheStats s_lru = particle_vb_cache_stats();
            expect(s_lru.resident_buffers == 2 && s_lru.resident_bytes <= 3200 && s_lru.evictions == 1 &&
                       dev.live_dynamic_vbs == 2,
                   "LRU budget cap evicts oldest persistent VB and keeps resident_bytes strictly within budget");

            // Idle-frame eviction: advance 56 frames without drawing e2/e3, then draw e1 once -> sweeps & frees e2, e3!
            set_particle_vb_cache_budget_for_test(0);
            pr_e3->enabled = false;
            for (int f = 0; f < 56; ++f) render::present_frame();
            pr_e1->enabled = true;
            render::render_camera_scene(dcam);  // e1 is frame 0 (transient); sync_context sweeps idle e2 & e3!
            const ParticleVBCacheStats s_idle = particle_vb_cache_stats();
            expect(s_idle.resident_buffers == 0 && dev.live_dynamic_vbs == 0 && s_idle.evictions >= 3,
                   "idle sweep evicts persistent VBs unseen for > 48 frames");

            for (GameObject* g : {go_e1, go_e2, go_e3}) {
                for (Component* c : g->components) retire_object(c);
                retire_object(g);
            }
        }

        expect(dev.update_buffer_calls == 0, "persistent VB cache never calls update_buffer (GXM safety invariant)");
        set_particle_vb_cache_for_test(-1);
        set_particle_vb_cache_budget_for_test(0);
        render::set_device_for_test(nullptr);
        expect(dev.live_dynamic_vbs == 0 && dev.live_static_ibs == 0,
               "set_device_for_test(nullptr) releases all persistent particle VBs and static IBs with 0 leaks");
        for (GameObject* g : {dcam_go, dcam2_go}) {
            for (Component* c : g->components) retire_object(c);
            retire_object(g);
        }
        retire_object(mesh);
        retire_object(fwd_mat);
        retire_object(fwd_sh);
        retire_object(lit_mat);
        retire_object(lit_sh);
        flush_graveyard();
    }

    // --- Tight-cropped Sprites-mode TextureSheetAnimation, Velocity alignment, and 3D rotations ---------------------
    {
        auto read_pos = [](render::Mesh* m) {
            std::vector<uint8_t> raw;
            m->get_channel(0, gfx::AttribFormat::Float32, 3, raw);
            std::vector<Vector3> out(raw.size() / sizeof(Vector3));
            if (!out.empty()) std::memcpy(out.data(), raw.data(), raw.size());
            return out;
        };
        auto read_uv = [](render::Mesh* m) {
            std::vector<uint8_t> raw;
            m->get_channel(4, gfx::AttribFormat::Float32, 2, raw);
            std::vector<Vector2> out(raw.size() / sizeof(Vector2));
            if (!out.empty()) std::memcpy(out.data(), raw.data(), raw.size());
            return out;
        };

        // 1. Tight-cropped & multi-sprite TextureSheetAnimation sizing and renderer/sprite pivots.
        {
            auto* tex = new render::Texture2D();
            tex->width = 320;
            tex->height = 64;
            auto* sp_full = new render::Sprite();
            sp_full->texture = tex;
            sp_full->rect = {0, 0, 160, 64};
            sp_full->texture_rect = {0, 0, 160, 64};
            sp_full->pivot_norm = {0.5f, 0.5f};

            auto* sp_crop = new render::Sprite();
            sp_crop->texture = tex;
            sp_crop->rect = {160, 0, 160, 64};
            sp_crop->texture_rect = {180, 12, 32, 8};
            sp_crop->texture_rect_offset = {20, 12};
            sp_crop->pivot_norm = {0.5f, 0.5f};

            auto* sp_crop_piv = new render::Sprite();
            sp_crop_piv->texture = tex;
            sp_crop_piv->rect = {160, 0, 160, 64};
            sp_crop_piv->texture_rect = {180, 12, 32, 16};
            sp_crop_piv->texture_rect_offset = {20, 12};
            sp_crop_piv->pivot_norm = {0.25f, 0.75f};

            ParticleSystem* ps = make_system("sprite-crop");
            auto* pr = new ParticleSystemRenderer();
            ps->game_object->add_component(pr);
            pr->max_particle_size = 10.0f;
            ps->edit().main.simulation_space = 1;
            ps->edit().main.start_size = MinMaxCurve(2.0f);
            TextureSheetModule& ts = ps->edit().texture_sheet.ensure();
            ts.enabled = true;
            ts.mode = 1;
            ts.frame_over_time = MinMaxCurve(0.0f);
            ts.start_frame = MinMaxCurve(0.0f);
            ts.sprite_ids = {sp_crop->instance_id};
            play(ps);
            emit(ps, 1);
            auto* mesh = new render::Mesh();

            // Single tight-cropped 32x8 inside 160x64: aspect follows texture_rect (1, 8/32 = 0.25), not rect (1, 0.4).
            bake_mesh(pr, nullptr, 3, mesh);
            auto v = read_pos(mesh);
            expect(v.size() == 4 && near(v[2].x - v[0].x, 2.0f) && near(v[2].y - v[0].y, 0.5f),
                   "single tight-cropped sprite uses texture_rect aspect (2 x 0.5, not 2 x 0.8)");

            // Renderer pivot scales by pre-aspect particle size (2.0), not post-aspect sprite height (0.5).
            pr->pivot = {0.5f, -0.25f, 0.0f};
            bake_mesh(pr, nullptr, 3, mesh);
            v = read_pos(mesh);
            expect(v.size() == 4 && near(0.5f * (v[0].x + v[2].x), 1.0f) && near(0.5f * (v[0].y + v[2].y), -0.5f),
                   "renderer pivot applies in pre-aspect particle size");
            pr->pivot = {0.0f, 0.0f, 0.0f};

            // Off-center sprite pivot (0.25, 0.75) on tight-cropped 32x16 sprite (size 2 x 1).
            ps->edit().texture_sheet.ensure().sprite_ids = {sp_crop_piv->instance_id};
            bake_mesh(pr, nullptr, 3, mesh);
            v = read_pos(mesh);
            expect(v.size() == 4 && near(v[0].x, -0.5f) && near(v[2].x, 1.5f) && near(v[0].y, -0.75f) &&
                       near(v[2].y, 0.25f),
                   "tight-cropped sprite with custom pivot places quad via normalized sprite pivot");

            // Multi-sprite [Full 160x64, Tight 32x8]: frame 1 shrinks to (32/160, 8/160) * startSize = (0.4, 0.1).
            TextureSheetModule& ts2 = ps->edit().texture_sheet.ensure();
            ts2.sprite_ids = {sp_full->instance_id, sp_crop->instance_id};
            ts2.start_frame = MinMaxCurve(0.5f);
            bake_mesh(pr, nullptr, 3, mesh);
            v = read_pos(mesh);
            auto uv = read_uv(mesh);
            expect(v.size() == 4 && near(v[2].x - v[0].x, 0.4f) && near(v[2].y - v[0].y, 0.1f) &&
                       near(uv[0].x, 180.0f / 320.0f) && near(uv[2].x, 212.0f / 320.0f),
                   "multi-sprite tight-cropped frame scales by texture_rect / sprites[0].texture_rect.width");

            // Reversed [Tight 32x8, Full 160x64]: frame 1 scales up to (160/32, 64/32) * 2 = (10, 4), and bounds cover it.
            ps->edit().texture_sheet.ensure().sprite_ids = {sp_crop->instance_id, sp_full->instance_id};
            bake_mesh(pr, nullptr, 3, mesh);
            v = read_pos(mesh);
            Vector3 bc{}, be{};
            const bool got_bounds = renderer_world_bounds(pr, bc, be);
            expect(v.size() == 4 && near(v[2].x - v[0].x, 10.0f) && near(v[2].y - v[0].y, 4.0f) && got_bounds &&
                       be.x >= 5.0f && be.y >= 2.0f,
                   "multi-sprite frame larger than sprite[0] scales up and expands renderer_world_bounds");

            retire_object(mesh);
            for (Component* c : ps->game_object->components) retire_object(c);
            retire_object(ps->game_object);
            retire_object(sp_full);
            retire_object(sp_crop);
            retire_object(sp_crop_piv);
            retire_object(tex);
            flush_graveyard();
        }

        // 2. ParticleSystemRenderSpace.Velocity (render_alignment == 4) + startRotation3D = (pi/2, pi/2, 0).
        {
            constexpr float kHalfPi = 1.57079632679f;
            ParticleSystem* ps = make_system("vel-align");
            auto* pr = new ParticleSystemRenderer();
            ps->game_object->add_component(pr);
            pr->render_mode = 0;
            pr->render_alignment = 4;  // Velocity
            pr->max_particle_size = 10.0f;
            SystemConfig& cfg = ps->edit();
            cfg.main.simulation_space = 1;
            cfg.main.size3d = true;
            cfg.main.start_size = MinMaxCurve(2.0f);
            cfg.main.start_size_y = MinMaxCurve(1.0f);
            cfg.main.start_size_z = MinMaxCurve(1.0f);
            cfg.main.rotation3d = true;
            cfg.main.start_rotation_x = MinMaxCurve(kHalfPi);
            cfg.main.start_rotation_y = MinMaxCurve(kHalfPi);
            cfg.main.start_rotation = MinMaxCurve(0.0f);
            play(ps);
            emit(ps, 1);

            auto* mesh = new render::Mesh();
            const Vector3 xy_vels[4] = {{1, 0, 0}, {0, 1, 0}, {-1, 0, 0}, {1, 1, 0}};
            bool xy_ok = true;
            for (const Vector3& vel : xy_vels) {
                ps->particles[0].position = {0, 0, 0};
                ps->particles[0].velocity = vel;
                bake_mesh(pr, nullptr, 3, mesh);
                auto v = read_pos(mesh);
                if (v.size() != 4) { xy_ok = false; break; }
                // Quad corners: 0=(bl), 1=(tl), 2=(tr), 3=(br). +X edge is v[3]-v[0] (length 2), +Y is v[1]-v[0] (length 1).
                const Vector3 ex = {v[3].x - v[0].x, v[3].y - v[0].y, v[3].z - v[0].z};
                const Vector3 ey = {v[1].x - v[0].x, v[1].y - v[0].y, v[1].z - v[0].z};
                const Vector3 dir = normalized(vel);
                const Vector3 n = normalized(cross(ex, ey));
                // Faces Z camera (all z == 0, normal == +Z) and +X aligns along velocity!
                if (!near(v[0].z, 0.0f) || !near(v[2].z, 0.0f) || !near(n.z, 1.0f, 1e-3f) ||
                    !near(ex.x, dir.x * 2.0f, 1e-3f) || !near(ex.y, dir.y * 2.0f, 1e-3f) ||
                    !near(length(ey), 1.0f, 1e-3f)) {
                    xy_ok = false;
                }
            }
            expect(xy_ok,
                   "Velocity alignment + startRotation3D(pi/2,pi/2,0) faces XY camera with +X along velocity");

            // Zero-velocity fallback uses identity alignment basis: with rot=(pi/2,pi/2,0), +X maps to +Z, +Y maps to +X.
            ps->particles[0].velocity = {0, 0, 0};
            bake_mesh(pr, nullptr, 3, mesh);
            auto vz = read_pos(mesh);
            expect(vz.size() == 4 && near(vz[3].z - vz[0].z, 2.0f) && near(vz[1].x - vz[0].x, 1.0f),
                   "Velocity alignment zero-velocity fallback uses identity basis before 3D rotation");

            // Collinear velocity (0, 0, -1) with zero rotation stays orthonormal without NaN.
            ps->particles[0].rotation = {0, 0, 0};
            ps->particles[0].velocity = {0, 0, -1};
            bake_mesh(pr, nullptr, 3, mesh);
            auto vnz = read_pos(mesh);
            expect(vnz.size() == 4 && near(vnz[3].x - vnz[0].x, 2.0f) && near(vnz[1].y - vnz[0].y, -1.0f) &&
                       near(vnz[0].z, 0.0f),
                   "Velocity alignment handles collinear -Z velocity cleanly");

            // Camera independence: rotated camera produces identical vertices for Velocity alignment.
            GameObject* cam_go = make_go("vel-cam", {-10, 0, 0});
            cam_go->transform()->local_rotation = {0.0f, std::sin(kHalfPi * 0.5f), 0.0f, std::cos(kHalfPi * 0.5f)};
            auto* cam = new Camera();
            cam->orthographic = true;
            cam->orthographic_size = 5.0f;
            cam_go->add_component(cam);
            ps->particles[0].velocity = {1, 1, 1};
            bake_mesh(pr, nullptr, 3, mesh);
            auto v_id = read_pos(mesh);
            bake_mesh(pr, cam, 3, mesh);
            auto v_rot = read_pos(mesh);
            bool cam_indep = (v_id.size() == 4 && v_rot.size() == 4);
            for (size_t i = 0; cam_indep && i < 4; i++) {
                if (!near(v_id[i].x, v_rot[i].x) || !near(v_id[i].y, v_rot[i].y) || !near(v_id[i].z, v_rot[i].z))
                    cam_indep = false;
            }
            expect(cam_indep, "Velocity alignment is camera-independent");

            // 3. 3D start rotations on World, Local, View alignments + 3D RotationOverLifetime & RotationBySpeed.
            constexpr float kDeg2Rad = 3.14159265359f / 180.0f;
            ps->particles[0].rotation = {30.0f * kDeg2Rad, 45.0f * kDeg2Rad, 60.0f * kDeg2Rad};
            pr->render_alignment = 1;  // World
            bake_mesh(pr, nullptr, 3, mesh);
            auto vw = read_pos(mesh);
            // World: +X axis = 2*(0.047368, -0.75, 0.65974), +Y axis = (0.789149, 0.433012, 0.435595)
            const Vector3 wx = {vw[3].x - vw[0].x, vw[3].y - vw[0].y, vw[3].z - vw[0].z};
            const Vector3 wy = {vw[1].x - vw[0].x, vw[1].y - vw[0].y, vw[1].z - vw[0].z};
            expect(vw.size() == 4 && near(wx.x, 0.094736f, 2e-3f) && near(wx.y, -1.5f, 2e-3f) &&
                       near(wx.z, 1.31948f, 2e-3f) && near(wy.x, 0.789149f, 2e-3f) && near(wy.y, 0.433012f, 2e-3f) &&
                       near(wy.z, 0.435595f, 2e-3f),
                   "3D rotation on World alignment matches Unity ZXY Euler convention");

            // View alignment negates Z relative to World on identity camera.
            pr->render_alignment = 0;  // View
            bake_mesh(pr, nullptr, 3, mesh);
            auto vv = read_pos(mesh);
            const Vector3 vx = {vv[3].x - vv[0].x, vv[3].y - vv[0].y, vv[3].z - vv[0].z};
            expect(vv.size() == 4 && near(vx.x, wx.x, 2e-3f) && near(vx.y, wx.y, 2e-3f) && near(vx.z, -wx.z, 2e-3f),
                   "3D rotation on View alignment uses camera view-facing basis");

            // Local alignment composes emitter rotation (90 deg about Z) with 3D particle rotation.
            pr->render_alignment = 2;  // Local
            ps->game_object->transform()->local_rotation = {0.0f, 0.0f, std::sin(kHalfPi * 0.5f),
                                                            std::cos(kHalfPi * 0.5f)};
            bake_mesh(pr, nullptr, 3, mesh);
            auto vl = read_pos(mesh);
            const Vector3 lx = {vl[3].x - vl[0].x, vl[3].y - vl[0].y, vl[3].z - vl[0].z};
            expect(vl.size() == 4 && near(lx.x, -wx.y, 2e-3f) && near(lx.y, wx.x, 2e-3f) && near(lx.z, wx.z, 2e-3f),
                   "3D rotation on Local alignment composes with emitter rotation");

            // RotationOverLifetime + RotationBySpeed separateAxes integrate all 3 axes.
            ps->particles.clear();
            SystemConfig& rc = ps->edit();
            rc.main.start_rotation_x = MinMaxCurve(0.0f);
            rc.main.start_rotation_y = MinMaxCurve(0.0f);
            rc.main.start_rotation = MinMaxCurve(0.0f);
            RotationModule& rol = rc.rotation.ensure();
            rol.enabled = true;
            rol.separate_axes = true;
            rol.x = MinMaxCurve(1.0f);
            rol.y = MinMaxCurve(2.0f);
            rol.z = MinMaxCurve(3.0f);
            emit(ps, 1);
            step(ps, 0.25f);
            expect(ps->particle_count() == 1 && near(ps->particles[0].rotation.x, 0.25f) &&
                       near(ps->particles[0].rotation.y, 0.50f) && near(ps->particles[0].rotation.z, 0.75f),
                   "RotationOverLifetime separateAxes integrates x, y, z rotations");

            rol.enabled = false;
            RotationBySpeedModule& rbs = rc.rotation_by_speed.ensure();
            rbs.enabled = true;
            rbs.separate_axes = true;
            rbs.range = {0.0f, 2.0f};
            rbs.x = MinMaxCurve(4.0f);
            rbs.y = MinMaxCurve(6.0f);
            rbs.z = MinMaxCurve(8.0f);
            ps->particles[0].rotation = {0, 0, 0};
            ps->particles[0].velocity = {1, 0, 0};
            step(ps, 0.5f);
            expect(ps->particle_count() == 1 && near(ps->particles[0].rotation.x, 2.0f) &&
                       near(ps->particles[0].rotation.y, 3.0f) && near(ps->particles[0].rotation.z, 4.0f),
                   "RotationBySpeed separateAxes integrates x, y, z rotations");

            rol.enabled = true;
            ps->particles[0].rotation = {0, 0, 0};
            step(ps, 0.25f);
            const Particle* both = ps->particles.empty() ? nullptr : &ps->particles[0];
            expect(both && both->angular_velocity.x == 1 && both->angular_velocity.y == 2 &&
                       both->angular_velocity.z == 3 && both->rotation.x == 1.25f &&
                       both->rotation.y == 2 && both->rotation.z == 2.75f,
                   "speed rotation adds to integrated spin without replacing lifetime angular velocity");

            retire_object(mesh);
            for (Component* c : cam_go->components) retire_object(c);
            retire_object(cam_go);
            for (Component* c : ps->game_object->components) retire_object(c);
            retire_object(ps->game_object);
            flush_graveyard();
        }
    }

    // --- system_uses_unorm8_color() LDR vs HDR color source classification ------------------------------------------
    {
        SystemConfig c;
        expect(system_uses_unorm8_color(c), "default SystemConfig uses UNorm8 color");

        // Constant ColorOverLifetime: LDR -> true, HDR (> 1.0) or negative (< 0.0) or NaN -> false.
        ColorModule& col = c.color.ensure();
        col.enabled = true;
        col.gradient.mode = kColor;
        col.gradient.max_color = {0.0f, 0.5f, 1.0f, 0.25f};
        expect(system_uses_unorm8_color(c), "LDR constant ColorOverLifetime uses UNorm8");
        col.gradient.max_color = {1.5f, 1.0f, 1.0f, 1.0f};
        expect(!system_uses_unorm8_color(c), "HDR constant ColorOverLifetime (> 1.0) uses Float32");
        col.gradient.max_color = {0.5f, -0.01f, 0.5f, 1.0f};
        expect(!system_uses_unorm8_color(c), "negative constant ColorOverLifetime (< 0.0) uses Float32");
        col.gradient.max_color = {0.5f, 0.5f, 0.5f, 1.2f};
        expect(!system_uses_unorm8_color(c), "HDR alpha constant ColorOverLifetime (> 1.0) uses Float32");
        col.gradient.max_color = {NAN, 1.0f, 1.0f, 1.0f};
        expect(!system_uses_unorm8_color(c), "NaN ColorOverLifetime uses Float32");
        col.enabled = false;
        expect(system_uses_unorm8_color(c), "disabled ColorOverLifetime with HDR stops still uses UNorm8");

        // Gradient mode (kGradient) + RandomColor mode (kRandomColor).
        col.enabled = true;
        col.gradient.mode = kGradient;
        Gradient& mg = col.gradient.edit_max_gradient();
        mg.color_count = 3;
        mg.colors[0] = {1.0f, 0.8f, 0.2f, 1.0f};
        mg.colors[1] = {0.2f, 0.4f, 1.0f, 1.0f};
        mg.colors[2] = {0.0f, 0.0f, 0.0f, 1.0f};
        mg.alpha_count = 2;
        mg.alphas[0] = 1.0f;
        mg.alphas[1] = 0.0f;
        expect(system_uses_unorm8_color(c), "LDR kGradient ColorOverLifetime uses UNorm8");
        col.gradient.mode = kRandomColor;
        expect(system_uses_unorm8_color(c), "LDR kRandomColor ColorOverLifetime uses UNorm8");
        mg.colors[1].b = 2.0f;
        expect(!system_uses_unorm8_color(c), "HDR stop in kRandomColor ColorOverLifetime uses Float32");
        col.gradient.mode = kGradient;
        expect(!system_uses_unorm8_color(c), "HDR stop in kGradient ColorOverLifetime uses Float32");
        mg.colors[1].b = 1.0f;
        mg.alphas[0] = 1.5f;
        expect(!system_uses_unorm8_color(c), "HDR alpha stop in kGradient ColorOverLifetime uses Float32");
        mg.alphas[0] = 1.0f;

        // kTwoColors and kTwoGradients.
        col.gradient.mode = kTwoColors;
        col.gradient.min_color = {0.1f, 0.2f, 0.3f, 0.4f};
        col.gradient.max_color = {0.9f, 0.8f, 0.7f, 1.0f};
        expect(system_uses_unorm8_color(c), "LDR kTwoColors ColorOverLifetime uses UNorm8");
        col.gradient.min_color.g = 1.1f;
        expect(!system_uses_unorm8_color(c), "HDR min_color in kTwoColors uses Float32");
        col.gradient.min_color.g = 0.2f;

        col.gradient.mode = kTwoGradients;
        Gradient& ming = col.gradient.edit_min_gradient();
        ming.color_count = 2;
        ming.colors[0] = {0.2f, 0.3f, 0.4f, 1.0f};
        ming.colors[1] = {0.5f, 0.6f, 0.7f, 1.0f};
        expect(system_uses_unorm8_color(c), "LDR kTwoGradients ColorOverLifetime uses UNorm8");
        ming.colors[1].r = 2.5f;
        expect(!system_uses_unorm8_color(c), "HDR stop in min_gradient of kTwoGradients uses Float32");
        ming.colors[1].r = 0.5f;
        col.enabled = false;

        // ColorBySpeed: LDR -> true, HDR -> false.
        ColorBySpeedModule& cbs = c.color_by_speed.ensure();
        cbs.enabled = true;
        cbs.gradient.mode = kGradient;
        cbs.gradient.edit_max_gradient().colors[0] = {0.5f, 0.5f, 0.5f, 1.0f};
        cbs.gradient.edit_max_gradient().colors[1] = {1.0f, 1.0f, 1.0f, 1.0f};
        expect(system_uses_unorm8_color(c), "LDR ColorBySpeed gradient uses UNorm8");
        cbs.gradient.edit_max_gradient().colors[1].g = 1.25f;
        expect(!system_uses_unorm8_color(c), "HDR ColorBySpeed gradient uses Float32");
        cbs.enabled = false;

        // startColor: LDR -> true, HDR -> false.
        c.main.start_color.mode = kColor;
        c.main.start_color.max_color = {1.0f, 1.0f, 1.0f, 1.0f};
        expect(system_uses_unorm8_color(c), "LDR startColor uses UNorm8");
        c.main.start_color.max_color = {2.0f, 1.0f, 1.0f, 1.0f};
        expect(!system_uses_unorm8_color(c), "HDR startColor uses Float32");
    }

    // --- Fast kTwoConstants ballistic simulation + compute_world_bounds + ortho XY billboard culling ---
    {
        // 1. MinMaxCurve::needs_random() skips degenerate equal-bounds kTwoConstants.
        MinMaxCurve eq;
        eq.mode = kTwoConstants;
        eq.min_scalar = 0.0f;
        eq.scalar = 0.0f;
        expect(!eq.needs_random(), "kTwoConstants with min == max does not need random");
        eq.min_scalar = -1.0f;
        eq.scalar = 1.0f;
        expect(eq.needs_random(), "kTwoConstants with min != max needs random");
        eq.min_scalar = NAN;
        eq.scalar = NAN;
        expect(eq.needs_random(), "kTwoConstants with NaN conservatively needs random");

        // 2. ForceModule + RotationModule kTwoConstants fast_ballistic parity against general path
        //    (forced onto the general path via a no-op LimitVelocityModule with huge limit & zero drag).
        auto make_two_const_system = [&](bool force_slow, bool three_axis_force, bool sep_rot) {
            GameObject* go = make_go(force_slow ? "two_const_slow" : "two_const_fast");
            Transform* tf = go->transform();
            tf->local_position = {1.5f, 2.5f, -0.5f};
            // 90 deg about X (like downward snow emitter)
            tf->local_rotation = {0.70710678f, 0.0f, 0.0f, 0.70710678f};
            auto* ps = new ParticleSystem();
            go->add_component(ps);
            SystemConfig& cfg = ps->edit();
            cfg.main.duration = 5.0f;
            cfg.main.looping = true;
            cfg.main.simulation_space = 1;  // World
            cfg.main.auto_random_seed = false;
            cfg.main.random_seed = 0x13579bdfu;
            cfg.main.max_particles = 128;
            cfg.main.start_lifetime.mode = kTwoConstants;
            cfg.main.start_lifetime.min_scalar = 4.0f;
            cfg.main.start_lifetime.scalar = 8.0f;
            cfg.main.start_speed.mode = kTwoConstants;
            cfg.main.start_speed.min_scalar = 1.0f;
            cfg.main.start_speed.scalar = 2.5f;
            cfg.main.start_size.mode = kConstant;
            cfg.main.start_size.scalar = 0.25f;
            cfg.emission.rate_over_time = MinMaxCurve(60.0f);
            cfg.shape.type = kBox;
            cfg.shape.scale = {20.0f, 1.0f, 1.0f};
            ForceModule& fm = cfg.force.ensure();
            fm.enabled = true;
            fm.world_space = false;
            fm.x.mode = kTwoConstants;
            fm.x.min_scalar = 1.0f;
            fm.x.scalar = -1.0f;
            fm.y.mode = kTwoConstants;
            fm.y.min_scalar = three_axis_force ? -0.5f : 0.0f;
            fm.y.scalar = three_axis_force ? 0.5f : 0.0f;
            fm.z.mode = kTwoConstants;
            fm.z.min_scalar = three_axis_force ? 0.2f : 0.0f;
            fm.z.scalar = three_axis_force ? -0.3f : 0.0f;
            RotationModule& rm = cfg.rotation.ensure();
            rm.enabled = true;
            rm.separate_axes = sep_rot;
            rm.z.mode = kTwoConstants;
            rm.z.min_scalar = 0.0f;
            rm.z.scalar = 1.5707963f;
            if (sep_rot) {
                rm.x.mode = kTwoConstants;
                rm.x.min_scalar = -0.5f;
                rm.x.scalar = 0.5f;
                rm.y.mode = kConstant;
                rm.y.scalar = 0.25f;
            }
            if (force_slow) {
                LimitVelocityModule& lm = cfg.limit_velocity.ensure();
                lm.enabled = true;
                lm.magnitude = MinMaxCurve(1e6f);
                lm.drag = MinMaxCurve(0.0f);
                lm.dampen = 0.0f;
            }
            play(ps);
            for (int f = 0; f < 40; ++f) step(ps, 1.0f / 60.0f);
            return ps;
        };

        ParticleSystem* fast_1ax = make_two_const_system(false, false, false);
        ParticleSystem* slow_1ax = make_two_const_system(true, false, false);
        expect(!fast_1ax->particles.empty() && fast_1ax->particles.size() == slow_1ax->particles.size() &&
                   std::memcmp(fast_1ax->particles.data(), slow_1ax->particles.data(),
                               fast_1ax->particles.size() * sizeof(Particle)) == 0,
               "fast_ballistic 1-axis kTwoConstants Force+Rotation is bit-identical to general path");

        ParticleSystem* fast_3ax = make_two_const_system(false, true, true);
        ParticleSystem* slow_3ax = make_two_const_system(true, true, true);
        expect(!fast_3ax->particles.empty() && fast_3ax->particles.size() == slow_3ax->particles.size() &&
                   std::memcmp(fast_3ax->particles.data(), slow_3ax->particles.data(),
                               fast_3ax->particles.size() * sizeof(Particle)) == 0,
               "fast_ballistic 3-axis kTwoConstants Force+Rotation3D is bit-identical to general path");

        // 3. ParticleSystemRenderer::compute_world_bounds() and compute_local_bounds() in World and Local space.
        {
            GameObject* parent = make_go("bounds_parent");
            parent->transform()->local_position = {10.0f, -5.0f, 2.0f};
            GameObject* child = make_go("bounds_child");
            child->transform()->set_parent(parent->transform(), false);
            child->transform()->local_position = {3.0f, 4.0f, 0.0f};
            child->transform()->local_rotation = {0.70710678f, 0.0f, 0.0f, 0.70710678f};
            auto* ps = new ParticleSystem();
            child->add_component(ps);
            auto* pr = new ParticleSystemRenderer();
            child->add_component(pr);
            ps->edit().main.simulation_space = 1;  // World
            Particle p0{}, p1{};
            p0.position = {-2.0f, 1.0f, 0.0f};
            p0.start_size = {2.0f, 2.0f, 2.0f};
            p0.lifetime = p0.start_lifetime = 1.0f;
            p1.position = {6.0f, 5.0f, 4.0f};
            p1.start_size = {4.0f, 4.0f, 4.0f};
            p1.lifetime = p1.start_lifetime = 1.0f;
            ps->particles = {p0, p1};
            Vector3 wc{}, we{};
            pr->compute_world_bounds(wc, we);
            // X: [-3, 8] -> c=2.5, e=5.5; Y: [0, 7] -> c=3.5, e=3.5; Z: [-1, 6] -> c=2.5, e=3.5
            expect(near(wc.x, 2.5f) && near(wc.y, 3.5f) && near(wc.z, 2.5f) &&
                       near(we.x, 5.5f) && near(we.y, 3.5f) && near(we.z, 3.5f),
                   "ParticleSystemRenderer::compute_world_bounds matches exact world AABB");

            // Local bounds: verify hoisted inverse matrix matches Transform::inverse_transform_point.
            Vector3 lc{}, le{};
            pr->compute_local_bounds(lc, le);
            const Vector3 l0 = child->transform()->inverse_transform_point(p0.position);
            const Vector3 l1 = child->transform()->inverse_transform_point(p1.position);
            const Vector3 exp_lo{std::min(l0.x - 1.0f, l1.x - 2.0f), std::min(l0.y - 1.0f, l1.y - 2.0f),
                                 std::min(l0.z - 1.0f, l1.z - 2.0f)};
            const Vector3 exp_hi{std::max(l0.x + 1.0f, l1.x + 2.0f), std::max(l0.y + 1.0f, l1.y + 2.0f),
                                 std::max(l0.z + 1.0f, l1.z + 2.0f)};
            expect(near(lc.x, (exp_lo.x + exp_hi.x) * 0.5f) && near(lc.y, (exp_lo.y + exp_hi.y) * 0.5f) &&
                       near(lc.z, (exp_lo.z + exp_hi.z) * 0.5f) && near(le.x, (exp_hi.x - exp_lo.x) * 0.5f) &&
                       near(le.y, (exp_hi.y - exp_lo.y) * 0.5f) && near(le.z, (exp_hi.z - exp_lo.z) * 0.5f),
                   "ParticleSystemRenderer::compute_local_bounds matches inverse_transform_point");

            // Local simulation space world bounds cover every particle's world position + half-size.
            ps->edit().main.simulation_space = 0;  // Local
            pr->compute_world_bounds(wc, we);
            const Vector3 w0 = child->transform()->transform_point(p0.position);
            const Vector3 w1 = child->transform()->transform_point(p1.position);
            const bool covers = (w0.x - 1.0f >= wc.x - we.x - 1e-3f) && (w0.x + 1.0f <= wc.x + we.x + 1e-3f) &&
                                (w1.y - 2.0f >= wc.y - we.y - 1e-3f) && (w1.y + 2.0f <= wc.y + we.y + 1e-3f) &&
                                (w1.z - 2.0f >= wc.z - we.z - 1e-3f) && (w1.z + 2.0f <= wc.z + we.z + 1e-3f);
            expect(covers, "ParticleSystemRenderer::compute_world_bounds covers rotated local-space particles");
        }

        // 4. fast_sincos accuracy directly across quadrants + BakeMesh rotated corners.
        {
            const float angles[] = {-9000.0f, -100.0f, -3.5f, -0.75f, 0.0f, 0.42f, 1.5707963f, 3.1415926f, 25.0f, 9000.0f};
            float max_sc_err = 0.0f;
            for (float a : angles) {
                float fs = 0.0f, fc = 0.0f;
                fast_sincos(a, fs, fc);
                max_sc_err = std::max(max_sc_err, std::fabs(fs - std::sin(a)));
                max_sc_err = std::max(max_sc_err, std::fabs(fc - std::cos(a)));
            }
            expect(max_sc_err < 1e-5f, "fast_sincos matches std::sin/std::cos within 1e-5 across all quadrants");

            GameObject* go = make_go("fast_sincos_rot");
            auto* ps = new ParticleSystem();
            go->add_component(ps);
            auto* pr = new ParticleSystemRenderer();
            go->add_component(pr);
            ps->edit().main.simulation_space = 1;
            for (float a : angles) {
                Particle p{};
                p.position = {0.0f, 0.0f, 0.0f};
                p.start_size = {2.0f, 2.0f, 2.0f};
                p.rotation = {0.0f, 0.0f, a};
                p.lifetime = p.start_lifetime = 1.0f;
                p.start_color = 0xffffffffu;
                ps->particles.push_back(p);
            }
            auto* mesh = new render::Mesh();
            expect(bake_mesh(pr, nullptr, 3, mesh) && mesh->vertex_count() == int(std::size(angles) * 4),
                   "BakeMesh rotated particles across quadrants");
            std::vector<uint8_t> bytes;
            expect(mesh->read_channel(0, gfx::AttribFormat::Float32, 3, bytes), "read rotated BakeMesh positions");
            const auto* pos = reinterpret_cast<const Vector3*>(bytes.data());
            float max_err = 0.0f;
            for (size_t i = 0; i < std::size(angles); ++i) {
                const float a = -angles[i];
                const float ca = std::cos(a), sa = std::sin(a);
                // dst[0] is (-ax - ay) with hx=hy=1: ax=(ca,sa), ay=(-sa,ca) => (-ca+sa, -sa-ca)
                const float ex = -ca + sa, ey = -sa - ca;
                max_err = std::max(max_err, std::fabs(pos[i * 4].x - ex));
                max_err = std::max(max_err, std::fabs(pos[i * 4].y - ey));
            }
            expect(max_err < 1e-5f, "billboard corners match std::sin/std::cos within 1e-5");
        }

        // 5. kTwoConstants zero-span Y/Z force (e.g. Snow ForceModule x=[-1,1], y=[0,0], z=[0,0]) hits the
        // specialized single-axis ballistic loop and matches the generic path identically.
        {
            GameObject* go_fast = make_go("snow_fast");
            auto* ps_fast = new ParticleSystem();
            go_fast->add_component(ps_fast);
            auto& fc = ps_fast->edit().force.ensure();
            fc.enabled = true;
            fc.x.mode = kTwoConstants;
            fc.x.min_scalar = -1.0f;
            fc.x.scalar = 1.0f;
            fc.y.mode = kTwoConstants;
            fc.y.min_scalar = 0.0f;
            fc.y.scalar = 0.0f;
            fc.z.mode = kTwoConstants;
            fc.z.min_scalar = 0.0f;
            fc.z.scalar = 0.0f;
            auto& rc = ps_fast->edit().rotation.ensure();
            rc.enabled = true;
            rc.separate_axes = false;
            rc.z.mode = kTwoConstants;
            rc.z.min_scalar = -1.5f;
            rc.z.scalar = 1.5f;

            // Reference system: identical config + a no-op velocity curve forcing the generic loop.
            GameObject* go_ref = make_go("snow_ref");
            auto* ps_ref = new ParticleSystem();
            go_ref->add_component(ps_ref);
            ps_ref->edit().force.ensure() = fc;
            ps_ref->edit().rotation.ensure() = rc;
            auto& vel_ref = ps_ref->edit().velocity.ensure();
            vel_ref.enabled = true;
            vel_ref.x.mode = kCurve;
            vel_ref.x.scalar = 1.0f;
            vel_ref.x.edit_max_curve().set_keys({{0.0f, 0.0f, 0.0f, 0.0f}, {1.0f, 0.0f, 0.0f, 0.0f}});

            for (int i = 0; i < 8; ++i) {
                Particle p{};
                p.position = {float(i), float(i) * 0.5f, 0.0f};
                p.velocity = {0.1f * float(i), -1.2f, 0.0f};
                p.start_size = {0.1f, 0.1f, 0.1f};
                p.lifetime = p.start_lifetime = 5.0f;
                p.seed = uint32_t(1000 + i * 37);
                ps_fast->particles.push_back(p);
                ps_ref->particles.push_back(p);
            }
            for (int s = 0; s < 5; ++s) {
                step(ps_fast, 0.02f);
                step(ps_ref, 0.02f);
            }
            bool match = (ps_fast->particles.size() == ps_ref->particles.size());
            for (size_t i = 0; match && i < ps_fast->particles.size(); ++i) {
                const Particle& a = ps_fast->particles[i];
                const Particle& b = ps_ref->particles[i];
                if (!near(a.position.x, b.position.x, 1e-5f) || !near(a.position.y, b.position.y, 1e-5f) ||
                    !near(a.position.z, b.position.z, 1e-5f) || !near(a.velocity.x, b.velocity.x, 1e-5f) ||
                    !near(a.rotation.z, b.rotation.z, 1e-5f))
                    match = false;
            }
            expect(match, "kTwoConstants zero-span Y/Z force fast path matches generic loop");
        }

        // ParticleSystem MinMaxCurveBlittable getters cache NativeAnimationCurve per ParticleSystem
        // (no unbounded leak), isolate COW clones from mutable managed curve edits, preserve aliased
        // min/max swap setters, reject stale handles after reclamation, and free on flush_graveyard().
        {
            struct BlittableCurve {
                int32_t mode;
                float curve_multiplier;
                intptr_t curve_min, curve_max;
                float constant_min, constant_max;
            };
            struct BlittableBurst {
                float time;
                BlittableCurve count;
                int32_t repeat_count;
                float repeat_interval;
                float inv_probability;
            };
            auto get_lifetime = test::test_icall<void (*)(Il2CppObject**, BlittableCurve*)>(
                "UnityEngine.ParticleSystem/MainModule::get_startLifetimeBlittable_Injected("
                "UnityEngine.ParticleSystem/MainModule&,UnityEngine.ParticleSystem/MinMaxCurveBlittable&)");
            auto set_lifetime = test::test_icall<void (*)(Il2CppObject**, BlittableCurve*)>(
                "UnityEngine.ParticleSystem/MainModule::set_startLifetimeBlittable_Injected("
                "UnityEngine.ParticleSystem/MainModule&,UnityEngine.ParticleSystem/MinMaxCurveBlittable&)");
            auto get_rate = test::test_icall<void (*)(Il2CppObject**, BlittableCurve*)>(
                "UnityEngine.ParticleSystem/EmissionModule::get_rateOverTimeBlittable_Injected("
                "UnityEngine.ParticleSystem/EmissionModule&,UnityEngine.ParticleSystem/MinMaxCurveBlittable&)");
            auto get_burst = test::test_icall<void (*)(Il2CppObject**, int32_t, BlittableBurst*)>(
                "UnityEngine.ParticleSystem/EmissionModule::GetBurst_Injected("
                "UnityEngine.ParticleSystem/EmissionModule&,System.Int32,UnityEngine.ParticleSystem/Burst&)");
            auto set_burst_count = test::test_icall<void (*)(Il2CppObject**, int32_t)>(
                "UnityEngine.ParticleSystem/EmissionModule::set_burstCount(System.Int32)");
            auto curve_add_key = test::test_icall<int32_t (*)(intptr_t, float, float)>(
                "UnityEngine.AnimationCurve::AddKey_Injected(System.IntPtr,System.Single,System.Single)");
            auto curve_move_key = test::test_icall<int32_t (*)(intptr_t, int32_t, const NativeKeyframe*)>(
                "UnityEngine.AnimationCurve::MoveKey_Injected(System.IntPtr,System.Int32,UnityEngine.Keyframe&)");
            auto curve_copy_from = test::test_icall<void (*)(intptr_t, intptr_t)>(
                "UnityEngine.AnimationCurve::Internal_CopyFrom_Injected(System.IntPtr,System.IntPtr)");
            const bool have_icalls = get_lifetime && set_lifetime && get_rate && get_burst && set_burst_count &&
                                     curve_add_key && curve_move_key && curve_copy_from;
            expect(have_icalls, "ParticleSystem and AnimationCurve icalls are registered for curve cache tests");
            if (have_icalls) {
                flush_graveyard();
                const size_t base_live = animation_curve_live_count_for_test();

                ParticleSystem* ps1 = make_system("curve_cache_1");
                {
                    SystemConfig& cfg = ps1->edit();
                    cfg.main.start_lifetime.mode = kTwoCurves;
                    cfg.main.start_lifetime.scalar = 2.0f;
                    cfg.main.start_lifetime.edit_max_curve() = linear01();
                    cfg.main.start_lifetime.edit_min_curve().set_keys(
                        {{0, 0.25f, 0, 0, 0, 0, 0}, {1, 0.25f, 0, 0, 0, 0, 0}});
                    cfg.emission.rate_over_time.mode = kCurve;
                    cfg.emission.rate_over_time.scalar = 10.0f;
                    cfg.emission.rate_over_time.edit_max_curve() = linear01();
                    Burst b{};
                    b.count.mode = kCurve;
                    b.count.scalar = 5.0f;
                    b.count.edit_max_curve() = linear01();
                    cfg.emission.bursts.push_back(b);
                }
                // Before any getter call, no NativeAnimationCurve is allocated (lazy).
                expect(animation_curve_live_count_for_test() == base_live,
                       "ParticleSystem curves lazily defer NativeAnimationCurve creation until queried");

                intptr_t ptr1 = reinterpret_cast<intptr_t>(ps1);
                auto* mod1 = reinterpret_cast<Il2CppObject*>(&ptr1);
                BlittableCurve out_lt{}, out_rate{};
                BlittableBurst out_burst{};
                get_lifetime(&mod1, &out_lt);
                get_rate(&mod1, &out_rate);
                get_burst(&mod1, 0, &out_burst);
                const intptr_t first_max = out_lt.curve_max;
                const intptr_t first_min = out_lt.curve_min;
                const intptr_t first_rate = out_rate.curve_max;
                const intptr_t first_burst = out_burst.count.curve_max;
                expect(first_max != 0 && first_min != 0 && first_rate != 0 && first_burst != 0 &&
                           animation_curve_live_count_for_test() == base_live + 4,
                       "ParticleSystem curve getters allocate one cached NativeAnimationCurve per queried curve");

                // Repeated getter calls must reuse the cached handles without leaking.
                bool stable_ptrs = true;
                for (int i = 0; i < 200; ++i) {
                    BlittableCurve lt2{}, rt2{};
                    BlittableBurst bt2{};
                    get_lifetime(&mod1, &lt2);
                    get_rate(&mod1, &rt2);
                    get_burst(&mod1, 0, &bt2);
                    if (lt2.curve_max != first_max || lt2.curve_min != first_min || rt2.curve_max != first_rate ||
                        bt2.count.curve_max != first_burst) {
                        stable_ptrs = false;
                        break;
                    }
                }
                expect(stable_ptrs && animation_curve_live_count_for_test() == base_live + 4 &&
                           near(evaluate_animation_curve(first_max, 0.5f), 0.5f, 1e-4f),
                       "repeated ParticleSystem curve getters reuse cached NativeAnimationCurve with zero leak");

                // COW clone isolation before either clone calls edit():
                // ps2 shares SystemConfig with ps1, yet gets its OWN mutable curve handles.
                ParticleSystem* ps2 = make_system("curve_cache_2");
                ps2->config = ps1->config;
                intptr_t ptr2 = reinterpret_cast<intptr_t>(ps2);
                auto* mod2 = reinterpret_cast<Il2CppObject*>(&ptr2);
                BlittableCurve clone_lt{};
                get_lifetime(&mod2, &clone_lt);
                expect(clone_lt.curve_max != 0 && clone_lt.curve_max != first_max && clone_lt.curve_min != 0 &&
                           clone_lt.curve_min != first_min && animation_curve_live_count_for_test() == base_live + 6,
                       "COW-shared ParticleSystem clones get distinct cached native curve handles");

                // Mutating ps1's returned handle via AddKey / MoveKey / CopyFrom WITHOUT assigning back
                // must NOT affect ps2's handle or ps1's simulation, and ps1's next getter must refresh back.
                curve_add_key(first_max, 0.5f, 99.0f);
                NativeKeyframe moved_k{1.0f, 77.0f, 0, 0, 0, 0, 0};
                curve_move_key(first_max, 2, &moved_k);
                curve_copy_from(first_min, first_max);
                expect(near(evaluate_animation_curve(clone_lt.curve_max, 0.5f), 0.5f, 1e-4f) &&
                           near(evaluate_animation_curve(clone_lt.curve_min, 0.5f), 0.25f, 1e-4f) &&
                           near(ps1->cfg().main.start_lifetime.max_curve().eval(0.5f), 0.5f, 1e-4f),
                       "unassigned AddKey/MoveKey/CopyFrom on ps1 handle does not leak into COW clone or simulation");
                BlittableCurve refreshed_lt{};
                get_lifetime(&mod1, &refreshed_lt);
                expect(refreshed_lt.curve_max == first_max && refreshed_lt.curve_min == first_min &&
                           near(evaluate_animation_curve(refreshed_lt.curve_max, 0.5f), 0.5f, 1e-4f) &&
                           near(evaluate_animation_curve(refreshed_lt.curve_min, 0.5f), 0.25f, 1e-4f),
                       "subsequent getter refreshes cached handle from Curve::keys (no stale managed mutations)");

                // Mutating ps2's handle and assigning back via set_startLifetime updates ps2 without touching ps1.
                curve_add_key(clone_lt.curve_max, 0.5f, 9.0f);
                set_lifetime(&mod2, &clone_lt);
                expect(near(ps2->cfg().main.start_lifetime.max_curve().eval(0.5f), 9.0f, 1e-3f) &&
                           near(ps1->cfg().main.start_lifetime.max_curve().eval(0.5f), 0.5f, 1e-3f),
                       "assigning mutated handle back updates only target ParticleSystem");

                // Aliased swap regression: get kTwoCurves, swap min and max handles, set back.
                BlittableCurve swap_lt{};
                get_lifetime(&mod1, &swap_lt);
                std::swap(swap_lt.curve_min, swap_lt.curve_max);
                set_lifetime(&mod1, &swap_lt);
                expect(near(ps1->cfg().main.start_lifetime.max_curve().eval(0.5f), 0.25f, 1e-4f) &&
                           near(ps1->cfg().main.start_lifetime.min_curve().eval(0.5f), 0.5f, 1e-4f),
                       "swapping min/max handles in set_startLifetime preserves both curves without aliasing corruption");
                BlittableCurve after_swap{};
                get_lifetime(&mod1, &after_swap);
                expect(near(evaluate_animation_curve(after_swap.curve_max, 0.5f), 0.25f, 1e-4f) &&
                           near(evaluate_animation_curve(after_swap.curve_min, 0.5f), 0.5f, 1e-4f),
                       "getter after aliased min/max swap reflects swapped curves");

                // Switching ps2's start_lifetime to kConstant retires its 2 cached handles; shrinking bursts frees burst handle.
                BlittableCurve as_const{};
                as_const.mode = kConstant;
                as_const.constant_max = 1.5f;
                set_lifetime(&mod2, &as_const);
                set_burst_count(&mod1, 0);
                expect(animation_curve_live_count_for_test() == base_live + 3,
                       "switching to kConstant and shrinking bursts retires unused cached curve handles");
                flush_graveyard();
                expect(animation_curve_graveyard_size_for_test() == 0,
                       "retired MinMaxCurve native curves drain on flush_graveyard()");

                // Destroying both ParticleSystems frees all remaining cached curves, and stale handles
                // never alias newly allocated curves after reclamation & slot reuse.
                const intptr_t stale_h = after_swap.curve_max;
                player::destroy_immediate(ps1->game_object);
                player::destroy_immediate(ps2->game_object);
                flush_graveyard();
                expect(animation_curve_live_count_for_test() == base_live &&
                           animation_curve_graveyard_size_for_test() == 0,
                       "destroying ParticleSystems frees all cached NativeAnimationCurves on flush_graveyard()");

                ParticleSystem* ps3 = make_system("curve_cache_3");
                ps3->edit().main.start_lifetime.mode = kCurve;
                ps3->edit().main.start_lifetime.scalar = 1.0f;
                ps3->edit().main.start_lifetime.edit_max_curve().set_keys(
                    {{0, 42.0f, 0, 0, 0, 0, 0}, {1, 42.0f, 0, 0, 0, 0, 0}});
                intptr_t ptr3 = reinterpret_cast<intptr_t>(ps3);
                auto* mod3 = reinterpret_cast<Il2CppObject*>(&ptr3);
                BlittableCurve lt3{};
                get_lifetime(&mod3, &lt3);
                expect(lt3.curve_max != 0 && lt3.curve_max != stale_h && acquire_animation_curve(stale_h) == nullptr &&
                           near(evaluate_animation_curve(stale_h, 0.5f), 0.0f, 1e-4f) &&
                           near(evaluate_animation_curve(lt3.curve_max, 0.5f), 42.0f, 1e-4f),
                       "retained stale ParticleSystem curve handle never aliases new curve after reclamation");
                player::destroy_immediate(ps3->game_object);
                flush_graveyard();
                expect(animation_curve_live_count_for_test() == base_live &&
                           animation_curve_graveyard_size_for_test() == 0,
                       "final ParticleSystem cleanup leaves zero live or graveyard curves");
            }
        }

        // 6. NoiseModule constant-scale fast path (noise_scale_const): 1-octave & 3-octave bit-identical
        //    parity against non-const general path + single-axis zero-scale skipping + IEEE rounding order.
        {
            auto run_noise_case = [&](int octaves, float sx, float sy, float amt, bool force_non_const) {
                ParticleSystem* ps = make_system(force_non_const ? "noise_dyn" : "noise_const");
                NoiseModule& nm = ps->edit().noise.ensure();
                nm.enabled = true;
                nm.octaves = octaves;
                nm.frequency = 1.35f;
                nm.octave_multiplier = 0.5f;
                nm.octave_scale = 2.0f;
                nm.separate_axes = true;
                nm.strength = MinMaxCurve(sx);
                nm.strength_y = MinMaxCurve(sy);
                if (force_non_const) {
                    nm.position_amount.mode = kCurve;
                    nm.position_amount.scalar = amt;
                    nm.position_amount.edit_max_curve().set_keys({{0.0f, 1.0f, 0.0f, 0.0f, 0, 0, 0},
                                                                  {1.0f, 1.0f, 0.0f, 0.0f, 0, 0, 0}});
                } else {
                    nm.position_amount = MinMaxCurve(amt);
                }
                for (int i = 0; i < 6; ++i) {
                    Particle p{};
                    p.position = {float(i) * 0.73f - 1.5f, float(i) * 0.41f + 0.25f, 0.0f};
                    p.velocity = {0.2f, -0.3f, 0.0f};
                    p.start_size = {1.0f, 1.0f, 1.0f};
                    p.lifetime = p.start_lifetime = 5.0f;
                    p.seed = uint32_t(500 + i * 19);
                    ps->particles.push_back(p);
                }
                for (int s = 0; s < 4; ++s) step(ps, 0.025f);
                return ps;
            };

            // 1-octave non-power-of-two strength & position_amount: exact bit parity.
            ParticleSystem* n1_fast = run_noise_case(1, 1.7f, -0.9f, 0.6f, false);
            ParticleSystem* n1_slow = run_noise_case(1, 1.7f, -0.9f, 0.6f, true);
            bool n1_nonzero = false;
            for (const Particle& p : n1_fast->particles)
                if (p.animated_velocity.x != 0.0f && p.animated_velocity.y != 0.0f) n1_nonzero = true;
            expect(n1_nonzero && n1_fast->particles.size() == n1_slow->particles.size() &&
                       std::memcmp(n1_fast->particles.data(), n1_slow->particles.data(),
                                   n1_fast->particles.size() * sizeof(Particle)) == 0,
                   "NoiseModule 1-octave constant-scale path matches non-const path bit-identically");

            // 3-octave non-power-of-two strength & position_amount: exact bit parity.
            ParticleSystem* n3_fast = run_noise_case(3, -2.3f, 1.15f, 0.35f, false);
            ParticleSystem* n3_slow = run_noise_case(3, -2.3f, 1.15f, 0.35f, true);
            bool n3_nonzero = false;
            for (const Particle& p : n3_fast->particles)
                if (p.animated_velocity.x != 0.0f && p.animated_velocity.y != 0.0f) n3_nonzero = true;
            expect(n3_nonzero && n3_fast->particles.size() == n3_slow->particles.size() &&
                       std::memcmp(n3_fast->particles.data(), n3_slow->particles.data(),
                                   n3_fast->particles.size() * sizeof(Particle)) == 0,
                   "NoiseModule 3-octave constant-scale path matches non-const path bit-identically");

            // Single-axis zero scale leaves zero axis untouched while displacing the non-zero axis.
            ParticleSystem* nx_only = run_noise_case(1, 2.0f, 0.0f, 0.75f, false);
            bool only_x_ok = !nx_only->particles.empty();
            bool any_x_nonzero = false;
            for (const Particle& p : nx_only->particles) {
                if (p.animated_velocity.y != 0.0f) only_x_ok = false;
                if (p.animated_velocity.x != 0.0f) any_x_nonzero = true;
            }
            expect(only_x_ok && any_x_nonzero, "NoiseModule zero strength_y leaves Y animated_velocity zero");

            // Bit-exact IEEE-754 left-associative rounding check: (value_noise(1, 0, 17) * 1.7f) * 0.6f == 0xbf725c7e
            // (reassociating to value_noise * (1.7f * 0.6f) would round to 0xbf725c7f).
            ParticleSystem* n_ieee = make_system("noise_ieee_order");
            NoiseModule& nm_ieee = n_ieee->edit().noise.ensure();
            nm_ieee.enabled = true;
            nm_ieee.octaves = 1;
            nm_ieee.frequency = 1.0f;
            nm_ieee.separate_axes = false;
            nm_ieee.strength = MinMaxCurve(1.7f);
            nm_ieee.position_amount = MinMaxCurve(0.6f);
            Particle p_ieee{};
            p_ieee.position = {1.0f, 0.0f, 0.0f};
            p_ieee.start_size = {1.0f, 1.0f, 1.0f};
            p_ieee.lifetime = p_ieee.start_lifetime = 5.0f;
            p_ieee.seed = 1u;
            n_ieee->particles.push_back(p_ieee);
            step(n_ieee, 0.01f);
            uint32_t av_x_bits = 0;
            std::memcpy(&av_x_bits, &n_ieee->particles[0].animated_velocity.x, sizeof(av_x_bits));
            expect(av_x_bits == 0xbf725c7eu,
                   "NoiseModule preserves exact IEEE-754 left-associative (noise * strength) * amount rounding");
        }

        // 7. 3D particle rotation rendering (apply_particle_rotation via billboard_sincos) across quadrants
        //    for both Billboard and Mesh render modes.
        {
            const Vector3 rots[] = {
                {0.4f, -0.7f, 1.1f},
                {-2.3f, 3.1f, -4.2f},
                {5.5f, -6.2f, 2.7f},
                {1.5707963f, -1.5707963f, 3.1415926f},
            };
            auto expected_zxy = [](const Vector3& r, bool is_mesh, Vector3& c0, Vector3& c1, Vector3& c2) {
                const float ex = is_mesh ? r.x : -r.x;
                const float ey = is_mesh ? r.y : -r.y;
                const float ez = is_mesh ? r.z : -r.z;
                const float cx = std::cos(ex), sx = std::sin(ex);
                const float cy = std::cos(ey), sy = std::sin(ey);
                const float cz = std::cos(ez), sz = std::sin(ez);
                c0 = {cy * cz + sy * sx * sz, cx * sz, -sy * cz + cy * sx * sz};
                c1 = {-cy * sz + sy * sx * cz, cx * cz, sy * sz + cy * sx * cz};
                c2 = {sy * cx, -sx, cy * cx};
            };

            GameObject* go = make_go("rot3d_render");
            auto* ps = new ParticleSystem();
            go->add_component(ps);
            auto* pr = new ParticleSystemRenderer();
            go->add_component(pr);
            ps->edit().main.simulation_space = 1;  // World
            pr->render_alignment = 1;              // World basis: right=(1,0,0), up=(0,1,0), fwd=(0,0,1)
            for (const Vector3& r : rots) {
                Particle p{};
                p.position = {0.0f, 0.0f, 0.0f};
                p.start_size = {2.0f, 2.0f, 2.0f};
                p.rotation = r;
                p.lifetime = p.start_lifetime = 1.0f;
                p.start_color = 0xffffffffu;
                ps->particles.push_back(p);
            }

            // Billboard mode (is_mesh = false): quad edges span 2*rr and 2*uu.
            auto* baked = new render::Mesh();
            expect(bake_mesh(pr, nullptr, 3, baked) && baked->vertex_count() == int(std::size(rots) * 4),
                   "3D rotation BakeMesh billboard emits 4 verts per particle");
            std::vector<uint8_t> bytes;
            expect(baked->read_channel(0, gfx::AttribFormat::Float32, 3, bytes), "read 3D billboard positions");
            const auto* bpos = reinterpret_cast<const Vector3*>(bytes.data());
            float max_bb_err = 0.0f;
            for (size_t i = 0; i < std::size(rots); ++i) {
                Vector3 c0{}, c1{}, c2{};
                expected_zxy(rots[i], false, c0, c1, c2);
                const Vector3 gx = bpos[i * 4 + 3] - bpos[i * 4 + 0];  // 2 * rr
                const Vector3 gy = bpos[i * 4 + 1] - bpos[i * 4 + 0];  // 2 * uu
                max_bb_err = std::max({max_bb_err, std::fabs(gx.x - 2.0f * c0.x), std::fabs(gx.y - 2.0f * c0.y),
                                       std::fabs(gx.z - 2.0f * c0.z), std::fabs(gy.x - 2.0f * c1.x),
                                       std::fabs(gy.y - 2.0f * c1.y), std::fabs(gy.z - 2.0f * c1.z)});
            }
            expect(max_bb_err < 1e-5f, "3D billboard rotation across quadrants matches ZXY Euler within 1e-5");

            // Mesh mode (is_mesh = true): unit basis triangle verifies rr, uu, and ff (all 3 axes).
            auto* basis_mesh = new render::Mesh();
            const Vector3 mp[3] = {{1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 1.0f}};
            const uint32_t mi[3] = {0, 1, 2};
            basis_mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(mp), 3, true);
            basis_mesh->set_indices(-1, 0, mi, 3, true, 0);
            pr->render_mode = 4;  // Mesh
            pr->mesh_id = basis_mesh->instance_id;
            expect(bake_mesh(pr, nullptr, 3, baked) && baked->vertex_count() == int(std::size(rots) * 3),
                   "3D rotation BakeMesh mesh mode emits 3 verts per particle");
            bytes.clear();
            expect(baked->read_channel(0, gfx::AttribFormat::Float32, 3, bytes), "read 3D mesh positions");
            const auto* mpos = reinterpret_cast<const Vector3*>(bytes.data());
            float max_mesh_err = 0.0f;
            for (size_t i = 0; i < std::size(rots); ++i) {
                Vector3 c0{}, c1{}, c2{};
                expected_zxy(rots[i], true, c0, c1, c2);
                const Vector3 mx = mpos[i * 3 + 0];  // 2 * rr
                const Vector3 my = mpos[i * 3 + 1];  // 2 * uu
                const Vector3 mz = mpos[i * 3 + 2];  // 2 * ff
                max_mesh_err = std::max({max_mesh_err, std::fabs(mx.x - 2.0f * c0.x), std::fabs(mx.y - 2.0f * c0.y),
                                         std::fabs(mx.z - 2.0f * c0.z), std::fabs(my.x - 2.0f * c1.x),
                                         std::fabs(my.y - 2.0f * c1.y), std::fabs(my.z - 2.0f * c1.z),
                                         std::fabs(mz.x - 2.0f * c2.x), std::fabs(mz.y - 2.0f * c2.y),
                                         std::fabs(mz.z - 2.0f * c2.z)});
            }
            expect(max_mesh_err < 1e-5f, "3D mesh rotation across quadrants matches ZXY Euler within 1e-5");
        }

        // 8. Multi-substep hoisting parity (update() with n > 1 vs n == 1 step-by-step reference):
        //    verifies bit-exact parity for simple_no_mods, fast_ballistic, orbital/radial moving emitter
        //    (pu.center per-substep update), Local space, and birth/death sub-emitters.
        {
            auto same_f32 = [](float a, float b) {
                uint32_t ba = 0, bb = 0;
                std::memcpy(&ba, &a, sizeof(ba));
                std::memcpy(&bb, &b, sizeof(bb));
                return ba == bb;
            };
            auto same_v3 = [&](const Vector3& a, const Vector3& b) {
                return same_f32(a.x, b.x) && same_f32(a.y, b.y) && same_f32(a.z, b.z);
            };
            auto particle_equal_exact = [&](const Particle& a, const Particle& b) {
                return same_v3(a.position, b.position) && same_v3(a.velocity, b.velocity) &&
                       same_v3(a.animated_velocity, b.animated_velocity) && same_v3(a.start_size, b.start_size) &&
                       same_v3(a.rotation, b.rotation) && same_v3(a.angular_velocity, b.angular_velocity) &&
                       same_f32(a.lifetime, b.lifetime) && same_f32(a.start_lifetime, b.start_lifetime) &&
                       a.start_color == b.start_color && a.seed == b.seed && a.fresh == b.fresh;
            };
            auto particle_arrays_equal_exact = [&](const std::vector<Particle>& a, const std::vector<Particle>& b) {
                if (a.size() != b.size() || a.empty()) return false;
                for (size_t i = 0; i < a.size(); ++i)
                    if (!particle_equal_exact(a[i], b[i])) return false;
                return true;
            };
            auto expect_particles_exact = [&](const ParticleSystem* a, const ParticleSystem* b, const char* msg) {
                const bool same =
                    particle_arrays_equal_exact(a->particles, b->particles) &&
                    same_f32(a->time, b->time) && same_f32(a->total_time, b->total_time) &&
                    a->rate_accum == b->rate_accum && a->distance_accum == b->distance_accum &&
                    same_v3(a->last_world_pos, b->last_world_pos) &&
                    a->rng.x == b->rng.x && a->rng.y == b->rng.y && a->rng.z == b->rng.z && a->rng.w == b->rng.w;
                expect(same, msg);
            };

            auto run_pair = [&](const char* label, auto configure, bool move_emitter) {
                ParticleSystem* ps_multi = make_system("hoist_multi");
                ParticleSystem* ps_ref = make_system("hoist_ref");
                auto init_one = [&](ParticleSystem* ps) {
                    SystemConfig& c = ps->edit();
                    c.main.auto_random_seed = false;
                    c.main.random_seed = 0x1234567u;
                    c.main.play_on_awake = false;
                    c.main.duration = 2.0f;
                    c.main.looping = true;
                    c.main.start_lifetime = MinMaxCurve(1.5f);
                    c.main.start_speed = MinMaxCurve(2.0f);
                    c.main.start_size = MinMaxCurve(0.5f);
                    c.emission.enabled = true;
                    c.emission.rate_over_time = MinMaxCurve(40.0f);
                    configure(ps, c);
                    ps->game_object->transform()->local_position = {0.0f, 0.0f, 0.0f};
                    reconcile(ps);
                    play(ps);
                };
                init_one(ps_multi);
                init_one(ps_ref);

                // Establish identical baseline frame_last_pos = origin on both with one n=1 warmup step.
                update(0.02f, 0.02f, 0.05f);

                // Advance 3 frames with dyadic 4x substeps (dt = 0.08, max_step = 0.02 -> n = 4).
                // On ps_multi: 1 call of update(0.08, 0.08, 0.02) moving by (+4, -2, +1).
                // On ps_ref:   4 calls of update(0.02, 0.02, 0.05) moving by (+1, -0.5, +0.25) each.
                for (int frame = 0; frame < 3; ++frame) {
                    const Vector3 base = move_emitter ? Vector3{float(frame) * 4.0f, float(frame) * -2.0f, float(frame)}
                                                      : Vector3{0.0f, 0.0f, 0.0f};
                    const Vector3 delta = move_emitter ? Vector3{1.0f, -0.5f, 0.25f} : Vector3{0.0f, 0.0f, 0.0f};
                    // Step ps_multi with n=4 substeps in one frame.
                    ps_ref->paused = true;
                    ps_multi->paused = false;
                    ps_multi->game_object->transform()->local_position = {base.x + delta.x * 4.0f,
                                                                          base.y + delta.y * 4.0f,
                                                                          base.z + delta.z * 4.0f};
                    update(0.08f, 0.08f, 0.02f);

                    // Step ps_ref with 4 separate n=1 frames along the exact same interpolated path.
                    ps_multi->paused = true;
                    ps_ref->paused = false;
                    for (int s = 1; s <= 4; ++s) {
                        ps_ref->game_object->transform()->local_position = {base.x + delta.x * float(s),
                                                                            base.y + delta.y * float(s),
                                                                            base.z + delta.z * float(s)};
                        update(0.02f, 0.02f, 0.05f);
                    }
                }
                ps_multi->paused = false;
                ps_ref->paused = false;
                expect_particles_exact(ps_multi, ps_ref, label);
                player::set_active(ps_multi->game_object, false);
                player::set_active(ps_ref->game_object, false);
            };

            run_pair(
                "multi-substep hoisting parity: simple_no_mods moving World emitter",
                [](ParticleSystem*, SystemConfig& c) {
                    c.main.simulation_space = 1;
                    c.emission.rate_over_distance = MinMaxCurve(3.0f);
                    Burst b{};
                    b.time = 0.05f;
                    b.count = MinMaxCurve(4.0f);
                    b.cycles = 2;
                    b.interval = 0.06f;
                    c.emission.bursts.push_back(b);
                },
                true);

            run_pair(
                "multi-substep hoisting parity: fast_ballistic with gravity, random X force, and 2D rotation",
                [](ParticleSystem*, SystemConfig& c) {
                    c.main.simulation_space = 1;
                    c.main.gravity_modifier = MinMaxCurve(0.8f);
                    ForceModule& fm = c.force.ensure();
                    fm.enabled = true;
                    fm.x.mode = kTwoConstants;
                    fm.x.min_scalar = -2.0f;
                    fm.x.scalar = 3.5f;
                    RotationModule& rm = c.rotation.ensure();
                    rm.enabled = true;
                    rm.z.mode = kTwoConstants;
                    rm.z.min_scalar = -1.5f;
                    rm.z.scalar = 2.0f;
                },
                true);

            run_pair(
                "multi-substep hoisting parity: moving World emitter with orbital + radial velocity + offset",
                [](ParticleSystem*, SystemConfig& c) {
                    c.main.simulation_space = 1;
                    VelocityModule& vm = c.velocity.ensure();
                    vm.enabled = true;
                    vm.orbital_z = MinMaxCurve(1.75f);
                    vm.radial = MinMaxCurve(0.6f);
                    vm.offset_x = MinMaxCurve(0.25f);
                    vm.offset_y = MinMaxCurve(-0.5f);
                    LimitVelocityModule& lm = c.limit_velocity.ensure();
                    lm.enabled = true;
                    lm.magnitude = MinMaxCurve(4.0f);
                    lm.dampen = 0.35f;
                },
                true);

            run_pair(
                "multi-substep hoisting parity: moving Local emitter with gravity and inherit velocity",
                [](ParticleSystem*, SystemConfig& c) {
                    c.main.simulation_space = 0;
                    c.main.gravity_modifier = MinMaxCurve(0.5f);
                    InheritVelocityModule& iv = c.inherit_velocity.ensure();
                    iv.enabled = true;
                    iv.curve = MinMaxCurve(0.4f);
                },
                true);

            // Sub-emitters (birth + death) across n=4 substeps vs 4x n=1 steps.
            {
                auto make_sub_pair = [&](const char* name, ParticleSystem*& parent_out, ParticleSystem*& sub_out) {
                    parent_out = make_system(name);
                    sub_out = make_system(name);
                    SystemConfig& sc = sub_out->edit();
                    sc.main.auto_random_seed = false;
                    sc.main.random_seed = 0x7654321u;
                    sc.main.play_on_awake = false;
                    sc.main.simulation_space = 1;
                    sc.main.duration = 0.5f;
                    sc.main.start_lifetime = MinMaxCurve(0.4f);
                    sc.main.start_speed = MinMaxCurve(1.0f);
                    sc.emission.enabled = true;
                    sc.emission.rate_over_time = MinMaxCurve(25.0f);
                    Burst sb{};
                    sb.time = 0.0f;
                    sb.count = MinMaxCurve(2.0f);
                    sb.cycles = 1;
                    sc.emission.bursts.push_back(sb);
                    reconcile(sub_out);

                    SystemConfig& pc = parent_out->edit();
                    pc.main.auto_random_seed = false;
                    pc.main.random_seed = 0x2468135u;
                    pc.main.play_on_awake = false;
                    pc.main.simulation_space = 1;
                    pc.main.duration = 2.0f;
                    pc.main.start_lifetime = MinMaxCurve(0.1f);
                    pc.main.start_speed = MinMaxCurve(2.0f);
                    pc.emission.enabled = true;
                    pc.emission.rate_over_time = MinMaxCurve(30.0f);
                    SubEmittersModule& sm = pc.sub_emitters.ensure();
                    sm.enabled = true;
                    sm.emitters.push_back({sub_out->instance_id, 0, 1, 1.0f});  // Birth
                    sm.emitters.push_back({sub_out->instance_id, 2, 1, 1.0f});  // Death
                    reconcile(parent_out);
                    play(parent_out);
                };
                ParticleSystem *p_multi = nullptr, *s_multi = nullptr;
                ParticleSystem *p_ref = nullptr, *s_ref = nullptr;
                make_sub_pair("hoist_sub_m", p_multi, s_multi);
                make_sub_pair("hoist_sub_r", p_ref, s_ref);

                update(0.02f, 0.02f, 0.05f);  // identical n=1 warmup
                for (int frame = 0; frame < 3; ++frame) {
                    p_ref->paused = s_ref->paused = true;
                    p_multi->paused = s_multi->paused = false;
                    update(0.08f, 0.08f, 0.02f);

                    p_multi->paused = s_multi->paused = true;
                    p_ref->paused = s_ref->paused = false;
                    // Match update()'s parent-before-child ordering with unhoisted step_impl() calls.
                    for (int k = 0; k < 4; ++k) step(p_ref, 0.02f);
                    for (int k = 0; k < 4; ++k) step(s_ref, 0.02f);
                }
                p_multi->paused = s_multi->paused = p_ref->paused = s_ref->paused = false;
                expect_particles_exact(p_multi, p_ref, "multi-substep hoisting parity: parent with birth/death sub-emitters");
                expect(particle_arrays_equal_exact(s_multi->particles, s_ref->particles),
                       "multi-substep hoisting parity: sub-emitter particles match bit-for-bit");
                player::set_active(p_multi->game_object, false);
                player::set_active(s_multi->game_object, false);
                player::set_active(p_ref->game_object, false);
                player::set_active(s_ref->game_object, false);
            }
        }

        // 9. Skip unused animated_velocity writes when !has_av while clearing stale non-zero values
        //    after Velocity/Noise disable or external SetParticles (sync_nonempty).
        {
            ParticleSystem* ps = make_system("av_skip_test");
            SystemConfig& c = ps->edit();
            c.main.play_on_awake = false;
            c.main.simulation_space = 1;
            c.main.start_lifetime = MinMaxCurve(5.0f);
            c.main.start_speed = MinMaxCurve(1.0f);
            c.emission.enabled = false;
            reconcile(ps);
            emit(ps, 4);
            expect(!ps->has_nonzero_av, "freshly emitted !has_av system has has_nonzero_av == false");

            // Step in simple_no_mods: stays zero and has_nonzero_av stays false.
            step(ps, 0.02f);
            bool all_zero = true;
            for (const Particle& p : ps->particles)
                if (p.animated_velocity.x != 0.0f || p.animated_velocity.y != 0.0f || p.animated_velocity.z != 0.0f)
                    all_zero = false;
            expect(all_zero && !ps->has_nonzero_av, "simple_no_mods keeps animated_velocity zero");

            // Enable VelocityModule linear velocity -> writes non-zero animated_velocity and sets has_nonzero_av.
            {
                VelocityModule& vm = ps->edit().velocity.ensure();
                vm.enabled = true;
                vm.x = MinMaxCurve(3.0f);
                vm.y = MinMaxCurve(-2.0f);
            }
            step(ps, 0.02f);
            expect(ps->has_nonzero_av && ps->particles[0].animated_velocity.x == 3.0f &&
                       ps->particles[0].animated_velocity.y == -2.0f,
                   "VelocityModule sets non-zero animated_velocity and has_nonzero_av");

            // Disable VelocityModule and enable gravity (fast_ballistic with !has_av): stale av must be cleared once.
            ps->edit().velocity.ensure().enabled = false;
            ps->edit().main.gravity_modifier = MinMaxCurve(1.0f);
            step(ps, 0.02f);
            all_zero = true;
            for (const Particle& p : ps->particles)
                if (p.animated_velocity.x != 0.0f || p.animated_velocity.y != 0.0f || p.animated_velocity.z != 0.0f)
                    all_zero = false;
            expect(all_zero && !ps->has_nonzero_av,
                   "fast_ballistic clears stale animated_velocity once after VelocityModule disabled");

            // Simulate SetParticles injecting non-zero animated_velocity + sync_nonempty, then step simple_no_mods.
            ps->edit().main.gravity_modifier = MinMaxCurve(0.0f);
            for (Particle& p : ps->particles) p.animated_velocity = {4.0f, 5.0f, 6.0f};
            sync_nonempty(ps);
            expect(ps->has_nonzero_av, "sync_nonempty marks has_nonzero_av conservatively");
            step(ps, 0.02f);
            all_zero = true;
            for (const Particle& p : ps->particles)
                if (p.animated_velocity.x != 0.0f || p.animated_velocity.y != 0.0f || p.animated_velocity.z != 0.0f)
                    all_zero = false;
            expect(all_zero && !ps->has_nonzero_av,
                   "simple_no_mods clears externally injected animated_velocity and resets has_nonzero_av");
            player::set_active(ps->game_object, false);
        }

        // 10. Conservative world bounds and sample points for Mesh particles (render_mode == 4),
        //     including 3D extents, 3D start size, pivot, Local space scale/rotation, and cache invalidation.
        {
            GameObject* go = make_go("mesh_bounds_test");
            auto* ps = new ParticleSystem();
            go->add_component(ps);
            auto* pr = new ParticleSystemRenderer();
            go->add_component(pr);
            ps->edit().main.play_on_awake = false;
            ps->edit().main.simulation_space = 1;  // World
            pr->render_mode = 4;                   // Mesh
            pr->mesh_id = 0;
            pr->min_particle_size = 0.25f;  // Billboard-only: must not disable Mesh bounds!

            Particle p{};
            p.position = {10.0f, -5.0f, 2.0f};
            p.start_size = {2.0f, 2.0f, 2.0f};
            p.rotation = {0.7f, -1.1f, 0.9f};
            p.lifetime = p.start_lifetime = 2.0f;
            p.start_color = 0xffffffffu;
            ps->particles.push_back(p);

            Vector3 bc{}, be{};
            Vector3 samples[3];
            int n_samples = 0;
            expect(!renderer_world_bounds(pr, bc, be), "Mesh renderer_world_bounds returns false without a mesh");
            expect(!renderer_sample_world_points(pr, samples, n_samples),
                   "Mesh renderer_sample_world_points returns false without a mesh");

            // Asymmetric 3D mesh: x in [-2, 2], y in [-1, 1], z in [-3, 3].
            auto* mesh3d = new render::Mesh();
            const Vector3 mpos[4] = {{-2.0f, -1.0f, -3.0f}, {2.0f, -1.0f, 1.0f}, {0.0f, 1.0f, 3.0f}, {1.0f, 0.5f, -2.0f}};
            const uint32_t midx[6] = {0, 1, 2, 0, 2, 3};
            mesh3d->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(mpos), 4, true);
            mesh3d->set_indices(-1, 0, midx, 6, true, 0);
            pr->mesh_id = mesh3d->instance_id;
            pr->render_alignment = 1;  // World

            expect(renderer_sample_world_points(pr, samples, n_samples) && n_samples == 1 &&
                       samples[0].x == 10.0f && samples[0].y == -5.0f && samples[0].z == 2.0f,
                   "Mesh renderer_sample_world_points returns particle world position");

            auto verify_bounds_contain_baked = [&](int64_t stamp, const char* msg) {
                Vector3 c{}, e{};
                if (!renderer_world_bounds(pr, c, e, stamp)) {
                    expect(false, msg);
                    return;
                }
                auto* baked = new render::Mesh();
                if (!bake_mesh(pr, nullptr, 3, baked) || baked->vertex_count() <= 0) {
                    expect(false, msg);
                    return;
                }
                std::vector<uint8_t> bytes;
                baked->read_channel(0, gfx::AttribFormat::Float32, 3, bytes);
                const auto* v = reinterpret_cast<const Vector3*>(bytes.data());
                const size_t nv = size_t(baked->vertex_count());
                bool inside = true;
                for (size_t i = 0; i < nv; ++i) {
                    if (v[i].x < c.x - e.x - 1e-4f || v[i].x > c.x + e.x + 1e-4f ||
                        v[i].y < c.y - e.y - 1e-4f || v[i].y > c.y + e.y + 1e-4f ||
                        v[i].z < c.z - e.z - 1e-4f || v[i].z > c.z + e.z + 1e-4f) {
                        inside = false;
                        break;
                    }
                }
                expect(inside, msg);
            };

            verify_bounds_contain_baked(701, "Mesh renderer_world_bounds contains all rotated 3D mesh vertices (World uniform)");

            // Edit mesh to be 3x larger within the SAME cache_stamp -> revision bump must invalidate cache!
            const Vector3 mpos_big[4] = {{-6.0f, -3.0f, -9.0f}, {6.0f, -3.0f, 3.0f}, {0.0f, 3.0f, 9.0f}, {3.0f, 1.5f, -6.0f}};
            mesh3d->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(mpos_big), 4, true);
            verify_bounds_contain_baked(701, "Mesh renderer_world_bounds invalidates same-frame cache on mesh revision bump");

            // Test non-uniform 3D start size + pivot + Local simulation space with scale and rotation.
            ps->edit().main.simulation_space = 0;  // Local
            ps->edit().main.size3d = true;
            ps->particles[0].start_size = {1.5f, 0.8f, 2.5f};
            pr->pivot = {0.4f, -0.3f, 0.0f};
            go->transform()->local_position = {-3.0f, 4.0f, 1.0f};
            go->transform()->local_scale = {1.2f, 1.8f, 0.9f};
            go->transform()->local_rotation = {0.258819f, 0.0f, 0.0f, 0.965926f};  // 30 deg X
            go->transform()->mark_transform_changed();
            verify_bounds_contain_baked(702, "Mesh renderer_world_bounds contains Local-space 3D-sized pivoted mesh vertices");

            // Switching Mesh -> Billboard within the same cache_stamp must invalidate the Mesh bounds cache
            // (both renderer_sample_world_points and renderer_world_bounds).
            Vector3 mb_c{}, mb_e{}, bb_c{}, bb_e{};
            expect(renderer_world_bounds(pr, mb_c, mb_e, 703), "cache Mesh bounds at stamp 703");
            pr->render_mode = 0;  // Billboard
            pr->min_particle_size = 0.0f;
            expect(renderer_sample_world_points(pr, samples, n_samples, 703) && n_samples == 1,
                   "switching Mesh to Billboard invalidates renderer_sample_world_points cache check");
            expect(renderer_world_bounds(pr, bb_c, bb_e, 703) && bb_e.x < mb_e.x,
                   "switching Mesh to Billboard invalidates same-frame bounds cache");
            player::set_active(go, false);
        }
    }

    // --- Unity conformity regressions (playback, EmitParams, Burst repeat_count, modules, gradient cache) ----------
    {
        // Pause on stopped system, Clear after Stop(StopEmitting), Emit while stopped/paused, time/totalTime.
        ParticleSystem* ps = make_system("unity-playback");
        pause(ps);
        expect(ps->paused && is_alive(ps), "Pause on stopped system marks system paused and alive");
        stop(ps, 0);
        emit(ps, 2);
        expect(ps->playing && !ps->emitting && !ps->paused && ps->particle_count() == 2,
               "Emit on stopped system transitions to playing (not emitting)");
        clear(ps);
        expect(!ps->playing && !ps->paused && !is_alive(ps), "Clear while not emitting stops the system");
        play(ps);
        set_time(ps, -0.5f);
        expect(near(ps->time, -0.5f) && near(ps->total_time, -0.5f), "negative time setter preserves value");
        ps->edit().main.duration = 1.0f;
        ps->edit().main.looping = true;
        set_time(ps, 2.5f);
        expect(near(ps->time, 0.5f) && near(ps->total_time, 2.5f), "looping time setter wraps time and sets totalTime");
        ps->edit().main.looping = false;
        set_time(ps, 2.5f);
        expect(near(ps->time, 1.0f) && near(ps->total_time, 1.0f), "non-looping time setter clamps time and totalTime");

        // EmitParams overrides + applyShapeToPosition.
        ParticleSystem* ep_ps = make_system("unity-emit-params");
        ep_ps->edit().shape.enabled = true;
        ep_ps->edit().shape.type = kBox;
        ep_ps->edit().shape.scale = {0, 0, 0};
        ep_ps->edit().shape.position = {10, 0, 0};
        EmitParams ep{};
        ep.position_set = true;
        ep.particle.position = {1, 2, 3};
        ep.velocity_set = true;
        ep.particle.velocity = {4, 5, 6};
        ep.start_lifetime_set = true;
        ep.particle.start_lifetime = 3.5f;
        ep.start_size_set = true;
        ep.particle.start_size = {2, 3, 4};
        ep.apply_shape_to_position = false;
        emit(ep_ps, ep, 1);
        ep.apply_shape_to_position = true;
        emit(ep_ps, ep, 1);
        expect(ep_ps->particle_count() == 2 && near(ep_ps->particles[0].position.x, 1.0f) &&
                   near(ep_ps->particles[1].position.x, 11.0f) && near(ep_ps->particles[0].velocity.z, 6.0f) &&
                   near(ep_ps->particles[0].start_size.y, 3.0f),
               "EmitParams applies overrides and applyShapeToPosition");

        // Burst m_RepeatCount off-by-one and repeatInterval clamp via icalls.
        auto set_burst_count = test::test_icall<void (*)(Il2CppObject**, int32_t)>(
            "UnityEngine.ParticleSystem/EmissionModule::set_burstCount(System.Int32)");
        struct CurveWire {
            int32_t mode;
            float mult;
            intptr_t cmin, cmax;
            float kmin, kmax;
        };
        struct BurstWire {
            float time;
            CurveWire count;
            int32_t repeat_count;
            float repeat_interval;
            float inv_probability;
        };
        static_assert(offsetof(BurstWire, count) == alignof(CurveWire));
        auto set_burst = test::test_icall<void (*)(Il2CppObject**, int32_t, BurstWire*)>(
            "UnityEngine.ParticleSystem/EmissionModule::SetBurst_Injected(UnityEngine.ParticleSystem/EmissionModule&,System.Int32,UnityEngine.ParticleSystem/Burst&)");
        auto get_burst = test::test_icall<void (*)(Il2CppObject**, int32_t, BurstWire*)>(
            "UnityEngine.ParticleSystem/EmissionModule::GetBurst_Injected(UnityEngine.ParticleSystem/EmissionModule&,System.Int32,UnityEngine.ParticleSystem/Burst&)");
        if (set_burst_count && set_burst && get_burst) {
            ParticleSystem* bps = make_system("unity-burst");
            intptr_t cached = reinterpret_cast<intptr_t>(bps);
            auto* self = reinterpret_cast<Il2CppObject*>(&cached);
            set_burst_count(&self, 2);
            BurstWire bw{};
            bw.time = 0.0f;
            bw.count.mode = kConstant;
            bw.count.kmax = 3.0f;
            bw.repeat_count = 0;  // Unity: cycleCount = 1
            bw.repeat_interval = 0.0f;
            bw.inv_probability = 0.0f;
            set_burst(&self, 0, &bw);
            BurstWire bw_inf = bw;
            bw_inf.repeat_count = -1;  // Unity: cycleCount = 0 (infinite)
            bw_inf.repeat_interval = 0.1f;
            set_burst(&self, 1, &bw_inf);
            BurstWire out0{}, out1{};
            get_burst(&self, 0, &out0);
            get_burst(&self, 1, &out1);
            expect(bps->cfg().emission.bursts[0].cycles == 1 && bps->cfg().emission.bursts[1].cycles == 0 &&
                       out0.repeat_count == 0 && out1.repeat_count == -1 && near(out0.repeat_interval, 1e-4f, 1e-6f) &&
                       near(out0.count.kmax, 3.0f),
                   "Burst repeat_count maps cycleCount - 1 and clamps repeatInterval >= 1e-4");
        }

        // Custom simulation space scale + LimitVelocityOverLifetime separateAxes + drag + current_size/color.
        GameObject* custom_go = make_go("unity-custom", {10, 20, 30});
        custom_go->transform()->local_scale = {2, 4, 8};
        ParticleSystem* cps = make_system("unity-custom-ps", {12, 24, 38});
        cps->edit().main.simulation_space = 2;
        cps->edit().main.custom_space_id = custom_go->transform()->instance_id;
        cps->edit().main.start_speed = MinMaxCurve(8.0f);
        emit(cps, 1);
        expect(cps->particle_count() == 1 && near(cps->particles[0].position.x, 1.0f) &&
                   near(cps->particles[0].position.y, 1.0f) && near(cps->particles[0].position.z, 1.0f) &&
                   near(cps->particles[0].velocity.z, 1.0f),
               "Custom simulation space divides position and velocity by custom Transform lossyScale");

        ParticleSystem* lps = make_system("unity-limit-drag");
        auto& lm = lps->edit().limit_velocity.ensure();
        lm.enabled = true;
        lm.separate_axes = true;
        lm.world_space = true;
        lm.x = MinMaxCurve(2.0f);
        lm.y = MinMaxCurve(4.0f);
        lm.z = MinMaxCurve(6.0f);
        lm.dampen = 1.0f;
        EmitParams lep{};
        lep.velocity_set = true;
        lep.particle.velocity = {10, -10, 10};
        emit(lps, lep, 1);
        step(lps, 0.1f);
        expect(near(lps->particles[0].velocity.x, 2.0f) && near(lps->particles[0].velocity.y, -4.0f) &&
                   near(lps->particles[0].velocity.z, 6.0f),
               "LimitVelocityOverLifetime separateAxes clamps each axis");

        // Cached native Gradient handles via ColorOverLifetimeModule clean up cleanly on destroy.
        auto set_col_grad = test::test_icall<void (*)(Il2CppObject**, void*)>(
            "UnityEngine.ParticleSystem/ColorOverLifetimeModule::set_colorBlittable_Injected(UnityEngine.ParticleSystem/ColorOverLifetimeModule&,UnityEngine.ParticleSystem/MinMaxGradientBlittable&)");
        auto get_col_grad = test::test_icall<void (*)(Il2CppObject**, void*)>(
            "UnityEngine.ParticleSystem/ColorOverLifetimeModule::get_colorBlittable_Injected(UnityEngine.ParticleSystem/ColorOverLifetimeModule&,UnityEngine.ParticleSystem/MinMaxGradientBlittable&)");
        if (set_col_grad && get_col_grad) {
            struct GradWire {
                int32_t mode;
                intptr_t gmin, gmax;
                Color cmin, cmax;
            };
            const size_t base_grads = gradient_live_count_for_test();
            ParticleSystem* gps = make_system("unity-grad-cache");
            intptr_t cached = reinterpret_cast<intptr_t>(gps);
            auto* self = reinterpret_cast<Il2CppObject*>(&cached);
            NativeGradient ng;
            GradientColorKey ck[2] = {{{1, 0, 0, 1}, 0.0f}, {{0, 0, 1, 1}, 1.0f}};
            ng.set_color_keys(ck, 2);
            intptr_t src_h = create_gradient(ng);
            GradWire in{};
            in.mode = kGradient;
            in.gmax = src_h;
            set_col_grad(&self, &in);
            destroy_gradient(src_h);
            GradWire out{};
            get_col_grad(&self, &out);
            expect(out.mode == kGradient && out.gmax != 0 &&
                       near(evaluate_gradient(out.gmax, 0.5f).r, 0.5f, 1e-2f) &&
                       near(evaluate_gradient(out.gmax, 0.5f).b, 0.5f, 1e-2f),
                   "ColorOverLifetime MinMaxGradientBlittable round-trips native Gradient handles");
            retire_object(gps);
            retire_object(gps->game_object);
            flush_graveyard();
            expect(gradient_live_count_for_test() == base_grads,
                   "destroying ParticleSystem frees all cached native Gradient handles");
        }

        // Stop at time != 0 -> Pause -> Play preserves time and totalTime.
        {
            ParticleSystem* ps_np = make_system("unity-stop-pause-play");
            ps_np->edit().main.duration = 2.0f;
            play(ps_np);
            set_time(ps_np, 0.5f);
            stop(ps_np, 0);
            pause(ps_np);
            expect(ps_np->paused && !ps_np->playing && near(ps_np->time, 0.5f) && near(ps_np->total_time, 0.5f),
                   "Stop(time=0.5) -> Pause preserves time/totalTime");
            play(ps_np);
            expect(ps_np->playing && ps_np->emitting && !ps_np->paused && near(ps_np->time, 0.5f) &&
                       near(ps_np->total_time, 0.5f),
                   "Stop(time=0.5) -> Pause -> Play resumes from saved time/totalTime");
        }

        // Stop-action timing across Clear(), Emit() on stopped, maxParticles==0, startLifetime==0, Pause->Clear().
        {
            auto make_disable_ps = [&](const char* name) {
                ParticleSystem* s = make_system(name);
                auto& mm = s->edit().main;
                mm.looping = false;
                mm.duration = 1.0f;
                mm.start_lifetime = MinMaxCurve(0.04f);
                mm.stop_action = 1;  // Disable
                reconcile(s);
                return s;
            };
            // (a) Stop(StopEmitting) + Clear() queues stopAction.
            ParticleSystem* sa = make_disable_ps("scb-a");
            play(sa);
            emit(sa, 1);
            stop(sa, 1);
            clear(sa);
            expect(!sa->playing && !is_alive(sa) && sa->game_object->active_self(),
                   "Stop(StopEmitting) + Clear stops immediately and defers stopAction");
            update(1.0f / 64.0f, 1.0f / 64.0f, 0.05f);
            expect(!sa->game_object->active_self(), "Stop(StopEmitting) + Clear fires stopAction on next update");

            // (b) Emit(1) on stopped system -> particle dies -> fires stopAction & advances clock.
            ParticleSystem* sb = make_disable_ps("scb-b");
            emit(sb, 1);
            expect(sb->playing && !sb->emitting && is_alive(sb) && sb->particle_count() == 1,
                   "Emit(1) on stopped system is playing+alive with 1 particle");
            for (int f = 0; f < 4; ++f) update(1.0f / 64.0f, 1.0f / 64.0f, 0.05f);
            expect(!sb->playing && !sb->game_object->active_self() && near(sb->time, 3.0f / 64.0f, 1e-4f),
                   "Emit(1) on stopped system advances clock and fires stopAction when particle dies");

            // (c1) Emit(1) at maxParticles == 0 on stopped system.
            ParticleSystem* sc1 = make_disable_ps("scb-c1");
            sc1->edit().main.max_particles = 0;
            emit(sc1, 1);
            expect(sc1->playing && !sc1->emitting && is_alive(sc1) && sc1->particle_count() == 0,
                   "Emit(1) at maxParticles=0 marks system playing+alive with 0 particles");
            update(1.0f / 64.0f, 1.0f / 64.0f, 0.05f);
            expect(!sc1->playing && !sc1->game_object->active_self() && near(sc1->time, 1.0f / 64.0f, 1e-4f),
                   "Emit(1) at maxParticles=0 stops and fires stopAction on next update");

            // (c2) Emit(1) with startLifetime == 0 on stopped system.
            ParticleSystem* sc2 = make_disable_ps("scb-c2");
            sc2->edit().main.start_lifetime = MinMaxCurve(0.0f);
            emit(sc2, 1);
            expect(sc2->playing && !sc2->emitting && is_alive(sc2) && sc2->particle_count() == 1,
                   "Emit(1) with startLifetime=0 spawns 1 particle alive until first step");
            update(1.0f / 64.0f, 1.0f / 64.0f, 0.05f);
            expect(!sc2->playing && sc2->particle_count() == 0 && !sc2->game_object->active_self() &&
                       near(sc2->time, 1.0f / 64.0f, 1e-4f),
                   "Emit(1) with startLifetime=0 dies and fires stopAction on first update");

            // (d) Pause() on stopped system + Clear() does NOT fire stopAction.
            ParticleSystem* sd = make_disable_ps("scb-d");
            pause(sd);
            clear(sd);
            for (int f = 0; f < 4; ++f) update(1.0f / 64.0f, 1.0f / 64.0f, 0.05f);
            expect(sd->paused && is_alive(sd) && sd->game_object->active_self(),
                   "Pause() on stopped system + Clear() stays paused and does not fire stopAction");
        }

        // Shared DrawSalt: current_size_3d / current_color with TwoCurves & RandomColor match BakeMesh.
        {
            ParticleSystem* rps = make_system("unity-draw-salt");
            rps->edit().main.auto_random_seed = false;
            rps->edit().main.random_seed = 424242u;
            rps->edit().main.start_size = MinMaxCurve(2.0f);
            rps->edit().main.start_lifetime = MinMaxCurve(4.0f);
            auto& sz = rps->edit().size.ensure();
            sz.enabled = true;
            sz.x.mode = kTwoCurves;
            sz.x.scalar = 1.0f;
            sz.x.edit_min_curve().set_keys({{0, 0.5f, 0, 0, 0, 0, 0}, {1, 0.5f, 0, 0, 0, 0, 0}});
            sz.x.edit_max_curve().set_keys({{0, 2.5f, 0, 0, 0, 0, 0}, {1, 2.5f, 0, 0, 0, 0, 0}});
            auto& col = rps->edit().color.ensure();
            col.enabled = true;
            col.gradient.mode = kRandomColor;
            Gradient& mg = col.gradient.edit_max_gradient();
            mg.color_count = 2;
            mg.colors[0] = {1.0f, 0.0f, 0.0f, 1.0f};
            mg.color_times[0] = 0.0f;
            mg.colors[1] = {0.0f, 0.0f, 1.0f, 1.0f};
            mg.color_times[1] = 1.0f;
            mg.alpha_count = 2;
            mg.alphas[0] = 1.0f;
            mg.alpha_times[0] = 0.0f;
            mg.alphas[1] = 1.0f;
            mg.alpha_times[1] = 1.0f;
            auto* rpr = new ParticleSystemRenderer();
            rps->game_object->add_component(rpr);
            rpr->render_mode = 0;       // Billboard
            rpr->render_alignment = 1;  // World basis
            emit(rps, 1);
            step(rps, 1.0f);
            const Particle& p0 = rps->particles[0];
            const float cur_sz = current_size(rps, p0);
            const uint32_t cur_col = current_color(rps, p0);
            auto* baked = new render::Mesh();
            expect(bake_mesh(rpr, nullptr, 3, baked) && baked->vertex_count() == 4, "BakeMesh quad for DrawSalt check");
            std::vector<uint8_t> pbytes, cbytes;
            expect(baked->read_channel(0, gfx::AttribFormat::Float32, 3, pbytes) &&
                       baked->read_channel(3, gfx::AttribFormat::UNorm8, 4, cbytes),
                   "read DrawSalt BakeMesh pos and color");
            const auto* vp = reinterpret_cast<const Vector3*>(pbytes.data());
            const float baked_w = std::fabs(vp[3].x - vp[0].x);
            uint32_t baked_col = 0;
            std::memcpy(&baked_col, cbytes.data(), sizeof(baked_col));
            expect(near(cur_sz, baked_w, 1e-4f) && cur_col == baked_col,
                   "current_size and current_color match BakeMesh under TwoCurves + RandomColor");
        }

        // randomizePerFrame must not perturb the emission RNG stream.
        {
            auto make_rpf = [&](const char* name, bool rpf) {
                ParticleSystem* s = make_system(name);
                auto& mm = s->edit().main;
                mm.auto_random_seed = false;
                mm.random_seed = 7777u;
                mm.start_speed = MinMaxCurve(0.0f);
                mm.start_size.mode = kTwoConstants;
                mm.start_size.min_scalar = 1.0f;
                mm.start_size.scalar = 5.0f;
                auto& fm = s->edit().force.ensure();
                fm.enabled = true;
                fm.randomize_per_frame = rpf;
                fm.x.mode = kTwoConstants;
                fm.x.min_scalar = -2.0f;
                fm.x.scalar = 2.0f;
                play(s);
                emit(s, 1);
                step(s, 0.1f);
                step(s, 0.1f);
                emit(s, 1);
                return s->particles.back().start_size.x;
            };
            const float sz_no_rpf = make_rpf("rpf-off", false);
            const float sz_with_rpf = make_rpf("rpf-on", true);
            expect(near(sz_no_rpf, sz_with_rpf, 1e-6f), "randomizePerFrame does not perturb emission RNG stream");
        }
    }

    // --- Mesh / MeshRenderer / SkinnedMeshRenderer emission shapes --------------------------------------------------
    {
        auto build_plane_10x10 = [](bool with_normals) {
            auto* m = new render::Mesh();
            m->name = "Plane10x10";
            std::vector<Vector3> verts;
            std::vector<Vector3> norms;
            verts.reserve(121);
            norms.reserve(121);
            for (int iz = 0; iz <= 10; ++iz) {
                for (int ix = 0; ix <= 10; ++ix) {
                    verts.push_back({float(ix - 5), 0.0f, float(iz - 5)});
                    norms.push_back({0.0f, 1.0f, 0.0f});
                }
            }
            std::vector<uint32_t> idx;
            idx.reserve(10 * 10 * 6);
            for (int iz = 0; iz < 10; ++iz) {
                for (int ix = 0; ix < 10; ++ix) {
                    const uint32_t a = uint32_t(iz * 11 + ix);
                    const uint32_t b = a + 11;
                    const uint32_t c = b + 1;
                    const uint32_t d = a + 1;
                    // Clockwise from +Y: (a, b, c), (a, c, d) -> cross(b-a, c-a) = +Y.
                    idx.push_back(a); idx.push_back(b); idx.push_back(c);
                    idx.push_back(a); idx.push_back(c); idx.push_back(d);
                }
            }
            m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(verts.data()),
                           int(verts.size()), true);
            if (with_normals) {
                m->set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(norms.data()),
                               int(norms.size()));
            }
            m->set_indices(0, 0, idx.data(), int(idx.size()), true, 0);
            return m;
        };

        render::Mesh* plane = build_plane_10x10(true);

        // 1. kMesh Vertex mode (placementMode = 0) across 10x10 plane.
        {
            ParticleSystem* ps = make_system("mesh-vertex");
            auto& c = ps->edit();
            c.main.auto_random_seed = false;
            c.main.random_seed = 1001u;
            c.main.max_particles = 1000;
            c.main.start_speed = MinMaxCurve(4.0f);
            c.shape.enabled = true;
            c.shape.type = kMesh;
            c.shape.mesh_id = plane->instance_id;
            c.shape.mesh_shape_type = 0;  // Vertex
            emit(ps, 500);
            expect_count(ps, 500, "mesh Vertex mode emits 500 particles");
            bool all_on_vertex = true;
            bool all_vel_up = true;
            float min_x = 1e9f, max_x = -1e9f, min_z = 1e9f, max_z = -1e9f;
            for (const Particle& p : ps->particles) {
                const float rx = std::round(p.position.x);
                const float rz = std::round(p.position.z);
                if (!near(p.position.x, rx, 1e-4f) || !near(p.position.y, 0.0f, 1e-4f) ||
                    !near(p.position.z, rz, 1e-4f) || rx < -5.0f || rx > 5.0f || rz < -5.0f || rz > 5.0f) {
                    all_on_vertex = false;
                }
                if (!near(p.velocity.x, 0.0f, 1e-4f) || !near(p.velocity.y, 4.0f, 1e-4f) ||
                    !near(p.velocity.z, 0.0f, 1e-4f)) {
                    all_vel_up = false;
                }
                min_x = std::min(min_x, p.position.x);
                max_x = std::max(max_x, p.position.x);
                min_z = std::min(min_z, p.position.z);
                max_z = std::max(max_z, p.position.z);
            }
            expect(all_on_vertex && min_x <= -4.0f && max_x >= 4.0f && min_z <= -4.0f && max_z >= 4.0f,
                   "mesh Vertex mode spawns across all 10x10 plane vertices");
            expect(all_vel_up, "mesh Vertex mode emits along vertex normals");
        }

        // 2. kMesh Edge mode (placementMode = 1) across 10x10 plane.
        {
            ParticleSystem* ps = make_system("mesh-edge");
            auto& c = ps->edit();
            c.main.auto_random_seed = false;
            c.main.random_seed = 1002u;
            c.main.max_particles = 1000;
            c.shape.enabled = true;
            c.shape.type = kMesh;
            c.shape.mesh_id = plane->instance_id;
            c.shape.mesh_shape_type = 1;  // Edge
            emit(ps, 500);
            expect_count(ps, 500, "mesh Edge mode emits 500 particles");
            bool all_on_edge = true;
            int interior_edge_pts = 0;
            float min_x = 1e9f, max_x = -1e9f, min_z = 1e9f, max_z = -1e9f;
            for (const Particle& p : ps->particles) {
                if (p.position.x < -5.001f || p.position.x > 5.001f || p.position.z < -5.001f ||
                    p.position.z > 5.001f || !near(p.position.y, 0.0f, 1e-4f)) {
                    all_on_edge = false;
                }
                const float fx = std::fabs(p.position.x - std::round(p.position.x));
                const float fz = std::fabs(p.position.z - std::round(p.position.z));
                // Diagonal of each unit cell is (x - floor(x)) == (z - floor(z)) -> x - z is integer.
                const float fd = std::fabs((p.position.x - p.position.z) - std::round(p.position.x - p.position.z));
                if (fx > 1e-3f && fz > 1e-3f && fd > 1e-3f) all_on_edge = false;
                if (fx > 0.05f || fz > 0.05f) interior_edge_pts++;
                min_x = std::min(min_x, p.position.x);
                max_x = std::max(max_x, p.position.x);
                min_z = std::min(min_z, p.position.z);
                max_z = std::max(max_z, p.position.z);
            }
            expect(all_on_edge && interior_edge_pts > 400 && min_x <= -4.0f && max_x >= 4.0f &&
                       min_z <= -4.0f && max_z >= 4.0f,
                   "mesh Edge mode spawns strictly along triangle edges across full 10x10 plane");
        }

        // 3. kMesh Triangle mode (placementMode = 2) across 10x10 plane + determinism + area weighting.
        {
            auto emit_tri = [&](const char* name) {
                ParticleSystem* ps = make_system(name);
                auto& c = ps->edit();
                c.main.auto_random_seed = false;
                c.main.random_seed = 1003u;
                c.main.max_particles = 1000;
                c.shape.enabled = true;
                c.shape.type = kMesh;
                c.shape.mesh_id = plane->instance_id;
                c.shape.mesh_shape_type = 2;  // Triangle
                emit(ps, 500);
                return ps;
            };
            ParticleSystem* ps_a = emit_tri("mesh-tri-a");
            ParticleSystem* ps_b = emit_tri("mesh-tri-b");
            expect_count(ps_a, 500, "mesh Triangle mode emits 500 particles");
            bool all_in_plane = true;
            bool det_match = ps_a->particles.size() == ps_b->particles.size();
            int interior_tri_pts = 0;
            float min_x = 1e9f, max_x = -1e9f, min_z = 1e9f, max_z = -1e9f;
            for (size_t i = 0; i < ps_a->particles.size(); ++i) {
                const Particle& p = ps_a->particles[i];
                const Particle& q = ps_b->particles[i];
                if (p.position.x != q.position.x || p.position.y != q.position.y || p.position.z != q.position.z ||
                    p.velocity.x != q.velocity.x || p.velocity.y != q.velocity.y || p.velocity.z != q.velocity.z) {
                    det_match = false;
                }
                if (p.position.x < -5.001f || p.position.x > 5.001f || p.position.z < -5.001f ||
                    p.position.z > 5.001f || !near(p.position.y, 0.0f, 1e-4f)) {
                    all_in_plane = false;
                }
                const float fx = std::fabs(p.position.x - std::round(p.position.x));
                const float fz = std::fabs(p.position.z - std::round(p.position.z));
                const float fd = std::fabs((p.position.x - p.position.z) - std::round(p.position.x - p.position.z));
                if (fx > 0.05f && fz > 0.05f && fd > 0.05f) interior_tri_pts++;
                min_x = std::min(min_x, p.position.x);
                max_x = std::max(max_x, p.position.x);
                min_z = std::min(min_z, p.position.z);
                max_z = std::max(max_z, p.position.z);
            }
            expect(all_in_plane && interior_tri_pts > 200 && min_x <= -4.0f && max_x >= 4.0f &&
                       min_z <= -4.0f && max_z >= 4.0f,
                   "mesh Triangle mode distributes interior points across full 10x10 plane");
            expect(det_match, "mesh Triangle mode is bit-deterministic for identical fixed seeds");

            // Area weighting: 2 triangles, one area=50 (x in [0,10]), one area=0.5 (x in [100,101]).
            auto* area_mesh = new render::Mesh();
            const Vector3 av[6] = {
                {0, 0, 0}, {0, 0, 10}, {10, 0, 0},
                {100, 0, 0}, {100, 0, 1}, {101, 0, 0},
            };
            const uint32_t ai[6] = {0, 1, 2, 3, 4, 5};
            area_mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(av), 6, true);
            area_mesh->set_indices(0, 0, ai, 6, true, 0);
            ParticleSystem* ps_area = make_system("mesh-area");
            auto& ac = ps_area->edit();
            ac.main.auto_random_seed = false;
            ac.main.random_seed = 4444u;
            ac.main.max_particles = 1000;
            ac.shape.enabled = true;
            ac.shape.type = kMesh;
            ac.shape.mesh_id = area_mesh->instance_id;
            ac.shape.mesh_shape_type = 2;
            emit(ps_area, 1000);
            int in_big = 0;
            for (const Particle& p : ps_area->particles)
                if (p.position.x < 50.0f) in_big++;
            expect(in_big > 950, "mesh Triangle mode samples triangles proportional to area");
        }

        // 4. Normal offset, normal emission direction, face-normal fallback (no vertex normals), and randomDirection.
        {
            auto* sloped = new render::Mesh();
            // Triangle on plane 0.6*x + 0.8*y = 0, normal = (0.6, 0.8, 0).
            const Vector3 sv[3] = {{0, 0, 0}, {-0.8f, 0.6f, 0}, {0, 0, 1}};
            const Vector3 sn[3] = {{0.6f, 0.8f, 0}, {0.6f, 0.8f, 0}, {0.6f, 0.8f, 0}};
            const uint32_t si[3] = {0, 1, 2};
            sloped->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(sv), 3, true);
            sloped->set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(sn), 3);
            sloped->set_indices(0, 0, si, 3, true, 0);

            ParticleSystem* ps = make_system("mesh-normal-offset");
            auto& c = ps->edit();
            c.main.auto_random_seed = false;
            c.main.random_seed = 2001u;
            c.main.start_speed = MinMaxCurve(5.0f);
            c.shape.enabled = true;
            c.shape.type = kMesh;
            c.shape.mesh_id = sloped->instance_id;
            c.shape.mesh_shape_type = 2;
            c.shape.mesh_normal_offset = 2.0f;
            emit(ps, 100);
            bool offset_ok = true, vel_ok = true;
            for (const Particle& p : ps->particles) {
                const float plane_dist = p.position.x * 0.6f + p.position.y * 0.8f;
                if (!near(plane_dist, 2.0f, 1e-3f)) offset_ok = false;
                if (!near(p.velocity.x, 3.0f, 1e-3f) || !near(p.velocity.y, 4.0f, 1e-3f) ||
                    !near(p.velocity.z, 0.0f, 1e-3f)) {
                    vel_ok = false;
                }
            }
            expect(offset_ok && vel_ok, "mesh normalOffset offsets along normal and emits velocity along normal");

            // Without vertex normals: Triangle mode uses triangle face normal (+Y for build_plane_10x10(false)).
            render::Mesh* no_norm_plane = build_plane_10x10(false);
            ParticleSystem* ps_fn = make_system("mesh-face-normal");
            auto& fc = ps_fn->edit();
            fc.main.auto_random_seed = false;
            fc.main.random_seed = 2002u;
            fc.main.start_speed = MinMaxCurve(3.0f);
            fc.shape.enabled = true;
            fc.shape.type = kMesh;
            fc.shape.mesh_id = no_norm_plane->instance_id;
            fc.shape.mesh_shape_type = 2;
            fc.shape.mesh_normal_offset = 1.5f;
            emit(ps_fn, 50);
            bool fn_ok = ps_fn->particle_count() == 50;
            for (const Particle& p : ps_fn->particles) {
                if (!near(p.position.y, 1.5f, 1e-3f) || !near(p.velocity.y, 3.0f, 1e-3f)) fn_ok = false;
            }
            expect(fn_ok, "mesh without vertex normals derives face normal in Triangle mode");

            // randomDirectionAmount blends away from normal.
            ParticleSystem* ps_rd = make_system("mesh-rand-dir");
            auto& rc = ps_rd->edit();
            rc.main.auto_random_seed = false;
            rc.main.random_seed = 2003u;
            rc.main.start_speed = MinMaxCurve(5.0f);
            rc.shape.enabled = true;
            rc.shape.type = kMesh;
            rc.shape.mesh_id = sloped->instance_id;
            rc.shape.mesh_shape_type = 2;
            rc.shape.random_direction = 1.0f;
            emit(ps_rd, 50);
            int deviated = 0;
            for (const Particle& p : ps_rd->particles) {
                if (std::fabs(p.velocity.z) > 0.5f) deviated++;
            }
            expect(deviated > 20, "mesh shape respects randomDirectionAmount");
        }

        // 5. Submesh filtering (use_mesh_material_index / mesh_material_index) & vertex colors (use_mesh_colors).
        {
            auto* multi = new render::Mesh();
            const Vector3 mv[6] = {
                {-10, 0, 0}, {-10, 0, 2}, {-8, 0, 0},  // submesh 0: x in [-10, -8], red
                {8, 0, 0},   {8, 0, 2},   {10, 0, 0},  // submesh 1: x in [8, 10], blue alpha 0.5
            };
            const uint8_t mc[6 * 4] = {
                255, 0, 0, 255,  255, 0, 0, 255,  255, 0, 0, 255,
                0, 0, 255, 128,  0, 0, 255, 128,  0, 0, 255, 128,
            };
            const uint32_t s0[3] = {0, 1, 2};
            const uint32_t s1[3] = {3, 4, 5};
            multi->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(mv), 6, true);
            multi->set_channel(3, gfx::AttribFormat::UNorm8, 4, mc, 6);
            multi->set_submesh_count(2);
            multi->set_indices(0, 0, s0, 3, false, 0);
            multi->set_indices(1, 0, s1, 3, true, 0);

            for (int mode = 0; mode <= 2; ++mode) {
                ParticleSystem* ps = make_system("mesh-sub1");
                auto& c = ps->edit();
                c.main.auto_random_seed = false;
                c.main.random_seed = 3000u + uint32_t(mode);
                c.main.start_color.mode = kColor;
                c.main.start_color.max_color = {1.0f, 1.0f, 0.5f, 1.0f};
                c.shape.enabled = true;
                c.shape.type = kMesh;
                c.shape.mesh_id = multi->instance_id;
                c.shape.mesh_shape_type = mode;
                c.shape.use_mesh_material_index = true;
                c.shape.mesh_material_index = 1;
                c.shape.use_mesh_colors = true;
                emit(ps, 60);
                bool sub_ok = ps->particle_count() == 60;
                bool col_ok = true;
                for (const Particle& p : ps->particles) {
                    if (p.position.x < 7.99f || p.position.x > 10.01f) sub_ok = false;
                    const uint32_t r8 = p.start_color & 255u;
                    const uint32_t g8 = (p.start_color >> 8) & 255u;
                    const uint32_t b8 = (p.start_color >> 16) & 255u;
                    const uint32_t a8 = (p.start_color >> 24) & 255u;
                    // Blue (0, 0, 1, 128/255) * start_color (1, 1, 0.5, 1) -> (0, 0, ~128, ~128).
                    if (r8 != 0 || g8 != 0 || b8 < 126 || b8 > 130 || a8 < 126 || a8 > 130) col_ok = false;
                }
                expect(sub_ok, "useMeshMaterialIndex filters submesh across Vertex/Edge/Triangle modes");
                expect(col_ok, "useMeshColors tints startColor by vertex color");
            }

            // useMeshColors = false leaves startColor untinted.
            {
                ParticleSystem* ps = make_system("mesh-no-colors");
                auto& c = ps->edit();
                c.main.auto_random_seed = false;
                c.main.random_seed = 3010u;
                c.main.start_color.mode = kColor;
                c.main.start_color.max_color = {0.5f, 1.0f, 1.0f, 1.0f};
                c.shape.enabled = true;
                c.shape.type = kMesh;
                c.shape.mesh_id = multi->instance_id;
                c.shape.mesh_shape_type = 2;
                c.shape.use_mesh_material_index = true;
                c.shape.mesh_material_index = 1;
                c.shape.use_mesh_colors = false;
                emit(ps, 10);
                bool ok = ps->particle_count() == 10;
                for (const Particle& p : ps->particles) {
                    const uint32_t r8 = p.start_color & 255u;
                    const uint32_t g8 = (p.start_color >> 8) & 255u;
                    const uint32_t b8 = (p.start_color >> 16) & 255u;
                    const uint32_t a8 = (p.start_color >> 24) & 255u;
                    if (r8 < 126 || r8 > 130 || g8 != 255 || b8 != 255 || a8 != 255) ok = false;
                }
                expect(ok, "useMeshColors=false leaves startColor untinted");
            }

            // Out-of-bounds meshMaterialIndex falls back cleanly to origin.
            {
                ParticleSystem* ps = make_system("mesh-oob-sub");
                auto& c = ps->edit();
                c.shape.enabled = true;
                c.shape.type = kMesh;
                c.shape.mesh_id = multi->instance_id;
                c.shape.mesh_shape_type = 2;
                c.shape.use_mesh_material_index = true;
                c.shape.mesh_material_index = 9;
                emit(ps, 5);
                bool ok = ps->particle_count() == 5;
                for (const Particle& p : ps->particles)
                    if (!near(p.position.x, 0) || !near(p.position.y, 0) || !near(p.position.z, 0)) ok = false;
                expect(ok, "out-of-range meshMaterialIndex falls back to origin without crashing");
            }
        }

        // 6. kMeshRenderer and kSkinnedMeshRenderer (same GO and separate transformed GO).
        {
            // Separate GameObject MeshRenderer at (20, 10, -5), rotated 90 deg around Z (+Y normal -> -X), scale (2,2,2).
            GameObject* mr_go = make_go("MRSource", {20.0f, 10.0f, -5.0f});
            mr_go->transform()->local_rotation = {0.0f, 0.0f, std::sin(3.14159265f * 0.25f),
                                                  std::cos(3.14159265f * 0.25f)};
            mr_go->transform()->local_scale = {2.0f, 2.0f, 2.0f};
            auto* mf = new render::MeshFilter();
            mf->shared_mesh = plane;
            auto* mr = new render::MeshRenderer();
            mr_go->add_component(mf);
            mr_go->add_component(mr);

            ParticleSystem* ps_mr = make_system("ps-mesh-renderer", {0, 0, 0});
            auto& mc = ps_mr->edit();
            mc.main.auto_random_seed = false;
            mc.main.random_seed = 4001u;
            mc.main.simulation_space = 1;  // World
            mc.main.start_speed = MinMaxCurve(6.0f);
            mc.shape.enabled = true;
            mc.shape.type = kMeshRenderer;
            mc.shape.mesh_renderer_id = mr->instance_id;
            mc.shape.mesh_shape_type = 2;  // Triangle
            emit(ps_mr, 200);
            bool mr_pos_ok = ps_mr->particle_count() == 200;
            bool mr_vel_ok = true;
            float min_y = 1e9f, max_y = -1e9f, min_z = 1e9f, max_z = -1e9f;
            for (const Particle& p : ps_mr->particles) {
                // Plane local (x in [-5,5], y=0, z in [-5,5]) * scale 2 -> ([-10,10], 0, [-10,10])
                // Rotated +90 deg around Z: (x', y', z') = (-y, x, z) = (0, [-10,10], [-10,10])
                // Translated by (20, 10, -5): x=20, y in [0, 20], z in [-15, 5].
                if (!near(p.position.x, 20.0f, 1e-2f) || p.position.y < -0.01f || p.position.y > 20.01f ||
                    p.position.z < -15.01f || p.position.z > 5.01f) {
                    mr_pos_ok = false;
                }
                // Local normal (0, 1, 0) rotated +90 deg around Z -> (-1, 0, 0), speed 6 -> (-6, 0, 0).
                if (!near(p.velocity.x, -6.0f, 1e-2f) || !near(p.velocity.y, 0.0f, 1e-2f) ||
                    !near(p.velocity.z, 0.0f, 1e-2f)) {
                    mr_vel_ok = false;
                }
                min_y = std::min(min_y, p.position.y);
                max_y = std::max(max_y, p.position.y);
                min_z = std::min(min_z, p.position.z);
                max_z = std::max(max_z, p.position.z);
            }
            expect(mr_pos_ok && min_y < 2.0f && max_y > 18.0f && min_z < -13.0f && max_z > 3.0f,
                   "kMeshRenderer transforms sampled positions from referenced renderer's Transform");
            expect(mr_vel_ok, "kMeshRenderer transforms sampled normals from referenced renderer's Transform");

            // SkinnedMeshRenderer on a separate GameObject at (-15, 3, 7).
            GameObject* smr_go = make_go("SMRSource", {-15.0f, 3.0f, 7.0f});
            auto* smr = new render::SkinnedMeshRenderer();
            smr->mesh_id = plane->instance_id;
            smr_go->add_component(smr);

            ParticleSystem* ps_smr = make_system("ps-skinned-mesh-renderer", {0, 0, 0});
            auto& sc = ps_smr->edit();
            sc.main.auto_random_seed = false;
            sc.main.random_seed = 4002u;
            sc.main.simulation_space = 1;  // World
            sc.main.start_speed = MinMaxCurve(2.0f);
            sc.shape.enabled = true;
            sc.shape.type = kSkinnedMeshRenderer;
            sc.shape.skinned_mesh_renderer_id = smr->instance_id;
            sc.shape.mesh_shape_type = 0;  // Vertex
            emit(ps_smr, 200);
            bool smr_ok = ps_smr->particle_count() == 200;
            float smin_x = 1e9f, smax_x = -1e9f;
            for (const Particle& p : ps_smr->particles) {
                if (p.position.x < -20.01f || p.position.x > -9.99f || !near(p.position.y, 3.0f, 1e-3f) ||
                    p.position.z < 1.99f || p.position.z > 12.01f || !near(p.velocity.y, 2.0f, 1e-3f)) {
                    smr_ok = false;
                }
                smin_x = std::min(smin_x, p.position.x);
                smax_x = std::max(smax_x, p.position.x);
            }
            expect(smr_ok && smin_x <= -19.0f && smax_x >= -11.0f,
                   "kSkinnedMeshRenderer samples shared_mesh in renderer Transform space");
        }

        // 7. Null, empty, vertex-only, and retired meshes fall back gracefully without crashing.
        {
            ParticleSystem* ps_null = make_system("mesh-null");
            auto& nc = ps_null->edit();
            nc.shape.enabled = true;
            nc.shape.type = kMesh;
            nc.shape.mesh_id = 0;
            nc.shape.mesh_shape_type = 2;
            emit(ps_null, 5);
            expect(ps_null->particle_count() == 5 && near(ps_null->particles[0].position.x, 0.0f) &&
                       near(ps_null->particles[0].position.y, 0.0f) && near(ps_null->particles[0].position.z, 0.0f),
                   "null kMesh falls back cleanly to origin");

            auto* empty_m = new render::Mesh();
            ParticleSystem* ps_empty = make_system("mesh-empty");
            auto& ec = ps_empty->edit();
            ec.shape.enabled = true;
            ec.shape.type = kMesh;
            ec.shape.mesh_id = empty_m->instance_id;
            ec.shape.mesh_shape_type = 2;
            emit(ps_empty, 5);
            expect(ps_empty->particle_count() == 5 && near(ps_empty->particles[0].position.x, 0.0f),
                   "empty kMesh falls back cleanly to origin");

            auto* vonly = new render::Mesh();
            const Vector3 vv[2] = {{3, 0, 0}, {-3, 0, 0}};
            vonly->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(vv), 2, true);
            ParticleSystem* ps_vo = make_system("mesh-vonly");
            auto& vc = ps_vo->edit();
            vc.shape.enabled = true;
            vc.shape.type = kMesh;
            vc.shape.mesh_id = vonly->instance_id;
            vc.shape.mesh_shape_type = 2;  // Triangle on 0-triangle mesh -> origin
            emit(ps_vo, 4);
            const bool tri_fallback = ps_vo->particle_count() == 4 && near(ps_vo->particles[0].position.x, 0.0f);
            clear(ps_vo);
            ps_vo->edit().shape.mesh_shape_type = 0;  // Vertex on vertex-only mesh -> samples {+-3, 0, 0}
            emit(ps_vo, 10);
            bool vert_ok = ps_vo->particle_count() == 10;
            for (const Particle& p : ps_vo->particles)
                if (!near(std::fabs(p.position.x), 3.0f, 1e-4f)) vert_ok = false;
            expect(tri_fallback && vert_ok, "vertex-only mesh falls back in Triangle mode and samples in Vertex mode");

            // Retire mesh -> cache invalidated and subsequent emit falls back to origin.
            retire_object(vonly);
            clear(ps_vo);
            emit(ps_vo, 3);
            expect(ps_vo->particle_count() == 3 && near(ps_vo->particles[0].position.x, 0.0f),
                   "retired mesh clears shape cache and falls back cleanly to origin");
        }

        // 8. Managed ShapeModule icall bindings (Unity 6 + Unity 2020 _Injected and direct forms).
        {
            using Obj = Il2CppObject*;
            auto get_mst = test::test_icall<int32_t (*)(Obj*)>(
                "UnityEngine.ParticleSystem/ShapeModule::get_meshShapeType()");
            auto set_mst = test::test_icall<void (*)(Obj*, int32_t)>(
                "UnityEngine.ParticleSystem/ShapeModule::set_meshShapeType(UnityEngine.ParticleSystemMeshShapeType)");
            auto get_mst_inj = test::test_icall<int32_t (*)(Obj*)>(
                "UnityEngine.ParticleSystem/ShapeModule::get_meshShapeType_Injected(UnityEngine.ParticleSystem/ShapeModule&)");
            auto set_mst_inj = test::test_icall<void (*)(Obj*, int32_t)>(
                "UnityEngine.ParticleSystem/ShapeModule::set_meshShapeType_Injected(UnityEngine.ParticleSystem/ShapeModule&,UnityEngine.ParticleSystemMeshShapeType)");
            auto get_no = test::test_icall<float (*)(Obj*)>(
                "UnityEngine.ParticleSystem/ShapeModule::get_normalOffset()");
            auto set_no = test::test_icall<void (*)(Obj*, float)>(
                "UnityEngine.ParticleSystem/ShapeModule::set_normalOffset(System.Single)");
            auto get_umi = test::test_icall<bool (*)(Obj*)>(
                "UnityEngine.ParticleSystem/ShapeModule::get_useMeshMaterialIndex()");
            auto set_umi = test::test_icall<void (*)(Obj*, bool)>(
                "UnityEngine.ParticleSystem/ShapeModule::set_useMeshMaterialIndex(System.Boolean)");
            auto get_mmi = test::test_icall<int32_t (*)(Obj*)>(
                "UnityEngine.ParticleSystem/ShapeModule::get_meshMaterialIndex()");
            auto set_mmi = test::test_icall<void (*)(Obj*, int32_t)>(
                "UnityEngine.ParticleSystem/ShapeModule::set_meshMaterialIndex(System.Int32)");
            auto get_umc = test::test_icall<bool (*)(Obj*)>(
                "UnityEngine.ParticleSystem/ShapeModule::get_useMeshColors()");
            auto set_umc = test::test_icall<void (*)(Obj*, bool)>(
                "UnityEngine.ParticleSystem/ShapeModule::set_useMeshColors(System.Boolean)");
            auto set_mesh_inj = test::test_icall<void (*)(Obj*, intptr_t)>(
                "UnityEngine.ParticleSystem/ShapeModule::set_mesh_Injected(UnityEngine.ParticleSystem/ShapeModule&,System.IntPtr)");
            auto set_mr_inj = test::test_icall<void (*)(Obj*, intptr_t)>(
                "UnityEngine.ParticleSystem/ShapeModule::set_meshRenderer_Injected(UnityEngine.ParticleSystem/ShapeModule&,System.IntPtr)");
            auto set_smr_inj = test::test_icall<void (*)(Obj*, intptr_t)>(
                "UnityEngine.ParticleSystem/ShapeModule::set_skinnedMeshRenderer_Injected(UnityEngine.ParticleSystem/ShapeModule&,System.IntPtr)");
            const bool all_reg = get_mst && set_mst && get_mst_inj && set_mst_inj && get_no && set_no && get_umi &&
                                 set_umi && get_mmi && set_mmi && get_umc && set_umc && set_mesh_inj && set_mr_inj &&
                                 set_smr_inj;
            expect(all_reg, "ShapeModule mesh icalls are registered");
            if (all_reg) {
                ParticleSystem* ps_ic = make_system("shape-icalls");
                intptr_t cached = reinterpret_cast<intptr_t>(ps_ic);
                Obj self = reinterpret_cast<Obj>(&cached);
                expect(get_umc(&self) == true, "ShapeModule.useMeshColors defaults to true");
                set_mst(&self, 2);
                set_no(&self, 1.25f);
                set_umi(&self, true);
                set_mmi(&self, 3);
                set_umc(&self, false);
                set_mesh_inj(&self, reinterpret_cast<intptr_t>(plane));
                expect(get_mst(&self) == 2 && get_mst_inj(&self) == 2 && near(get_no(&self), 1.25f) &&
                           get_umi(&self) && get_mmi(&self) == 3 && !get_umc(&self) &&
                           ps_ic->cfg().shape.mesh_id == plane->instance_id,
                       "ShapeModule mesh icalls read and write config cleanly");
                set_mst_inj(&self, 1);
                expect(get_mst(&self) == 1, "ShapeModule _Injected meshShapeType updates config");
            }
        }

        // 9. Instantiate cloning preserves mesh shape config and remaps renderer refs; UnloadUnusedAssets keeps m_Mesh alive.
        {
            GameObject* prefab_root = make_go("MeshEmitterPrefab");
            auto* pmf = new render::MeshFilter();
            pmf->shared_mesh = plane;
            auto* pmr = new render::MeshRenderer();
            auto* psmr = new render::SkinnedMeshRenderer();
            psmr->mesh_id = plane->instance_id;
            auto* pps = new ParticleSystem();
            prefab_root->add_component(pmf);
            prefab_root->add_component(pmr);
            prefab_root->add_component(psmr);
            prefab_root->add_component(pps);
            {
                auto& pc = pps->edit();
                pc.main.play_on_awake = false;
                pc.shape.enabled = true;
                pc.shape.type = kMeshRenderer;
                pc.shape.mesh_id = plane->instance_id;
                pc.shape.mesh_renderer_id = pmr->instance_id;
                pc.shape.skinned_mesh_renderer_id = psmr->instance_id;
                pc.shape.mesh_shape_type = 2;
                pc.shape.mesh_normal_offset = 0.75f;
                pc.shape.use_mesh_material_index = true;
                pc.shape.mesh_material_index = 0;
                pc.shape.use_mesh_colors = false;
            }
            auto* clone_go = fast_object_cast<GameObject>(player::instantiate(prefab_root));
            expect(clone_go != nullptr, "Instantiate clones GameObject with mesh ParticleSystem");
            if (clone_go) {
                ParticleSystem* cps = nullptr;
                render::MeshRenderer* cmr = nullptr;
                render::SkinnedMeshRenderer* csmr = nullptr;
                for (Component* comp : clone_go->components) {
                    if (comp->class_id == ClassID::ParticleSystem) cps = static_cast<ParticleSystem*>(comp);
                    else if (comp->class_id == ClassID::MeshRenderer) cmr = static_cast<render::MeshRenderer*>(comp);
                    else if (comp->class_id == ClassID::SkinnedMeshRenderer)
                        csmr = static_cast<render::SkinnedMeshRenderer*>(comp);
                }
                expect(cps && cmr && csmr && cps->cfg().shape.mesh_id == plane->instance_id &&
                           cps->cfg().shape.mesh_renderer_id == cmr->instance_id && cmr->instance_id != pmr->instance_id &&
                           cps->cfg().shape.skinned_mesh_renderer_id == csmr->instance_id &&
                           csmr->instance_id != psmr->instance_id && cps->cfg().shape.mesh_shape_type == 2 &&
                           near(cps->cfg().shape.mesh_normal_offset, 0.75f) && cps->cfg().shape.use_mesh_material_index &&
                           !cps->cfg().shape.use_mesh_colors,
                       "Instantiate preserves mesh shape settings and remaps MeshRenderer/SkinnedMeshRenderer refs");
            }

            // UnloadUnusedAssets keeps a Mesh referenced only by ParticleSystem.shape.mesh_id alive,
            // while unloading an unreferenced Mesh.
            render::Mesh* kept_mesh = build_plane_10x10(true);
            render::Mesh* unused_mesh = build_plane_10x10(true);
            const int32_t kept_id = kept_mesh->instance_id;
            const int32_t unused_id = unused_mesh->instance_id;
            ParticleSystem* ps_hold = make_system("mesh-gc-holder");
            {
                auto& hc = ps_hold->edit();
                hc.shape.enabled = true;
                hc.shape.type = kMesh;
                hc.shape.mesh_id = kept_id;
                hc.shape.mesh_shape_type = 2;
            }
            player::unload_unused_assets("particles-mesh-shape-keep");
            expect(find_object(kept_id) != nullptr && !kept_mesh->is_destroyed() && find_object(unused_id) == nullptr,
                   "UnloadUnusedAssets keeps ShapeModule.m_Mesh alive and collects unreferenced mesh");
            player::destroy_immediate(ps_hold->game_object);
            player::unload_unused_assets("particles-mesh-shape-release");
            expect(find_object(kept_id) == nullptr,
                   "UnloadUnusedAssets collects ShapeModule.m_Mesh after ParticleSystem is destroyed");
        }

        // 10. Cross-GO MeshRenderer cofactor normal normalization across tiny (0.0005) and negative ({-1, 1, 1}) scales.
        {
            auto* sloped = new render::Mesh();
            const Vector3 sv[3] = {{0, 0, 0}, {-0.8f, 0.6f, 0}, {0, 0, 1}};
            const Vector3 sn[3] = {{0.6f, 0.8f, 0}, {0.6f, 0.8f, 0}, {0.6f, 0.8f, 0}};
            const uint32_t si[3] = {0, 1, 2};
            sloped->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(sv), 3, true);
            sloped->set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(sn), 3);
            sloped->set_indices(0, 0, si, 3, true, 0);

            auto check_mr_scale = [&](const char* label, Vector3 scale, Vector3 want_vel) {
                GameObject* mr_go = make_go(label, {1.0f, 2.0f, 3.0f});
                mr_go->transform()->local_scale = scale;
                auto* mf = new render::MeshFilter();
                mf->shared_mesh = sloped;
                auto* mr = new render::MeshRenderer();
                mr_go->add_component(mf);
                mr_go->add_component(mr);

                ParticleSystem* ps = make_system(label, {0, 0, 0});
                auto& c = ps->edit();
                c.main.auto_random_seed = false;
                c.main.random_seed = 5001u;
                c.main.simulation_space = 1;  // World
                c.main.start_speed = MinMaxCurve(5.0f);
                c.shape.enabled = true;
                c.shape.type = kMeshRenderer;
                c.shape.mesh_renderer_id = mr->instance_id;
                c.shape.mesh_shape_type = 2;
                emit(ps, 32);
                bool ok = ps->particle_count() == 32;
                for (const Particle& p : ps->particles) {
                    if (!near(p.velocity.x, want_vel.x, 1e-3f) || !near(p.velocity.y, want_vel.y, 1e-3f) ||
                        !near(p.velocity.z, want_vel.z, 1e-3f)) {
                        ok = false;
                    }
                }
                expect(ok, label);
            };

            // Tiny scale 0.0005: cofactor entries would be ~2.5e-7 without normalization and collapse to (0, 1, 0).
            check_mr_scale("cross-GO MeshRenderer tiny scale (0.0005) preserves exact normal direction",
                           {0.0005f, 0.0005f, 0.0005f}, {3.0f, 4.0f, 0.0f});
            // Negative scale {-1, 1, 1}: mirrors normal X component to (-0.6, 0.8, 0) * 5 = (-3, 4, 0).
            check_mr_scale("cross-GO MeshRenderer negative scale (-1, 1, 1) mirrors normal direction cleanly",
                           {-1.0f, 1.0f, 1.0f}, {-3.0f, 4.0f, 0.0f});
        }

        // 11. MeshShapeCache lazy tri_indices in unfiltered Vertex mode + LRU byte-budget eviction.
        {
            clear_mesh_shape_cache_for_test();
            set_mesh_shape_cache_budget_for_test(0);

            // Positions-only 10x10 plane: 121 vertices (1452 bytes) and 200 triangles (600 indices = 2400 bytes).
            render::Mesh* lazy_m = build_plane_10x10(false);
            ParticleSystem* ps_lazy = make_system("mesh-lazy-tri");
            auto& lc = ps_lazy->edit();
            lc.main.auto_random_seed = false;
            lc.main.random_seed = 6001u;
            lc.shape.enabled = true;
            lc.shape.type = kMesh;
            lc.shape.mesh_id = lazy_m->instance_id;
            lc.shape.mesh_shape_type = 0;  // Unfiltered Vertex mode
            emit(ps_lazy, 20);
            const size_t vert_only_bytes = mesh_shape_cache_memory().requested;
            const size_t expected_pos_bytes = size_t(lazy_m->vertex_count()) * sizeof(Vector3);
            expect(vert_only_bytes == expected_pos_bytes,
                   "unfiltered Vertex mode skips tri_indices and CDF allocation in MeshShapeCache");

            clear(ps_lazy);
            ps_lazy->edit().shape.mesh_shape_type = 2;  // Switch same mesh to Triangle mode -> lazy tri_indices + CDF
            emit(ps_lazy, 20);
            const size_t tri_bytes = mesh_shape_cache_memory().requested;
            expect(tri_bytes >= expected_pos_bytes + 600u * sizeof(uint32_t) + 200u * sizeof(float),
                   "switching cached mesh to Triangle mode builds tri_indices and tri_area_cdf lazily");

            // LRU byte-budget eviction keeps total cached bytes bounded while retaining a single large mesh.
            clear_mesh_shape_cache_for_test();
            const size_t cap_bytes = expected_pos_bytes * 2 + 128;  // Fits at most 2 planes
            set_mesh_shape_cache_budget_for_test(cap_bytes);
            bool bounded_ok = true;
            for (int i = 0; i < 5; ++i) {
                render::Mesh* bm = build_plane_10x10(false);
                ParticleSystem* bps = make_system("mesh-budget-evict");
                auto& bc = bps->edit();
                bc.shape.enabled = true;
                bc.shape.type = kMesh;
                bc.shape.mesh_id = bm->instance_id;
                bc.shape.mesh_shape_type = 0;
                emit(bps, 4);
                const size_t used = mesh_shape_cache_memory().requested;
                if (bps->particle_count() != 4 || used == 0 || used > cap_bytes) bounded_ok = false;
            }
            expect(bounded_ok && mesh_shape_cache_memory().requested == expected_pos_bytes * 2,
                   "MeshShapeCache LRU eviction bounds total memory to configured byte budget");

            // Single mesh exceeding cap_bytes still works and evicts all older slots.
            auto* big_m = new render::Mesh();
            std::vector<Vector3> big_v(500, Vector3{7.0f, 0.0f, 0.0f});
            big_m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(big_v.data()),
                               int(big_v.size()), true);
            ParticleSystem* ps_big = make_system("mesh-over-budget");
            auto& bigc = ps_big->edit();
            bigc.shape.enabled = true;
            bigc.shape.type = kMesh;
            bigc.shape.mesh_id = big_m->instance_id;
            bigc.shape.mesh_shape_type = 0;
            emit(ps_big, 5);
            expect(ps_big->particle_count() == 5 && near(ps_big->particles[0].position.x, 7.0f) &&
                       mesh_shape_cache_memory().requested == big_v.size() * sizeof(Vector3),
                   "MeshShapeCache retains active slot when a single mesh exceeds the byte budget");

            set_mesh_shape_cache_budget_for_test(0);
            clear_mesh_shape_cache_for_test();
        }

        // 12. Leading degenerate zero-area triangles and zero-length edges are never selected (even at u == 0.0f).
        {
            // Triangle 0: degenerate zero-area (and zero-length edges) at x = -100.
            // Triangle 1: degenerate collinear zero-area at x = -50.
            // Triangle 2: valid right triangle at x in [10, 20].
            auto* degen_tri = new render::Mesh();
            const Vector3 dtv[9] = {
                {-100, 0, 0}, {-100, 0, 0}, {-100, 0, 0},
                {-50, 0, 0},  {-49, 0, 0},  {-48, 0, 0},
                {10, 0, 0},   {10, 0, 10},  {20, 0, 0},
            };
            const uint32_t dti[9] = {0, 1, 2, 3, 4, 5, 6, 7, 8};
            degen_tri->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(dtv), 9, true);
            degen_tri->set_indices(0, 0, dti, 9, true, 0);

            ParticleSystem* ps_dt = make_system("mesh-degen-tri");
            auto& dtc = ps_dt->edit();
            dtc.main.auto_random_seed = false;
            dtc.main.random_seed = 7001u;
            dtc.main.max_particles = 1000;
            dtc.shape.enabled = true;
            dtc.shape.type = kMesh;
            dtc.shape.mesh_id = degen_tri->instance_id;
            dtc.shape.mesh_shape_type = 2;  // Triangle

            // Force exact u == 0.0f on the first CDF lookup via EmitParams (no RNG draws before sample_shape).
            EmitParams ep{};
            ep.random_seed_set = true;
            ep.particle.seed = 1u;
            ep.start_lifetime_set = true;
            ep.particle.start_lifetime = 5.0f;
            ps_dt->rng_seeded = true;
            ps_dt->rng = {0u, 1u, 1u, 0u};  // First r.next() returns 0 -> r.value() == 0.0f.
            emit(ps_dt, ep, 1);
            emit(ps_dt, 500);
            bool dt_ok = ps_dt->particle_count() == 501;
            for (const Particle& p : ps_dt->particles) {
                if (p.position.x < 9.99f || p.position.x > 20.01f) dt_ok = false;
            }
            expect(dt_ok, "Triangle CDF uses upper_bound so leading degenerate zero-area triangles are never sampled");

            // Leading degenerate zero-length edges (all 3 edges of triangle 0 have length 0 at x = -100),
            // followed by a valid triangle at x in [10, 20].
            auto* degen_edge = new render::Mesh();
            const Vector3 dev[6] = {
                {-100, 0, 0}, {-100, 0, 0}, {-100, 0, 0},
                {10, 0, 0},   {10, 0, 10},  {20, 0, 0},
            };
            const uint32_t dei[6] = {0, 1, 2, 3, 4, 5};
            degen_edge->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(dev), 6, true);
            degen_edge->set_indices(0, 0, dei, 6, true, 0);

            ParticleSystem* ps_de = make_system("mesh-degen-edge");
            auto& dec = ps_de->edit();
            dec.main.auto_random_seed = false;
            dec.main.random_seed = 7002u;
            dec.main.max_particles = 1000;
            dec.shape.enabled = true;
            dec.shape.type = kMesh;
            dec.shape.mesh_id = degen_edge->instance_id;
            dec.shape.mesh_shape_type = 1;  // Edge
            ps_de->rng_seeded = true;
            ps_de->rng = {0u, 1u, 1u, 0u};  // Exact u == 0.0f on first CDF lookup.
            emit(ps_de, ep, 1);
            emit(ps_de, 500);
            bool de_ok = ps_de->particle_count() == 501;
            for (const Particle& p : ps_de->particles) {
                if (p.position.x < 9.99f || p.position.x > 20.01f) de_ok = false;
            }
            expect(de_ok, "Edge CDF uses upper_bound so leading degenerate zero-length edges are never sampled");
        }
    }

    // --- CollisionModule 2D, TriggerModule 2D, and TextureSheetAnimationModule.cycleCount --------------------------
    {
        // 1. TextureSheetAnimationModule.cycleCount icalls & UV frame progression.
        {
            using GetInt = int32_t (*)(Il2CppObject**);
            using SetInt = void (*)(Il2CppObject**, int32_t);
            const auto get_cc = test::test_icall<GetInt>(
                "UnityEngine.ParticleSystem/TextureSheetAnimationModule::get_cycleCount()");
            const auto set_cc = test::test_icall<SetInt>(
                "UnityEngine.ParticleSystem/TextureSheetAnimationModule::set_cycleCount(System.Int32)");
            const auto get_cc_inj = test::test_icall<GetInt>(
                "UnityEngine.ParticleSystem/TextureSheetAnimationModule::get_cycleCount_Injected("
                "UnityEngine.ParticleSystem/TextureSheetAnimationModule&)");
            const auto set_cc_inj = test::test_icall<SetInt>(
                "UnityEngine.ParticleSystem/TextureSheetAnimationModule::set_cycleCount_Injected("
                "UnityEngine.ParticleSystem/TextureSheetAnimationModule&,System.Int32)");
            expect(get_cc && set_cc && get_cc_inj && set_cc_inj,
                   "TextureSheetAnimationModule cycleCount direct and _Injected icalls registered");
            if (get_cc && set_cc && get_cc_inj && set_cc_inj) {
                ParticleSystem* ps = make_system("cycle-count");
                intptr_t cached = reinterpret_cast<intptr_t>(ps);
                auto* self = reinterpret_cast<Il2CppObject*>(&cached);
                expect(get_cc(&self) == 1 && get_cc_inj(&self) == 1, "cycleCount defaults to 1");
                set_cc(&self, 3);
                expect(get_cc(&self) == 3 && get_cc_inj(&self) == 3 && near(ps->cfg().texture_sheet.get().cycles, 3.0f),
                       "set_cycleCount updates cycles");
                set_cc_inj(&self, 0);
                expect(get_cc(&self) == 1, "set_cycleCount clamps 0 to 1");
                set_cc(&self, -5);
                expect(get_cc(&self) == 1, "set_cycleCount clamps negative values to 1");

                TextureSheetModule ts;
                ts.enabled = true;
                ts.time_mode = 0;  // Lifetime
                ts.frame_over_time.mode = kCurve;
                ts.frame_over_time.scalar = 1.0f;
                ts.frame_over_time.edit_max_curve() = linear01();
                Particle p{};
                p.start_lifetime = 1.0f;
                p.lifetime = 0.5f;
                p.seed = 42u;
                ts.cycles = 1.0f;
                const int32_t f1_a = sheet_frame(ts, p, 0.30f, 0.0f, 4);
                const int32_t f1_b = sheet_frame(ts, p, 0.60f, 0.0f, 4);
                ts.cycles = 2.0f;
                const int32_t f2_a = sheet_frame(ts, p, 0.15f, 0.0f, 4);  // tt = 0.30 -> frame 1
                const int32_t f2_b = sheet_frame(ts, p, 0.55f, 0.0f, 4);  // tt = 0.10 -> frame 0
                const int32_t f2_c = sheet_frame(ts, p, 0.80f, 0.0f, 4);  // tt = 0.60 -> frame 2
                ts.cycles = 0.0f;                                          // unset/0 defaults to 1 cycle
                const int32_t f0_b = sheet_frame(ts, p, 0.60f, 0.0f, 4);
                expect(f1_a == 1 && f1_b == 2 && f2_a == 1 && f2_b == 0 && f2_c == 2 && f0_b == 2,
                       "TextureSheetAnimationModule cycleCount advances UV frames and defaults 0 to 1");
            }
        }

        // Minimal scoped fake IL2CPP dispatch table for OnParticleCollision / OnParticleTrigger tests.
        struct FakeMsgClass;
        struct FakeMsgType {
            int type_enum = IL2CPP_TYPE_VOID;
            FakeMsgClass* klass = nullptr;
            bool byref = false;
        };
        struct FakeMsgMethod {
            const char* name = "";
            FakeMsgClass* owner = nullptr;
            std::vector<const FakeMsgType*> params;
            const FakeMsgType* ret = nullptr;
        };
        struct FakeMsgClass {
            const char* ns = "Test";
            const char* name = "";
            FakeMsgClass* parent = nullptr;
            std::vector<FakeMsgMethod> methods;
        };
        struct FakeWrapper {
            intptr_t cached_ptr = 0;  // offset 0 matches managed::cached_ptr without managed::init()
            void* klass = nullptr;
        };
        struct ParticleMsgLog {
            std::vector<std::pair<int32_t, int32_t>> collisions;  // (receiver_go_id, other_go_id)
            std::vector<int32_t> triggers;                        // receiver_go_id
        };
        static ParticleMsgLog* g_msg_log = nullptr;

        FakeMsgClass cls_void{"System", "Void", nullptr, {}};
        FakeMsgClass cls_go{"UnityEngine", "GameObject", nullptr, {}};
        FakeMsgType ty_void{IL2CPP_TYPE_VOID, &cls_void, false};
        FakeMsgType ty_go{IL2CPP_TYPE_CLASS, &cls_go, false};
        FakeMsgClass cls_listener{"Test", "ParticleListener", nullptr, {}};
        cls_listener.methods.push_back({"OnParticleCollision", &cls_listener, {&ty_go}, &ty_void});
        cls_listener.methods.push_back({"OnParticleTrigger", &cls_listener, {}, &ty_void});

        ParticleMsgLog msg_log;
        std::unordered_map<const Object*, FakeWrapper> wrappers;
        g_msg_log = &msg_log;

        // Save and install minimal IL2CPP hooks (restored at scope exit).
        const auto saved_get_methods = il2cpp::il2cpp_class_get_methods;
        const auto saved_get_parent = il2cpp::il2cpp_class_get_parent;
        const auto saved_get_decl = il2cpp::il2cpp_class_get_declaring_type;
        const auto saved_get_name = il2cpp::il2cpp_class_get_name;
        const auto saved_get_ns = il2cpp::il2cpp_class_get_namespace;
        const auto saved_m_name = il2cpp::il2cpp_method_get_name;
        const auto saved_m_inst = il2cpp::il2cpp_method_is_instance;
        const auto saved_m_pcount = il2cpp::il2cpp_method_get_param_count;
        const auto saved_m_param = il2cpp::il2cpp_method_get_param;
        const auto saved_m_ret = il2cpp::il2cpp_method_get_return_type;
        const auto saved_t_type = il2cpp::il2cpp_type_get_type;
        const auto saved_t_byref = il2cpp::il2cpp_type_is_byref;
        const auto saved_c_from_t = il2cpp::il2cpp_class_from_type;
        const auto saved_invoke = il2cpp::il2cpp_runtime_invoke;
        const auto saved_obj_cls = il2cpp::il2cpp_object_get_class;
        const auto saved_gc_alloc = il2cpp::il2cpp_gc_alloc_fixed;
        const auto saved_gc_new = il2cpp::il2cpp_gchandle_new;
        const auto saved_gc_target = il2cpp::il2cpp_gchandle_get_target;
        const auto saved_gc_free = il2cpp::il2cpp_gchandle_free;

        il2cpp::il2cpp_class_get_methods = [](Il2CppClass* c, void** iter) -> const MethodInfo* {
            auto* fc = reinterpret_cast<FakeMsgClass*>(c);
            if (!fc || !iter) return nullptr;
            uintptr_t idx = reinterpret_cast<uintptr_t>(*iter);
            if (idx >= fc->methods.size()) return nullptr;
            *iter = reinterpret_cast<void*>(idx + 1);
            return reinterpret_cast<const MethodInfo*>(&fc->methods[idx]);
        };
        il2cpp::il2cpp_class_get_parent = [](Il2CppClass* c) -> Il2CppClass* {
            auto* fc = reinterpret_cast<FakeMsgClass*>(c);
            return fc ? reinterpret_cast<Il2CppClass*>(fc->parent) : nullptr;
        };
        il2cpp::il2cpp_class_get_declaring_type = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
        il2cpp::il2cpp_class_get_name = [](Il2CppClass* c) -> const char* {
            auto* fc = reinterpret_cast<FakeMsgClass*>(c);
            return fc ? fc->name : "";
        };
        il2cpp::il2cpp_class_get_namespace = [](Il2CppClass* c) -> const char* {
            auto* fc = reinterpret_cast<FakeMsgClass*>(c);
            return fc ? fc->ns : "";
        };
        il2cpp::il2cpp_method_get_name = [](const MethodInfo* m) -> const char* {
            return reinterpret_cast<const FakeMsgMethod*>(m)->name;
        };
        il2cpp::il2cpp_method_is_instance = [](const MethodInfo*) -> bool { return true; };
        il2cpp::il2cpp_method_get_param_count = [](const MethodInfo* m) -> uint32_t {
            return uint32_t(reinterpret_cast<const FakeMsgMethod*>(m)->params.size());
        };
        il2cpp::il2cpp_method_get_param = [](const MethodInfo* m, uint32_t i) -> const Il2CppType* {
            return reinterpret_cast<const Il2CppType*>(reinterpret_cast<const FakeMsgMethod*>(m)->params[i]);
        };
        il2cpp::il2cpp_method_get_return_type = [](const MethodInfo* m) -> const Il2CppType* {
            return reinterpret_cast<const Il2CppType*>(reinterpret_cast<const FakeMsgMethod*>(m)->ret);
        };
        il2cpp::il2cpp_type_get_type = [](const Il2CppType* t) -> int {
            return reinterpret_cast<const FakeMsgType*>(t)->type_enum;
        };
        il2cpp::il2cpp_type_is_byref = [](const Il2CppType* t) -> bool {
            return reinterpret_cast<const FakeMsgType*>(t)->byref;
        };
        il2cpp::il2cpp_class_from_type = [](const Il2CppType* t) -> Il2CppClass* {
            return reinterpret_cast<Il2CppClass*>(reinterpret_cast<const FakeMsgType*>(t)->klass);
        };
        il2cpp::il2cpp_object_get_class = [](Il2CppObject* o) -> Il2CppClass* {
            return o ? reinterpret_cast<Il2CppClass*>(reinterpret_cast<FakeWrapper*>(o)->klass) : nullptr;
        };
        il2cpp::il2cpp_gc_alloc_fixed = [](size_t) -> void* { return nullptr; };
        il2cpp::il2cpp_gchandle_new = [](Il2CppObject* o, bool) -> Il2CppGCHandle {
            return reinterpret_cast<Il2CppGCHandle>(o);
        };
        il2cpp::il2cpp_gchandle_get_target = [](Il2CppGCHandle h) -> Il2CppObject* {
            return reinterpret_cast<Il2CppObject*>(h);
        };
        il2cpp::il2cpp_gchandle_free = [](Il2CppGCHandle) {};
        il2cpp::il2cpp_runtime_invoke = [](const MethodInfo* m, void* self, void** params,
                                           Il2CppException** exc) -> Il2CppObject* {
            if (exc) *exc = nullptr;
            const auto* fm = reinterpret_cast<const FakeMsgMethod*>(m);
            const auto* sw = reinterpret_cast<const FakeWrapper*>(self);
            auto* mb = sw ? reinterpret_cast<MonoBehaviour*>(sw->cached_ptr) : nullptr;
            const int32_t recv_go_id = (mb && mb->game_object) ? mb->game_object->instance_id : 0;
            if (std::strcmp(fm->name, "OnParticleCollision") == 0) {
                const auto* ow = (params && params[0]) ? reinterpret_cast<const FakeWrapper*>(params[0]) : nullptr;
                auto* other_go = ow ? reinterpret_cast<GameObject*>(ow->cached_ptr) : nullptr;
                g_msg_log->collisions.push_back({recv_go_id, other_go ? other_go->instance_id : 0});
            } else if (std::strcmp(fm->name, "OnParticleTrigger") == 0) {
                g_msg_log->triggers.push_back(recv_go_id);
            }
            return nullptr;
        };
        player::reset_physics_message_cache_for_test();

        auto bind_wrapper = [&](Object* o, void* klass) -> Il2CppObject* {
            FakeWrapper& w = wrappers[o];
            w.cached_ptr = reinterpret_cast<intptr_t>(o);
            w.klass = klass;
            managed::bind_wrapper(o, reinterpret_cast<Il2CppObject*>(&w));
            return reinterpret_cast<Il2CppObject*>(&w);
        };
        auto attach_listener = [&](GameObject* go) -> MonoBehaviour* {
            bind_wrapper(go, &cls_go);
            auto* mb = new MonoBehaviour();
            mb->managed_class.store(reinterpret_cast<Il2CppClass*>(&cls_listener));
            mb->did_awake = true;
            go->add_component(mb);
            bind_wrapper(mb, &cls_listener);
            return mb;
        };

        struct FakeParticleCollisionEvent {
            Vector3 intersection;
            Vector3 normal;
            Vector3 velocity;
            int32_t collider_instance_id;
        };
        static_assert(sizeof(FakeParticleCollisionEvent) == 40);
        struct FakeManagedParticle {
            Vector3 position, velocity, animated_velocity, initial_velocity, axis_of_rotation, rotation,
                angular_velocity, start_size;
            uint32_t start_color;
            uint32_t random_seed, parent_random_seed;
            float lifetime, start_lifetime;
            int32_t mesh_index;
            float emit_accumulator0, emit_accumulator1;
            uint32_t flags;
        };
        static_assert(sizeof(FakeManagedParticle) == 132);

        // 2. CollisionModule 2D World collision: bounce, dampen, lifetimeLoss, GetCollisionEvents,
        //    OnParticleCollision (once per frame per collider pair), layer mask, triggers, dynamic colliders.
        {
            physics2d::reset_for_test();
            using SetBool = void (*)(Il2CppObject**, bool);
            using SetI32 = void (*)(Il2CppObject**, int32_t);
            using SetF32 = void (*)(Il2CppObject**, float);
            using GetF32 = float (*)(Il2CppObject**);
            using SetMask = void (*)(Il2CppObject**, const int32_t*);
            using GetMask = void (*)(Il2CppObject**, int32_t*);
            using GetColSize = int32_t (*)(intptr_t);
            using GetColEvents = int32_t (*)(intptr_t, intptr_t, bindings::BlittableListWrapper*);

            const auto col_set_enabled = test::test_icall<SetBool>(
                "UnityEngine.ParticleSystem/CollisionModule::set_enabled(System.Boolean)");
            const auto col_set_type = test::test_icall<SetI32>(
                "UnityEngine.ParticleSystem/CollisionModule::set_type(UnityEngine.ParticleSystemCollisionType)");
            const auto col_set_mode = test::test_icall<SetI32>(
                "UnityEngine.ParticleSystem/CollisionModule::set_mode(UnityEngine.ParticleSystemCollisionMode)");
            const auto col_set_quality = test::test_icall<SetI32>(
                "UnityEngine.ParticleSystem/CollisionModule::set_quality(UnityEngine.ParticleSystemCollisionQuality)");
            const auto col_set_dyn = test::test_icall<SetBool>(
                "UnityEngine.ParticleSystem/CollisionModule::set_enableDynamicColliders(System.Boolean)");
            const auto col_set_msg = test::test_icall<SetBool>(
                "UnityEngine.ParticleSystem/CollisionModule::set_sendCollisionMessages(System.Boolean)");
            const auto col_set_mask = test::test_icall<SetMask>(
                "UnityEngine.ParticleSystem/CollisionModule::set_collidesWith_Injected("
                "UnityEngine.ParticleSystem/CollisionModule&,UnityEngine.LayerMask&)");
            const auto col_get_mask = test::test_icall<GetMask>(
                "UnityEngine.ParticleSystem/CollisionModule::get_collidesWith_Injected("
                "UnityEngine.ParticleSystem/CollisionModule&,UnityEngine.LayerMask&)");
            const auto col_get_rad = test::test_icall<GetF32>(
                "UnityEngine.ParticleSystem/CollisionModule::get_radiusScale()");
            const auto col_set_rad = test::test_icall<SetF32>(
                "UnityEngine.ParticleSystem/CollisionModule::set_radiusScale(System.Single)");
            const auto col_set_bounce = test::test_icall<SetF32>(
                "UnityEngine.ParticleSystem/CollisionModule::set_bounceMultiplier(System.Single)");
            const auto col_set_dampen = test::test_icall<SetF32>(
                "UnityEngine.ParticleSystem/CollisionModule::set_dampenMultiplier(System.Single)");
            const auto col_set_loss = test::test_icall<SetF32>(
                "UnityEngine.ParticleSystem/CollisionModule::set_lifetimeLossMultiplier(System.Single)");
            const auto get_safe_col_size = test::test_icall<GetColSize>(
                "UnityEngine.ParticleSystemExtensionsImpl::GetSafeCollisionEventSize_Injected(System.IntPtr)");
            const auto get_col_events = test::test_icall<GetColEvents>(
                "UnityEngine.ParticleSystemExtensionsImpl::GetCollisionEvents_Injected("
                "System.IntPtr,System.IntPtr,UnityEngine.Bindings.BlittableListWrapper&)");

            expect(col_set_enabled && col_set_type && col_set_mode && col_set_quality && col_set_dyn &&
                       col_set_msg && col_set_mask && col_get_mask && col_get_rad && col_set_rad &&
                       col_set_bounce && col_set_dampen && col_set_loss && get_safe_col_size && get_col_events,
                   "CollisionModule and GetCollisionEvents icalls registered");

            if (col_set_enabled && col_set_type && col_set_mode && col_set_quality && col_set_dyn &&
                col_set_msg && col_set_mask && col_get_mask && col_get_rad && col_set_rad &&
                col_set_bounce && col_set_dampen && col_set_loss && get_safe_col_size && get_col_events) {
                GameObject* wall_go = make_go("col2d-wall", {2.0f, 0.0f, 0.0f});
                wall_go->layer = 4;
                auto* wall_col = new physics2d::Collider2D(ClassID::BoxCollider2D);
                wall_col->size = {1.0f, 4.0f};  // left edge at x = 1.5
                wall_go->add_component(wall_col);
                attach_listener(wall_go);

                ParticleSystem* ps = make_system("col2d-ps", {0.0f, 0.0f, 0.0f});
                ps->edit().main.simulation_space = 1;  // World
                attach_listener(ps->game_object);

                intptr_t ps_cached = reinterpret_cast<intptr_t>(ps);
                auto* ps_ref = reinterpret_cast<Il2CppObject*>(&ps_cached);
                col_set_enabled(&ps_ref, true);
                col_set_type(&ps_ref, 1);     // World
                col_set_mode(&ps_ref, 1);     // Collision2D
                col_set_quality(&ps_ref, 0);  // High
                col_set_dyn(&ps_ref, true);
                col_set_msg(&ps_ref, true);
                col_set_rad(&ps_ref, 1.0f);
                col_set_bounce(&ps_ref, 0.5f);
                col_set_dampen(&ps_ref, 0.2f);
                col_set_loss(&ps_ref, 0.25f);
                int32_t layer_mask = 1 << 4;
                col_set_mask(&ps_ref, &layer_mask);
                int32_t read_mask = 0;
                col_get_mask(&ps_ref, &read_mask);
                expect(read_mask == (1 << 4) && near(col_get_rad(&ps_ref), 1.0f),
                       "CollisionModule collidesWith and radiusScale round-trip");

                // Emit 3 particles heading right toward the wall in the same frame.
                for (int k = 0; k < 3; ++k) {
                    Particle p{};
                    p.position = {1.0f, float(k - 1) * 0.5f, 0.0f};
                    p.velocity = {10.0f, 0.0f, 0.0f};
                    p.start_size = {0.2f, 0.2f, 0.2f};  // radius = 0.1
                    p.lifetime = 10.0f;
                    p.start_lifetime = 10.0f;
                    p.seed = 500u + uint32_t(k);
                    emit_particle(ps, p);
                }

                msg_log.collisions.clear();
                step(ps, 0.1f);  // travel 1.0 unit from x=1.0 -> x=2.0, hitting left face x=1.5

                bool phys_ok = ps->particle_count() == 3;
                for (const Particle& p : ps->particles) {
                    // v_after = -10 * bounce(0.5) * (1 - dampen(0.2)) = -4.0; lifetime = 10 - 0.1 - 2.5 = 7.4
                    if (!near(p.velocity.x, -4.0f, 1e-2f) || p.position.x > 1.5f ||
                        !near(p.lifetime, 7.4f, 1e-2f)) {
                        phys_ok = false;
                    }
                }
                expect(phys_ok, "CollisionModule 2D bounces, dampens, loses lifetime, and prevents tunneling");

                FakeParticleCollisionEvent ev_buf[8]{};
                bindings::BlittableListWrapper lw{};
                lw.array.data = ev_buf;
                lw.array.size = 8;
                const int32_t safe_n = get_safe_col_size(reinterpret_cast<intptr_t>(ps));
                const int32_t got_n = get_col_events(reinterpret_cast<intptr_t>(ps),
                                                     reinterpret_cast<intptr_t>(wall_go), &lw);
                expect(safe_n == 3 && got_n == 3 && lw.list_size == 3 &&
                           ev_buf[0].collider_instance_id == wall_col->instance_id &&
                           near(ev_buf[0].normal.x, -1.0f, 1e-2f) && near(ev_buf[0].velocity.x, 10.0f, 1e-2f),
                       "GetSafeCollisionEventSize and GetCollisionEvents report 2D collision hits");

                // Once-per-frame-per-collider-pair dispatch on both ps_go and wall_go.
                const bool msg_pair_ok =
                    msg_log.collisions.size() == 2 &&
                    msg_log.collisions[0].first == ps->game_object->instance_id &&
                    msg_log.collisions[0].second == wall_go->instance_id &&
                    msg_log.collisions[1].first == wall_go->instance_id &&
                    msg_log.collisions[1].second == ps->game_object->instance_id;
                expect(msg_pair_ok,
                       "OnParticleCollision fires once per frame per collider pair on both ParticleSystem and Collider2D GameObjects");

                // sendCollisionMessages == false: still collides, no message dispatched.
                clear(ps);
                col_set_msg(&ps_ref, false);
                Particle p_nomsg{};
                p_nomsg.position = {1.0f, 0.0f, 0.0f};
                p_nomsg.velocity = {10.0f, 0.0f, 0.0f};
                p_nomsg.start_size = {0.2f, 0.2f, 0.2f};
                p_nomsg.lifetime = p_nomsg.start_lifetime = 10.0f;
                p_nomsg.seed = 601u;
                emit_particle(ps, p_nomsg);
                msg_log.collisions.clear();
                step(ps, 0.1f);
                expect(ps->particle_count() == 1 && near(ps->particles[0].velocity.x, -4.0f, 1e-2f) &&
                           msg_log.collisions.empty(),
                       "sendCollisionMessages == false skips OnParticleCollision dispatch");

                // Layer mask mismatch: particle passes through with no collision or message.
                clear(ps);
                col_set_msg(&ps_ref, true);
                int32_t wrong_mask = 1 << 5;
                col_set_mask(&ps_ref, &wrong_mask);
                emit_particle(ps, p_nomsg);
                msg_log.collisions.clear();
                step(ps, 0.1f);
                expect(ps->particle_count() == 1 && near(ps->particles[0].position.x, 2.0f, 1e-2f) &&
                           near(ps->particles[0].velocity.x, 10.0f, 1e-2f) && msg_log.collisions.empty() &&
                           get_safe_col_size(reinterpret_cast<intptr_t>(ps)) == 0,
                       "CollisionModule collidesWith layer mask filters out non-matching colliders");

                // Trigger collider skipped by World collision.
                clear(ps);
                col_set_mask(&ps_ref, &layer_mask);
                wall_col->is_trigger = true;
                physics2d::collider_changed(wall_col, true);
                emit_particle(ps, p_nomsg);
                msg_log.collisions.clear();
                step(ps, 0.1f);
                expect(ps->particle_count() == 1 && near(ps->particles[0].position.x, 2.0f, 1e-2f) &&
                           msg_log.collisions.empty(),
                       "CollisionModule 2D skips trigger colliders");
                wall_col->is_trigger = false;
                physics2d::collider_changed(wall_col, true);

                // enableDynamicColliders == false skips Dynamic Rigidbody2D colliders.
                auto* dyn_rb = new physics2d::Rigidbody2D();
                dyn_rb->body_type = 0;  // Dynamic
                wall_go->add_component(dyn_rb);
                physics2d::mark_dirty(wall_go);
                clear(ps);
                col_set_dyn(&ps_ref, false);
                emit_particle(ps, p_nomsg);
                msg_log.collisions.clear();
                step(ps, 0.1f);
                const bool skipped_dyn = ps->particle_count() == 1 && near(ps->particles[0].position.x, 2.0f, 1e-2f) &&
                                         msg_log.collisions.empty();
                clear(ps);
                col_set_dyn(&ps_ref, true);
                emit_particle(ps, p_nomsg);
                msg_log.collisions.clear();
                step(ps, 0.1f);
                const bool hit_dyn = ps->particle_count() == 1 && near(ps->particles[0].velocity.x, -4.0f, 1e-2f) &&
                                     msg_log.collisions.size() == 2;
                expect(skipped_dyn && hit_dyn, "CollisionModule enableDynamicColliders filters dynamic Rigidbody2Ds");
            }
        }

        // 3. TriggerModule 2D trigger: AddCollider/RemoveCollider/colliderCount, Kill, Callback,
        //    GetSafeTriggerParticlesSize, GetTriggerParticles, SetTriggerParticles, OnParticleTrigger.
        {
            physics2d::reset_for_test();
            using SetBool = void (*)(Il2CppObject**, bool);
            using SetI32 = void (*)(Il2CppObject**, int32_t);
            using GetI32 = int32_t (*)(Il2CppObject**);
            using SetF32 = void (*)(Il2CppObject**, float);
            using AddCol = void (*)(Il2CppObject**, intptr_t);
            using GetCol = intptr_t (*)(Il2CppObject**, int32_t);
            using GetTrigSize = int32_t (*)(intptr_t, int32_t);
            using GetTrigList = int32_t (*)(intptr_t, int32_t, bindings::BlittableListWrapper*);
            using SetTrigList = void (*)(intptr_t, int32_t, bindings::BlittableListWrapper*, int32_t, int32_t);

            const auto tr_set_enabled = test::test_icall<SetBool>(
                "UnityEngine.ParticleSystem/TriggerModule::set_enabled(System.Boolean)");
            const auto tr_set_enter = test::test_icall<SetI32>(
                "UnityEngine.ParticleSystem/TriggerModule::set_enter(UnityEngine.ParticleSystemOverlapAction)");
            const auto tr_set_exit = test::test_icall<SetI32>(
                "UnityEngine.ParticleSystem/TriggerModule::set_exit(UnityEngine.ParticleSystemOverlapAction)");
            const auto tr_set_inside = test::test_icall<SetI32>(
                "UnityEngine.ParticleSystem/TriggerModule::set_inside(UnityEngine.ParticleSystemOverlapAction)");
            const auto tr_set_outside = test::test_icall<SetI32>(
                "UnityEngine.ParticleSystem/TriggerModule::set_outside(UnityEngine.ParticleSystemOverlapAction)");
            const auto tr_set_rad = test::test_icall<SetF32>(
                "UnityEngine.ParticleSystem/TriggerModule::set_radiusScale(System.Single)");
            const auto tr_set_qmode = test::test_icall<SetI32>(
                "UnityEngine.ParticleSystem/TriggerModule::set_colliderQueryMode("
                "UnityEngine.ParticleSystemColliderQueryMode)");
            const auto tr_get_count = test::test_icall<GetI32>(
                "UnityEngine.ParticleSystem/TriggerModule::get_colliderCount()");
            const auto tr_add_col = test::test_icall<AddCol>(
                "UnityEngine.ParticleSystem/TriggerModule::AddCollider_Injected("
                "UnityEngine.ParticleSystem/TriggerModule&,System.IntPtr)");
            const auto tr_rem_col = test::test_icall<SetI32>(
                "UnityEngine.ParticleSystem/TriggerModule::RemoveCollider(System.Int32)");
            const auto tr_get_col = test::test_icall<GetCol>(
                "UnityEngine.ParticleSystem/TriggerModule::GetCollider_Injected("
                "UnityEngine.ParticleSystem/TriggerModule&,System.Int32)");
            const auto get_safe_trig_size = test::test_icall<GetTrigSize>(
                "UnityEngine.ParticleSystemExtensionsImpl::GetSafeTriggerParticlesSize_Injected("
                "System.IntPtr,System.Int32)");
            const auto get_trig_list = test::test_icall<GetTrigList>(
                "UnityEngine.ParticleSystemExtensionsImpl::GetTriggerParticles_Injected("
                "System.IntPtr,System.Int32,UnityEngine.Bindings.BlittableListWrapper&)");
            const auto set_trig_list = test::test_icall<SetTrigList>(
                "UnityEngine.ParticleSystemExtensionsImpl::SetTriggerParticles_Injected("
                "System.IntPtr,System.Int32,UnityEngine.Bindings.BlittableListWrapper&,System.Int32,System.Int32)");

            expect(tr_set_enabled && tr_set_enter && tr_set_exit && tr_set_inside && tr_set_outside &&
                       tr_set_rad && tr_set_qmode && tr_get_count && tr_add_col && tr_rem_col &&
                       tr_get_col && get_safe_trig_size && get_trig_list && set_trig_list,
                   "TriggerModule and TriggerParticles icalls registered");

            if (tr_set_enabled && tr_set_enter && tr_set_exit && tr_set_inside && tr_set_outside &&
                tr_set_rad && tr_set_qmode && tr_get_count && tr_add_col && tr_rem_col &&
                tr_get_col && get_safe_trig_size && get_trig_list && set_trig_list) {
                GameObject* zone_go = make_go("trig2d-zone", {2.0f, 0.0f, 0.0f});
                auto* zone_col = new physics2d::Collider2D(ClassID::BoxCollider2D);
                zone_col->size = {2.0f, 2.0f};  // x in [1, 3]
                zone_col->is_trigger = true;
                zone_go->add_component(zone_col);
                bind_wrapper(zone_col, &cls_go);

                ParticleSystem* ps = make_system("trig2d-ps", {0.0f, 0.0f, 0.0f});
                ps->edit().main.simulation_space = 1;  // World
                attach_listener(ps->game_object);

                intptr_t ps_cached = reinterpret_cast<intptr_t>(ps);
                auto* ps_ref = reinterpret_cast<Il2CppObject*>(&ps_cached);
                tr_set_enabled(&ps_ref, true);
                tr_set_rad(&ps_ref, 1.0f);
                tr_set_qmode(&ps_ref, 1);  // One
                tr_add_col(&ps_ref, reinterpret_cast<intptr_t>(zone_col));
                const intptr_t got_col = tr_get_col(&ps_ref, 0);
                expect(tr_get_count(&ps_ref) == 1 && ps->cfg().trigger.get().collider_ids[0] == zone_col->instance_id &&
                           got_col == reinterpret_cast<intptr_t>(zone_col->wrapper_handle.load()),
                       "TriggerModule AddCollider/GetCollider update colliderCount and return stored collider");

                // 3a. Kill action on Enter.
                tr_set_enter(&ps_ref, 1);    // Kill
                tr_set_inside(&ps_ref, 0);   // Ignore
                tr_set_exit(&ps_ref, 0);     // Ignore
                tr_set_outside(&ps_ref, 0);  // Ignore
                Particle p{};
                p.position = {0.0f, 0.0f, 0.0f};
                p.velocity = {10.0f, 0.0f, 0.0f};
                p.start_size = {0.2f, 0.2f, 0.2f};  // radius = 0.1
                p.lifetime = p.start_lifetime = 10.0f;
                p.seed = 701u;
                emit_particle(ps, p);
                step(ps, 0.05f);  // x = 0.5 (outside)
                const bool alive_outside = ps->particle_count() == 1;
                step(ps, 0.10f);  // x = 1.5 (enters [1, 3]) -> killed
                const bool killed_on_enter = ps->particle_count() == 0;
                expect(alive_outside && killed_on_enter, "TriggerModule Kill action kills particles entering collider");

                // 3b. Callback action on Enter / Inside / Exit.
                tr_set_enter(&ps_ref, 2);    // Callback
                tr_set_inside(&ps_ref, 2);   // Callback
                tr_set_exit(&ps_ref, 2);     // Callback
                tr_set_outside(&ps_ref, 0);  // Ignore
                emit_particle(ps, p);

                msg_log.triggers.clear();
                step(ps, 0.05f);  // x = 0.5: outside (Ignore)
                const bool s1_ok = msg_log.triggers.empty() &&
                                   get_safe_trig_size(reinterpret_cast<intptr_t>(ps), 2) == 0;

                msg_log.triggers.clear();
                step(ps, 0.10f);  // x = 1.5: Enter + Inside
                FakeManagedParticle tp_buf[4]{};
                bindings::BlittableListWrapper tlw{};
                tlw.array.data = tp_buf;
                tlw.array.size = 4;
                const int32_t enter_n = get_safe_trig_size(reinterpret_cast<intptr_t>(ps), 2);
                const int32_t inside_n1 = get_safe_trig_size(reinterpret_cast<intptr_t>(ps), 0);
                const int32_t exit_n1 = get_safe_trig_size(reinterpret_cast<intptr_t>(ps), 3);
                const int32_t got_tp = get_trig_list(reinterpret_cast<intptr_t>(ps), 2, &tlw);
                const bool s2_ok = msg_log.triggers.size() == 1 &&
                                   msg_log.triggers[0] == ps->game_object->instance_id &&
                                   enter_n == 1 && inside_n1 == 1 && exit_n1 == 0 && got_tp == 1 &&
                                   tp_buf[0].random_seed == 701u && near(tp_buf[0].position.x, 1.5f, 1e-2f);

                msg_log.triggers.clear();
                step(ps, 0.10f);  // x = 2.5: Inside only
                const bool s3_ok = msg_log.triggers.size() == 1 &&
                                   get_safe_trig_size(reinterpret_cast<intptr_t>(ps), 2) == 0 &&
                                   get_safe_trig_size(reinterpret_cast<intptr_t>(ps), 0) == 1 &&
                                   get_safe_trig_size(reinterpret_cast<intptr_t>(ps), 3) == 0;

                msg_log.triggers.clear();
                step(ps, 0.10f);  // x = 3.5: Exit
                const bool s4_ok = msg_log.triggers.size() == 1 &&
                                   get_safe_trig_size(reinterpret_cast<intptr_t>(ps), 2) == 0 &&
                                   get_safe_trig_size(reinterpret_cast<intptr_t>(ps), 0) == 0 &&
                                   get_safe_trig_size(reinterpret_cast<intptr_t>(ps), 3) == 1;

                // SetTriggerParticles can kill the exited particle directly.
                tlw.array.data = tp_buf;
                tlw.array.size = 4;
                const int32_t exit_got = get_trig_list(reinterpret_cast<intptr_t>(ps), 3, &tlw);
                tp_buf[0].lifetime = 0.0f;
                set_trig_list(reinterpret_cast<intptr_t>(ps), 3, &tlw, 0, exit_got);
                const bool set_killed = exit_got == 1 && ps->particle_count() == 0;

                expect(s1_ok && s2_ok && s3_ok && s4_ok && set_killed,
                       "TriggerModule Enter/Inside/Exit callbacks, GetSafeTriggerParticlesSize, Get/SetTriggerParticles work");

                // 3c. RemoveCollider removes the trigger collider.
                tr_rem_col(&ps_ref, 0);
                emit_particle(ps, p);
                msg_log.triggers.clear();
                step(ps, 0.15f);  // x = 1.5 (would have entered)
                expect(tr_get_count(&ps_ref) == 0 && msg_log.triggers.empty() && ps->particle_count() == 1,
                       "TriggerModule RemoveCollider stops triggering against removed collider");
            }
        }

        // 4. CollisionModule 2D edge cases: queriesStartInColliders = false, enableInteriorCollisions,
        //    corner hits (rejected fraction==0 wall A must not mask wall B), Local-space moving emitter sweep.
        {
            physics2d::reset_for_test();
            using SetBool = void (*)(Il2CppObject**, bool);
            using GetBool = bool (*)(Il2CppObject**);
            const auto col_get_int = test::test_icall<GetBool>(
                "UnityEngine.ParticleSystem/CollisionModule::get_enableInteriorCollisions()");
            const auto col_set_int = test::test_icall<SetBool>(
                "UnityEngine.ParticleSystem/CollisionModule::set_enableInteriorCollisions(System.Boolean)");
            const auto col_get_int_inj = test::test_icall<GetBool>(
                "UnityEngine.ParticleSystem/CollisionModule::get_enableInteriorCollisions_Injected("
                "UnityEngine.ParticleSystem/CollisionModule&)");
            const auto col_set_int_inj = test::test_icall<SetBool>(
                "UnityEngine.ParticleSystem/CollisionModule::set_enableInteriorCollisions_Injected("
                "UnityEngine.ParticleSystem/CollisionModule&,System.Boolean)");
            expect(col_get_int && col_set_int && col_get_int_inj && col_set_int_inj,
                   "CollisionModule enableInteriorCollisions direct and _Injected icalls registered");

            // Disable global Physics2D.queriesStartInColliders to verify particle casts override it.
            physics2d::settings().queries_start_in_colliders = false;

            // Floor A (top edge y = 0.0) and vertical Wall B (left edge x = 1.5) forming a corner.
            GameObject* floor_go = make_go("corner-floor", {0.0f, -0.5f, 0.0f});
            auto* floor_col = new physics2d::Collider2D(ClassID::BoxCollider2D);
            floor_col->size = {10.0f, 1.0f};  // y in [-1.0, 0.0]
            floor_go->add_component(floor_col);

            GameObject* wall_go = make_go("corner-wall", {2.0f, 1.0f, 0.0f});
            auto* wall_col = new physics2d::Collider2D(ClassID::BoxCollider2D);
            wall_col->size = {1.0f, 4.0f};  // x in [1.5, 2.5]
            wall_go->add_component(wall_col);

            ParticleSystem* ps = make_system("col2d-corner-ps", {0.0f, 0.0f, 0.0f});
            ps->edit().main.simulation_space = 1;  // World
            CollisionModule& cm = ps->edit().collision.ensure();
            cm.enabled = true;
            cm.type = 1;  // World
            cm.mode = 1;  // Collision2D
            cm.bounce = MinMaxCurve(1.0f);
            cm.dampen = MinMaxCurve(0.0f);
            cm.radius_scale = 1.0f;
            cm.interior_collisions = false;

            intptr_t ps_cached = reinterpret_cast<intptr_t>(ps);
            auto* ps_ref = reinterpret_cast<Il2CppObject*>(&ps_cached);
            if (col_get_int && col_set_int && col_get_int_inj && col_set_int_inj) {
                expect(!col_get_int(&ps_ref) && !col_get_int_inj(&ps_ref),
                       "enableInteriorCollisions defaults to false");
                col_set_int(&ps_ref, true);
                expect(col_get_int(&ps_ref) && col_get_int_inj(&ps_ref) && ps->cfg().collision.get().interior_collisions,
                       "set_enableInteriorCollisions updates interior_collisions");
                col_set_int_inj(&ps_ref, false);
                expect(!col_get_int(&ps_ref) && !ps->cfg().collision.get().interior_collisions,
                       "set_enableInteriorCollisions_Injected updates interior_collisions");
            }

            // 4a. Particle with radius 0.2 starts grazing floor (y=0.15 -> circle overlaps floor y=0 at fraction==0,
            //     center p0 outside floor) moving DOWN into floor: MUST bounce up even with queriesStartInColliders=false.
            Particle p_graze{};
            p_graze.position = {0.0f, 0.15f, 0.0f};
            p_graze.velocity = {0.0f, -10.0f, 0.0f};
            p_graze.start_size = {0.4f, 0.4f, 0.4f};  // radius = 0.2
            p_graze.lifetime = p_graze.start_lifetime = 5.0f;
            p_graze.seed = 801u;
            emit_particle(ps, p_graze);
            step(ps, 0.1f);
            expect(ps->particle_count() == 1 && ps->particles[0].velocity.y > 5.0f && ps->particles[0].position.y >= 0.0f,
                   "grazing fraction==0 particle moving into wall bounces even with queriesStartInColliders=false");

            // 4b. Corner hit: particle starts grazing floor (y=0.15, radius=0.2 -> fraction==0 against floor)
            //     moving UP-RIGHT (+10, +2) away from floor and INTO wall B at x=1.5:
            //     rejected fraction==0 floor hit inside accept_hit must NOT mask wall B!
            clear(ps);
            Particle p_corner{};
            p_corner.position = {1.0f, 0.15f, 0.0f};
            p_corner.velocity = {10.0f, 2.0f, 0.0f};
            p_corner.start_size = {0.4f, 0.4f, 0.4f};  // radius = 0.2
            p_corner.lifetime = p_corner.start_lifetime = 5.0f;
            p_corner.seed = 802u;
            emit_particle(ps, p_corner);
            step(ps, 0.1f);  // x: 1.0 -> 2.0 crosses wall B left face x=1.5
            expect(ps->particle_count() == 1 && ps->particles[0].velocity.x < -5.0f &&
                       ps->particles[0].position.x <= 1.5f,
                   "rejected fraction==0 floor hit does not prevent corner bounce off wall B");

            // 4c. Zero-radius raycast path: particle starts strictly INSIDE an enclosing collider A (x in [-0.5, 0.5])
            //     heading right toward wall B (x in [1.5, 2.5]) with queriesStartInColliders=false:
            //     - interior_collisions=false -> skips A and bounces off wall B!
            //     - interior_collisions=true  -> bounces immediately inside A!
            GameObject* box_a_go = make_go("interior-box-a", {0.0f, 1.0f, 0.0f});
            auto* box_a_col = new physics2d::Collider2D(ClassID::BoxCollider2D);
            box_a_col->size = {1.0f, 1.0f};  // x in [-0.5, 0.5], y in [0.5, 1.5]
            box_a_go->add_component(box_a_col);

            clear(ps);
            ps->edit().collision.ensure().interior_collisions = false;
            Particle p_ray{};
            p_ray.position = {0.0f, 1.0f, 0.0f};  // strictly inside box_a
            p_ray.velocity = {25.0f, 0.0f, 0.0f};
            p_ray.start_size = {0.0f, 0.0f, 0.0f};  // radius = 0 -> raycast path
            p_ray.lifetime = p_ray.start_lifetime = 5.0f;
            p_ray.seed = 803u;
            emit_particle(ps, p_ray);
            step(ps, 0.1f);  // 0.0 -> 2.5, skips box_a, hits wall B at x=1.5
            const bool ray_skip_a_hit_b = ps->particle_count() == 1 && ps->particles[0].velocity.x < -10.0f &&
                                          ps->particles[0].position.x > 1.0f && ps->particles[0].position.x <= 1.5f;

            clear(ps);
            ps->edit().collision.ensure().interior_collisions = true;
            emit_particle(ps, p_ray);
            step(ps, 0.1f);  // interior collision immediately at x=0.0 inside box_a even with queriesStartInColliders=false
            const bool ray_hit_a_interior = ps->particle_count() == 1 && ps->particles[0].velocity.x < -10.0f &&
                                            ps->particles[0].position.x < 0.5f;
            expect(ray_skip_a_hit_b && ray_hit_a_interior,
                   "raycast collision respects enableInteriorCollisions and scans past interior collider even when queriesStartInColliders=false");

            // 4d. Local simulation space: stationary local particle carried across wall B by emitter motion sweeps cleanly.
            ParticleSystem* ps_loc = make_system("col2d-local-sweep", {0.5f, 1.0f, 0.0f});
            ps_loc->edit().main.simulation_space = 0;  // Local
            CollisionModule& lcm = ps_loc->edit().collision.ensure();
            lcm.enabled = true;
            lcm.type = 1;
            lcm.mode = 1;
            lcm.bounce = MinMaxCurve(0.5f);
            lcm.dampen = MinMaxCurve(0.0f);
            lcm.interior_collisions = false;
            Particle p_loc{};
            p_loc.position = {0.0f, 0.0f, 0.0f};
            p_loc.velocity = {0.0f, 0.0f, 0.0f};
            p_loc.start_size = {0.2f, 0.2f, 0.2f};
            p_loc.lifetime = p_loc.start_lifetime = 5.0f;
            p_loc.seed = 804u;
            emit_particle(ps_loc, p_loc);
            step(ps_loc, 0.01f);  // establish last_world_pos at x = 0.5
            ps_loc->game_object->transform()->set_local_position({2.2f, 1.0f, 0.0f});  // move across wall B (x=1.5)
            step(ps_loc, 0.05f);
            // World position after hit must remain on left side of wall B (world x <= 1.5), i.e. local x <= -0.7.
            const float world_x_after = 2.2f + (ps_loc->particle_count() ? ps_loc->particles[0].position.x : 99.0f);
            expect(ps_loc->particle_count() == 1 && world_x_after <= 1.5f,
                   "Local simulation space sweeps from prev_emitter_pos when emitter moves across a 2D collider");

            physics2d::settings().queries_start_in_colliders = true;
        }

        // 5. simulate(..., restart=false) honors deferred ps->needs_prewarm.
        {
            ParticleSystem* ps_pw = make_system("sim-prewarm");
            SystemConfig& cfg = ps_pw->edit();
            cfg.main.duration = 1.0f;
            cfg.main.looping = true;
            cfg.main.prewarm = true;
            cfg.main.play_on_awake = false;
            cfg.main.start_lifetime = MinMaxCurve(2.0f);
            cfg.emission.enabled = true;
            cfg.emission.rate_over_time = MinMaxCurve(20.0f);
            play(ps_pw);
            const bool armed = ps_pw->needs_prewarm && ps_pw->particle_count() == 0;
            simulate(ps_pw, 0.05f, /*restart=*/false, /*fixed_time_step=*/true);
            expect(armed && !ps_pw->needs_prewarm && ps_pw->particle_count() >= 15,
                   "simulate(restart=false) runs deferred prewarm before advancing substeps");
        }

        // 6. Multi-substep TriggerModule swap-remove & seed==0 SetTriggerParticles + stale trigger_inside clearing.
        {
            physics2d::reset_for_test();
            using GetTrigSize = int32_t (*)(intptr_t, int32_t);
            using GetTrigList = int32_t (*)(intptr_t, int32_t, bindings::BlittableListWrapper*);
            using SetTrigList = void (*)(intptr_t, int32_t, bindings::BlittableListWrapper*, int32_t, int32_t);
            const auto get_safe_trig_size = test::test_icall<GetTrigSize>(
                "UnityEngine.ParticleSystemExtensionsImpl::GetSafeTriggerParticlesSize_Injected("
                "System.IntPtr,System.Int32)");
            const auto get_trig_list = test::test_icall<GetTrigList>(
                "UnityEngine.ParticleSystemExtensionsImpl::GetTriggerParticles_Injected("
                "System.IntPtr,System.Int32,UnityEngine.Bindings.BlittableListWrapper&)");
            const auto set_trig_list = test::test_icall<SetTrigList>(
                "UnityEngine.ParticleSystemExtensionsImpl::SetTriggerParticles_Injected("
                "System.IntPtr,System.Int32,UnityEngine.Bindings.BlittableListWrapper&,System.Int32,System.Int32)");

            GameObject* zone_go = make_go("substep-trig-zone", {2.0f, 0.0f, 0.0f});
            auto* zone_col = new physics2d::Collider2D(ClassID::BoxCollider2D);
            zone_col->size = {2.0f, 2.0f};  // x in [1, 3]
            zone_col->is_trigger = true;
            zone_go->add_component(zone_col);

            ParticleSystem* ps = make_system("substep-trig-ps");
            ps->edit().main.simulation_space = 1;  // World
            ps->edit().main.play_on_awake = false;
            ps->edit().emission.enabled = false;
            TriggerModule& tm = ps->edit().trigger.ensure();
            tm.enabled = true;
            tm.enter = 2;   // Callback
            tm.inside = 2;  // Callback
            tm.exit = 0;
            tm.outside = 0;
            tm.collider_ids = {zone_col->instance_id};
            attach_listener(ps->game_object);

            // Emit 3 particles ALL with seed == 0. Also verify emit_particle resets trigger_inside = false.
            Particle p0{};
            p0.position = {2.0f, 0.0f, 0.0f};
            p0.start_size = {0.2f, 0.2f, 0.2f};
            p0.lifetime = p0.start_lifetime = 0.06f;  // alive in substep 0 (0.05s), dies in substep 1 (0.05s)
            p0.start_color = 0x01010101u;
            p0.seed = 0u;
            p0.trigger_inside = true;  // emit_particle must clear this to false!
            emit_particle(ps, p0);
            const bool emit_cleared_inside = ps->particle_count() == 1 && !ps->particles[0].trigger_inside;

            Particle p1{};
            p1.position = {-5.0f, 0.0f, 0.0f};  // outside trigger, seed == 0
            p1.start_size = {0.2f, 0.2f, 0.2f};
            p1.lifetime = p1.start_lifetime = 5.0f;
            p1.start_color = 0x02020202u;
            p1.seed = 0u;
            emit_particle(ps, p1);

            Particle p2{};
            p2.position = {2.2f, 0.0f, 0.0f};  // inside trigger at slot 2 -> swap-moved to slot 0 when p0 dies
            p2.start_size = {0.2f, 0.2f, 0.2f};
            p2.lifetime = p2.start_lifetime = 5.0f;
            p2.start_color = 0x03030303u;
            p2.seed = 0u;
            emit_particle(ps, p2);

            // Force 2 substeps (dt=0.10, max_step=0.05).
            msg_log.triggers.clear();
            update(0.10f, 0.10f, 0.05f);

            const int32_t enter_sz = get_safe_trig_size(reinterpret_cast<intptr_t>(ps), 2);
            const int32_t inside_sz = get_safe_trig_size(reinterpret_cast<intptr_t>(ps), 0);
            FakeManagedParticle tp_buf[4]{};
            bindings::BlittableListWrapper tlw{};
            tlw.array.data = tp_buf;
            tlw.array.size = 4;
            const int32_t got_in = get_trig_list(reinterpret_cast<intptr_t>(ps), 0, &tlw);
            // Modify both returned Inside entries: [0] was dead p0 (must NOT clobber outside p1 with seed==0!),
            // [1] is alive p2 now at slot 0 (MUST update p2!).
            if (got_in == 2) {
                tp_buf[0].start_color = 0xdeadbeefu;
                tp_buf[1].start_color = 0x11223344u;
                set_trig_list(reinterpret_cast<intptr_t>(ps), 0, &tlw, 0, got_in);
            }
            const bool swap_seed0_ok = emit_cleared_inside && ps->particle_count() == 2 && enter_sz == 2 &&
                                       inside_sz == 2 && got_in == 2 &&
                                       ps->particles[0].start_color == 0x11223344u &&
                                       ps->particles[1].start_color == 0x02020202u;
            expect(swap_seed0_ok,
                   "multi-substep TriggerModule swap-remove updates live_index and prevents seed==0 SetTriggerParticles mismatch");

            // Stale trigger_inside clearing when trig_cols becomes empty while exit==0 && outside==0.
            ps->edit().trigger.ensure().collider_ids.clear();
            step(ps, 0.02f);  // trig_cols empty -> must clear p2.trigger_inside
            const bool cleared_when_empty = ps->particle_count() == 2 && !ps->particles[0].trigger_inside;
            ps->edit().trigger.ensure().collider_ids = {zone_col->instance_id};
            step(ps, 0.02f);  // re-added collider -> p2 should trigger Enter again!
            const int32_t reenter_sz = get_safe_trig_size(reinterpret_cast<intptr_t>(ps), 2);
            expect(cleared_when_empty && reenter_sz == 1,
                   "TriggerModule clears trigger_inside when collider list becomes empty so re-adding fires Enter");
        }

        // 7. New Unity 6000 / 2020 icalls: ParticleCollisionEvent::InstanceIDToColliderComponent*,
        //    RemovePlaneObject / RemoveColliderObject, SetPlane/SetCollider index guard, SetTriggerParticles(List).
        {
            using EntityIdToCol = intptr_t (*)(int32_t*);
            using IntToColInj = intptr_t (*)(int32_t);
            using IntToColDirect = Il2CppObject* (*)(int32_t);
            using AddObj = void (*)(Il2CppObject**, intptr_t);
            using SetObjIdx = void (*)(Il2CppObject**, int32_t, intptr_t);
            using GetCount = int32_t (*)(Il2CppObject**);
            using SetTrigListDirect = void (*)(Il2CppObject*, int32_t, Il2CppObject*, int32_t, int32_t);

            const auto pce_6000_3 = test::test_icall<EntityIdToCol>(
                "UnityEngine.ParticleCollisionEvent::InstanceIDToColliderComponent_Injected(UnityEngine.EntityId&)");
            const auto pce_6000_0 = test::test_icall<IntToColInj>(
                "UnityEngine.ParticleCollisionEvent::InstanceIDToColliderComponent_Injected(System.Int32)");
            const auto pce_2020 = test::test_icall<IntToColDirect>(
                "UnityEngine.ParticleCollisionEvent::InstanceIDToColliderComponent(System.Int32)");
            const auto col_add_plane = test::test_icall<AddObj>(
                "UnityEngine.ParticleSystem/CollisionModule::AddPlane_Injected("
                "UnityEngine.ParticleSystem/CollisionModule&,System.IntPtr)");
            const auto col_set_plane = test::test_icall<SetObjIdx>(
                "UnityEngine.ParticleSystem/CollisionModule::SetPlane_Injected("
                "UnityEngine.ParticleSystem/CollisionModule&,System.Int32,System.IntPtr)");
            const auto col_rem_plane_obj = test::test_icall<AddObj>(
                "UnityEngine.ParticleSystem/CollisionModule::RemovePlaneObject_Injected("
                "UnityEngine.ParticleSystem/CollisionModule&,System.IntPtr)");
            const auto col_rem_plane_2020 = test::test_icall<void (*)(Il2CppObject**, Il2CppObject*)>(
                "UnityEngine.ParticleSystem/CollisionModule::RemovePlaneObject_Injected("
                "UnityEngine.ParticleSystem/CollisionModule&,UnityEngine.Transform)");
            const auto col_rem_plane_dir = test::test_icall<void (*)(Il2CppObject**, Il2CppObject*)>(
                "UnityEngine.ParticleSystem/CollisionModule::RemovePlane(UnityEngine.Transform)");
            const auto col_plane_count = test::test_icall<GetCount>(
                "UnityEngine.ParticleSystem/CollisionModule::get_planeCount()");
            const auto tr_add_col = test::test_icall<AddObj>(
                "UnityEngine.ParticleSystem/TriggerModule::AddCollider_Injected("
                "UnityEngine.ParticleSystem/TriggerModule&,System.IntPtr)");
            const auto tr_set_col = test::test_icall<SetObjIdx>(
                "UnityEngine.ParticleSystem/TriggerModule::SetCollider_Injected("
                "UnityEngine.ParticleSystem/TriggerModule&,System.Int32,System.IntPtr)");
            const auto tr_rem_col_obj = test::test_icall<AddObj>(
                "UnityEngine.ParticleSystem/TriggerModule::RemoveColliderObject_Injected("
                "UnityEngine.ParticleSystem/TriggerModule&,System.IntPtr)");
            const auto tr_rem_col_2020 = test::test_icall<void (*)(Il2CppObject**, Il2CppObject*)>(
                "UnityEngine.ParticleSystem/TriggerModule::RemoveColliderObject_Injected("
                "UnityEngine.ParticleSystem/TriggerModule&,UnityEngine.Component)");
            const auto tr_rem_col_dir = test::test_icall<void (*)(Il2CppObject**, Il2CppObject*)>(
                "UnityEngine.ParticleSystem/TriggerModule::RemoveCollider(UnityEngine.Component)");
            const auto tr_col_count = test::test_icall<GetCount>(
                "UnityEngine.ParticleSystem/TriggerModule::get_colliderCount()");
            const auto set_trig_typed_list = test::test_icall<SetTrigListDirect>(
                "UnityEngine.ParticleSystemExtensionsImpl::SetTriggerParticles(UnityEngine.ParticleSystem,"
                "System.Int32,System.Collections.Generic.List_UnityEngine_ParticleSystem_Particle,"
                "System.Int32,System.Int32)");

            expect(pce_6000_3 && pce_6000_0 && pce_2020 && col_add_plane && col_set_plane && col_rem_plane_obj &&
                       col_rem_plane_2020 && col_rem_plane_dir && col_plane_count && tr_add_col && tr_set_col &&
                       tr_rem_col_obj && tr_rem_col_2020 && tr_rem_col_dir && tr_col_count && set_trig_typed_list,
                   "ParticleCollisionEvent, RemovePlaneObject, RemoveColliderObject, and typed List SetTriggerParticles icalls registered");

            if (pce_6000_3 && pce_6000_0 && pce_2020 && col_add_plane && col_set_plane && col_rem_plane_obj &&
                col_plane_count && tr_add_col && tr_set_col && tr_rem_col_obj && tr_col_count) {
                GameObject* cgo = make_go("pce-col-go");
                auto* c2d = new physics2d::Collider2D(ClassID::BoxCollider2D);
                cgo->add_component(c2d);
                Il2CppObject* c2d_wrap = bind_wrapper(c2d, &cls_go);
                int32_t cid = c2d->instance_id;
                int32_t zero_id = 0;
                expect(pce_6000_3(&cid) == reinterpret_cast<intptr_t>(c2d_wrap) && pce_6000_3(&zero_id) == 0 &&
                           pce_6000_0(cid) == reinterpret_cast<intptr_t>(c2d_wrap) && pce_6000_0(0) == 0 &&
                           pce_2020(cid) == c2d_wrap && pce_2020(0) == nullptr,
                       "ParticleCollisionEvent::InstanceIDToColliderComponent resolves collider across Unity 2020/6000.0/6000.3");

                ParticleSystem* ps = make_system("rem-obj-ps");
                intptr_t ps_cached = reinterpret_cast<intptr_t>(ps);
                auto* ps_ref = reinterpret_cast<Il2CppObject*>(&ps_cached);
                Transform* tr_a = make_go("plane-a")->transform();
                Transform* tr_b = make_go("plane-b")->transform();
                col_add_plane(&ps_ref, reinterpret_cast<intptr_t>(tr_a));
                col_add_plane(&ps_ref, reinterpret_cast<intptr_t>(tr_b));
                col_set_plane(&ps_ref, 5000, reinterpret_cast<intptr_t>(tr_a));  // absurd index > 1024 rejected
                const bool plane_guard_ok = col_plane_count(&ps_ref) == 2;
                col_rem_plane_obj(&ps_ref, reinterpret_cast<intptr_t>(tr_a));
                const bool plane_rem_ok = col_plane_count(&ps_ref) == 1 &&
                                          ps->cfg().collision.get().plane_ids[0] == tr_b->instance_id;
                expect(plane_guard_ok && plane_rem_ok,
                       "CollisionModule RemovePlaneObject removes matching plane and SetPlane rejects index > 1024");

                tr_add_col(&ps_ref, reinterpret_cast<intptr_t>(c2d));
                tr_set_col(&ps_ref, 5000, reinterpret_cast<intptr_t>(c2d));  // absurd index > 1024 rejected
                const bool trig_guard_ok = tr_col_count(&ps_ref) == 1;
                tr_rem_col_obj(&ps_ref, reinterpret_cast<intptr_t>(c2d));
                const bool trig_rem_ok = tr_col_count(&ps_ref) == 0;
                expect(trig_guard_ok && trig_rem_ok,
                       "TriggerModule RemoveColliderObject removes matching collider and SetCollider rejects index > 1024");
            }
        }

        // 8. Disabled-module serialized bounce/dampen preservation and Unity <=2020.1 plane0/collisionShape0 load.
        {
            auto push_be32 = [&](std::vector<uint8_t>& v, uint32_t x) {
                v.push_back(uint8_t(x >> 24)); v.push_back(uint8_t(x >> 16));
                v.push_back(uint8_t(x >> 8));  v.push_back(uint8_t(x));
            };
            auto push_le16 = [&](std::vector<uint8_t>& v, uint16_t x) {
                v.push_back(uint8_t(x)); v.push_back(uint8_t(x >> 8));
            };
            auto push_le32 = [&](std::vector<uint8_t>& v, uint32_t x) {
                v.push_back(uint8_t(x));       v.push_back(uint8_t(x >> 8));
                v.push_back(uint8_t(x >> 16)); v.push_back(uint8_t(x >> 24));
            };
            auto push_le64 = [&](std::vector<uint8_t>& v, uint64_t x) {
                push_le32(v, uint32_t(x)); push_le32(v, uint32_t(x >> 32));
            };
            auto push_f32 = [&](std::vector<uint8_t>& v, float f) {
                uint32_t u = 0; std::memcpy(&u, &f, 4); push_le32(v, u);
            };
            struct TTNode {
                uint8_t level; const char* type; const char* name; int32_t size; uint32_t flags;
            };
            auto write_tree = [&](std::vector<uint8_t>& meta, const std::vector<TTNode>& nodes) {
                std::string strs;
                auto intern = [&](const char* s) -> uint32_t {
                    uint32_t off = uint32_t(strs.size()); strs.append(s); strs.push_back('\0'); return off;
                };
                std::vector<std::pair<uint32_t, uint32_t>> offs;
                for (const TTNode& n : nodes) offs.push_back({intern(n.type), intern(n.name)});
                push_le32(meta, uint32_t(nodes.size()));
                push_le32(meta, uint32_t(strs.size()));
                for (size_t i = 0; i < nodes.size(); i++) {
                    push_le16(meta, 1); meta.push_back(nodes[i].level); meta.push_back(0);
                    push_le32(meta, offs[i].first); push_le32(meta, offs[i].second);
                    push_le32(meta, uint32_t(nodes[i].size)); push_le32(meta, uint32_t(i));
                    push_le32(meta, nodes[i].flags);
                }
                meta.insert(meta.end(), strs.begin(), strs.end());
            };

            // Type 0: ParticleSystem with disabled CollisionModule (m_Bounce, m_Dampen, legacy plane0)
            //         and disabled TriggerModule (legacy collisionShape0).
            const std::vector<TTNode> tree_ps = {
                {0, "ParticleSystem", "Base", -1, 0},
                {1, "CollisionModule", "CollisionModule", -1, 0},
                {2, "bool", "enabled", 1, 0x4000},
                {2, "PPtr<Transform>", "plane0", 12, 0},
                {3, "int", "m_FileID", 4, 0},
                {3, "SInt64", "m_PathID", 8, 0},
                {2, "MinMaxCurve", "m_Dampen", -1, 0},
                {3, "UInt16", "minMaxState", 2, 0x4000},
                {3, "float", "scalar", 4, 0},
                {3, "float", "minScalar", 4, 0},
                {2, "MinMaxCurve", "m_Bounce", -1, 0},
                {3, "UInt16", "minMaxState", 2, 0x4000},
                {3, "float", "scalar", 4, 0},
                {3, "float", "minScalar", 4, 0},
                {1, "TriggerModule", "TriggerModule", -1, 0},
                {2, "bool", "enabled", 1, 0x4000},
                {2, "PPtr<Component>", "collisionShape0", 12, 0},
                {3, "int", "m_FileID", 4, 0},
                {3, "SInt64", "m_PathID", 8, 0},
            };
            // Type 1: Minimal BoxCollider2D (all fields optional; PPtr target for plane0 / collisionShape0).
            const std::vector<TTNode> tree_col = {
                {0, "BoxCollider2D", "Base", -1, 0},
            };

            // obj 201: disabled CollisionModule with bounce=0.25, dampen=0.6, plane0->200, collisionShape0->200.
            std::vector<uint8_t> pay_custom;
            pay_custom.push_back(0); pay_custom.push_back(0); pay_custom.push_back(0); pay_custom.push_back(0);  // enabled=false + align4
            push_le32(pay_custom, 0); push_le64(pay_custom, 200);  // plane0 -> pathID 200
            push_le16(pay_custom, 0); push_le16(pay_custom, 0); push_f32(pay_custom, 0.6f); push_f32(pay_custom, 0.6f);   // dampen
            push_le16(pay_custom, 0); push_le16(pay_custom, 0); push_f32(pay_custom, 0.25f); push_f32(pay_custom, 0.25f); // bounce
            pay_custom.push_back(0); pay_custom.push_back(0); pay_custom.push_back(0); pay_custom.push_back(0);  // trig enabled=false + align4
            push_le32(pay_custom, 0); push_le64(pay_custom, 200);  // collisionShape0 -> pathID 200

            // obj 202: all-default disabled CollisionModule & TriggerModule (must stay unmaterialized!).
            std::vector<uint8_t> pay_default;
            pay_default.push_back(0); pay_default.push_back(0); pay_default.push_back(0); pay_default.push_back(0);
            push_le32(pay_default, 0); push_le64(pay_default, 0);  // null plane0
            push_le16(pay_default, 0); push_le16(pay_default, 0); push_f32(pay_default, 0.0f); push_f32(pay_default, 0.0f);
            push_le16(pay_default, 0); push_le16(pay_default, 0); push_f32(pay_default, 1.0f); push_f32(pay_default, 1.0f);
            pay_default.push_back(0); pay_default.push_back(0); pay_default.push_back(0); pay_default.push_back(0);
            push_le32(pay_default, 0); push_le64(pay_default, 0);  // null collisionShape0

            std::vector<uint8_t> meta;
            const char* ver = "2020.1.17f1";
            meta.insert(meta.end(), ver, ver + std::strlen(ver) + 1);
            push_le32(meta, 5);
            meta.push_back(1);
            push_le32(meta, 2);
            for (int ti = 0; ti < 2; ti++) {
                push_le32(meta, int32_t(ti == 0 ? ClassID::ParticleSystem : ClassID::BoxCollider2D));
                meta.push_back(0);
                push_le16(meta, 0xFFFF);
                for (int i = 0; i < 16; i++) meta.push_back(0);
                write_tree(meta, ti == 0 ? tree_ps : tree_col);
            }
            push_le32(meta, 3);
            auto push_obj = [&](int64_t pid, uint32_t off, uint32_t sz, uint32_t type_idx) {
                while (meta.size() % 4) meta.push_back(0);
                push_le64(meta, uint64_t(pid));
                push_le32(meta, off);
                push_le32(meta, sz);
                push_le32(meta, type_idx);
            };
            push_obj(200, 0, 0, 1);  // Transform
            push_obj(201, 0, uint32_t(pay_custom.size()), 0);
            push_obj(202, uint32_t(pay_custom.size()), uint32_t(pay_default.size()), 0);
            push_le32(meta, 0);
            push_le32(meta, 0);
            meta.push_back(0);

            const uint32_t header_size = 20;
            const uint32_t data_offset = (header_size + uint32_t(meta.size()) + 15u) & ~15u;
            const uint32_t file_size = data_offset + uint32_t(pay_custom.size() + pay_default.size());
            std::vector<uint8_t> file_bytes;
            push_be32(file_bytes, uint32_t(meta.size()));
            push_be32(file_bytes, file_size);
            push_be32(file_bytes, 17);
            push_be32(file_bytes, data_offset);
            file_bytes.resize(20, 0);
            file_bytes.insert(file_bytes.end(), meta.begin(), meta.end());
            file_bytes.resize(data_offset, 0);
            file_bytes.insert(file_bytes.end(), pay_custom.begin(), pay_custom.end());
            file_bytes.insert(file_bytes.end(), pay_default.begin(), pay_default.end());

            radical::test::TempDir tmp("radical_particles_col_trig_load_test_");
            const std::filesystem::path tmp_dir = tmp.path();
            {
                std::ofstream out(tmp_dir / "level_col_trig_test", std::ios::binary);
                out.write(reinterpret_cast<const char*>(file_bytes.data()), std::streamsize(file_bytes.size()));
            }
            const std::string prev_overlay = assets::db().overlay_dir();
            assets::db().set_overlay_dir(tmp_dir.string());
            serialize::SerializedFile* sf = assets::db().file("level_col_trig_test");
            expect(sf != nullptr, "opened synthetic SerializedFile for CollisionModule/TriggerModule load test");
            if (sf) {
                auto load_obj = [&](int64_t pid) -> Object* {
                    const serialize::ObjectInfo* oi = sf->find(pid);
                    return oi ? assets::load(serialize::ObjectHandle{sf, oi}) : nullptr;
                };
                Object* tr_obj = load_obj(200);
                auto* ps_custom = dynamic_cast<ParticleSystem*>(load_obj(201));
                auto* ps_def = dynamic_cast<ParticleSystem*>(load_obj(202));
                const bool custom_ok = tr_obj != nullptr && ps_custom != nullptr &&
                                       bool(ps_custom->cfg().collision) &&
                                       !ps_custom->cfg().collision.raw()->enabled &&
                                       near(ps_custom->cfg().collision.raw()->bounce.scalar, 0.25f) &&
                                       near(ps_custom->cfg().collision.raw()->dampen.scalar, 0.6f) &&
                                       ps_custom->cfg().collision.raw()->plane_ids.size() == 1 &&
                                       ps_custom->cfg().collision.raw()->plane_ids[0] == tr_obj->instance_id &&
                                       bool(ps_custom->cfg().trigger) &&
                                       !ps_custom->cfg().trigger.raw()->enabled &&
                                       ps_custom->cfg().trigger.raw()->collider_ids.size() == 1 &&
                                       ps_custom->cfg().trigger.raw()->collider_ids[0] == tr_obj->instance_id;
                const bool default_ok = ps_def != nullptr && !bool(ps_def->cfg().collision) &&
                                        !bool(ps_def->cfg().trigger);
                expect(custom_ok && default_ok,
                       "load.cpp preserves disabled CollisionModule bounce/dampen and reads Unity <=2020.1 plane0/collisionShape0 while keeping defaults unmaterialized");
            }
            assets::db().set_overlay_dir(prev_overlay);
        }

        // Detach stack wrappers and retire systems/behaviours referencing stack-allocated FakeMsgClass
        // before restoring IL2CPP hooks and leaving this block.
        for (const auto& kv : wrappers) {
            Object* obj = const_cast<Object*>(kv.first);
            managed::release_wrapper(obj);
            if (!obj->is_destroyed() &&
                (obj->class_id == ClassID::ParticleSystem || obj->class_id == ClassID::MonoBehaviour)) {
                retire_object(obj);
            }
        }
        // Restore IL2CPP hooks and clear physics message cache.
        il2cpp::il2cpp_class_get_methods = saved_get_methods;
        il2cpp::il2cpp_class_get_parent = saved_get_parent;
        il2cpp::il2cpp_class_get_declaring_type = saved_get_decl;
        il2cpp::il2cpp_class_get_name = saved_get_name;
        il2cpp::il2cpp_class_get_namespace = saved_get_ns;
        il2cpp::il2cpp_method_get_name = saved_m_name;
        il2cpp::il2cpp_method_is_instance = saved_m_inst;
        il2cpp::il2cpp_method_get_param_count = saved_m_pcount;
        il2cpp::il2cpp_method_get_param = saved_m_param;
        il2cpp::il2cpp_method_get_return_type = saved_m_ret;
        il2cpp::il2cpp_type_get_type = saved_t_type;
        il2cpp::il2cpp_type_is_byref = saved_t_byref;
        il2cpp::il2cpp_class_from_type = saved_c_from_t;
        il2cpp::il2cpp_runtime_invoke = saved_invoke;
        il2cpp::il2cpp_object_get_class = saved_obj_cls;
        il2cpp::il2cpp_gc_alloc_fixed = saved_gc_alloc;
        il2cpp::il2cpp_gchandle_new = saved_gc_new;
        il2cpp::il2cpp_gchandle_get_target = saved_gc_target;
        il2cpp::il2cpp_gchandle_free = saved_gc_free;
        player::reset_physics_message_cache_for_test();
        g_msg_log = nullptr;
        physics2d::reset_for_test();
    }

    // --- ParticleSystem.cullingMode frustum culling & deterministic parallel FrameWorkers stepping ------------------
    {
        // Temporarily disable any cameras left active by earlier test blocks so culling tests have a clean scene.
        std::vector<Camera*> saved_cams;
        for (Object* o : objects_of_class_raw(ClassID::Camera)) {
            auto* c = static_cast<Camera*>(o);
            if (c && !c->is_destroyed() && c->enabled) {
                c->enabled = false;
                saved_cams.push_back(c);
            }
        }

        auto retire_go_tree = [](GameObject* go) {
            if (!go || go->is_destroyed()) return;
            for (Component* c : go->components) {
                if (c && !c->is_destroyed()) retire_object(c);
            }
            retire_object(go);
        };

        auto make_cull_ps = [](const char* name, Vector3 pos, int32_t culling_mode, bool add_renderer = true) {
            GameObject* go = make_go(name, pos);
            auto* ps = new ParticleSystem();
            go->add_component(ps);
            ParticleSystemRenderer* pr = nullptr;
            if (add_renderer) {
                pr = new ParticleSystemRenderer();
                go->add_component(pr);
            }
            SystemConfig& c = ps->edit();
            c.main.play_on_awake = false;
            c.main.looping = true;
            c.main.duration = 5.0f;
            c.main.start_lifetime = MinMaxCurve(2.0f);
            c.main.start_speed = MinMaxCurve(1.0f);
            c.main.start_size = MinMaxCurve(0.5f);
            c.main.culling_mode = culling_mode;
            c.main.auto_random_seed = false;
            c.main.random_seed = 42u;
            c.emission.enabled = true;
            c.emission.rate_over_time = MinMaxCurve(20.0f);
            c.shape.enabled = false;
            reconcile(ps);
            return std::tuple<GameObject*, ParticleSystem*, ParticleSystemRenderer*>{go, ps, pr};
        };

        // 1. No-camera scenes never cull (even far off-screen in Pause / PauseAndCatchup / Automatic).
        {
            set_particles_cull_for_test(1);
            reset_particle_update_stats();
            auto [g_pause, ps_pause, pr_pause] = make_cull_ps("nocam_pause", {500, 0, 0}, 2);
            auto [g_catch, ps_catch, pr_catch] = make_cull_ps("nocam_catch", {500, 0, 0}, 1);
            auto [g_auto, ps_auto, pr_auto] = make_cull_ps("nocam_auto", {500, 0, 0}, 0);
            play(ps_pause);
            play(ps_catch);
            play(ps_auto);
            for (int i = 0; i < 10; ++i) update(0.02f, 0.02f, 0.03f);
            const ParticleUpdateStats st = particle_update_stats();
            expect(st.culled_pause == 0 && st.culled_catchup == 0 &&
                       ps_pause->particle_count() > 0 && ps_catch->particle_count() > 0 &&
                       ps_auto->particle_count() > 0,
                   "no-camera scene never culls Pause / PauseAndCatchup / Automatic systems");
            retire_go_tree(g_pause);
            retire_go_tree(g_catch);
            retire_go_tree(g_auto);
        }

        // Create an isolated orthographic camera covering x,y in [-5, 5], z in [-9.7, 990].
        GameObject* cull_cam_go = make_go("cull_test_cam", {0, 0, -10});
        auto* cull_cam = new Camera();
        cull_cam->orthographic = true;
        cull_cam->orthographic_size = 5.0f;
        cull_cam->aspect = 1.0f;
        cull_cam->near_clip = 0.3f;
        cull_cam->far_clip = 1000.0f;
        cull_cam->culling_mask = 1u << 0;  // layer 0 only
        cull_cam_go->add_component(cull_cam);

        // 2. Pause (2): off-screen skips stepping, resumes without catchup on re-entering frustum.
        {
            set_particles_cull_for_test(1);
            reset_particle_update_stats();
            auto [go, ps, pr] = make_cull_ps("cull_pause", {0, 0, 0}, 2);
            play(ps);
            for (int i = 0; i < 5; ++i) update(0.02f, 0.02f, 0.03f);  // 0.1s on-screen
            const int32_t count_before = ps->particle_count();
            const float time_before = ps->time;
            expect(count_before > 0 && near(time_before, 0.10f), "Pause system steps normally while on-screen");

            go->transform()->set_local_position({100, 0, 0});  // far off-screen
            for (int i = 0; i < 20; ++i) update(0.02f, 0.02f, 0.03f);  // 0.4s off-screen
            expect(ps->particle_count() == count_before && near(ps->time, time_before) &&
                       ps->culled_elapsed_time == 0.0f && particle_update_stats().culled_pause >= 20,
                   "Pause system skips stepping off-screen without accumulating catchup time");

            go->transform()->set_local_position({0, 0, 0});  // back on-screen
            update(0.02f, 0.02f, 0.03f);
            expect(near(ps->time, time_before + 0.02f) && particle_update_stats().catchup_flushes == 0,
                   "Pause system resumes on-screen without catchup");
            retire_go_tree(go);
        }

        // 3. PauseAndCatchup (1): skips off-screen, catches up on re-entry, and flushes on script inspection.
        {
            set_particles_cull_for_test(1);
            reset_particle_update_stats();
            auto [go, ps, pr] = make_cull_ps("cull_catchup", {100, 0, 0}, 1);
            auto [go_ref, ps_ref, pr_ref] = make_cull_ps("cull_catchup_ref", {100, 0, 0}, 3);  // AlwaysSimulate
            play(ps);
            play(ps_ref);
            for (int i = 0; i < 25; ++i) update(0.02f, 0.02f, 0.03f);  // 0.5s off-screen
            expect(ps->particle_count() == 0 && near(ps->time, 0.0f) && near(ps->culled_elapsed_time, 0.5f) &&
                       particle_update_stats().culled_catchup >= 25 && ps_ref->particle_count() == 10,
                   "PauseAndCatchup skips stepping off-screen and accumulates culled_elapsed_time while AlwaysSimulate runs");

            // Move back on-screen: should catch up 0.5s + current 0.02s = 0.52s!
            go->transform()->set_local_position({0, 0, 0});
            update(0.02f, 0.02f, 0.03f);
            expect(ps->culled_elapsed_time == 0.0f && near(ps->time, 0.52f) && ps->particle_count() == 10 &&
                       particle_update_stats().catchup_flushes >= 1,
                   "PauseAndCatchup catches up accurately upon re-entering camera frustum");

            // Script inspection while STILL off-screen flushes catchup (particleCount, GetParticles, time, IsAlive).
            auto get_count_ic =
                test::test_icall<int32_t (*)(intptr_t)>("UnityEngine.ParticleSystem::get_particleCount_Injected(System.IntPtr)");
            auto get_time_ic =
                test::test_icall<float (*)(intptr_t)>("UnityEngine.ParticleSystem::get_time_Injected(System.IntPtr)");
            auto get_parts_ic = test::test_icall<int32_t (*)(intptr_t, managed::BlittableArrayWrapper*, int32_t, int32_t)>(
                "UnityEngine.ParticleSystem::GetParticles_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&,System.Int32,System.Int32)");
            auto is_alive_ic = test::test_icall<bool (*)(intptr_t, bool)>(
                "UnityEngine.ParticleSystem::IsAlive_Injected(System.IntPtr,System.Boolean)");
            expect(get_count_ic && get_time_ic && get_parts_ic && is_alive_ic,
                   "ParticleSystem inspection icalls registered");

            if (get_count_ic && get_time_ic && get_parts_ic && is_alive_ic) {
                const intptr_t ptr = reinterpret_cast<intptr_t>(ps);
                go->transform()->set_local_position({100, 0, 0});
                for (int i = 0; i < 10; ++i) update(0.02f, 0.02f, 0.03f);  // +0.2s off-screen -> 0.72s
                expect(near(ps->culled_elapsed_time, 0.2f), "culled_elapsed_time accumulated before particleCount inspect");
                const int32_t c_insp = get_count_ic(ptr);
                expect(ps->culled_elapsed_time == 0.0f && near(ps->time, 0.72f) && c_insp == 14,
                       "get_particleCount_Injected flushes culled catchup");

                for (int i = 0; i < 10; ++i) update(0.02f, 0.02f, 0.03f);  // +0.2s off-screen -> 0.92s
                const float t_insp = get_time_ic(ptr);
                expect(ps->culled_elapsed_time == 0.0f && near(t_insp, 0.92f),
                       "get_time_Injected flushes culled catchup");

                for (int i = 0; i < 10; ++i) update(0.02f, 0.02f, 0.03f);  // +0.2s off-screen -> 1.12s
                std::vector<uint8_t> raw_buf(64 * 132, 0);
                managed::BlittableArrayWrapper wrap{raw_buf.data(), 64, 0};
                const int32_t got = get_parts_ic(ptr, &wrap, 64, 0);
                expect(ps->culled_elapsed_time == 0.0f && near(ps->time, 1.12f) && got == ps->particle_count() && got > 14,
                       "GetParticles_Injected flushes culled catchup");

                // Non-looping PauseAndCatchup dies while off-screen -> IsAlive flushes and returns false.
                auto [go_nl, ps_nl, pr_nl] = make_cull_ps("cull_catchup_nl", {100, 0, 0}, 1);
                ps_nl->edit().main.looping = false;
                ps_nl->edit().main.duration = 0.2f;
                ps_nl->edit().main.start_lifetime = MinMaxCurve(0.1f);
                play(ps_nl);
                for (int i = 0; i < 25; ++i) update(0.02f, 0.02f, 0.03f);  // 0.5s > 0.2+0.1
                expect(ps_nl->culled_elapsed_time > 0.0f, "non-looping PauseAndCatchup accumulated culled time");
                const bool alive_after = is_alive_ic(reinterpret_cast<intptr_t>(ps_nl), false);
                expect(!alive_after && ps_nl->culled_elapsed_time == 0.0f && ps_nl->particle_count() == 0,
                       "IsAlive_Injected flushes catchup and observes off-screen completion");
                retire_go_tree(go_nl);
            }

            // Stop(StopEmittingAndClear) & Clear() reset culled_elapsed_time to 0.
            for (int i = 0; i < 5; ++i) update(0.02f, 0.02f, 0.03f);
            expect(ps->culled_elapsed_time > 0.0f, "culled_elapsed_time pending before Clear");
            clear(ps);
            expect(ps->culled_elapsed_time == 0.0f, "Clear resets culled_elapsed_time to 0");
            for (int i = 0; i < 5; ++i) update(0.02f, 0.02f, 0.03f);
            stop(ps, 0);
            expect(ps->culled_elapsed_time == 0.0f, "Stop(StopEmittingAndClear) resets culled_elapsed_time to 0");

            retire_go_tree(go);
            retire_go_tree(go_ref);
        }

        // 4. Automatic (0): culls eligible looping local systems, does NOT cull collision/trigger/sub-emitters/stop_action/non-looping/world-space.
        {
            set_particles_cull_for_test(1);
            reset_particle_update_stats();
            auto [g_ok, ps_ok, pr_ok] = make_cull_ps("auto_ok", {100, 0, 0}, 0);
            auto [g_col, ps_col, pr_col] = make_cull_ps("auto_col", {100, 0, 0}, 0);
            ps_col->edit().collision.ensure().enabled = true;
            auto [g_trig, ps_trig, pr_trig] = make_cull_ps("auto_trig", {100, 0, 0}, 0);
            ps_trig->edit().trigger.ensure().enabled = true;
            auto [g_sub, ps_sub, pr_sub] = make_cull_ps("auto_sub", {100, 0, 0}, 0);
            ps_sub->edit().sub_emitters.ensure().enabled = true;
            auto [g_sa, ps_sa, pr_sa] = make_cull_ps("auto_sa", {100, 0, 0}, 0);
            ps_sa->edit().main.stop_action = 3;
            auto [g_nl, ps_nl, pr_nl] = make_cull_ps("auto_nl", {100, 0, 0}, 0);
            ps_nl->edit().main.looping = false;
            auto [g_ws, ps_ws, pr_ws] = make_cull_ps("auto_ws", {100, 0, 0}, 0);
            ps_ws->edit().main.simulation_space = 1;
            // Disabled renderer on-screen should also cull in Automatic mode; wrong layer should also cull.
            auto [g_dis, ps_dis, pr_dis] = make_cull_ps("auto_dis_rend", {0, 0, 0}, 0);
            pr_dis->enabled = false;
            auto [g_lay, ps_lay, pr_lay] = make_cull_ps("auto_layer", {0, 0, 0}, 0);
            g_lay->layer = 5;  // cull_cam only sees layer 0

            for (ParticleSystem* s : {ps_ok, ps_col, ps_trig, ps_sub, ps_sa, ps_nl, ps_ws, ps_dis, ps_lay}) play(s);
            for (int i = 0; i < 10; ++i) update(0.02f, 0.02f, 0.03f);

            expect(ps_ok->particle_count() == 0 && ps_ok->culled_elapsed_time > 0.0f,
                   "Automatic culls eligible off-screen looping local system via PauseAndCatchup");
            expect(ps_dis->particle_count() == 0 && ps_dis->culled_elapsed_time > 0.0f,
                   "Automatic culls system whose ParticleSystemRenderer is disabled");
            expect(ps_lay->particle_count() == 0 && ps_lay->culled_elapsed_time > 0.0f,
                   "Automatic culls system outside Camera.cullingMask");
            expect(ps_col->particle_count() > 0 && ps_trig->particle_count() > 0 && ps_sub->particle_count() > 0 &&
                       ps_sa->particle_count() > 0 && ps_nl->particle_count() > 0 && ps_ws->particle_count() > 0,
                   "Automatic does NOT cull systems with collision, trigger, sub-emitters, stop_action, non-looping, or World space");

            // Check Unity 6 & Unity 2020 MainModule.cullingMode icalls.
            auto get_cm_6 = test::test_icall<int32_t (*)(Il2CppObject**)>(
                "UnityEngine.ParticleSystem/MainModule::get_cullingMode()");
            auto set_cm_6 = test::test_icall<void (*)(Il2CppObject**, int32_t)>(
                "UnityEngine.ParticleSystem/MainModule::set_cullingMode(UnityEngine.ParticleSystemCullingMode)");
            auto get_cm_20 = test::test_icall<int32_t (*)(Il2CppObject**)>(
                "UnityEngine.ParticleSystem/MainModule::get_cullingMode_Injected(UnityEngine.ParticleSystem/MainModule&)");
            auto set_cm_20 = test::test_icall<void (*)(Il2CppObject**, int32_t)>(
                "UnityEngine.ParticleSystem/MainModule::set_cullingMode_Injected(UnityEngine.ParticleSystem/MainModule&,UnityEngine.ParticleSystemCullingMode)");
            expect(get_cm_6 && set_cm_6 && get_cm_20 && set_cm_20,
                   "MainModule cullingMode direct and _Injected icalls registered");

            for (GameObject* g : {g_ok, g_col, g_trig, g_sub, g_sa, g_nl, g_ws, g_dis, g_lay}) retire_go_tree(g);
        }

        // 5. Kill switch RADICAL_PARTICLES_CULL=0 disables culling.
        {
            set_particles_cull_for_test(0);
            reset_particle_update_stats();
            auto [g_p, ps_p, pr_p] = make_cull_ps("ks_pause", {100, 0, 0}, 2);
            auto [g_c, ps_c, pr_c] = make_cull_ps("ks_catch", {100, 0, 0}, 1);
            auto [g_a, ps_a, pr_a] = make_cull_ps("ks_auto", {100, 0, 0}, 0);
            play(ps_p);
            play(ps_c);
            play(ps_a);
            for (int i = 0; i < 10; ++i) update(0.02f, 0.02f, 0.03f);
            expect(particle_update_stats().culled_pause == 0 && particle_update_stats().culled_catchup == 0 &&
                       ps_p->particle_count() > 0 && ps_c->particle_count() > 0 && ps_a->particle_count() > 0,
                   "RADICAL_PARTICLES_CULL=0 disables culling for Pause / PauseAndCatchup / Automatic");
            retire_go_tree(g_p);
            retire_go_tree(g_c);
            retire_go_tree(g_a);
            set_particles_cull_for_test(-1);
        }

        // 5b. BakeMesh (with disabled renderer, e.g. UIParticle) and Renderer bounds flush pending culled catchup.
        {
            set_particles_cull_for_test(1);
            reset_particle_update_stats();
            auto [g_ba, ps_ba, pr_ba] = make_cull_ps("bake_auto", {0, 0, 0}, 0);
            auto [g_bc, ps_bc, pr_bc] = make_cull_ps("bake_catch", {0, 0, 0}, 1);
            pr_ba->enabled = false;
            pr_bc->enabled = false;
            auto [g_bl, ps_bl, pr_bl] = make_cull_ps("bounds_local", {100, 0, 0}, 1);
            auto [g_bw, ps_bw, pr_bw] = make_cull_ps("bounds_world", {100, 0, 0}, 1);
            for (ParticleSystem* s : {ps_ba, ps_bc, ps_bl, ps_bw}) play(s);
            for (int i = 0; i < 15; ++i) update(0.02f, 0.02f, 0.03f);
            expect(ps_ba->particle_count() == 0 && ps_ba->culled_elapsed_time > 0.0f &&
                       ps_bc->particle_count() == 0 && ps_bc->culled_elapsed_time > 0.0f &&
                       ps_bl->particle_count() == 0 && ps_bl->culled_elapsed_time > 0.0f &&
                       ps_bw->particle_count() == 0 && ps_bw->culled_elapsed_time > 0.0f,
                   "BakeMesh / bounds test systems accumulated culled_elapsed_time before query");

            auto* m_auto = new render::Mesh();
            auto* m_catch = new render::Mesh();
            const bool ok_a = bake_mesh(pr_ba, cull_cam, 3, m_auto);
            const bool ok_c = bake_mesh(pr_bc, cull_cam, 3, m_catch);
            expect(ok_a && ps_ba->culled_elapsed_time == 0.0f && ps_ba->particle_count() > 0 &&
                       m_auto->vertex_count() > 0,
                   "BakeMesh flushes culled_elapsed_time for disabled-renderer Automatic system");
            expect(ok_c && ps_bc->culled_elapsed_time == 0.0f && ps_bc->particle_count() > 0 &&
                       m_catch->vertex_count() > 0,
                   "BakeMesh flushes culled_elapsed_time for disabled-renderer PauseAndCatchup system");

            Vector3 lc{0, 0, 0}, le{0, 0, 0}, wc{0, 0, 0}, we{0, 0, 0};
            pr_bl->compute_local_bounds(lc, le);
            pr_bw->compute_world_bounds(wc, we);
            expect(ps_bl->culled_elapsed_time == 0.0f && ps_bl->particle_count() > 0 &&
                       (le.x > 0.0f || le.y > 0.0f || le.z > 0.0f),
                   "ParticleSystemRenderer::compute_local_bounds flushes culled catchup");
            expect(ps_bw->culled_elapsed_time == 0.0f && ps_bw->particle_count() > 0 &&
                       (we.x > 0.0f || we.y > 0.0f || we.z > 0.0f),
                   "ParticleSystemRenderer::compute_world_bounds flushes culled catchup");

            retire_object(m_auto);
            retire_object(m_catch);
            for (GameObject* g : {g_ba, g_bc, g_bl, g_bw}) retire_go_tree(g);
        }

        // 5c. NaN inputs and Hermite curves with 0-value endpoints + large tangents are never falsely culled.
        {
            set_particles_cull_for_test(1);
            reset_particle_update_stats();
            const float kNaN = std::numeric_limits<float>::quiet_NaN();

            auto [g_nc, ps_nc, pr_nc] = make_cull_ps("nan_curve", {25, 0, 0}, 1);
            {
                auto& sc = ps_nc->edit().main.start_speed;
                sc.mode = kCurve;
                sc.scalar = 1.0f;
                sc.edit_max_curve().set_keys({NativeKeyframe{0.0f, 0.0f, 0.0f, 0.0f},
                                              NativeKeyframe{1.0f, kNaN, 0.0f, 0.0f}});
            }

            auto [g_nsh, ps_nsh, pr_nsh] = make_cull_ps("nan_shape", {25, 0, 0}, 1);
            {
                auto& sh = ps_nsh->edit().shape;
                sh.enabled = true;
                sh.type = kSphere;
                sh.radius.value = 1.0f;
                sh.random_position = kNaN;
            }

            auto [g_nsp, ps_nsp, pr_nsp] = make_cull_ps("nan_speed", {25, 0, 0}, 1);
            ps_nsp->edit().main.start_speed = MinMaxCurve(kNaN);

            auto [g_herm, ps_herm, pr_herm] = make_cull_ps("hermite_overshoot", {25, 0, 0}, 1);
            {
                SystemConfig& hc = ps_herm->edit();
                hc.main.start_lifetime = MinMaxCurve(1.0f);
                hc.main.start_speed.mode = kCurve;
                hc.main.start_speed.scalar = 1.0f;
                hc.main.start_speed.edit_max_curve().set_keys(
                    {NativeKeyframe{0.0f, 0.0f, 0.0f, 200.0f}, NativeKeyframe{1.0f, 0.0f, -200.0f, 0.0f}});
            }

            for (ParticleSystem* s : {ps_nc, ps_nsh, ps_nsp, ps_herm}) play(s);
            for (int i = 0; i < 10; ++i) update(0.02f, 0.02f, 0.03f);
            expect(ps_nc->culled_elapsed_time == 0.0f && ps_nc->particle_count() > 0 &&
                       ps_nsh->culled_elapsed_time == 0.0f && ps_nsh->particle_count() > 0 &&
                       ps_nsp->culled_elapsed_time == 0.0f && ps_nsp->particle_count() > 0,
                   "NaN in curve, shape random_position, or start_speed never falsely culls");
            expect(ps_herm->culled_elapsed_time == 0.0f && ps_herm->particle_count() > 0,
                   "Hermite curve with 0-value endpoints and large tangents is never falsely culled");

            for (GameObject* g : {g_nc, g_nsh, g_nsp, g_herm}) retire_go_tree(g);
        }

        // 5d. Conservative bounds cover InheritVelocity, stretched velocity_scale, offset pivot, and Mesh mode.
        {
            set_particles_cull_for_test(1);
            reset_particle_update_stats();

            // Dynamic InheritVelocity (Transform mode) -> uncullable.
            auto [g_ivd, ps_ivd, pr_ivd] = make_cull_ps("iv_dynamic", {30, 0, 0}, 1);
            {
                SystemConfig& c = ps_ivd->edit();
                c.main.emitter_velocity_mode = 0;
                auto& iv = c.inherit_velocity.ensure();
                iv.enabled = true;
                iv.curve = MinMaxCurve(1.0f);
            }

            // Custom InheritVelocity pointing toward camera: speed 20 * lifetime 2 = 40 > distance 25.
            auto [g_ivc, ps_ivc, pr_ivc] = make_cull_ps("iv_custom", {30, 0, 0}, 1);
            {
                SystemConfig& c = ps_ivc->edit();
                c.main.emitter_velocity_mode = 2;
                c.main.custom_emitter_velocity = {-20.0f, 0.0f, 0.0f};
                c.main.start_speed = MinMaxCurve(0.0f);
                c.main.start_lifetime = MinMaxCurve(2.0f);
                auto& iv = c.inherit_velocity.ensure();
                iv.enabled = true;
                iv.curve = MinMaxCurve(1.0f);
            }

            // Stretched billboard with high velocity_scale: motion_r = 1.0, stretched half-len = 0.5*10*6 = 30 > 20.
            auto [g_str, ps_str, pr_str] = make_cull_ps("stretched_vel", {25, 0, 0}, 1);
            {
                SystemConfig& c = ps_str->edit();
                c.main.start_lifetime = MinMaxCurve(0.1f);
                c.main.start_speed = MinMaxCurve(10.0f);
                c.main.start_size = MinMaxCurve(0.1f);
                pr_str->render_mode = 1;
                pr_str->length_scale = 0.0f;
                pr_str->velocity_scale = 6.0f;
            }

            // Large offset pivot reaching into camera frustum from x=20.
            auto [g_piv, ps_piv, pr_piv] = make_cull_ps("offset_pivot", {20, 0, 0}, 1);
            {
                SystemConfig& c = ps_piv->edit();
                c.main.start_speed = MinMaxCurve(0.0f);
                c.main.start_size = MinMaxCurve(1.0f);
                pr_piv->pivot = {-20.0f, 0.0f, 0.0f};
            }

            // Large Mesh-mode particle reaching into camera frustum from x=20.
            auto* big_mesh = new render::Mesh();
            {
                const Vector3 mp[4] = {{-20.0f, -1.0f, 0.0f}, {20.0f, -1.0f, 0.0f},
                                       {-20.0f, 1.0f, 0.0f},  {20.0f, 1.0f, 0.0f}};
                const uint32_t mi[6] = {0, 2, 1, 2, 3, 1};
                big_mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(mp), 4, true);
                big_mesh->set_indices(-1, 0, mi, 6, true, 0);
            }
            auto [g_msh, ps_msh, pr_msh] = make_cull_ps("mesh_bounds", {20, 0, 0}, 1);
            {
                SystemConfig& c = ps_msh->edit();
                c.main.start_speed = MinMaxCurve(0.0f);
                c.main.start_size = MinMaxCurve(1.0f);
                pr_msh->render_mode = 4;
                pr_msh->mesh_id = big_mesh->instance_id;
            }

            // Mesh-mode without a mesh (uncomputable bounds) conservatively stays uncullable.
            auto [g_msh0, ps_msh0, pr_msh0] = make_cull_ps("mesh_missing", {100, 0, 0}, 1);
            pr_msh0->render_mode = 4;
            pr_msh0->mesh_id = 0;

            for (ParticleSystem* s : {ps_ivd, ps_ivc, ps_str, ps_piv, ps_msh, ps_msh0}) play(s);
            for (int i = 0; i < 10; ++i) update(0.02f, 0.02f, 0.03f);
            expect(ps_ivd->culled_elapsed_time == 0.0f && ps_ivd->particle_count() > 0 &&
                       ps_ivc->culled_elapsed_time == 0.0f && ps_ivc->particle_count() > 0,
                   "InheritVelocity (dynamic & custom) systems are conservatively kept visible");
            expect(ps_str->culled_elapsed_time == 0.0f && ps_str->particle_count() > 0,
                   "Stretched billboard velocity_scale uses true speed bound instead of hardcoded 2.0");
            expect(ps_piv->culled_elapsed_time == 0.0f && ps_piv->particle_count() > 0,
                   "ParticleSystemRenderer.pivot offset is included in conservative culling bounds");
            expect(ps_msh->culled_elapsed_time == 0.0f && ps_msh->particle_count() > 0 &&
                       ps_msh0->culled_elapsed_time == 0.0f && ps_msh0->particle_count() > 0,
                   "Mesh-mode vertex extents (and missing-mesh fallback) prevent false culling");

            retire_object(big_mesh);
            for (GameObject* g : {g_ivd, g_ivc, g_str, g_piv, g_msh, g_msh0}) retire_go_tree(g);
        }

        // 5e. Lifecycle edge cases: Time.timeScale==0 re-entry catchup, looping stop_action drain after StopEmitting,
        //     and first-frame sub-emitter targeting.
        {
            set_particles_cull_for_test(1);
            reset_particle_update_stats();

            // Time.timeScale == 0 (dt == 0) re-entry flushes accumulated culled_elapsed_time only when visible.
            auto [g_ts0, ps_ts0, pr_ts0] = make_cull_ps("timescale_zero", {100, 0, 0}, 1);
            play(ps_ts0);
            for (int i = 0; i < 15; ++i) update(0.02f, 0.02f, 0.03f);  // 0.3s off-screen
            expect(near(ps_ts0->culled_elapsed_time, 0.3f) && ps_ts0->particle_count() == 0,
                   "PauseAndCatchup accumulated 0.3s off-screen before timeScale==0");
            update(0.0f, 0.02f, 0.03f);  // still off-screen at dt==0
            expect(near(ps_ts0->culled_elapsed_time, 0.3f) && ps_ts0->particle_count() == 0,
                   "dt==0 while still off-screen does not flush culled_elapsed_time");
            g_ts0->transform()->set_local_position({0, 0, 0});  // re-enter camera while dt==0
            update(0.0f, 0.02f, 0.03f);
            expect(ps_ts0->culled_elapsed_time == 0.0f && near(ps_ts0->time, 0.3f) && ps_ts0->particle_count() > 0,
                   "dt==0 re-entering camera frustum flushes accumulated culled_elapsed_time");
            retire_go_tree(g_ts0);

            // Looping system with stop_action=Disable stopped via Stop(StopEmitting) drains off-screen and disables.
            auto [g_lsa, ps_lsa, pr_lsa] = make_cull_ps("loop_stop_action", {0, 0, 0}, 2);  // Pause
            {
                SystemConfig& c = ps_lsa->edit();
                c.main.looping = true;
                c.main.stop_action = 1;  // Disable
                c.main.start_lifetime = MinMaxCurve(0.15f);
            }
            play(ps_lsa);
            for (int i = 0; i < 5; ++i) update(0.02f, 0.02f, 0.03f);  // emit on-screen
            expect(ps_lsa->particle_count() > 0 && g_lsa->active_self(), "looping stop_action system emitted on-screen");
            g_lsa->transform()->set_local_position({100, 0, 0});  // move off-screen
            reset_particle_update_stats();
            update(0.02f, 0.02f, 0.03f);
            expect(particle_update_stats().culled_pause >= 1,
                   "looping stop_action system in Pause mode culls off-screen while still emitting");
            stop(ps_lsa, 1);  // StopEmitting while off-screen
            for (int i = 0; i < 15; ++i) update(0.02f, 0.02f, 0.03f);  // 0.3s > 0.15s lifetime
            expect(ps_lsa->particle_count() == 0 && !ps_lsa->playing && !g_lsa->active_self(),
                   "looping stop_action system stopped via StopEmitting drains off-screen and fires stop_action");
            retire_go_tree(g_lsa);

            // First-frame sub-emitter target registered in g_pending_sub_targets is never culled.
            auto [g_par, ps_par, pr_par] = make_cull_ps("sub_parent", {0, 0, 0}, 0);
            auto [g_sub, ps_sub, pr_sub] = make_cull_ps("sub_child_first", {100, 0, 0}, 2);  // Pause, off-screen
            {
                auto& se = ps_par->edit().sub_emitters.ensure();
                se.enabled = true;
                SubEmitter e{};
                e.system_id = ps_sub->instance_id;
                e.type = 0;  // Birth
                e.probability = 1.0f;
                se.emitters.push_back(e);
            }
            reset_particle_update_stats();
            play(ps_par);
            play(ps_sub);
            update(0.05f, 0.05f, 0.05f);  // first frame: parent puts ps_sub into g_pending_sub_targets
            expect(particle_update_stats().culled_pause == 0,
                   "first-frame sub-emitter target in g_pending_sub_targets is not culled");
            retire_go_tree(g_sub);
            retire_go_tree(g_par);
        }

        retire_go_tree(cull_cam_go);

        // 6. Parallel FrameWorkers stepping vs serial: bit-exact determinism across 18 mixed systems.
        {
            struct SystemSnap {
                bool playing = false;
                bool emitting = false;
                float time = 0.0f;
                float total_time = 0.0f;
                double rate_accum = 0.0;
                uint32_t emitted_total = 0;
                uint32_t step_counter = 0;
                uint32_t rx = 0, ry = 0, rz = 0, rw = 0;
                std::vector<Particle> particles;
            };

            auto run_batch = [&](bool parallel_mode, uint64_t& out_dispatches) -> std::vector<SystemSnap> {
                reset_auto_seed(0x12345678u);
                FrameWorkers::set_max_workers_for_test(parallel_mode ? 2 : 0);
                set_particles_parallel_for_test(parallel_mode ? 1 : 0);
                set_particles_cull_for_test(0);
                reset_particle_update_stats();

                constexpr int kNumSystems = 18;
                std::vector<GameObject*> gos;
                std::vector<ParticleSystem*> systems;
                gos.reserve(kNumSystems + 1);
                systems.reserve(kNumSystems);

                GameObject* custom_space_go = make_go("par_custom_space", {3.0f, -2.0f, 1.0f});
                gos.push_back(custom_space_go);

                for (int i = 0; i < kNumSystems; ++i) {
                    char buf[32];
                    std::snprintf(buf, sizeof buf, "par_sys_%d", i);
                    GameObject* go = make_go(buf, {float(i) * 1.5f, float(i % 4), 0.0f});
                    auto* ps = new ParticleSystem();
                    go->add_component(ps);
                    SystemConfig& c = ps->edit();
                    c.main.play_on_awake = false;
                    c.main.looping = (i % 5 != 0);
                    c.main.duration = 0.45f + float(i % 3) * 0.25f;
                    c.main.start_lifetime = MinMaxCurve(0.6f);
                    c.main.start_lifetime.mode = kTwoConstants;
                    c.main.start_lifetime.min_scalar = 0.25f;
                    c.main.start_speed = MinMaxCurve(4.0f + float(i % 4));
                    c.main.start_size = MinMaxCurve(0.4f);
                    c.main.start_rotation = MinMaxCurve(0.3f);
                    c.main.flip_rotation = (i % 3 == 0) ? 0.5f : 0.0f;
                    c.main.auto_random_seed = false;
                    c.main.random_seed = 1000u + uint32_t(i) * 73u;
                    c.main.simulation_space = (i == 17) ? 2 : (i % 2);  // #17 uses Custom space (serial)
                    if (i == 17) c.main.custom_space_id = custom_space_go->transform()->instance_id;
                    c.main.max_particles = 256;
                    c.emission.enabled = true;
                    c.emission.rate_over_time = MinMaxCurve(35.0f + float(i * 3));
                    if (i % 3 == 1) {
                        Burst b{};
                        b.time = 0.05f;
                        b.count = MinMaxCurve(6.0f);
                        b.cycles = 2;
                        b.interval = 0.15f;
                        c.emission.bursts.push_back(b);
                    }
                    c.shape.enabled = (i % 4 != 0);
                    c.shape.type = (i % 4 == 1) ? kSphere : ((i % 4 == 2) ? kCone : kBox);
                    c.shape.radius.value = 1.5f;
                    c.shape.scale = {1.0f, 1.2f, 0.8f};

                    if (i % 4 == 1) {
                        c.main.gravity_modifier = MinMaxCurve(0.5f);
                        auto& fm = c.force.ensure();
                        fm.enabled = true;
                        fm.x = MinMaxCurve(1.2f);
                        fm.x.mode = kTwoConstants;
                        fm.x.min_scalar = -0.8f;
                    } else if (i % 4 == 2) {
                        auto& vm = c.velocity.ensure();
                        vm.enabled = true;
                        vm.x = MinMaxCurve(0.5f);
                        vm.orbital_z = MinMaxCurve(1.5f);
                        vm.radial = MinMaxCurve(0.4f);
                        auto& nm = c.noise.ensure();
                        nm.enabled = true;
                        nm.strength = MinMaxCurve(0.75f);
                        nm.frequency = 0.8f;
                        nm.octaves = 2;
                    } else if (i % 4 == 3) {
                        auto& lm = c.limit_velocity.ensure();
                        lm.enabled = true;
                        lm.magnitude = MinMaxCurve(2.0f);
                        lm.dampen = 0.3f;
                        lm.drag = MinMaxCurve(0.15f);
                        auto& rm = c.rotation.ensure();
                        rm.enabled = true;
                        rm.z = MinMaxCurve(2.0f);
                        auto& rbs = c.rotation_by_speed.ensure();
                        rbs.enabled = true;
                        rbs.z = MinMaxCurve(1.0f);
                    }
                    reconcile(ps);
                    play(ps);
                    gos.push_back(go);
                    systems.push_back(ps);
                }

                // Step 30 frames including moving emitters and multi-substep frames (dt=0.025, max_step=0.01 -> 3 substeps).
                for (int frame = 0; frame < 30; ++frame) {
                    for (int i = 0; i < kNumSystems; ++i) {
                        if (i % 3 == 0) {
                            Vector3 p = gos[size_t(i + 1)]->transform()->local_position;
                            p.x += 0.125f;
                            p.y -= 0.05f;
                            gos[size_t(i + 1)]->transform()->set_local_position(p);
                        }
                    }
                    update(0.025f, 0.025f, 0.01f);
                }
                out_dispatches = particle_update_stats().parallel_dispatches;

                std::vector<SystemSnap> snaps;
                snaps.reserve(kNumSystems);
                for (ParticleSystem* ps : systems) {
                    SystemSnap s;
                    s.playing = ps->playing;
                    s.emitting = ps->emitting;
                    s.time = ps->time;
                    s.total_time = ps->total_time;
                    s.rate_accum = ps->rate_accum;
                    s.emitted_total = ps->emitted_total;
                    s.step_counter = ps->step_counter;
                    s.rx = ps->rng.x;
                    s.ry = ps->rng.y;
                    s.rz = ps->rng.z;
                    s.rw = ps->rng.w;
                    s.particles = ps->particles;
                    snaps.push_back(std::move(s));
                }
                for (GameObject* go : gos) retire_go_tree(go);
                return snaps;
            };

            uint64_t serial_dispatches = 0, parallel_dispatches = 0;
            const std::vector<SystemSnap> serial_snaps = run_batch(false, serial_dispatches);
            const std::vector<SystemSnap> parallel_snaps = run_batch(true, parallel_dispatches);

            FrameWorkers::set_max_workers_for_test(-1);
            set_particles_parallel_for_test(-1);
            set_particles_cull_for_test(-1);

            expect(serial_dispatches == 0, "RADICAL_PARTICLES_PARALLEL=0 performs zero parallel dispatches");
            expect(parallel_dispatches >= 30, "parallel FrameWorkers dispatched for >= 8 pure particle systems");

            bool bit_exact = serial_snaps.size() == parallel_snaps.size();
            size_t total_particles_checked = 0;
            for (size_t i = 0; bit_exact && i < serial_snaps.size(); ++i) {
                const SystemSnap& a = serial_snaps[i];
                const SystemSnap& b = parallel_snaps[i];
                auto f_eq = [](float x, float y) { return std::memcmp(&x, &y, sizeof(float)) == 0; };
                auto d_eq = [](double x, double y) { return std::memcmp(&x, &y, sizeof(double)) == 0; };
                auto v_eq = [&](const Vector3& u, const Vector3& v) {
                    return f_eq(u.x, v.x) && f_eq(u.y, v.y) && f_eq(u.z, v.z);
                };
                if (a.playing != b.playing || a.emitting != b.emitting || !f_eq(a.time, b.time) ||
                    !f_eq(a.total_time, b.total_time) || !d_eq(a.rate_accum, b.rate_accum) ||
                    a.emitted_total != b.emitted_total || a.step_counter != b.step_counter || a.rx != b.rx ||
                    a.ry != b.ry || a.rz != b.rz || a.rw != b.rw || a.particles.size() != b.particles.size()) {
                    bit_exact = false;
                    break;
                }
                for (size_t pi = 0; pi < a.particles.size(); ++pi) {
                    const Particle& pa = a.particles[pi];
                    const Particle& pb = b.particles[pi];
                    if (!v_eq(pa.position, pb.position) || !v_eq(pa.velocity, pb.velocity) ||
                        !v_eq(pa.animated_velocity, pb.animated_velocity) || !v_eq(pa.start_size, pb.start_size) ||
                        !v_eq(pa.rotation, pb.rotation) || !v_eq(pa.angular_velocity, pb.angular_velocity) ||
                        !f_eq(pa.lifetime, pb.lifetime) || !f_eq(pa.start_lifetime, pb.start_lifetime) ||
                        pa.start_color != pb.start_color || pa.seed != pb.seed || pa.fresh != pb.fresh ||
                        pa.trigger_inside != pb.trigger_inside) {
                        bit_exact = false;
                        break;
                    }
                    ++total_particles_checked;
                }
            }
            expect(bit_exact && total_particles_checked > 200,
                   "parallel FrameWorkers particle stepping is bit-exact identical to serial across 18 mixed systems");
        }

        // Restore previously active cameras.
        for (Camera* c : saved_cams) {
            if (c && !c->is_destroyed()) c->enabled = true;
        }
    }

    // --- SystemConfig content-hashed weak-reference interning, COW, trimming, and memory accounting ---
    {
        clear_system_config_cache_for_test();
        set_system_config_intern_for_test(1);

        // 1. Default-constructed ParticleSystems share default_system_config() singleton and COW-clone on edit().
        {
            const std::shared_ptr<SystemConfig> def_cfg = default_system_config();
            auto* a = new ParticleSystem();
            auto* b = new ParticleSystem();
            expect(a->config.get() == def_cfg.get() && b->config.get() == def_cfg.get() && a->config.use_count() >= 3,
                   "default-constructed ParticleSystems share default_system_config() singleton");
            a->edit().main.duration = 42.0f;
            expect(a->config.get() != def_cfg.get() && b->config.get() == def_cfg.get() &&
                       near(def_cfg->main.duration, 5.0f) && near(b->cfg().main.duration, 5.0f) &&
                       near(a->cfg().main.duration, 42.0f) && !a->config->interned,
                   "edit() COW-clones default_system_config() without mutating singleton or sibling");
            const SystemConfig* a_ptr = a->config.get();
            a->edit().main.duration = 43.0f;
            expect(a->config.get() == a_ptr, "subsequent edit() on exclusive SystemConfig mutates in place");
            delete a;
            delete b;
        }

        // 2. End-to-end load_system() deduplicates identical serialized ParticleSystems and separates differing ones.
        {
            clear_system_config_cache_for_test();
            auto push_be32 = [&](std::vector<uint8_t>& v, uint32_t x) {
                v.push_back(uint8_t(x >> 24)); v.push_back(uint8_t(x >> 16));
                v.push_back(uint8_t(x >> 8));  v.push_back(uint8_t(x));
            };
            auto push_le16 = [&](std::vector<uint8_t>& v, uint16_t x) {
                v.push_back(uint8_t(x)); v.push_back(uint8_t(x >> 8));
            };
            auto push_le32 = [&](std::vector<uint8_t>& v, uint32_t x) {
                v.push_back(uint8_t(x));       v.push_back(uint8_t(x >> 8));
                v.push_back(uint8_t(x >> 16)); v.push_back(uint8_t(x >> 24));
            };
            auto push_le64 = [&](std::vector<uint8_t>& v, uint64_t x) {
                push_le32(v, uint32_t(x)); push_le32(v, uint32_t(x >> 32));
            };
            auto push_f32 = [&](std::vector<uint8_t>& v, float f) {
                uint32_t u = 0; std::memcpy(&u, &f, 4); push_le32(v, u);
            };
            struct TTNode {
                uint8_t level; const char* type; const char* name; int32_t size; uint32_t flags;
            };
            auto write_tree = [&](std::vector<uint8_t>& meta, const std::vector<TTNode>& nodes) {
                std::string strs;
                auto intern = [&](const char* s) -> uint32_t {
                    uint32_t off = uint32_t(strs.size()); strs.append(s); strs.push_back('\0'); return off;
                };
                std::vector<std::pair<uint32_t, uint32_t>> offs;
                for (const TTNode& n : nodes) offs.push_back({intern(n.type), intern(n.name)});
                push_le32(meta, uint32_t(nodes.size()));
                push_le32(meta, uint32_t(strs.size()));
                for (size_t i = 0; i < nodes.size(); i++) {
                    push_le16(meta, 1); meta.push_back(nodes[i].level); meta.push_back(0);
                    push_le32(meta, offs[i].first); push_le32(meta, offs[i].second);
                    push_le32(meta, uint32_t(nodes[i].size)); push_le32(meta, uint32_t(i));
                    push_le32(meta, nodes[i].flags);
                }
                meta.insert(meta.end(), strs.begin(), strs.end());
            };
            const std::vector<TTNode> tree_ps = {
                {0, "ParticleSystem", "Base", -1, 0},
                {1, "float", "lengthInSec", 4, 0},
                {1, "float", "simulationSpeed", 4, 0},
                {1, "bool", "looping", 1, 0x4000},
            };
            auto make_pay = [&](float dur, float speed, bool loop) {
                std::vector<uint8_t> p;
                push_f32(p, dur);
                push_f32(p, speed);
                p.push_back(loop ? 1 : 0); p.push_back(0); p.push_back(0); p.push_back(0);
                return p;
            };
            const std::vector<uint8_t> pay_a = make_pay(7.5f, 1.25f, true);
            const std::vector<uint8_t> pay_b = make_pay(7.5f, 1.25f, true);
            const std::vector<uint8_t> pay_c = make_pay(7.5f, 1.25f, false);

            std::vector<uint8_t> meta;
            const char* ver = "6000.0.51f1";
            meta.insert(meta.end(), ver, ver + std::strlen(ver) + 1);
            push_le32(meta, 5);
            meta.push_back(1);
            push_le32(meta, 1);
            push_le32(meta, int32_t(ClassID::ParticleSystem));
            meta.push_back(0);
            push_le16(meta, 0xFFFF);
            for (int i = 0; i < 16; i++) meta.push_back(0);
            write_tree(meta, tree_ps);
            push_le32(meta, 3);
            auto push_obj = [&](int64_t pid, uint32_t off, uint32_t sz) {
                while (meta.size() % 4) meta.push_back(0);
                push_le64(meta, uint64_t(pid));
                push_le32(meta, off);
                push_le32(meta, sz);
                push_le32(meta, 0);
            };
            push_obj(301, 0, uint32_t(pay_a.size()));
            push_obj(302, uint32_t(pay_a.size()), uint32_t(pay_b.size()));
            push_obj(303, uint32_t(pay_a.size() + pay_b.size()), uint32_t(pay_c.size()));
            push_le32(meta, 0);
            push_le32(meta, 0);
            meta.push_back(0);

            const uint32_t header_size = 20;
            const uint32_t data_offset = (header_size + uint32_t(meta.size()) + 15u) & ~15u;
            const uint32_t file_size = data_offset + uint32_t(pay_a.size() + pay_b.size() + pay_c.size());
            std::vector<uint8_t> file_bytes;
            push_be32(file_bytes, uint32_t(meta.size()));
            push_be32(file_bytes, file_size);
            push_be32(file_bytes, 17);
            push_be32(file_bytes, data_offset);
            file_bytes.resize(20, 0);
            file_bytes.insert(file_bytes.end(), meta.begin(), meta.end());
            file_bytes.resize(data_offset, 0);
            file_bytes.insert(file_bytes.end(), pay_a.begin(), pay_a.end());
            file_bytes.insert(file_bytes.end(), pay_b.begin(), pay_b.end());
            file_bytes.insert(file_bytes.end(), pay_c.begin(), pay_c.end());

            radical::test::TempDir tmp("radical_particles_intern_load_test_");
            const std::filesystem::path tmp_dir = tmp.path();
            {
                std::ofstream out(tmp_dir / "level_intern_test", std::ios::binary);
                out.write(reinterpret_cast<const char*>(file_bytes.data()), std::streamsize(file_bytes.size()));
            }
            const std::string prev_overlay = assets::db().overlay_dir();
            assets::db().set_overlay_dir(tmp_dir.string());
            serialize::SerializedFile* sf = assets::db().file("level_intern_test");
            expect(sf != nullptr, "opened synthetic SerializedFile for SystemConfig interning test");
            if (sf) {
                auto load_ps = [&](int64_t pid) -> ParticleSystem* {
                    const serialize::ObjectInfo* oi = sf->find(pid);
                    return oi ? dynamic_cast<ParticleSystem*>(assets::load(serialize::ObjectHandle{sf, oi})) : nullptr;
                };
                ParticleSystem* ps1 = load_ps(301);
                ParticleSystem* ps2 = load_ps(302);
                ParticleSystem* ps3 = load_ps(303);
                const SystemConfigCacheStats st = system_config_cache_stats();
                expect(ps1 != nullptr && ps2 != nullptr && ps3 != nullptr &&
                           ps1->config.get() == ps2->config.get() && ps1->config.use_count() >= 2 &&
                           ps1->config.get() != ps3->config.get() && st.hits == 1 && st.misses == 2 &&
                           st.live_entries == 2,
                       "load_system() interns identical ParticleSystems to one shared SystemConfig and keeps differing ones distinct");

                // 3. COW on shared interned config leaves sibling AND intern cache completely unmodified.
                const SystemConfig* shared_ptr_before = ps1->config.get();
                ps1->edit().main.duration = 99.0f;
                expect(ps1->config.get() != shared_ptr_before && ps2->config.get() == shared_ptr_before &&
                           near(ps2->cfg().main.duration, 7.5f) && near(ps1->cfg().main.duration, 99.0f),
                       "edit() on shared interned SystemConfig triggers COW without affecting sibling");
                SystemConfig probe = *ps2->config;
                probe.interned = false;
                auto re_interned = intern_system_config(std::move(probe));
                expect(re_interned.get() == shared_ptr_before && near(re_interned->main.duration, 7.5f),
                       "intern cache still serves unmodified canonical SystemConfig after sibling edit()");

                // 4. Sole holder of an interned config MUST also COW-clone on edit() so cache is never mutated in place.
                const SystemConfig* sole_ptr_before = ps3->config.get();
                expect(ps3->config.use_count() == 1 && ps3->config->interned,
                       "sole-holder interned SystemConfig has use_count==1 and interned==true");
                SystemConfig orig_ps3 = *ps3->config;
                orig_ps3.interned = false;
                ps3->edit().main.duration = 123.0f;
                expect(ps3->config.get() != sole_ptr_before && !ps3->config->interned &&
                           near(ps3->cfg().main.duration, 123.0f),
                       "edit() on sole-holder interned SystemConfig COW-clones instead of mutating cache entry in place");
                auto re_ps3 = intern_system_config(std::move(orig_ps3));
                expect(near(re_ps3->main.duration, 7.5f) && re_ps3.get() != ps3->config.get(),
                       "sole-holder edit() did not poison intern cache with mutated config");
            }
            assets::db().set_overlay_dir(prev_overlay);
        }

        // 5. Exhaustive zero-false-sharing checks: floats (-0.0f vs +0.0f, NaN bit patterns), curves, gradients,
        //    bursts, PPtr IDs, all 15 optional modules (absent vs present & field diffs), and TextureSheetModule cache_*.
        {
            clear_system_config_cache_for_test();
            auto make_base = []() {
                SystemConfig c;
                c.main.duration = 3.0f;
                c.main.start_speed = MinMaxCurve(0.0f);  // +0.0f
                c.shape.radius.value = 1.0f;
                c.shape.arc.value = 360.0f;
                return c;
            };
            auto base = intern_system_config(make_base());
            auto same = intern_system_config(make_base());
            expect(base.get() == same.get() && base.use_count() == 2, "identical SystemConfigs intern to same pointer");

            // -0.0f vs +0.0f must NOT collide
            {
                SystemConfig c = make_base();
                c.main.start_speed = MinMaxCurve(-0.0f);
                auto neg0 = intern_system_config(std::move(c));
                expect(neg0.get() != base.get(), "-0.0f vs +0.0f produce distinct SystemConfigs");
            }
            // NaN bit patterns: identical NaN payload matches; differing NaN payload does NOT collide
            {
                auto make_nan = [](uint32_t bits) {
                    float f = 0.0f;
                    std::memcpy(&f, &bits, 4);
                    return f;
                };
                SystemConfig n1a = make_base();
                n1a.main.flip_rotation = make_nan(0x7fc00001u);
                SystemConfig n1b = make_base();
                n1b.main.flip_rotation = make_nan(0x7fc00001u);
                SystemConfig n2 = make_base();
                n2.main.flip_rotation = make_nan(0x7fc00002u);
                auto sp1a = intern_system_config(std::move(n1a));
                auto sp1b = intern_system_config(std::move(n1b));
                auto sp2 = intern_system_config(std::move(n2));
                expect(sp1a.get() == sp1b.get() && sp1a.get() != sp2.get() && sp1a.get() != base.get(),
                       "NaN bit patterns: identical payload interns cleanly, differing payload stays distinct");
            }
            // Curve keys, gradient keys, bursts, PPtr IDs, trails_enabled
            {
                SystemConfig c_curve = make_base();
                c_curve.main.start_lifetime.mode = kCurve;
                c_curve.main.start_lifetime.edit_max_curve().set_keys({{0, 0, 1, 1, 0, 0, 0}, {1, 1, 1, 1, 0, 0, 0}});
                auto sp_c1 = intern_system_config(SystemConfig(c_curve));
                c_curve.main.start_lifetime.edit_max_curve().set_keys({{0, 0, 1, 2, 0, 0, 0}, {1, 1, 1, 1, 0, 0, 0}});
                auto sp_c2 = intern_system_config(std::move(c_curve));
                expect(sp_c1.get() != base.get() && sp_c1.get() != sp_c2.get(),
                       "curve key tangent difference produces distinct SystemConfig");

                SystemConfig c_grad = make_base();
                c_grad.main.start_color.mode = kGradient;
                c_grad.main.start_color.edit_max_gradient().colors[0] = {1, 0, 0, 1};
                auto sp_g1 = intern_system_config(SystemConfig(c_grad));
                c_grad.main.start_color.edit_max_gradient().alphas[1] = 0.5f;
                auto sp_g2 = intern_system_config(std::move(c_grad));
                expect(sp_g1.get() != base.get() && sp_g1.get() != sp_g2.get(),
                       "gradient key alpha difference produces distinct SystemConfig");

                SystemConfig c_burst = make_base();
                Burst b;
                b.time = 0.5f;
                b.cycles = 2;
                c_burst.emission.bursts.push_back(b);
                auto sp_b1 = intern_system_config(SystemConfig(c_burst));
                c_burst.emission.bursts[0].probability = 0.5f;
                auto sp_b2 = intern_system_config(std::move(c_burst));
                expect(sp_b1.get() != base.get() && sp_b1.get() != sp_b2.get(),
                       "emission burst difference produces distinct SystemConfig");

                SystemConfig c_pptr = make_base();
                c_pptr.main.custom_space_id = 101;
                auto sp_p1 = intern_system_config(SystemConfig(c_pptr));
                c_pptr.main.custom_space_id = 102;
                auto sp_p2 = intern_system_config(std::move(c_pptr));
                expect(sp_p1.get() != base.get() && sp_p1.get() != sp_p2.get(),
                       "custom_space_id PPtr difference produces distinct SystemConfig");

                SystemConfig c_trail = make_base();
                c_trail.trails_enabled = true;
                auto sp_tr = intern_system_config(std::move(c_trail));
                expect(sp_tr.get() != base.get(), "trails_enabled difference produces distinct SystemConfig");
            }
            // All 15 optional modules: absent vs present (even with default values) must be distinct
            {
                bool all_distinct = true;
                auto check_opt = [&](auto fn) {
                    SystemConfig c = make_base();
                    fn(c);
                    auto sp = intern_system_config(std::move(c));
                    if (sp.get() == base.get()) all_distinct = false;
                };
                check_opt([](SystemConfig& c) { c.velocity.ensure(); });
                check_opt([](SystemConfig& c) { c.limit_velocity.ensure(); });
                check_opt([](SystemConfig& c) { c.force.ensure(); });
                check_opt([](SystemConfig& c) { c.inherit_velocity.ensure(); });
                check_opt([](SystemConfig& c) { c.color.ensure(); });
                check_opt([](SystemConfig& c) { c.color_by_speed.ensure(); });
                check_opt([](SystemConfig& c) { c.size.ensure(); });
                check_opt([](SystemConfig& c) { c.size_by_speed.ensure(); });
                check_opt([](SystemConfig& c) { c.rotation.ensure(); });
                check_opt([](SystemConfig& c) { c.rotation_by_speed.ensure(); });
                check_opt([](SystemConfig& c) { c.noise.ensure(); });
                check_opt([](SystemConfig& c) { c.texture_sheet.ensure(); });
                check_opt([](SystemConfig& c) { c.sub_emitters.ensure(); });
                check_opt([](SystemConfig& c) { c.collision.ensure(); });
                check_opt([](SystemConfig& c) { c.trigger.ensure(); });
                expect(all_distinct, "all 15 OptionalBox modules distinguish null vs allocated");
            }
            // TextureSheetModule mutable cache_* fields are ignored for interning
            {
                SystemConfig ts1 = make_base();
                ts1.texture_sheet.ensure().enabled = true;
                ts1.texture_sheet.ensure().mode = 1;
                ts1.texture_sheet.ensure().sprite_ids = {11, 22};
                auto sp_ts1 = intern_system_config(std::move(ts1));
                // Simulate render.cpp populating mutable cache_* on the shared interned config
                sp_ts1->texture_sheet.raw()->cache_retire_epoch = 777;
                sp_ts1->texture_sheet.raw()->cache_tex_gen = 888;
                sp_ts1->texture_sheet.raw()->cache_ids = {11, 22};
                sp_ts1->texture_sheet.raw()->cache_frames.resize(2);

                SystemConfig ts2 = make_base();
                ts2.texture_sheet.ensure().enabled = true;
                ts2.texture_sheet.ensure().mode = 1;
                ts2.texture_sheet.ensure().sprite_ids = {11, 22};
                auto sp_ts2 = intern_system_config(std::move(ts2));
                expect(sp_ts1.get() == sp_ts2.get(),
                       "TextureSheetModule mutable cache_* fields do not prevent SystemConfig interning");
            }
            // Vector trimming (shrink_to_fit) trims excess capacity across retained configs
            {
                SystemConfig trim_cfg = make_base();
                trim_cfg.emission.bursts.reserve(32);
                trim_cfg.emission.bursts.push_back(Burst{});
                trim_cfg.main.start_lifetime.mode = kCurve;
                auto& cv = trim_cfg.main.start_lifetime.edit_max_curve();
                cv.set_keys({{0, 0, 1, 1, 0, 0, 0}, {1, 1, 1, 1, 0, 0, 0}});
                cv.keys.reserve(64);
                cv.segs.reserve(64);
                trim_cfg.texture_sheet.ensure().sprite_ids.reserve(32);
                trim_cfg.texture_sheet.ensure().sprite_ids.push_back(5);
                trim_cfg.sub_emitters.ensure().emitters.reserve(32);
                trim_cfg.sub_emitters.ensure().emitters.push_back(SubEmitter{9, 0, 0, 1.0f});
                trim_cfg.collision.ensure().plane_ids.reserve(32);
                trim_cfg.collision.ensure().plane_ids.push_back(7);
                trim_cfg.trigger.ensure().collider_ids.reserve(32);
                trim_cfg.trigger.ensure().collider_ids.push_back(8);

                auto sp_trimmed = intern_system_config(std::move(trim_cfg));
                const bool trimmed_ok =
                    sp_trimmed->emission.bursts.capacity() == sp_trimmed->emission.bursts.size() &&
                    sp_trimmed->main.start_lifetime.max_curve().keys.capacity() ==
                        sp_trimmed->main.start_lifetime.max_curve().keys.size() &&
                    sp_trimmed->main.start_lifetime.max_curve().segs.capacity() ==
                        sp_trimmed->main.start_lifetime.max_curve().segs.size() &&
                    sp_trimmed->texture_sheet.raw()->sprite_ids.capacity() ==
                        sp_trimmed->texture_sheet.raw()->sprite_ids.size() &&
                    sp_trimmed->sub_emitters.raw()->emitters.capacity() ==
                        sp_trimmed->sub_emitters.raw()->emitters.size() &&
                    sp_trimmed->collision.raw()->plane_ids.capacity() ==
                        sp_trimmed->collision.raw()->plane_ids.size() &&
                    sp_trimmed->trigger.raw()->collider_ids.capacity() ==
                        sp_trimmed->trigger.raw()->collider_ids.size();
                expect(trimmed_ok, "intern_system_config() trims excess vector capacities to exact size");
            }
        }

        // 6. Weak-reference expiration and automatic + explicit pruning (no memory leak).
        {
            clear_system_config_cache_for_test();
            {
                SystemConfig c;
                c.main.duration = 17.0f;
                auto sp1 = intern_system_config(SystemConfig(c));
                auto sp2 = intern_system_config(std::move(c));
                expect(sp1.get() == sp2.get() && system_config_cache_stats().live_entries == 1,
                       "intern cache tracks 1 live entry while referenced");
            }
            const SystemConfigCacheStats after_drop = system_config_cache_stats();
            expect(after_drop.live_entries == 0 && after_drop.expired_entries == 1,
                   "weak_ptr entry expires once all referencing ParticleSystems release it");
            prune_system_config_cache();
            const SystemConfigCacheStats after_prune = system_config_cache_stats();
            expect(after_prune.live_entries == 0 && after_prune.expired_entries == 0 && after_prune.bucket_count == 0,
                   "prune_system_config_cache() removes expired entries and empty buckets");

            // Periodic auto-sweep after 256 inserts
            for (int i = 0; i < 260; ++i) {
                SystemConfig c;
                c.main.duration = float(i + 1);
                auto tmp = intern_system_config(std::move(c));
                (void)tmp;
            }
            const SystemConfigCacheStats after_sweep = system_config_cache_stats();
            expect(after_sweep.live_entries == 0 && after_sweep.bucket_count < 16,
                   "periodic sweep automatically reclaims expired weak_ptr buckets every 256 inserts");
        }

        // 7. Kill-switch disables interning cleanly.
        {
            clear_system_config_cache_for_test();
            set_system_config_intern_for_test(0);
            SystemConfig c1;
            c1.main.duration = 12.0f;
            SystemConfig c2 = c1;
            auto sp1 = intern_system_config(std::move(c1));
            auto sp2 = intern_system_config(std::move(c2));
            expect(sp1.get() != sp2.get() && !sp1->interned && !sp2->interned &&
                       system_config_cache_stats().live_entries == 0,
                   "RADICAL_PARTICLES_INTERN_CONFIG=0 disables interning");
            set_system_config_intern_for_test(-1);
            clear_system_config_cache_for_test();
        }

        // 8. Read-only C-heap memory accounting helpers (Animator, ShaderData, Material::PassCaches, Physics2D, cache).
        {
            std::unordered_set<const void*> seen;
            auto* sh = new render::Shader();
            sh->data = std::make_shared<render::ShaderData>();
            sh->data->name = "Test/MemoryAccountingShaderLongNameForHeapAlloc";
            sh->data->keyword_names = {"KEYWORD_ALPHA_LONG_NAME_TEST", "KEYWORD_BETA_LONG_NAME_TEST"};
            sh->data->subshaders.resize(1);
            sh->data->subshaders[0].passes.resize(1);
            HeapBytes sh_bytes;
            render::add_shader_data_memory(sh->data.get(), seen, sh_bytes);
            HeapBytes sh_dup;
            render::add_shader_data_memory(sh->data.get(), seen, sh_dup);
            expect(sh_bytes.cost >= sizeof(render::ShaderData) && sh_bytes.blocks > 0 && sh_dup.cost == 0,
                   "render::add_shader_data_memory() counts ShaderData heap bytes and deduplicates shared pointers");

            auto* mat = new render::Material();
            mat->pass_cache_ = std::make_unique<render::Material::PassCaches>();
            HeapBytes mat_bytes;
            render::add_material_pass_cache_memory(mat, seen, mat_bytes);
            expect(mat_bytes.cost >= sizeof(render::Material::PassCaches),
                   "render::add_material_pass_cache_memory() counts Material::PassCaches heap bytes");

            auto* anim_obj = new Animator();
            anim_obj->behaviour_instances.reserve(4);
            anim_obj->behaviour_instances.push_back({1, 2});
            HeapBytes anim_bytes;
            anim::MemoryStats anim_bd;
            anim::add_animator_memory(anim_obj, seen, anim_bytes, &anim_bd);
            expect(anim_bytes.cost > 0, "anim::add_animator_memory() counts Animator auxiliary allocations");
            (void)anim::pool_memory_bytes();
            (void)render::frame_shader_cache_memory();
            (void)physics2d::world_memory_stats();
            (void)particles::system_config_cache_memory();

            delete anim_obj;
            delete mat;
            delete sh;
        }
    }

    std::printf("%s (%d failure%s)\n", g_failures ? "FAILED" : "ok", g_failures, g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
