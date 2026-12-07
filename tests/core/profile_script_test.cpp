// Verifies per-MonoBehaviour-class profile counters (report::message_profile_counter + profile::Scope nesting
// + profile::log script breakdown + profile::write_tsv), and that profiling stays off/no-op when disabled.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

#include "test_env.h"
#include "core/log.h"
#include "core/profile.h"
#include "player/report.h"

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

int main() {
    // 1. Off by default: profiling disabled, scopes record nothing.
    test::set_env("RADICAL_PROFILE", "");
    profile::set_main_thread();
    expect(!profile::enabled(), "profiling disabled when RADICAL_PROFILE is unset");
    expect(report::message_profile_counter(nullptr) == nullptr, "null slot returns null counter");

    // 2. Enable RADICAL_PROFILE=1 and re-latch on main thread.
    test::set_env("RADICAL_PROFILE", "1");
    profile::set_main_thread();
    expect(profile::enabled(), "profiling enabled when RADICAL_PROFILE=1");

    log_open("profile_script_test.log");

    report::MessageSlot* upd_slot = report::message_slot("Game.EnemyAI.Update");
    report::MessageSlot* late_slot = report::message_slot("Game.CameraRig.LateUpdate");
    report::MessageSlot* fixed_slot = report::message_slot("Game.PhysicsMover.FixedUpdate");

    profile::Counter* c_upd = report::message_profile_counter(upd_slot);
    profile::Counter* c_upd2 = report::message_profile_counter(upd_slot);
    profile::Counter* c_late = report::message_profile_counter(late_slot);
    profile::Counter* c_fixed = report::message_profile_counter(fixed_slot);

    expect(c_upd != nullptr && c_upd == c_upd2, "message_profile_counter caches pointer per MessageSlot");
    expect(std::strcmp(c_upd->name, "script: Game.EnemyAI.Update") == 0, "Update counter has script: prefix");
    expect(std::strcmp(c_late->name, "script: Game.CameraRig.LateUpdate") == 0, "LateUpdate counter has script: prefix");
    expect(std::strcmp(c_fixed->name, "script: Game.PhysicsMover.FixedUpdate") == 0,
           "FixedUpdate counter has script: prefix");

    profile::Counter* c_dispatch = profile::counter("player: Update dispatch");
    profile::Counter* c_icall = profile::counter("UnityEngine.Transform::get_position_Injected");

    profile::frame_begin();
    {
        profile::Scope dispatch(c_dispatch);
        for (int i = 0; i < 5; i++) {
            profile::Scope sc(c_upd);
            spin_work();
            {
                profile::Scope ic(c_icall);
                spin_work();
            }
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

    expect(c_upd->calls.load() == 5, "Update script counter recorded 5 calls");
    expect(c_late->calls.load() == 1, "LateUpdate script counter recorded 1 call");
    expect(c_fixed->calls.load() == 1, "FixedUpdate script counter recorded 1 call");
    expect(c_icall->calls.load() == 5, "nested icall counter recorded 5 calls");
    expect(c_upd->total_ns.load() >= c_upd->self_ns.load(), "script total_ns >= self_ns");
    expect(c_upd->total_ns.load() >= c_icall->total_ns.load(), "script total_ns includes nested icalls");
    expect(c_dispatch->total_ns.load() >= c_upd->total_ns.load() + c_late->total_ns.load(),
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
        expect(text.find("Game.EnemyAI.Update") != std::string::npos, "profile::log lists Game.EnemyAI.Update");
        expect(text.find("Game.CameraRig.LateUpdate") != std::string::npos, "profile::log lists Game.CameraRig.LateUpdate");
        expect(text.find("Game.PhysicsMover.FixedUpdate") != std::string::npos,
               "profile::log lists Game.PhysicsMover.FixedUpdate");
    }

    {
        std::ifstream tsv_in("profile_script_test.tsv");
        std::stringstream buf;
        buf << tsv_in.rdbuf();
        const std::string text = buf.str();
        expect(text.find("script: Game.EnemyAI.Update\t5\t") != std::string::npos, "TSV records Update script calls");
        expect(text.find("script: Game.CameraRig.LateUpdate\t1\t") != std::string::npos,
               "TSV records LateUpdate script calls");
        expect(text.find("script: Game.PhysicsMover.FixedUpdate\t1\t") != std::string::npos,
               "TSV records FixedUpdate script calls");
    }

    return g_failures ? 1 : 0;
}
