// Headless tests of a PlayableDirector's PlayableGraph as scripts reach it (player/player.h, bindings/playables.cpp),
// linked against the whole runtime with no managed runtime loaded: the graph handle is valid from Play() until
// Stop(); a new graph gets a new version (old handles go invalid) and root speed 1, a paused graph keeps its speed,
// RebuildGraph replaces a graph that exists, and a destroyed director's graph is invalid.
#include <cstdio>

#include "core/object.h"
#include "player/player.h"

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

}  // namespace

int main() {
    using namespace radical;
    {
        auto* pd = new PlayableDirector();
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
        player::director_play(pd);
        const player::PlayableGraphHandle g2 = player::director_graph(pd);
        expect(g2.version != g1.version && !player::director_of_graph(g1) && player::director_of_graph(g2) == pd,
               "a new graph has a new version; the old handle stays invalid");
        expect(pd->root_speed == 1.0, "a new graph's root plays at speed 1");
        pd->root_speed = 0.0;
        player::director_rebuild_graph(pd);
        expect(!player::director_of_graph(g2) && player::director_of_graph(player::director_graph(pd)) == pd &&
                   pd->root_speed == 1.0,
               "RebuildGraph replaces the graph (new version, speed 1)");
        player::director_stop(pd);
        player::director_rebuild_graph(pd);
        expect(player::director_graph(pd).handle == 0, "RebuildGraph without a graph makes none");
        const int32_t id = pd->instance_id;
        player::director_play(pd);
        const player::PlayableGraphHandle g3 = player::director_graph(pd);
        retire_object(pd);
        expect(!player::director_of_graph(g3) && !find_object(id), "a destroyed director's graph is invalid");
        expect(!player::director_of_graph(player::PlayableGraphHandle{}), "a null handle is invalid");
    }

    flush_graveyard();
    std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "ok", g_failures);
    return g_failures ? 1 : 0;
}
