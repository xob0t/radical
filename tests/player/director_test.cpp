// Headless tests of a PlayableDirector's PlayableGraph as scripts reach it (player/player.h, bindings/playables.cpp),
// linked against the whole runtime with no managed runtime loaded:
// - the graph handle is valid from Play() or RebuildGraph until Stop(); a new graph gets a new version (old handles go
//   invalid) and root speed 1, a paused graph keeps its speed, RebuildGraph before the first Play makes a valid graph
//   and leaves playback stopped, Resume doesn't bring a stopped graph back, a destroyed director's graph is invalid;
// - Stop, RebuildGraph and destroying the director run the outgoing graph's ActivationTrack post-playback actions;
// - the root's speed scales the time step, its Pause holds it, a negative speed stops at 0 in Hold and None and wraps
//   in Loop;
// - the playables icalls: GetRootPlayable / GetGraph, speed, time, duration, play state, IsDone, Evaluate(dt) (how a
//   Manual director moves), counts, and reads on a stopped graph.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <vector>

#include "core/object.h"
#include "player/director.h"
#include "player/player.h"
#include "player/player_internal.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "test_runner.h"

namespace {

using namespace radical;

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

// UnityEngine.Playables.PlayableGraph / PlayableHandle.
struct Handle {
    intptr_t handle = 0;
    uint32_t version = 0;
};

template <class F>
F icall(const char* name) {
    void* fn = icalls::registered_for_test(name);
    if (!fn) std::printf("FAIL: no icall %s\n", name), g_failures++;
    return reinterpret_cast<F>(fn);
}

GameObject* new_game_object(bool active = true) {
    auto* go = new GameObject();
    go->add_component(new Transform());
    go->set_active_self(active);
    return go;
}

// A director whose tracks stand for a parsed TimelineAsset of `duration` seconds.
PlayableDirector* new_director(double duration, GameObject* owner = nullptr) {
    auto* pd = new PlayableDirector();
    if (owner) owner->add_component(pd);
    pd->tracks_parsed = true;
    pd->duration = duration;
    return pd;
}

PlayableDirector::ActivationTrackState track(GameObject* target, int32_t post, double start, double end) {
    PlayableDirector::ActivationTrackState t;
    t.target_id = target->instance_id;
    t.post_playback_state = post;  // 0 Active, 1 Inactive, 2 Revert, 3 LeaveAsIs
    t.clips.push_back({start, end});
    return t;
}

bool near(double a, double b) { return a - b < 1e-9 && b - a < 1e-9; }

}  // namespace

RADICAL_TEST_MAIN() {
    // 1. Graph lifetime.
    {
        auto* pd = new_director(2.0);
        expect(player::director_graph(pd).handle == 0, "a director that never played has no graph");
        player::director_play(pd);
        const player::PlayableGraphHandle g1 = player::director_graph(pd);
        expect(g1.handle != 0 && player::director_of_graph(g1) == pd, "Play() makes a graph that resolves to it");
        pd->root_speed = 0.0;  // PlayableHandle.SetSpeed(0) on the root playable
        player::director_pause(pd);
        player::director_play(pd);
        expect(player::director_of_graph(g1) == pd && pd->root_speed == 0.0,
               "Play() after Pause() keeps the graph and its root speed");
        player::director_stop(pd);
        expect(player::director_graph(pd).handle == 0 && !player::director_of_graph(g1),
               "Stop() destroys the graph: the old handle is invalid");
        player::director_resume(pd);
        expect(player::director_graph(pd).handle == 0 && !player::director_of_graph(g1) && pd->play_state == 0,
               "Resume() on a stopped director makes no graph and doesn't play");
        player::director_play(pd);
        const player::PlayableGraphHandle g2 = player::director_graph(pd);
        expect(g2.version != g1.version && !player::director_of_graph(g1) && player::director_of_graph(g2) == pd,
               "a new graph has a new version; the old handle stays invalid");
        expect(pd->root_speed == 1.0, "a new graph's root plays at speed 1");
        pd->root_speed = 0.0;
        player::director_rebuild_graph(pd);
        expect(!player::director_of_graph(g2) && player::director_of_graph(player::director_graph(pd)) == pd &&
                   pd->root_speed == 1.0 && pd->play_state == 1,
               "RebuildGraph replaces the graph (new version, speed 1) and keeps playing");
        player::director_stop(pd);
        player::director_rebuild_graph(pd);
        expect(player::director_of_graph(player::director_graph(pd)) == pd && pd->play_state == 0,
               "RebuildGraph on a stopped director makes a valid graph and leaves it stopped");
        auto* fresh = new_director(2.0);
        player::director_rebuild_graph(fresh);
        expect(player::director_of_graph(player::director_graph(fresh)) == fresh && fresh->play_state == 0,
               "RebuildGraph before the first Play makes a valid graph, playback stopped");
        const int32_t id = pd->instance_id;
        player::director_play(pd);
        const player::PlayableGraphHandle g3 = player::director_graph(pd);
        retire_object(pd);
        expect(!player::director_of_graph(g3) && !find_object(id), "a destroyed director's graph is invalid");
        expect(!player::director_of_graph(player::PlayableGraphHandle{}), "a null handle is invalid");
    }

    // 2. The outgoing graph's post-playback: Stop, RebuildGraph, destroying the director.
    for (int how = 0; how < 3; how++) {
        static const char* const what[] = {"Stop()", "RebuildGraph", "destroying the director"};
        auto* owner = new_game_object();
        auto* to_active = new_game_object(false);
        auto* to_inactive = new_game_object(true);
        auto* to_revert = new_game_object(false);
        auto* leave = new_game_object(false);
        auto* pd = new_director(2.0, owner);
        // Clips over [0, 1): all four are on while it plays.
        pd->activation_tracks = {track(to_active, 0, 0.0, 1.0), track(to_inactive, 1, 0.0, 1.0),
                                 track(to_revert, 2, 0.0, 1.0), track(leave, 3, 0.0, 1.0)};
        player::director_play(pd);
        player::director_evaluate(pd);  // Play() applies nothing itself (its first directors' pass would)
        const bool all_on = to_active->active_self() && to_inactive->active_self() && to_revert->active_self() && leave->active_self();
        if (how == 0) {
            player::director_stop(pd);
            expect(to_active->active_self() && to_inactive->active_self() && to_revert->active_self() && leave->active_self(),
                   "Stop() defers ActivationTrack post-playback until the next director/post-late flush");
            player::flush_director_post_playback();
        }
        else if (how == 1) player::director_rebuild_graph(pd);
        else {
            player::destroy_immediate(pd);
            player::flush_director_post_playback();
        }
        char msg[160];
        std::snprintf(msg, sizeof msg, "%s runs the post-playback: Active on, Inactive off, Revert back, LeaveAsIs on",
                      what[how]);
        expect(all_on && to_active->active_self() && !to_inactive->active_self() && !to_revert->active_self() && leave->active_self(), msg);
    }

    // 3. Time steps: the root's speed and Pause, and a negative speed at either end.
    {
        auto* pd = new_director(2.0);
        pd->wrap_mode = 0;  // Hold
        player::director_play(pd);
        player::director_advance(pd, 0.25);
        expect(near(pd->time, 0.25), "speed 1 moves by dt");
        pd->root_speed = 2.0;
        player::director_advance(pd, 0.25);
        expect(near(pd->time, 0.75), "speed 2 moves by twice dt");
        pd->root_speed = 0.0;
        player::director_advance(pd, 0.25);
        expect(near(pd->time, 0.75), "speed 0 holds the timeline");
        pd->root_speed = 1.0;
        pd->root_paused = true;
        player::director_advance(pd, 0.25);
        expect(near(pd->time, 0.75), "a paused root holds the timeline");
        pd->root_paused = false;
        pd->root_speed = -1.0;
        player::director_advance(pd, 1.0);
        expect(near(pd->time, 0.0) && pd->play_state == 1, "Hold: a negative speed stops at 0, still playing");
        pd->wrap_mode = 2;  // None
        pd->time = 0.5;
        player::director_advance(pd, 1.0);
        expect(near(pd->time, 0.0) && pd->play_state == 1, "None: a negative speed stops at 0, still playing");
        pd->wrap_mode = 1;  // Loop
        pd->time = 0.5;
        player::director_advance(pd, 1.0);
        expect(near(pd->time, 1.5), "Loop: a negative speed wraps to the end");
        pd->root_speed = 1.0;
        player::director_advance(pd, 1.0);
        expect(near(pd->time, 0.5), "Loop: past the end wraps to the start");
        pd->wrap_mode = 0;
        player::director_advance(pd, 5.0);
        expect(near(pd->time, 2.0) && pd->play_state == 1, "Hold: past the end stays at the end");
        pd->wrap_mode = 2;
        pd->time = 1.5;
        player::director_advance(pd, 1.0);
        expect(near(pd->time, 2.0) && pd->play_state == 1,
               "None (no ActivationTrack): past the end shows the end on that update, still playing");
        player::director_advance(pd, 1.0);
        expect(pd->play_state == 0 && player::director_graph(pd).handle == 0, "None: stops on the next update");
    }

    // 4. The icalls scripts reach the graph through.
    {
        using GraphHandleFn = void (*)(intptr_t, Handle*);
        using GraphBool = bool (*)(Handle*);
        using GraphInt = int32_t (*)(Handle*);
        using GraphRoot = void (*)(Handle*, int32_t, Handle*);
        using GraphEval = void (*)(Handle*, float);
        using HandleGraph = void (*)(Handle*, Handle*);
        using HandleDouble = double (*)(Handle*);
        using HandleSetDouble = void (*)(Handle*, double);
        using HandleVoid = void (*)(Handle*);
        auto get_graph = icall<GraphHandleFn>("UnityEngine.Playables.PlayableDirector::GetGraphHandle_Injected(System.IntPtr,UnityEngine.Playables.PlayableGraph&)");
        auto graph_valid = icall<GraphBool>("UnityEngine.Playables.PlayableGraph::IsValid()");
        auto graph_done = icall<GraphBool>("UnityEngine.Playables.PlayableGraph::IsDone()");
        auto graph_count = icall<GraphInt>("UnityEngine.Playables.PlayableGraph::GetPlayableCount()");
        auto graph_root = icall<GraphRoot>("UnityEngine.Playables.PlayableGraph::GetRootPlayableInternal_Injected(UnityEngine.Playables.PlayableGraph&,System.Int32,UnityEngine.Playables.PlayableHandle&)");
        auto graph_eval = icall<GraphEval>("UnityEngine.Playables.PlayableGraph::Evaluate(System.Single)");
        auto root_graph = icall<HandleGraph>("UnityEngine.Playables.PlayableHandle::GetGraph_Injected(UnityEngine.Playables.PlayableHandle&,UnityEngine.Playables.PlayableGraph&)");
        auto root_valid = icall<GraphBool>("UnityEngine.Playables.PlayableHandle::IsValid()");
        auto get_speed = icall<HandleDouble>("UnityEngine.Playables.PlayableHandle::GetSpeed()");
        auto set_speed = icall<HandleSetDouble>("UnityEngine.Playables.PlayableHandle::SetSpeed(System.Double)");
        auto get_time = icall<HandleDouble>("UnityEngine.Playables.PlayableHandle::GetTime()");
        auto set_time = icall<HandleSetDouble>("UnityEngine.Playables.PlayableHandle::SetTime(System.Double)");
        auto get_duration = icall<HandleDouble>("UnityEngine.Playables.PlayableHandle::GetDuration()");
        auto play_state = icall<GraphInt>("UnityEngine.Playables.PlayableHandle::GetPlayState()");
        auto root_pause = icall<HandleVoid>("UnityEngine.Playables.PlayableHandle::Pause()");
        auto root_play = icall<HandleVoid>("UnityEngine.Playables.PlayableHandle::Play()");
        auto root_done = icall<GraphBool>("UnityEngine.Playables.PlayableHandle::IsDone()");
        auto inputs = icall<GraphInt>("UnityEngine.Playables.PlayableHandle::GetInputCount()");
        if (g_failures) return 1;

        auto* pd = new_director(2.0);
        pd->update_mode = 3;  // Manual: only Evaluate moves it
        pd->wrap_mode = 0;
        Handle graph, root, other, back;
        get_graph(reinterpret_cast<intptr_t>(pd), &graph);
        expect(graph.handle == 0 && !graph_valid(&graph), "no graph before Play");
        player::director_play(pd);
        get_graph(reinterpret_cast<intptr_t>(pd), &graph);
        graph_root(&graph, 0, &root);
        graph_root(&graph, 1, &other);
        root_graph(&root, &back);
        expect(graph_valid(&graph) && root_valid(&root) && other.handle == 0, "the graph has one root playable");
        expect(back.handle == graph.handle && back.version == graph.version,
               "the root's GetGraph is the director's graph");
        expect(graph_count(&graph) == 1 && inputs(&root) == 0, "one playable, and no track playables under the root");
        expect(get_speed(&root) == 1.0 && play_state(&root) == 1, "the root plays at speed 1");
        set_speed(&root, 0.5);
        graph_eval(&graph, 1.0f);
        expect(near(get_time(&root), 0.5) && near(pd->time, 0.5), "Evaluate(dt) moves a Manual director by dt * speed");
        root_pause(&root);
        graph_eval(&graph, 1.0f);
        expect(play_state(&root) == 0 && near(get_time(&root), 0.5), "the root's Pause holds it");
        root_play(&root);
        set_time(&root, 1.75);
        expect(near(get_time(&root), 1.75) && near(get_duration(&root), 2.0), "SetTime / GetTime / GetDuration");
        expect(!root_done(&root) && !graph_done(&graph), "not done before the end");
        set_speed(&root, 1.0);
        graph_eval(&graph, 1.0f);
        expect(root_done(&root) && graph_done(&graph) && near(get_time(&root), 2.0), "Hold: done at the end");
        player::director_stop(pd);
        expect(!graph_valid(&graph) && !root_valid(&root) && get_speed(&root) == 0.0,
               "a stopped graph's handles are invalid and read 0");
        player::director_resume(pd);
        expect(!graph_valid(&graph) && !root_valid(&root), "Resume doesn't bring the stopped graph back");
    }

    // 7. A PlayableDirector inside an inactive hierarchy still resets play_state when set_active or set_parent
    //    runs on its inactive subtree (early-out paths preserve main's director reset).
    {
        auto* root = new GameObject();
        auto* root_t = new Transform();
        root->add_component(root_t);
        root->set_active_self(false);

        auto* child = new GameObject();
        auto* child_t = new Transform();
        child->add_component(child_t);
        child->set_active_self(false);
        child_t->set_parent(root_t, false);

        auto* pd = new PlayableDirector();
        pd->play_state = 1;
        pd->graph_active = true;
        pd->started_initial = true;
        child->add_component(pd);

        player::set_active(child, true);  // root is inactive -> activeInHierarchy stays false
        expect(pd->play_state == 0 && !pd->graph_active && !pd->started_initial,
               "set_active early-out under inactive ancestor resets PlayableDirector state");

        auto* other_inactive = new GameObject();
        auto* other_t = new Transform();
        other_inactive->add_component(other_t);
        other_inactive->set_active_self(false);
        pd->play_state = 1;
        pd->graph_active = true;
        pd->started_initial = true;

        player::set_parent(child_t, other_t, false);  // inactive parent -> inactive parent
        expect(pd->play_state == 0 && !pd->graph_active && !pd->started_initial,
               "set_parent early-out between inactive parents resets PlayableDirector state");
    }

    // 8. Mixed PlayableDirector.time and PlayableHandle.SetTime seeks behave deterministically.
    {
        using GraphHandleFn = void (*)(intptr_t, Handle*);
        using GraphRoot = void (*)(Handle*, int32_t, Handle*);
        using GraphEval = void (*)(Handle*, float);
        using HandleSetDouble = void (*)(Handle*, double);
        auto get_graph = icall<GraphHandleFn>(
            "UnityEngine.Playables.PlayableDirector::GetGraphHandle_Injected(System.IntPtr,UnityEngine.Playables.PlayableGraph&)");
        auto graph_root = icall<GraphRoot>(
            "UnityEngine.Playables.PlayableGraph::GetRootPlayableInternal_Injected(UnityEngine.Playables.PlayableGraph&,System.Int32,UnityEngine.Playables.PlayableHandle&)");
        auto graph_eval = icall<GraphEval>("UnityEngine.Playables.PlayableGraph::Evaluate(System.Single)");
        auto root_set_time = icall<HandleSetDouble>("UnityEngine.Playables.PlayableHandle::SetTime(System.Double)");

        auto* pd = new_director(2.0);
        pd->update_mode = 3;
        pd->wrap_mode = 0;
        player::director_play(pd);
        Handle graph, root;
        get_graph(reinterpret_cast<intptr_t>(pd), &graph);
        graph_root(&graph, 0, &root);

        player::director_set_time(pd, 1.0);
        const uint64_t epoch_after_dir_seek = pd->play_epoch;
        root_set_time(&root, 0.5);
        expect(near(pd->time, 0.5) && !pd->time_dirty && pd->play_epoch > epoch_after_dir_seek,
               "PlayableHandle.SetTime clears stale time_dirty from director.time and bumps play_epoch");
        graph_eval(&graph, 0.25f);
        expect(near(pd->time, 0.75), "Evaluate(dt) after PlayableHandle.SetTime advances directly without holding");

        player::director_set_time(pd, 1.0);
        expect(pd->time_dirty, "director_set_time marks time_dirty");
        graph_eval(&graph, 0.25f);
        expect(near(pd->time, 1.0) && !pd->time_dirty, "first advance after director_set_time holds at sought time");
        graph_eval(&graph, 0.25f);
        expect(near(pd->time, 1.25), "second advance after director_set_time moves forward by dt");
        player::director_stop(pd);
    }

    // 9. Non-Manual update_directors: first pass consumes time_dirty once (Play(); time = 0.75;).
    {
        auto* owner = new_game_object();
        auto* target = new_game_object(false);
        auto* pd = new_director(2.0, owner);
        pd->update_mode = 1;  // GameTime
        pd->wrap_mode = 0;    // Hold
        pd->activation_tracks = {track(target, 1, 0.5, 1.5)};

        player::state.delta_time = 0.125f;
        player::director_play(pd);
        player::director_set_time(pd, 0.75);
        player::update_directors("test");
        expect(near(pd->time, 0.75) && !pd->time_dirty && target->active_self(),
               "Play() + time=0.75 before first update_directors evaluates and holds 0.75 on pass 1");
        player::update_directors("test");
        expect(near(pd->time, 0.875) && target->active_self(),
               "pass 2 after Play() + time=0.75 advances by dt instead of holding twice");
        player::director_stop(pd);
        player::flush_director_post_playback();

        // Also check Play() + time >= duration on None with ActivationTrack before first pass.
        auto* owner2 = new_game_object();
        auto* target2 = new_game_object(false);
        auto* pd2 = new_director(2.0, owner2);
        pd2->update_mode = 1;
        pd2->wrap_mode = 2;  // None
        pd2->activation_tracks = {track(target2, 3, 1.5, 2.0)};
        player::director_play(pd2);
        player::director_set_time(pd2, 2.0);
        player::update_directors("test");
        expect(pd2->play_state == 0 && !target2->active_self(),
               "Play() + time=clipEnd on None with ActivationTrack evaluates unclamped on pass 1 and stops");

        // Also check Play() + Evaluate() + time = 0.75 before first pass.
        auto* owner3 = new_game_object();
        auto* target3 = new_game_object(false);
        auto* pd3 = new_director(2.0, owner3);
        pd3->update_mode = 1;
        pd3->wrap_mode = 0;
        pd3->activation_tracks = {track(target3, 1, 0.5, 1.5)};
        player::director_play(pd3);
        player::director_evaluate(pd3);
        player::director_set_time(pd3, 0.75);
        player::update_directors("test");
        expect(near(pd3->time, 0.75) && !pd3->time_dirty && target3->active_self(),
               "Play() + Evaluate() + time=0.75 before first pass evaluates and holds 0.75 once");
        player::update_directors("test");
        expect(near(pd3->time, 0.875), "pass 2 after Play() + Evaluate() + time=0.75 advances by dt");
        player::director_stop(pd3);
        player::flush_director_post_playback();
    }

    // 10. eval_done clears on reverse playback (speed = -1) and wrap-mode switch to Loop/Hold.
    {
        using GetStateFn = int32_t (*)(intptr_t);
        using SetWrapFn = void (*)(intptr_t, int32_t);
        auto get_play_state = icall<GetStateFn>("UnityEngine.Playables.PlayableDirector::GetPlayState_Injected(System.IntPtr)");
        auto set_wrap_mode = icall<SetWrapFn>(
            "UnityEngine.Playables.PlayableDirector::SetWrapMode_Injected(System.IntPtr,UnityEngine.Playables.DirectorWrapMode)");

        auto* owner = new_game_object();
        auto* target = new_game_object(false);
        auto* pd = new_director(2.0, owner);
        pd->update_mode = 1;  // GameTime
        pd->wrap_mode = 2;    // None
        pd->activation_tracks = {track(target, 3, 1.0, 2.0)};

        player::state.delta_time = 0.05f;
        player::director_play(pd);
        player::update_directors("test");  // hold pass

        // 10a. Reverse playback clears eval_done.
        player::director_set_time(pd, 2.0);
        player::director_evaluate(pd);
        const bool paused_after_eval = pd->eval_done && get_play_state(reinterpret_cast<intptr_t>(pd)) == 0;
        pd->root_speed = -1.0;
        player::update_directors("test");
        expect(paused_after_eval && pd->play_state == 1 && !pd->eval_done &&
                   get_play_state(reinterpret_cast<intptr_t>(pd)) == 1 && near(pd->time, 1.95) && target->active_self(),
               "reverse playback after Evaluate() at duration clears eval_done and reports Playing");

        // 10b. Wrap-mode switch to Loop clears eval_done immediately and across update_directors.
        pd->root_speed = 1.0;
        player::director_set_time(pd, 2.0);
        player::director_evaluate(pd);
        const bool paused_before_wrap = pd->eval_done && get_play_state(reinterpret_cast<intptr_t>(pd)) == 0;
        set_wrap_mode(reinterpret_cast<intptr_t>(pd), 1);  // Loop
        const bool playing_after_wrap = !pd->eval_done && get_play_state(reinterpret_cast<intptr_t>(pd)) == 1;
        player::update_directors("test");
        expect(paused_before_wrap && playing_after_wrap && pd->play_state == 1 && !pd->eval_done &&
                   get_play_state(reinterpret_cast<intptr_t>(pd)) == 1 && near(pd->time, 0.05),
               "switching wrap_mode from None to Loop clears eval_done and wraps on update_directors");

        // 10c. Wrap-mode switch to Hold clears eval_done too.
        set_wrap_mode(reinterpret_cast<intptr_t>(pd), 2);  // None
        player::director_set_time(pd, 2.0);
        player::director_evaluate(pd);
        const bool paused_before_hold = pd->eval_done && get_play_state(reinterpret_cast<intptr_t>(pd)) == 0;
        set_wrap_mode(reinterpret_cast<intptr_t>(pd), 0);  // Hold
        player::update_directors("test");
        expect(paused_before_hold && pd->play_state == 1 && !pd->eval_done &&
                   get_play_state(reinterpret_cast<intptr_t>(pd)) == 1 && near(pd->time, 2.0),
               "switching wrap_mode from None to Hold clears eval_done and stays Playing");
        player::director_stop(pd);
        player::flush_director_post_playback();

        // 10d. None without ActivationTrack: reverse playback after Evaluate() at duration moves back instead of stopping.
        auto* owner_no_act = new_game_object();
        auto* pd_no_act = new_director(2.0, owner_no_act);
        pd_no_act->update_mode = 1;
        pd_no_act->wrap_mode = 2;
        player::director_play(pd_no_act);
        player::update_directors("test");  // hold pass
        player::director_set_time(pd_no_act, 2.0);
        player::director_evaluate(pd_no_act);
        const bool end_eval_set = pd_no_act->end_evaluated;
        pd_no_act->root_speed = -1.0;
        player::update_directors("test");
        expect(end_eval_set && pd_no_act->play_state == 1 && !pd_no_act->end_evaluated && near(pd_no_act->time, 1.95),
               "None without ActivationTrack: reverse playback after Evaluate() at duration moves backward instead of stopping");
        player::director_stop(pd_no_act);
    }

    // Graph registration, not scene component storage, determines simultaneous activation order.
    {
        auto* a = new_director(1.0, new_game_object());
        auto* b = new_director(1.0, new_game_object());
        auto* ta = new_game_object(false);
        auto* tb = new_game_object(false);
        a->activation_tracks = {track(ta, 3, 0.0, 1.0)};
        b->activation_tracks = {track(tb, 3, 0.0, 1.0)};
        a->initial_state = b->initial_state = 0;
        player::update_directors("test");  // Cache both before either graph exists.
        player::director_play(b);
        player::director_play(a);
        player::update_directors("test");
        expect(ta->active_self() && tb->active_self() && tb->activation_seq < ta->activation_seq,
               "first update follows graph registration even with a cached director list");
        player::director_stop(a);
        player::director_stop(b);
        player::flush_director_post_playback();
    }

    // 11. Re-entrancy regressions with a minimal fake IL2CPP table:
    //     - Pass 2 auto-stop must not stop a sibling director restarted or sought by an earlier stopped callback;
    //     - Deferred post-playback must not overwrite fresh playback started by an OnDisable callback (cross-director
    //       and single-director multi-track), and must handle destruction cleanly.
    {
        struct FakeMethod {
            const char* name;
            Il2CppClass* klass;
        };
        struct FakeClass {
            const char* name;
            std::vector<FakeMethod> methods;
        };
        struct FakeObject {
            Object* cached_ptr = nullptr;  // offset 0: matches managed::g_cached_ptr_offset when managed::init isn't run
            FakeClass* klass = nullptr;
            std::function<void()> on_stop;
            std::function<void()> on_disable;
        };

        static FakeClass director_cls{"PlayableDirector", {{"SendOnPlayableDirectorStop", nullptr}}};
        director_cls.methods[0].klass = reinterpret_cast<Il2CppClass*>(&director_cls);
        static FakeClass script_cls{"DisableHook", {{"OnDisable", nullptr}}};
        script_cls.methods[0].klass = reinterpret_cast<Il2CppClass*>(&script_cls);

        il2cpp::il2cpp_array_data_ptr = nullptr;
        il2cpp::il2cpp_class_get_name = [](Il2CppClass* k) -> const char* {
            return k ? reinterpret_cast<FakeClass*>(k)->name : "";
        };
        il2cpp::il2cpp_class_get_namespace = [](Il2CppClass*) -> const char* { return ""; };
        il2cpp::il2cpp_class_get_parent = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
        il2cpp::il2cpp_class_get_declaring_type = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
        il2cpp::il2cpp_class_get_methods = [](Il2CppClass* k, void** iter) -> const MethodInfo* {
            if (!k || !iter) return nullptr;
            auto* fc = reinterpret_cast<FakeClass*>(k);
            size_t idx = reinterpret_cast<uintptr_t>(*iter);
            if (idx >= fc->methods.size()) return nullptr;
            *iter = reinterpret_cast<void*>(uintptr_t(idx + 1));
            return reinterpret_cast<const MethodInfo*>(&fc->methods[idx]);
        };
        il2cpp::il2cpp_class_get_method_from_name = [](Il2CppClass* k, const char* name, int argc) -> const MethodInfo* {
            if (!k || !name || argc != 0) return nullptr;
            auto* fc = reinterpret_cast<FakeClass*>(k);
            for (auto& m : fc->methods)
                if (std::strcmp(m.name, name) == 0) return reinterpret_cast<const MethodInfo*>(&m);
            return nullptr;
        };
        il2cpp::il2cpp_method_get_name = [](const MethodInfo* m) -> const char* {
            return m ? reinterpret_cast<const FakeMethod*>(m)->name : "";
        };
        il2cpp::il2cpp_method_get_param_count = [](const MethodInfo*) -> uint32_t { return 0; };
        il2cpp::il2cpp_method_is_instance = [](const MethodInfo*) -> bool { return true; };
        il2cpp::il2cpp_method_get_class = [](const MethodInfo* m) -> Il2CppClass* {
            return m ? reinterpret_cast<const FakeMethod*>(m)->klass : nullptr;
        };
        il2cpp::il2cpp_gc_alloc_fixed = [](size_t size) -> void* { return std::calloc(1, size); };
        il2cpp::il2cpp_gc_wbarrier_set_field = [](Il2CppObject*, void** target, void* value) { *target = value; };
        il2cpp::il2cpp_gchandle_new = [](Il2CppObject* obj, bool) -> Il2CppGCHandle {
            return reinterpret_cast<Il2CppGCHandle>(obj);
        };
        il2cpp::il2cpp_gchandle_get_target = [](Il2CppGCHandle h) -> Il2CppObject* {
            return reinterpret_cast<Il2CppObject*>(h);
        };
        il2cpp::il2cpp_gchandle_free = [](Il2CppGCHandle) {};
        il2cpp::il2cpp_object_get_class = [](Il2CppObject* obj) -> Il2CppClass* {
            return obj ? reinterpret_cast<Il2CppClass*>(reinterpret_cast<FakeObject*>(obj)->klass) : nullptr;
        };
        il2cpp::il2cpp_runtime_invoke = [](const MethodInfo* m, void* obj, void**, Il2CppException** exc) -> Il2CppObject* {
            if (exc) *exc = nullptr;
            auto* fm = reinterpret_cast<const FakeMethod*>(m);
            auto* fo = static_cast<FakeObject*>(obj);
            if (!fm || !fo) return nullptr;
            if (std::strcmp(fm->name, "SendOnPlayableDirectorStop") == 0 && fo->on_stop) fo->on_stop();
            else if (std::strcmp(fm->name, "OnDisable") == 0 && fo->on_disable) fo->on_disable();
            return nullptr;
        };

        std::vector<std::unique_ptr<FakeObject>> keep_fakes;
        auto bind_director_stop = [&](PlayableDirector* pd, std::function<void()> cb) {
            auto fo = std::make_unique<FakeObject>();
            fo->cached_ptr = pd;
            fo->klass = &director_cls;
            fo->on_stop = std::move(cb);
            managed::bind_wrapper(pd, reinterpret_cast<Il2CppObject*>(fo.get()));
            keep_fakes.push_back(std::move(fo));
        };
        auto attach_on_disable = [&](GameObject* go, std::function<void()> cb) {
            auto* mb = new MonoBehaviour();
            mb->managed_class = reinterpret_cast<Il2CppClass*>(&script_cls);
            mb->did_awake = true;
            mb->enabled_active = go->active_self();
            go->add_component(mb);
            auto fo = std::make_unique<FakeObject>();
            fo->cached_ptr = mb;
            fo->klass = &script_cls;
            fo->on_disable = std::move(cb);
            managed::bind_wrapper(mb, reinterpret_cast<Il2CppObject*>(fo.get()));
            keep_fakes.push_back(std::move(fo));
            return mb;
        };

        // 11a. Two directors A and B finish together; A's stopped callback calls B.Play(), B.time = ...,
        //      PlayableHandle.SetTime(), or sets B.root_speed = -1 + PlayableGraph.Evaluate(0.75) -> Pass 2 must NOT stop B.
        for (int mode = 0; mode < 4; mode++) {
            auto* oa = new_game_object();
            auto* ob = new_game_object();
            auto* ta = new_game_object(false);
            auto* tb = new_game_object(false);
            auto* pa = new_director(1.0, oa);
            auto* pb = new_director(1.0, ob);
            pa->update_mode = pb->update_mode = 1;
            pa->wrap_mode = pb->wrap_mode = 2;  // None
            pa->activation_tracks = {track(ta, 3, 0.0, 1.0)};
            pb->activation_tracks = {track(tb, 3, 0.0, 1.0)};

            int a_stops = 0, b_stops = 0;
            bind_director_stop(pa, [&]() {
                a_stops++;
                if (mode == 0) player::director_play(pb);
                else if (mode == 1) player::director_set_time(pb, 0.25);
                else if (mode == 2) player::director_set_root_time(pb, 0.25);
                else {
                    pb->root_speed = -1.0;
                    player::director_advance(pb, 0.75);
                }
            });
            bind_director_stop(pb, [&]() { b_stops++; });

            player::state.delta_time = 1.0f;
            player::director_play(pa);
            player::director_play(pb);
            player::update_directors("test");  // hold pass at t = 0
            player::update_directors("test");  // both hit duration = 1.0 in Pass 1

            const char* labels[] = {
                "Pass 2 auto-stop skips B when A.stopped calls B.Play()",
                "Pass 2 auto-stop skips B when A.stopped seeks B via director_set_time",
                "Pass 2 auto-stop skips B when A.stopped seeks B via PlayableHandle.SetTime",
                "Pass 2 auto-stop skips B when A.stopped reverses B via PlayableGraph.Evaluate()",
            };
            const double expected_t = (mode == 0) ? 0.0 : 0.25;
            expect(a_stops == 1 && b_stops == 0 && pa->play_state == 0 && pb->play_state == 1 &&
                       near(pb->time, expected_t),
                   labels[mode]);
            player::director_stop(pb);
            player::flush_director_post_playback();
        }

        // 11b. Deferred post-playback callback on A plays & evaluates B: B's old queued Inactive must NOT overwrite
        //      B's freshly activated target.
        {
            auto* oa = new_game_object();
            auto* ob = new_game_object();
            auto* ta = new_game_object(false);
            auto* tb = new_game_object(false);
            auto* pa = new_director(1.0, oa);
            auto* pb = new_director(1.0, ob);
            pa->update_mode = pb->update_mode = 1;
            pa->activation_tracks = {track(ta, 1 /* Inactive */, 0.0, 1.0)};
            pb->activation_tracks = {track(tb, 1 /* Inactive */, 0.0, 1.0)};

            int hook_a_calls = 0;
            attach_on_disable(ta, [&]() {
                hook_a_calls++;
                player::director_play(pb);
                player::director_evaluate(pb);
            });

            player::director_play(pa);
            player::director_evaluate(pa);
            player::director_play(pb);
            player::director_evaluate(pb);
            const bool both_on = ta->active_self() && tb->active_self();
            player::director_stop(pa);
            player::director_stop(pb);

            player::flush_director_post_playback();
            expect(both_on && hook_a_calls == 1 && !ta->active_self() && pb->play_state == 1 && tb->active_self(),
                   "cross-director deferred post-playback: A's OnDisable playing B is not overwritten by B's old queued Inactive");
            player::director_stop(pb);
            player::flush_director_post_playback();
        }

        // 11c. Single-director multi-track batch: track 0's OnDisable replays & evaluates the same director ->
        //      track 1's old queued Inactive must NOT overwrite track 1's freshly activated target.
        {
            auto* oa = new_game_object();
            auto* t0 = new_game_object(false);
            auto* t1 = new_game_object(false);
            auto* pa = new_director(1.0, oa);
            pa->update_mode = 1;
            pa->activation_tracks = {track(t0, 1 /* Inactive */, 0.0, 1.0), track(t1, 1 /* Inactive */, 0.0, 1.0)};

            int hook_calls = 0;
            attach_on_disable(t0, [&]() {
                if (hook_calls++ == 0) {
                    player::director_play(pa);
                    player::director_evaluate(pa);
                }
            });

            player::director_play(pa);
            player::director_evaluate(pa);
            const bool both_on = t0->active_self() && t1->active_self();
            player::director_stop(pa);

            player::flush_director_post_playback();
            expect(both_on && hook_calls == 1 && pa->play_state == 1 && t0->active_self() && t1->active_self(),
                   "single-director multi-track deferred post-playback: track 0 OnDisable replaying director preserves track 1");
            player::director_stop(pa);
            player::flush_director_post_playback();
        }

        // 11d. A's deferred post-playback OnDisable destroys B while B still has a queued post-playback entry.
        {
            auto* oa = new_game_object();
            auto* ob = new_game_object();
            auto* ta = new_game_object(false);
            auto* tb = new_game_object(false);
            auto* pa = new_director(1.0, oa);
            auto* pb = new_director(1.0, ob);
            pa->activation_tracks = {track(ta, 1 /* Inactive */, 0.0, 1.0)};
            pb->activation_tracks = {track(tb, 1 /* Inactive */, 0.0, 1.0)};
            const int32_t pb_id = pb->instance_id;

            attach_on_disable(ta, [&]() { player::destroy_immediate(pb); });

            player::director_play(pa);
            player::director_evaluate(pa);
            player::director_play(pb);
            player::director_evaluate(pb);
            player::director_stop(pa);
            player::director_stop(pb);

            player::flush_director_post_playback();
            expect(!ta->active_self() && !tb->active_self() && !find_object(pb_id),
                   "deferred post-playback handles sibling director destroyed mid-flush cleanly");
        }
        flush_graveyard();

        // 11e. update_directors() ClassCache: steady-state ticks, mid-pass sibling destruction + flush_graveyard()
        //      and director creation during Pass 1 evaluation, set_instance_id() invalidation, and return to 0 directors.
        {
            // Clear all pre-existing directors so we also exercise the 0-director empty fast path.
            for (PlayableDirector* stale : objects_of_class<PlayableDirector>(ClassID::PlayableDirector))
                retire_object(stale);
            flush_graveyard();
            player::update_directors("test");  // 0 directors: empty fast path

            auto* oa = new_game_object();
            auto* ob = new_game_object();
            auto* oc = new_game_object();
            auto* ta = new_game_object(true);
            auto* pa = new_director(2.0, oa);
            auto* pb = new_director(5.0, ob);
            auto* pc = new_director(5.0, oc);
            pa->update_mode = pb->update_mode = pc->update_mode = 1;
            pa->wrap_mode = pb->wrap_mode = pc->wrap_mode = 0;  // Hold
            // Activation clip [0.0, 0.25) keeps ta active at hold pass t=0 and disables ta during Pass 1 at t=0.5,
            // firing OnDisable mid-iteration BEFORE the pass loop reaches pb or pc.
            pa->activation_tracks = {track(ta, 3, 0.0, 0.25)};

            PlayableDirector* spawned = nullptr;
            GameObject* spawned_go = nullptr;
            const int32_t pb_id = pb->instance_id;
            int mid_pass_calls = 0;
            attach_on_disable(ta, [&]() {
                if (mid_pass_calls++ != 0) return;
                if (auto* victim = fast_object_cast<PlayableDirector>(find_object(pb_id))) {
                    player::destroy_immediate(victim);
                    flush_graveyard();
                }
                spawned_go = new_game_object();
                spawned = new_director(5.0, spawned_go);
                spawned->update_mode = 1;
                spawned->wrap_mode = 0;
                player::director_play(spawned);
            });

            player::state.delta_time = 0.5f;
            player::director_play(pa);
            player::director_play(pb);
            player::director_play(pc);

            // Hold pass (t=0): ta stays active; cache populated with [pa, pb, pc].
            player::update_directors("test");
            expect(ta->active_self() && mid_pass_calls == 0 && near(pa->time, 0.0) && near(pb->time, 0.0) &&
                       near(pc->time, 0.0),
                   "ClassCache update_directors: hold pass evaluates all cached directors");

            // Steady-state Pass 1: pa advances to 0.5 -> disables ta -> OnDisable destroys pb + flushes graveyard +
            // spawns `spawned` mid-iteration. Loop safely skips freed pb, advances pc to 0.5, and defers spawned.
            player::update_directors("test");
            expect(mid_pass_calls == 1 && !ta->active_self() && !find_object(pb_id) && near(pa->time, 0.5) &&
                       near(pc->time, 0.5) && spawned != nullptr && spawned->play_state == 1 &&
                       near(spawned->time, 0.0),
                   "ClassCache update_directors: mid-pass Pass-1 sibling destroy + flush_graveyard + creation safe");

            // Next tick rebuilds cache: spawned enters its hold pass (t=0), pa & pc advance to 1.0.
            player::update_directors("test");
            expect(near(pa->time, 1.0) && near(pc->time, 1.0) && near(spawned->time, 0.0),
                   "ClassCache update_directors: newly created director enters next pass (hold pass)");
            // Following steady-state tick (cache hit) advances pa, pc, and spawned.
            player::update_directors("test");
            expect(near(pa->time, 1.5) && near(pc->time, 1.5) && near(spawned->time, 0.5),
                   "ClassCache update_directors: steady-state cache hit advances all live directors");

            // Reassigning a cached director's instance_id bumps instance_id_change_epoch() (not class_generation()):
            // DirectorIdCache must invalidate and keep ticking pc under its new ID.
            const int32_t new_pc_id = 777001;
            const bool reid_ok = set_instance_id(pc, new_pc_id);
            player::update_directors("test");
            expect(reid_ok && pc->instance_id == new_pc_id && near(pc->time, 2.0) && near(spawned->time, 1.0),
                   "ClassCache update_directors: set_instance_id() invalidates cached IDs so director keeps ticking");

            // Clean up all 5 GameObjects (and their directors) -> back to 0-director empty fast path cleanly.
            player::destroy_immediate(oa);
            player::destroy_immediate(ob);
            player::destroy_immediate(oc);
            player::destroy_immediate(ta);
            player::destroy_immediate(spawned_go);
            flush_graveyard();
            player::update_directors("test");
            expect(objects_of_class<PlayableDirector>(ClassID::PlayableDirector).empty(),
                   "ClassCache update_directors: cleans up all GameObjects and returns to 0-director empty fast path");
        }
        flush_graveyard();
    }

    flush_graveyard();
    std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "ok", g_failures);
    return g_failures ? 1 : 0;
}
