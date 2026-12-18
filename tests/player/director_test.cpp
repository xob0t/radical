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

#include "core/object.h"
#include "player/director.h"
#include "player/player.h"
#include "scripting/icalls.h"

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

int main() {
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
        else player::destroy_immediate(pd);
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

    flush_graveyard();
    std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "ok", g_failures);
    return g_failures ? 1 : 0;
}
