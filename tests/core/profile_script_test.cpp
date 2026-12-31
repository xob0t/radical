// Tests per-MonoBehaviour-class script profiling under RADICAL_PROFILE:
//   - off by default (script_counter returns null and allocates nothing)
//   - class-identity + message keying and assembly-qualified counter names
//   - main-thread-only guard before touching the lazy cache
//   - documented scope limitation: direct calls / SendMessage / coroutine initial MoveNext
//     inside a dispatched Update stay attributed to the caller
//   - nested icall attribution (total_ns vs self_ns) and profile::log / write_tsv output
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

#include "core/log.h"
#include "core/profile.h"
#include "test_env.h"
#include "test_runner.h"

using namespace radical;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

void spin_work() {
    volatile uint64_t acc = 0;
    for (int i = 0; i < 20000; i++) acc += uint64_t(i);
    (void)acc;
}

}  // namespace

RADICAL_TEST_MAIN() {
    // Distinct synthetic class identities representing two assemblies defining the same class name.
    int cls_enemy_main = 0;
    int cls_enemy_plugin = 0;
    int cls_camera = 0;
    int cls_mover = 0;
    int cls_direct_callee = 0;

    // 1. Off by default: profiling disabled, script_counter returns null and allocates nothing.
    test::set_env("RADICAL_PROFILE", "");
    profile::set_main_thread();
    expect(!profile::enabled(), "profiling disabled when RADICAL_PROFILE is unset");
    expect(profile::script_counter(&cls_enemy_main, "Assembly-CSharp.dll", "Game.EnemyAI", "Update") == nullptr,
           "script_counter returns null when profiling is off");

    // 2. Enable RADICAL_PROFILE=1 and re-latch on main thread.
    test::set_env("RADICAL_PROFILE", "1");
    test::set_env("RADICAL_PROFILE_SCRIPTS", "0");
    profile::set_main_thread();
    expect(profile::enabled() && !profile::scripts_timed(), "RADICAL_PROFILE_SCRIPTS=0 disables per-script timing");
    expect(profile::script_counter(&cls_enemy_main, "Assembly-CSharp.dll", "Game.EnemyAI", "Update") == nullptr,
           "script_counter returns null when RADICAL_PROFILE_SCRIPTS=0");

    test::set_env("RADICAL_PROFILE_SCRIPTS", "");
    profile::set_main_thread();
    expect(profile::enabled() && profile::scripts_timed(), "profiling enabled with script timing by default");
    expect(profile::script_counter(nullptr, "Assembly-CSharp.dll", "Game.EnemyAI", "Update") == nullptr,
           "null class_key returns null");

    // 3. Main-thread enforcement: worker thread must get null without touching the lazy cache.
    profile::Counter* worker_result = reinterpret_cast<profile::Counter*>(uintptr_t(1));
    std::thread worker([&]() {
        worker_result = profile::script_counter(&cls_enemy_main, "Assembly-CSharp.dll", "Game.EnemyAI", "Update");
    });
    worker.join();
    expect(worker_result == nullptr, "script_counter enforces main-thread only");

    log_open("profile_script_test.log");

    // 4. Class identity + assembly qualification: same class name in two assemblies -> distinct counters.
    profile::Counter* c_upd_main =
        profile::script_counter(&cls_enemy_main, "Assembly-CSharp.dll", "Game.EnemyAI", "Update");
    profile::Counter* c_upd_main2 =
        profile::script_counter(&cls_enemy_main, "Assembly-CSharp.dll", "Game.EnemyAI", "Update");
    profile::Counter* c_upd_plugin =
        profile::script_counter(&cls_enemy_plugin, "Plugin.AI.dll", "Game.EnemyAI", "Update");
    profile::Counter* c_late =
        profile::script_counter(&cls_camera, "Assembly-CSharp.dll", "Game.CameraRig", "LateUpdate");
    profile::Counter* c_fixed =
        profile::script_counter(&cls_mover, "Assembly-CSharp.dll", "Game.PhysicsMover", "FixedUpdate");
    profile::Counter* c_callee =
        profile::script_counter(&cls_direct_callee, "Assembly-CSharp.dll", "Game.HelperB", "Update");

    expect(c_upd_main != nullptr && c_upd_main == c_upd_main2, "script_counter caches per (class_key, message)");
    expect(c_upd_plugin != nullptr && c_upd_plugin != c_upd_main,
           "same class name in different assemblies gets distinct counters");
    expect(std::strcmp(c_upd_main->name, "script: [Assembly-CSharp] Game.EnemyAI.Update") == 0,
           "counter name qualifies assembly and strips .dll");
    expect(std::strcmp(c_upd_plugin->name, "script: [Plugin.AI] Game.EnemyAI.Update") == 0,
           "second assembly counter name qualifies Plugin.AI");
    expect(std::strcmp(c_late->name, "script: [Assembly-CSharp] Game.CameraRig.LateUpdate") == 0,
           "LateUpdate counter has assembly-qualified script: prefix");
    expect(std::strcmp(c_fixed->name, "script: [Assembly-CSharp] Game.PhysicsMover.FixedUpdate") == 0,
           "FixedUpdate counter has assembly-qualified script: prefix");

    profile::Counter* c_dispatch = profile::counter("player: Update dispatch");
    profile::Counter* c_icall = profile::counter("UnityEngine.Transform::get_position_Injected");

    // 5. Simulate dispatched Update/LateUpdate/FixedUpdate plus a direct B.Update / SendMessage / coroutine
    // initial MoveNext invoked from inside EnemyAI.Update (attributed to caller, not HelperB.Update).
    auto direct_helper_b_update = []() { spin_work(); };

    profile::frame_begin();
    {
        profile::Scope dispatch(c_dispatch);
        for (int i = 0; i < 5; i++) {
            profile::Scope sc(c_upd_main);
            spin_work();
            direct_helper_b_update();  // direct call / SendMessage / coroutine first MoveNext: not separately timed
            {
                profile::Scope ic(c_icall);
                spin_work();
            }
        }
        {
            profile::Scope sc(c_upd_plugin);
            spin_work();
        }
        {
            profile::Scope sc(c_late);
            spin_work();
        }
    }
    {
        profile::Scope sc(c_fixed);
        spin_work();
    }
    profile::frame_end(1, 1.0);

    expect(c_upd_main->calls.load() == 5, "Assembly-CSharp EnemyAI.Update recorded 5 calls");
    expect(c_upd_plugin->calls.load() == 1, "Plugin.AI EnemyAI.Update recorded 1 separate call");
    expect(c_callee->calls.load() == 0 && c_callee->total_ns.load() == 0,
           "direct call inside dispatched Update stays attributed to caller (0 calls on callee counter)");
    expect(c_late->calls.load() == 1, "LateUpdate script counter recorded 1 call");
    expect(c_fixed->calls.load() == 1, "FixedUpdate script counter recorded 1 call");
    expect(c_icall->calls.load() == 5, "nested icall counter recorded 5 calls");
    expect(c_upd_main->total_ns.load() >= c_upd_main->self_ns.load(), "script total_ns >= self_ns");
    expect(c_upd_main->total_ns.load() >= c_icall->total_ns.load(), "script total_ns includes nested icalls");
    expect(c_dispatch->total_ns.load() >= c_upd_main->total_ns.load() + c_upd_plugin->total_ns.load() +
                                              c_late->total_ns.load(),
           "dispatch total_ns covers nested scripts");

    profile::log("test end");
    log_flush();

    expect(profile::write_tsv("profile_script_test.tsv"), "profile::write_tsv succeeds");

    {
        std::ifstream log_in("profile_script_test.log");
        std::stringstream buf;
        buf << log_in.rdbuf();
        const std::string text = buf.str();
        expect(text.find("script counters, top") != std::string::npos, "profile::log prints script summary section");
        expect(text.find("[Assembly-CSharp] Game.EnemyAI.Update") != std::string::npos,
               "profile::log lists [Assembly-CSharp] Game.EnemyAI.Update");
        expect(text.find("[Plugin.AI] Game.EnemyAI.Update") != std::string::npos,
               "profile::log lists [Plugin.AI] Game.EnemyAI.Update");
        expect(text.find("[Assembly-CSharp] Game.CameraRig.LateUpdate") != std::string::npos,
               "profile::log lists Game.CameraRig.LateUpdate");
        expect(text.find("[Assembly-CSharp] Game.PhysicsMover.FixedUpdate") != std::string::npos,
               "profile::log lists Game.PhysicsMover.FixedUpdate");
    }

    {
        std::ifstream tsv_in("profile_script_test.tsv");
        std::stringstream buf;
        buf << tsv_in.rdbuf();
        const std::string text = buf.str();
        expect(text.find("script: [Assembly-CSharp] Game.EnemyAI.Update\t5\t") != std::string::npos,
               "TSV records Assembly-CSharp EnemyAI.Update calls");
        expect(text.find("script: [Plugin.AI] Game.EnemyAI.Update\t1\t") != std::string::npos,
               "TSV records Plugin.AI EnemyAI.Update calls");
        expect(text.find("script: [Assembly-CSharp] Game.CameraRig.LateUpdate\t1\t") != std::string::npos,
               "TSV records LateUpdate script calls");
        expect(text.find("script: [Assembly-CSharp] Game.PhysicsMover.FixedUpdate\t1\t") != std::string::npos,
               "TSV records FixedUpdate script calls");
    }

    return g_failures ? 1 : 0;
}
