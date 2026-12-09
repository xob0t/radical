// Host unit tests for sceGxm depth/stencil retention, active-scene discard ordering,
// and no-op background clear skipping (runtime/gfx/gxm/gxm_surface_keep.h).

#include <cstdio>

#include "gfx/gxm/gxm_surface_keep.h"

namespace {

using namespace radical::gfx::gxm;

int g_failures = 0;

void expect(bool ok, const char* msg) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        g_failures++;
    }
}

// Simulated single-surface GXM scene harness mirroring GxmDevice's scene lifecycle.
struct SimSurface {
    SurfaceKeep keep;
    bool has_stencil = true;
    bool in_scene = false;
    bool scene_stores = false;
    float on_chip_depth = 0.0f;
    uint8_t on_chip_stencil = 0;
    float stored_depth = 0.0f;
    uint8_t stored_stencil = 0;
    int begin_count = 0;
    int load_count = 0;
    int store_count = 0;
    int clear_depth_quads = 0;
    int lost_tests = 0;

    void begin() {
        if (in_scene) return;
        SceneKeepModes m = begin_scene_modes(&keep);
        in_scene = true;
        scene_stores = m.stores;
        begin_count++;
        if (m.stores) store_count++;
        if (m.loads) {
            load_count++;
            on_chip_depth = stored_depth;
            on_chip_stencil = stored_stencil;
        } else {
            on_chip_depth = 0.0f;
            on_chip_stencil = 0;
        }
    }

    void end() {
        if (!in_scene) return;
        if (scene_stores) {
            stored_depth = on_chip_depth;
            stored_stencil = on_chip_stencil;
        }
        end_scene_keep(&keep, scene_stores);
        in_scene = false;
        scene_stores = false;
    }

    void stencil_push(uint8_t ref) {
        if (keep_on_stencil_use(&keep, has_stencil, in_scene)) end();
        begin();
        keep.stencil_live = true;
        on_chip_stencil = ref;
    }

    void draw_depth(float z) {
        begin();
        keep.depth_live = true;
        on_chip_depth = z;
    }

    void masked_draw(uint8_t expected_stencil) {
        begin();
        LostCheck lc = check_lost_keep(&keep, false, has_stencil);
        if (lc.lost_depth || lc.lost_stencil) lost_tests++;
        expect(on_chip_stencil == expected_stencil, "masked draw sees intact on-chip stencil value");
    }

    void clear(bool req_depth, float z, bool req_stencil, uint8_t s) {
        bool do_d = clear_depth_needed(&keep, true, req_depth, z);
        bool do_s = clear_stencil_needed(&keep, has_stencil, req_stencil, s);
        if (!do_d && !do_s) return;
        if (do_s && s != 0) {
            if (keep_on_stencil_use(&keep, has_stencil, in_scene)) end();
        }
        if (!in_scene) {
            if (do_d) keep.depth_live = keep.depth_lost = false;
            if (do_s) keep.stencil_live = keep.stencil_lost = false;
        }
        begin();
        if (do_d) {
            on_chip_depth = z;
            keep.depth_live = (z != 0.0f);
            keep.depth_lost = false;
            clear_depth_quads++;
        }
        if (do_s) {
            on_chip_stencil = s;
            keep.stencil_live = (s != 0);
            keep.stencil_lost = false;
        }
    }

    void discard() {
        if (discard_needs_end_scene(in_scene)) end();
        reset_discarded_keep(&keep);
    }
};

void test_stencil_push_forced_split_masked_draw() {
    SimSurface s;
    // Initial scene draw (e.g. PostProcess blit) before first stencil push, no depth write.
    s.begin();
    // Stencil push (UI.Mask or SpriteMask): promotes keep=true and splits non-storing scene.
    s.stencil_push(1);
    expect(s.keep.keep, "stencil push retains surface from first use");
    expect(s.scene_stores, "stencil push runs in a storing scene");
    // Forced scene split (target switch, GrabPass, readback, or upload-triggered finish).
    s.end();
    expect(!s.keep.stencil_lost, "forced split after stencil push does not lose stencil");
    // Masked draw after split must load stored stencil and test with zero lost_tests.
    s.masked_draw(1);
    expect(s.load_count == 1, "post-split scene loads preserved stencil");
    expect(s.lost_tests == 0, "zero lost stencil tests across first scene split");
}

void test_discard_while_active_then_reuse_and_clear_zero() {
    SimSurface s;
    // Pass 1 draws depth into a temporary RT and leaves the scene open.
    s.draw_depth(0.75f);
    expect(s.in_scene && s.on_chip_depth == 0.75f, "pass 1 wrote non-zero depth into open scene");

    // release_temporary() discards depth while the RT is still bound in the open scene.
    s.discard();
    expect(!s.in_scene, "discard ends active scene before resetting live depth tracking");
    expect(!s.keep.depth_live && !s.keep.depth_lost, "discard clears live/lost depth flags");

    // Pass 2 re-acquires the same pooled RT, binds it, and clears depth to 0.0f.
    s.clear(true, 0.0f, false, 0);
    expect(s.clear_depth_quads == 0, "fresh scene after discard skips redundant clear-to-0 quad");
    // Next draw opens a fresh scene whose hardware background depth is 0.0f (NOT stale 0.75f!).
    s.begin();
    expect(s.on_chip_depth == 0.0f, "reused RT starts with hardware background depth 0.0f, not stale 0.75f");
}

void test_cross_frame_discard_avoids_force_load() {
    SimSurface s;
    // Frame 1: stencil push + end + present discard.
    s.stencil_push(1);
    s.end();
    s.discard();
    expect(!s.keep.stencil_live && !s.keep.depth_live, "present discard clears live flags");
    expect(s.keep.keep, "keep flag stays true so next frame stencil splits remain safe");

    // Frame 2: next scene starts with ForceLoad=DISABLED (loads=false) and clear(0,0) is a no-op.
    const int loads_before = s.load_count;
    s.clear(true, 0.0f, true, 0);
    s.begin();
    expect(s.load_count == loads_before, "next frame after present discard does not ForceLoad stale DS");
    expect(s.on_chip_depth == 0.0f && s.on_chip_stencil == 0, "next frame starts at hardware background 0");
}

void test_live_and_nonzero_clears_never_skipped() {
    SimSurface s;
    // Non-zero depth clear on clean surface must run.
    s.clear(true, 1.0f, false, 0);
    expect(s.clear_depth_quads == 1 && s.on_chip_depth == 1.0f && s.keep.depth_live,
           "clear to non-zero depth runs and marks depth_live");

    // Clear back to 0.0f while depth is live must run.
    s.clear(true, 0.0f, false, 0);
    expect(s.clear_depth_quads == 2 && s.on_chip_depth == 0.0f && !s.keep.depth_live,
           "clear to 0.0f while depth_live runs and resets depth_live");

    // Redundant second clear to 0.0f is skipped.
    s.clear(true, 0.0f, false, 0);
    expect(s.clear_depth_quads == 2, "second clear to 0.0f when !depth_live is skipped");
}

}  // namespace

int main() {
    test_stencil_push_forced_split_masked_draw();
    test_discard_while_active_then_reuse_and_clear_zero();
    test_cross_frame_discard_avoids_force_load();
    test_live_and_nonzero_clears_never_skipped();
    if (g_failures > 0) {
        std::fprintf(stderr, "gxm_surface_keep_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("gxm_surface_keep_test: all passed\n");
    return 0;
}
