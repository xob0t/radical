// Headless tests of the PlayerLoop walk (player/player_loop.h) and the RuntimeInitializeOnLoads.json order
// (player/runtime_init.h), linked against the whole runtime with no managed runtime loaded:
// - the game's systems run between Radical's phases at their places in the tree, in depth-first order;
// - the FixedUpdate subtree runs once per fixed step, and is skipped (what precedes it still runs) with no step;
// - a native system the game removed doesn't stop the walk: its systems run at the next point reached;
// - a tree set mid-frame takes effect at the next frame's start;
// - the systems after EarlyUpdate's last native one run before the fixed-step state, with or without a step;
// - dn2cpp: an exception out of one handler of a multicast UpdateFunction skips the rest of its list, as in .NET;
// - RuntimeInitializeOnLoads.json: load types 4, 2, 3, 1, 0; Unity's classes before the game's in each; unknown keys
//   and malformed files.
#include <cstdio>
#include <string>
#include <vector>

#include "player/player_loop.h"
#include "player/runtime_init.h"
#include "scripting/managed.h"
#include "test_runner.h"

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

void expect_eq(const std::string& got, const std::string& want, const char* what) {
    expect(got == want, what);
    if (got != want) std::printf("  got:  %s\n  want: %s\n", got.c_str(), want.c_str());
}

std::string g_trace;
std::vector<std::string> g_names;

void on_run(size_t index) { g_trace += g_names[index] + " "; }
void mark(const char* m) { g_trace += std::string("[") + m + "] "; }

using radical::player_loop::Native;
using radical::player_loop::TestSystem;
namespace pl = radical::player_loop;

// A tree from rows of (depth, name): "u..." is a managed system, "Group" a top-level system, anything else a native
// system of the group above it. descendants are computed from the depths.
std::vector<TestSystem> tree(const std::vector<std::pair<int, const char*>>& rows) {
    std::vector<TestSystem> out(rows.size());
    g_names.assign(rows.size(), "");
    const char* group = nullptr;
    for (size_t i = 0; i < rows.size(); i++) {
        const int depth = rows[i].first;
        const char* name = rows[i].second;
        g_names[i] = name;
        TestSystem& t = out[i];
        size_t j = i + 1;
        while (j < rows.size() && rows[j].first > depth) j++;
        t.descendants = int32_t(j - i - 1);
        if (name[0] == 'u') {
            t.managed = true;
        } else if (depth == 1) {
            group = name;
            t.group = name;
            t.fixed_group = std::string(name) == "FixedUpdate";
        } else if (depth >= 2) {
            t.group = group;
            t.system = name;
        }
    }
    return out;
}

// One frame in the order player.cpp drives it, with `steps` fixed steps; markers for Radical's phases.
void frame(int steps) {
    pl::begin_frame("frame");
    pl::run_to(Native::WaitForLastPresentationAndUpdateTime);
    mark("time");
    pl::run_to(Native::UpdateInputManager);
    mark("input");
    pl::run_to(Native::ScriptRunDelayedStartupFrame);
    mark("start");
    pl::enter_fixed_update();
    mark("fixedstate");  // Time reads fixed-step values from here until the steps end
    for (int s = 0; s < steps; s++) {
        pl::begin_fixed_step();
        pl::run_to(Native::ScriptRunBehaviourFixedUpdate);
        mark("fixed");
        pl::run_to(Native::ScriptRunDelayedFixedFrameRate);
        mark("fixedcoro");
        pl::end_fixed_step();
    }
    pl::end_fixed_steps();
    pl::run_to(Native::ScriptRunBehaviourUpdate);
    mark("update");
    pl::run_to(Native::ScriptRunDelayedDynamicFrameRate);
    mark("coro");
    pl::run_to(Native::ScriptRunDelayedTasks);
    pl::run_to(Native::DirectorUpdate);
    pl::run_to(Native::DirectorUpdateAnimationBegin);
    pl::run_to(Native::ScriptRunBehaviourLateUpdate);
    mark("late");
    pl::run_to(Native::FinishFrameRendering);
    mark("render");
    pl::run_to(Native::TriggerEndOfFrameCallbacks);
    pl::end_frame();
    mark("end");
}

const std::vector<std::pair<int, const char*>> kTree = {
    {0, "root"},
    {1, "TimeUpdate"},
    {2, "uTimeFirst"},
    {2, "WaitForLastPresentationAndUpdateTime"},
    {2, "uTimeLast"},
    {1, "EarlyUpdate"},
    {2, "UpdateInputManager"},
    {2, "ScriptRunDelayedStartupFrame"},
    {2, "uEarlyLast"},
    {1, "FixedUpdate"},
    {2, "uFixedFirst"},
    {2, "ScriptRunBehaviourFixedUpdate"},
    {2, "uFixedMid"},
    {3, "uFixedNested"},
    {2, "ScriptRunDelayedFixedFrameRate"},
    {2, "uFixedLast"},
    {1, "PreUpdate"},
    {2, "uPre"},
    {1, "Update"},
    {2, "uUpdateFirst"},
    {2, "ScriptRunBehaviourUpdate"},
    {2, "ScriptRunDelayedDynamicFrameRate"},
    {2, "uAfterCoro"},
    {2, "ScriptRunDelayedTasks"},
    {2, "DirectorUpdate"},
    {1, "PreLateUpdate"},
    {2, "DirectorUpdateAnimationBegin"},
    {2, "uBeforeParticles"},
    {2, "ParticleSystemBeginUpdateAll"},
    {2, "ScriptRunBehaviourLateUpdate"},
    {1, "PostLateUpdate"},
    {2, "uPostFirst"},
    {2, "FinishFrameRendering"},
    {2, "TriggerEndOfFrameCallbacks"},
    {2, "uPostLast"},
    {1, "uTopLevelLast"},
};

}  // namespace

RADICAL_TEST_MAIN() {
    // 1. Two fixed steps: the FixedUpdate subtree twice, every other system once, each at its place.
    pl::set_tree_for_test(tree(kTree), on_run);
    g_trace.clear();
    frame(2);
    expect_eq(g_trace,
              "uTimeFirst [time] uTimeLast [input] [start] "
              "uEarlyLast [fixedstate] uFixedFirst [fixed] uFixedMid uFixedNested [fixedcoro] uFixedLast "
              "uFixedFirst [fixed] uFixedMid uFixedNested [fixedcoro] uFixedLast "
              "uPre uUpdateFirst [update] [coro] uAfterCoro uBeforeParticles [late] uPostFirst [render] "
              "uPostLast uTopLevelLast [end] ",
              "systems run at their places; the FixedUpdate subtree once per step; EarlyUpdate's last before the "
              "fixed-step state");

    // 2. No fixed step: the subtree is skipped, what comes before it still runs.
    g_trace.clear();
    frame(0);
    expect_eq(g_trace,
              "uTimeFirst [time] uTimeLast [input] [start] "
              "uEarlyLast [fixedstate] uPre uUpdateFirst [update] [coro] uAfterCoro uBeforeParticles [late] "
              "uPostFirst [render] "
              "uPostLast uTopLevelLast [end] ",
              "no fixed step: the FixedUpdate subtree is skipped");

    // 3. A tree set mid-frame waits for the next frame; one without Update.ScriptRunBehaviourUpdate runs that
    //    system's neighbours at the next point reached.
    {
        std::vector<std::pair<int, const char*>> rows;
        for (const auto& r : kTree)
            if (std::string(r.second) != "ScriptRunBehaviourUpdate") rows.push_back(r);
        pl::begin_frame("frame");
        std::vector<std::string> kept = g_names;
        auto t = tree(rows);
        std::vector<std::string> new_names = g_names;
        g_names = kept;  // the frame in flight still runs the old tree
        pl::set_tree_for_test(t, on_run);
        g_trace.clear();
        pl::run_to(Native::ScriptRunBehaviourUpdate);
        pl::end_frame();
        expect(g_trace.find("uUpdateFirst") != std::string::npos && g_trace.find("uTopLevelLast") != std::string::npos,
               "a tree set mid-frame leaves the frame in flight alone");
        g_names = new_names;
        g_trace.clear();
        frame(1);
        expect_eq(g_trace,
                  "uTimeFirst [time] uTimeLast [input] [start] "
                  "uEarlyLast [fixedstate] uFixedFirst [fixed] uFixedMid uFixedNested [fixedcoro] uFixedLast "
                  "[update] uPre uUpdateFirst [coro] uAfterCoro uBeforeParticles [late] uPostFirst [render] "
                  "uPostLast uTopLevelLast [end] ",
                  "a removed native system: its neighbours run at the next point reached");
    }

    // 4. A multicast UpdateFunction on dn2cpp (fake delegates: header, target, method, prev): the list runs oldest
    //    first, and an exception out of one handler skips the handlers after it.
    {
        struct FakeDelegate {
            void* header[2];
            void* target;
            void* method;
            void* prev;
        };
        static std::string calls;
        void (*first)(void*) = [](void*) { calls += "a "; };
        void (*throws)(void*) = [](void*) {
            calls += "b ";
            throw 1;
        };
        void (*last)(void*) = [](void*) { calls += "c "; };
        FakeDelegate a{{}, nullptr, reinterpret_cast<void*>(first), nullptr};
        FakeDelegate b{{}, nullptr, reinterpret_cast<void*>(throws), &a};
        FakeDelegate c{{}, nullptr, reinterpret_cast<void*>(last), &b};
        calls.clear();
        const bool ok = pl::call_dn2cpp_delegate_for_test(&c, sizeof(FakeDelegate::header));
        expect(!ok, "dn2cpp multicast: the exception is reported");
        expect_eq(calls, "a b ", "dn2cpp multicast: an exception skips the rest of the invocation list");
        FakeDelegate b2{{}, nullptr, reinterpret_cast<void*>(first), &a};
        FakeDelegate c2{{}, nullptr, reinterpret_cast<void*>(last), &b2};
        calls.clear();
        expect(pl::call_dn2cpp_delegate_for_test(&c2, sizeof(FakeDelegate::header)) && calls == "a a c ",
               "dn2cpp multicast: every handler runs, oldest first");

        // 4b. >16-entry vector fallback pins the head delegate with a GC handle across the entire dispatch
        //     and releases it via RAII on both normal exit and exception.
        {
            struct PinTracker {
                int new_calls = 0;
                int free_calls = 0;
                int active = 0;
                Il2CppObject* pinned_obj = nullptr;
                Il2CppGCHandle last_handle = nullptr;
                bool all_saw_pin = true;
                std::vector<size_t> order;
            };
            static PinTracker pt;
            pt = {};

            auto prev_new = il2cpp::il2cpp_gchandle_new;
            auto prev_free = il2cpp::il2cpp_gchandle_free;
            struct GcHookGuard {
                decltype(il2cpp::il2cpp_gchandle_new) orig_new;
                decltype(il2cpp::il2cpp_gchandle_free) orig_free;
                ~GcHookGuard() {
                    il2cpp::il2cpp_gchandle_new = orig_new;
                    il2cpp::il2cpp_gchandle_free = orig_free;
                }
            } gc_guard{prev_new, prev_free};

            il2cpp::il2cpp_gchandle_new = [](Il2CppObject* obj, bool /*pinned*/) -> Il2CppGCHandle {
                pt.new_calls++;
                pt.active++;
                pt.pinned_obj = obj;
                pt.last_handle = reinterpret_cast<Il2CppGCHandle>(uintptr_t(0x1000 + pt.new_calls));
                return pt.last_handle;
            };
            il2cpp::il2cpp_gchandle_free = [](Il2CppGCHandle h) {
                if (h == pt.last_handle) {
                    pt.free_calls++;
                    pt.active--;
                }
            };

            constexpr size_t kChainLen = 20;
            std::vector<FakeDelegate> chain(kChainLen);
            void (*record_pinned)(void*) = [](void* target) {
                if (pt.active != 1) pt.all_saw_pin = false;
                pt.order.push_back(reinterpret_cast<uintptr_t>(target));
            };
            for (size_t i = 0; i < kChainLen; ++i) {
                chain[i] = {{},
                            reinterpret_cast<void*>(uintptr_t(i)),
                            reinterpret_cast<void*>(record_pinned),
                            i > 0 ? &chain[i - 1] : nullptr};
            }
            const bool ok_all = pl::call_dn2cpp_delegate_for_test(&chain.back(), sizeof(FakeDelegate::header));
            bool order_ok = pt.order.size() == kChainLen;
            for (size_t i = 0; order_ok && i < kChainLen; ++i) order_ok = (pt.order[i] == i);
            expect(ok_all && order_ok && pt.all_saw_pin && pt.new_calls == 1 && pt.free_calls == 1 &&
                       pt.active == 0 && pt.pinned_obj == reinterpret_cast<Il2CppObject*>(&chain.back()),
                   "dn2cpp multicast >16 entries: GC handle pins head across full dispatch and frees on return");

            // Exception mid-dispatch must still release the GC handle via RAII.
            pt = {};
            void (*throw_mid)(void*) = [](void* target) {
                if (pt.active != 1) pt.all_saw_pin = false;
                pt.order.push_back(reinterpret_cast<uintptr_t>(target));
                throw 1;
            };
            chain[10].method = reinterpret_cast<void*>(throw_mid);
            const bool ok_throw = pl::call_dn2cpp_delegate_for_test(&chain.back(), sizeof(FakeDelegate::header));
            expect(!ok_throw && pt.order.size() == 11 && pt.all_saw_pin && pt.new_calls == 1 &&
                       pt.free_calls == 1 && pt.active == 0,
                   "dn2cpp multicast >16 entries: GC handle pin is released via RAII when a handler throws");
        }

        // 4c. Valid acyclic chain >1024 listeners (1100) runs all 1100 in oldest-first order without truncation.
        {
            static std::vector<size_t> long_order;
            long_order.clear();
            constexpr size_t kLongLen = 1100;
            std::vector<FakeDelegate> chain(kLongLen);
            void (*rec)(void*) = [](void* target) { long_order.push_back(reinterpret_cast<uintptr_t>(target)); };
            for (size_t i = 0; i < kLongLen; ++i) {
                chain[i] = {{},
                            reinterpret_cast<void*>(uintptr_t(i)),
                            reinterpret_cast<void*>(rec),
                            i > 0 ? &chain[i - 1] : nullptr};
            }
            const bool ok_long = pl::call_dn2cpp_delegate_for_test(&chain.back(), sizeof(FakeDelegate::header));
            bool seq_ok = long_order.size() == kLongLen;
            for (size_t i = 0; seq_ok && i < kLongLen; ++i) seq_ok = (long_order[i] == i);
            expect(ok_long && seq_ok, "dn2cpp multicast: >1024-node acyclic chain (1100) invokes all oldest-first");
        }

        // 4d. Corrupt cycles (self-cycle, 2-node cycle, lollipop cycle) terminate cleanly, visiting each node once.
        {
            static std::string cyc_calls;
            void (*emit)(void*) = [](void* target) {
                cyc_calls += static_cast<const char*>(target);
                cyc_calls += ' ';
            };

            // Self-cycle: A -> A
            FakeDelegate self_node{{}, const_cast<char*>("A"), reinterpret_cast<void*>(emit), nullptr};
            self_node.prev = &self_node;
            cyc_calls.clear();
            expect(pl::call_dn2cpp_delegate_for_test(&self_node, sizeof(FakeDelegate::header)) && cyc_calls == "A ",
                   "dn2cpp multicast: self-cycle terminates and invokes node once");

            // 2-node cycle: B -> A -> B
            FakeDelegate n_a{{}, const_cast<char*>("A"), reinterpret_cast<void*>(emit), nullptr};
            FakeDelegate n_b{{}, const_cast<char*>("B"), reinterpret_cast<void*>(emit), &n_a};
            n_a.prev = &n_b;
            cyc_calls.clear();
            expect(pl::call_dn2cpp_delegate_for_test(&n_b, sizeof(FakeDelegate::header)) && cyc_calls == "A B ",
                   "dn2cpp multicast: 2-node cycle terminates and invokes each node once");

            // Lollipop cycle: D -> C -> B -> A -> B
            FakeDelegate l_a{{}, const_cast<char*>("A"), reinterpret_cast<void*>(emit), nullptr};
            FakeDelegate l_b{{}, const_cast<char*>("B"), reinterpret_cast<void*>(emit), &l_a};
            l_a.prev = &l_b;
            FakeDelegate l_c{{}, const_cast<char*>("C"), reinterpret_cast<void*>(emit), &l_b};
            FakeDelegate l_d{{}, const_cast<char*>("D"), reinterpret_cast<void*>(emit), &l_c};
            cyc_calls.clear();
            expect(pl::call_dn2cpp_delegate_for_test(&l_d, sizeof(FakeDelegate::header)) && cyc_calls == "A B C D ",
                   "dn2cpp multicast: lollipop cycle terminates and invokes every unique node once");
        }
    }

    // 5. RuntimeInitializeOnLoads.json order.
    {
        const std::string json = R"({"root":[
            {"assemblyName":"Game","nameSpace":"","className":"A","methodName":"After","loadTypes":0,"isUnityClass":false},
            {"assemblyName":"Game","nameSpace":"N","className":"B","methodName":"Before","loadTypes":1,"isUnityClass":false},
            {"assemblyName":"Unity.X","nameSpace":"U","className":"C","methodName":"Asm","loadTypes":2,"isUnityClass":true},
            {"assemblyName":"Game","nameSpace":"","className":"D","methodName":"Asm","loadTypes":2,"isUnityClass":false,"extra":[1,{"x":null}]},
            {"assemblyName":"Unity.X","nameSpace":"U","className":"E","methodName":"Asm2","loadTypes":2,"isUnityClass":true},
            {"assemblyName":"Game","nameSpace":"","className":"F","methodName":"Splash","loadTypes":3,"isUnityClass":false},
            {"assemblyName":"Game","nameSpace":"","className":"GA","methodName":"Sub","loadTypes":4,"isUnityClass":false}
        ],"other":"x"})";
        std::string out;
        const bool ok = radical::runtime_init::parse_for_test(json, &out);
        expect(ok, "RuntimeInitializeOnLoads.json parses");
        expect_eq(out,
                  "4 0 Game  GA Sub\n"
                  "2 1 Unity.X U C Asm\n"
                  "2 1 Unity.X U E Asm2\n"
                  "2 0 Game  D Asm\n"
                  "3 0 Game  F Splash\n"
                  "1 0 Game N B Before\n"
                  "0 0 Game  A After\n",
                  "load types 4, 2, 3, 1, 0; Unity's classes first within one");
        expect(radical::runtime_init::parse_for_test(R"({"root":[]})", &out) && out.empty(), "an empty list");
        expect(!radical::runtime_init::parse_for_test(R"({"root":[{"assemblyName":"A",}]})", &out),
               "malformed JSON is refused");
        expect(!radical::runtime_init::parse_for_test(R"({"root":[)", &out), "truncated JSON is refused");
    }

    // 6. managed::set_out_string and utf16_to_utf8 round-trips (empty, ASCII, multi-byte UTF-8, surrogate pairs).
    {
        auto roundtrip = [](std::string_view s) {
            radical::managed::ManagedSpanWrapper span{};
            radical::managed::set_out_string(&span, s);
            const std::string got = radical::managed::to_utf8(&span);
            const bool empty_sentinel = s.empty() ? (span.begin != nullptr && span.length == 0) : (span.begin != nullptr && span.length > 0);
            if (span.length > 0) radical::managed::bindings_free(span.begin);
            return empty_sentinel && got == s;
        };
        expect(roundtrip(""), "set_out_string empty string sentinel");
        expect(roundtrip("Player_Idle_01"), "set_out_string/to_utf8 ASCII round-trip");
        expect(roundtrip("caf\xC3\xA9-\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E"), "set_out_string/to_utf8 BMP UTF-8 round-trip");
        expect(roundtrip("hit\xF0\x9F\x94\xA5" "end"), "set_out_string/to_utf8 surrogate-pair round-trip");
    }

    std::printf("%s\n", g_failures ? "FAILED" : "ALL PASSED");
    return g_failures ? 1 : 0;
}
