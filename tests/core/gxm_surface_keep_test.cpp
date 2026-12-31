// Host unit tests for sceGxm depth/stencil retention, active-scene discard ordering,
// and no-op background clear skipping (runtime/gfx/gxm/gxm_surface_keep.h).

#include <cstdio>

#include "gfx/gxm/gxm_surface_keep.h"
#include "test_runner.h"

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
    bool scene_loads = false;
    float on_chip_depth = 0.0f;
    uint8_t on_chip_stencil = 0;
    float stored_depth = 0.0f;
    uint8_t stored_stencil = 0;
    int begin_count = 0;
    int load_count = 0;
    int store_count = 0;
    bool hw_force_store = false;
    bool hw_force_load = false;
    int clear_depth_quads = 0;
    int lost_tests = 0;

    void begin() {
        if (in_scene) return;
        SceneKeepModes m = begin_scene_modes(&keep);
        hw_force_store = m.stores;
        hw_force_load = m.loads;
        on_begin_scene(&keep, m);
        in_scene = true;
        scene_stores = m.stores;
        scene_loads = m.loads;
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
        if (pending_clear_at_end(&keep, scene_stores)) {
            if (keep.depth_pending) on_chip_depth = 0.0f;
            if (keep.stencil_pending) on_chip_stencil = 0;
            keep.depth_pending = keep.stencil_pending = false;
            pending_quads++;
        }
        if (scene_stores) {
            stored_depth = on_chip_depth;
            stored_stencil = on_chip_stencil;
        }
        end_scene_pending(&keep);
        end_scene_keep(&keep, scene_stores);
        in_scene = false;
        scene_stores = false;
        scene_loads = false;
    }

    void retain_depth() {
        if (retain_depth_keep(&keep, in_scene, scene_stores)) end();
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
        const bool was_in_scene = in_scene;
        if (!was_in_scene) {
            if (do_d) keep.depth_live = keep.depth_lost = false;
            if (do_s) keep.stencil_live = keep.stencil_lost = false;
        }
        begin();
        if (do_d && clear_satisfied_by_scene_start(was_in_scene, scene_loads, z == 0.0f)) do_d = false;
        if (do_s && clear_satisfied_by_scene_start(was_in_scene, scene_loads, s == 0)) do_s = false;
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

    // GxmDevice::clear with lazy clears, for a depth/stencil-only clear (no colour triangle to ride on).
    int pending_quads = 0;
    void lazy_clear(bool req_depth, float z, bool req_stencil, uint8_t s) {
        bool do_d = clear_depth_needed(&keep, true, req_depth, z);
        bool do_s = clear_stencil_needed(&keep, has_stencil, req_stencil, s);
        const DeferredClear dc = defer_background_clear(&keep, in_scene, do_d, z, do_s, s);
        if (dc.depth) do_d = false;
        if (dc.stencil) do_s = false;
        if (do_d || do_s) clear(do_d, z, do_s, s);
    }

    // GxmDevice::draw's check before a draw that uses depth or stencil.
    void use(bool depth, bool stencil) {
        begin();
        if (pending_clear_needed(&keep, depth, stencil)) {
            if (keep.depth_pending) on_chip_depth = 0.0f;
            if (keep.stencil_pending) on_chip_stencil = 0;
            keep.depth_pending = keep.stencil_pending = false;
            pending_quads++;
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
    // Frame 1: stencil push + end + present discard (no mid-frame split/reload).
    s.stencil_push(1);
    s.end();
    s.discard();
    expect(!s.keep.stencil_live && !s.keep.depth_live, "present discard clears live flags");
    expect(!s.keep.keep && !s.keep.keep_confirmed,
           "unloaded speculative stencil probe demotes keep on discard instead of latching ForceStore");

    // Frame 2: next scene starts with ForceStore=DISABLED & ForceLoad=DISABLED and clear(0,0) is a no-op.
    const int loads_before = s.load_count;
    const int stores_before = s.store_count;
    s.clear(true, 0.0f, true, 0);
    s.begin();
    expect(s.load_count == loads_before, "next frame after present discard does not ForceLoad stale DS");
    expect(s.store_count == stores_before && !s.hw_force_store && !s.hw_force_load,
           "next frame after unloaded probe resets hardware ForceStore/ForceLoad to DISABLED");
    expect(s.on_chip_depth == 0.0f && s.on_chip_stencil == 0, "next frame starts at hardware background 0");
}

// Steady-state single-scene stencil use across many frames (e.g. SpriteMask / UI.Mask without splits):
// frame 1 probes once, then frames 2..N run with ds=-- (zero ForceStore, zero extra splits, zero lost tests).
void test_speculative_stencil_demotes_after_discard_no_resplit() {
    SimSurface s;
    // Frame 1: plain draw, then stencil push + masked draw in the same scene, then present discard.
    s.begin();
    s.stencil_push(1);
    s.masked_draw(1);
    s.end();
    s.discard();
    expect(s.store_count == 1 && s.load_count == 0, "frame 1 ran one speculative store and zero loads");
    expect(!s.keep.keep && s.keep.stencil_probed, "frame 1 demoted keep while remembering probe ran");

    // Frames 2..5: plain draw + stencil push + masked draw each frame without splits.
    const int begins_after_f1 = s.begin_count;
    for (int f = 0; f < 4; f++) {
        s.clear(true, 0.0f, true, 0);
        s.begin();
        s.stencil_push(1);
        s.masked_draw(1);
        s.end();
        s.discard();
    }
    expect(s.store_count == 1, "frames 2..5 run zero ForceStore scenes");
    expect(s.load_count == 0, "frames 2..5 run zero ForceLoad scenes");
    expect(s.begin_count == begins_after_f1 + 4, "frames 2..5 do not re-split mid-scene on stencil push");
    expect(s.lost_tests == 0, "zero lost stencil tests when stencil stays within one scene");
}

// Persistent RT without discard_depth_stencil: frame 2 clears depth+stencil outside a scene, so frame 1's
// stored DS is never loaded and frame 2+ stop ForceStore.
void test_speculative_stencil_demotes_after_persistent_clear() {
    SimSurface s;
    // Frame 1: stencil push + end (no discard).
    s.stencil_push(1);
    s.end();
    expect(s.store_count == 1 && s.keep.stored_unloaded && s.keep.stencil_live, "frame 1 stored live stencil");

    // Frame 2: outside-scene clear replaces stencil before begin(), so nothing is loaded -> demotes.
    s.clear(true, 0.0f, true, 0);
    expect(s.store_count == 1 && !s.scene_stores && !s.keep.keep && !s.hw_force_store,
           "persistent RT clear without prior load demotes ForceStore on frame 2");
    s.stencil_push(1);
    s.masked_draw(1);
    s.end();
    expect(s.store_count == 1 && s.load_count == 0 && s.lost_tests == 0,
           "persistent RT stays ds=-- on subsequent frames with zero lost tests");
}

// True multi-scene stencil-preserving frame: scene 2 loads scene 1's stencil without clearing, confirming
// cross-scene retention across subsequent frames even after present discard.
void test_scene_split_reload_confirms_keep_across_frames() {
    SimSurface s;
    // Frame 1: stencil push -> split -> masked draw loads stored stencil -> present discard.
    s.stencil_push(2);
    s.end();
    s.masked_draw(2);
    s.end();
    s.discard();
    expect(s.keep.keep && s.keep.keep_confirmed, "cross-scene reload confirms keep across future frames");
    expect(s.load_count == 1 && s.lost_tests == 0, "frame 1 reloaded stencil with zero lost tests");

    // Frame 2: fresh frame after discard still stores and preserves stencil across a mid-frame split.
    s.clear(true, 0.0f, true, 0);
    s.begin();  // starts storing without needing a mid-scene split
    s.stencil_push(3);
    s.end();
    s.masked_draw(3);
    s.end();
    s.discard();
    expect(s.load_count == 2 && s.lost_tests == 0, "frame 2 preserves stencil across split with zero lost tests");
}

// A surface that demoted after single-scene frames later encounters a real mid-frame split:
// check_lost_keep catches it, promotes keep_confirmed=true, and every subsequent frame stays preserved.
void test_late_split_after_demotion_recovers_via_lost_check() {
    SimSurface s;
    // Frame 1: single-scene stencil -> demotes.
    s.stencil_push(1);
    s.end();
    s.discard();
    expect(!s.keep.keep, "demoted after single-scene frame 1");

    // Frame 2: sudden mid-frame split while ds=--.
    s.stencil_push(1);
    s.end();  // drops stencil (stencil_lost = true)
    expect(s.keep.stencil_lost, "non-storing split marks stencil_lost");
    s.begin();
    LostCheck lc = check_lost_keep(&s.keep, false, s.has_stencil);
    expect(lc.lost_stencil && lc.first_report && s.keep.keep && s.keep.keep_confirmed,
           "late split promotes keep_confirmed via check_lost_keep");
    s.end();
    s.discard();

    // Frame 3: now confirmed, so mid-frame split preserves stencil cleanly.
    s.stencil_push(4);
    s.end();
    s.masked_draw(4);
    s.end();
    expect(s.load_count == 1 && s.lost_tests == 0, "frame 3 reloads preserved stencil with zero lost tests");
}

// Depth live before first stencil push (no split in frame 1): frame 2 probes once and demotes on discard,
// so frames 3+ run ds=--.
void test_depth_live_before_first_stencil_then_no_split_demotes() {
    SimSurface s;
    // Frame 1: depth write prevents mid-scene split on first stencil push.
    s.draw_depth(0.5f);
    s.stencil_push(1);
    expect(!s.scene_stores && s.keep.keep && s.keep.stencil_probed, "frame 1 kept open scene with depth live");
    s.end();
    s.discard();
    // Frame 2: runs one probe store, then demotes on discard.
    s.stencil_push(1);
    expect(s.scene_stores, "frame 2 runs speculative probe store");
    s.end();
    s.discard();
    expect(!s.keep.keep && !s.keep.keep_confirmed, "frame 2 discard demotes unconfirmed keep");
    // Frame 3: ds=--.
    const int stores_before = s.store_count;
    s.draw_depth(0.5f);
    s.stencil_push(1);
    s.end();
    s.discard();
    expect(s.store_count == stores_before, "frame 3 runs with zero ForceStore");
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

// A camera clears stencil to 0 in the scene where masks wrote it, then draws nothing that uses it: no triangle, and
// the next scene on the surface starts from 0 without loading.
void test_lazy_stencil_clear_dropped_at_scene_end() {
    SimSurface s;
    s.stencil_push(3);
    s.lazy_clear(false, 0.0f, true, 0);
    expect(s.keep.stencil_pending && !s.keep.stencil_live, "in-scene background stencil clear is pending");
    expect(s.clear_depth_quads == 0, "deferred clear draws no triangle");
    s.end();
    expect(!s.keep.stencil_pending && !s.keep.stencil_lost, "scene end drops the pending clear, nothing lost");
    s.masked_draw(0);
    expect(s.load_count == 0, "next scene starts from the background instead of loading");
    expect(s.pending_quads == 0 && s.lost_tests == 0, "no clear triangle and no lost test");
}

// The same clear followed in the scene by a draw that uses stencil: the clear is drawn first.
void test_lazy_stencil_clear_drawn_before_use() {
    SimSurface s;
    s.stencil_push(3);
    s.lazy_clear(false, 0.0f, true, 0);
    s.use(false, false);
    expect(s.keep.stencil_pending && s.pending_quads == 0, "a draw without stencil leaves the clear pending");
    s.use(false, true);
    expect(s.pending_quads == 1 && s.on_chip_stencil == 0, "a stencil draw gets the clear first");
    s.masked_draw(0);
    expect(s.lost_tests == 0, "nothing lost");
}

// Outside a scene a kept surface's stored stencil is replaced by the background: the next scene doesn't load it.
void test_lazy_clear_outside_scene() {
    SimSurface s;
    s.stencil_push(5);
    s.end();
    expect(s.keep.stencil_live && s.stored_stencil == 5, "stencil stored");
    s.lazy_clear(false, 0.0f, true, 0);
    expect(!s.keep.stencil_pending && !s.keep.stencil_live, "outside a scene nothing is pending");
    s.masked_draw(0);
    expect(s.load_count == 0, "next scene starts from 0");
}

// Stencil cleared alone while depth stays live on a kept surface: the next scene loads both, so the pending stencil
// clear is drawn before the scene stores.
void test_lazy_clear_drawn_when_other_part_loads() {
    SimSurface s;
    s.stencil_push(3);
    s.draw_depth(0.5f);
    s.lazy_clear(false, 0.0f, true, 0);
    expect(s.keep.stencil_pending, "stencil clear pending, depth live");
    s.end();
    expect(s.pending_quads == 1 && s.stored_stencil == 0, "the stored stencil is the cleared one");
    s.masked_draw(0);
    expect(s.load_count == 1 && s.on_chip_depth == 0.5f, "the next scene loads depth and the cleared stencil");
}

// Values other than the background are always drawn.
void test_lazy_clear_nonzero_drawn() {
    SimSurface s;
    s.draw_depth(0.5f);
    s.lazy_clear(true, 1.0f, false, 0);
    expect(s.clear_depth_quads == 1 && s.on_chip_depth == 1.0f, "a clear to 1.0f draws its triangle");
    s.lazy_clear(true, 0.0f, false, 0);
    expect(s.clear_depth_quads == 1 && s.keep.depth_pending, "a clear back to 0.0f is deferred");
    s.use(true, false);
    expect(s.pending_quads == 1 && s.on_chip_depth == 0.0f, "a depth test gets the clear first");
}

// Per-camera retain_depth() preserves depth across PrePassBase -> PrePassFinal splits, but unlatches
// on discard_depth_stencil() (present() / release_temporary()) so subsequent non-deferred UI/menu
// scenes or reused pooled RTs run ds=-- with zero ForceStore memory traffic.
void test_retain_depth_unlatches_on_discard() {
    SimSurface s;
    // Frame 1 (3D deferred): retain_depth -> PrePassBase stores depth -> PrePassFinal loads depth -> present discard.
    s.retain_depth();
    s.draw_depth(0.75f);
    expect(s.scene_stores && !s.scene_loads, "PrePassBase stores depth without loading");
    s.end();
    s.begin();  // PrePassFinal
    expect(s.scene_stores && s.scene_loads && s.on_chip_depth == 0.75f,
           "PrePassFinal loads depth stored by PrePassBase");
    expect(!s.keep.keep && !s.keep.keep_confirmed,
           "depth-only PrePassFinal load under retain_depth does not permanently latch keep_confirmed");
    s.end();
    s.discard();
    expect(!s.keep.depth_retained && !s.keep.keep && !s.keep.keep_confirmed,
           "discard_depth_stencil unlatches retain_depth");

    // Frame 2 (pause menu / 2D UI, no retain_depth): must disable ForceStore & ForceLoad.
    const int stores_before = s.store_count;
    const int loads_before = s.load_count;
    s.clear(true, 0.0f, true, 0);
    s.draw_depth(0.25f);
    expect(!s.scene_stores && !s.scene_loads && !s.hw_force_store && !s.hw_force_load,
           "post-3D UI scene runs ds=-- with ForceStore=DISABLED and ForceLoad=DISABLED");
    s.end();
    s.discard();
    expect(s.store_count == stores_before && s.load_count == loads_before,
           "post-3D UI scene performs zero ForceStore/ForceLoad operations");

    // Frame 3 (back to 3D deferred): retain_depth re-enables storage cleanly.
    s.retain_depth();
    s.draw_depth(0.5f);
    expect(s.scene_stores && !s.scene_loads, "next 3D frame re-enables ForceStore cleanly");
    s.end();
    s.begin();
    expect(s.scene_loads && s.on_chip_depth == 0.5f, "next 3D frame reloads depth cleanly");
    s.end();
    s.discard();
}

// retain_depth() combined with stencil:
// - single-scene stencil use inside a depth-retained frame does not split the already-storing scene and
//   still demotes on discard;
// - a real stencil split confirms keep_confirmed, which survives discard even as depth_retained clears.
void test_retain_depth_with_stencil_interaction() {
    // 1. Single-scene stencil inside a depth-retained frame demotes cleanly on discard.
    {
        SimSurface s;
        s.retain_depth();
        s.begin();  // already storing because depth_retained is true
        const int begins_before = s.begin_count;
        s.stencil_push(2);
        expect(s.begin_count == begins_before, "stencil push inside already-storing depth_retained scene does not split");
        s.masked_draw(2);
        s.end();
        s.discard();
        expect(!s.keep.depth_retained && !s.keep.keep && !s.keep.keep_confirmed,
               "single-scene stencil inside depth_retained frame demotes cleanly on discard");
    }

    // 2. Real cross-scene stencil split during depth_retained confirms stencil retention across discard.
    {
        SimSurface s;
        s.retain_depth();
        s.stencil_push(5);
        s.end();
        s.masked_draw(5);  // reloads live stencil across split -> confirms keep_confirmed
        expect(s.keep.keep && s.keep.keep_confirmed, "cross-scene stencil reload confirms keep_confirmed");
        s.end();
        s.discard();
        expect(!s.keep.depth_retained && s.keep.keep && s.keep.keep_confirmed,
               "discard clears depth_retained while preserving confirmed stencil retention");
    }

    // 3. retain_depth() called on an already-open empty non-storing scene splits it so the next draw stores.
    {
        SimSurface s;
        s.begin();
        expect(!s.scene_stores, "initial scene is non-storing");
        s.retain_depth();
        expect(!s.in_scene && s.keep.depth_retained, "retain_depth ends empty non-storing open scene");
        s.draw_depth(0.8f);
        expect(s.scene_stores, "subsequent draw starts storing scene");
        s.end();
        s.discard();
    }
}

// Outside-scene background clears (depth=0.0f / stencil=0) skip the fullscreen clear quad when
// begin_scene starts with ForceLoad=DISABLED, while still drawing the quad whenever in-scene,
// ForceLoad=ENABLED (e.g. clearing depth=0 while keeping live stencil), or clearing to non-zero.
void test_outside_scene_background_clear_skips_redundant_quad() {
    // 1. Shadow map (sample_depth: keep=keep_confirmed=true, no stencil): Frame 2 clear(depth=0) skips clear quad.
    {
        SimSurface s;
        s.has_stencil = false;
        s.keep.keep = true;
        s.keep.keep_confirmed = true;
        s.draw_depth(0.6f);
        s.end();
        expect(s.keep.depth_live && s.stored_depth == 0.6f, "frame 1 shadow map stored depth 0.6");

        s.clear(true, 0.0f, false, 0);
        expect(s.in_scene && !s.scene_loads && s.scene_stores,
               "frame 2 shadow clear opens storing scene with ForceLoad=DISABLED");
        expect(s.clear_depth_quads == 0 && s.on_chip_depth == 0.0f,
               "frame 2 shadow clear skips redundant depth=0 clear quad (hardware initialized tiles to 0)");
        // Even with 0 shadow casters drawn, ending the scene ForceStores 0.0f into memory.
        s.end();
        expect(s.stored_depth == 0.0f, "0-caster shadow map still ForceStores hardware-cleared 0.0f");
    }

    // 2. Kept surface with BOTH live depth AND live stencil: outside-scene depth-only clear(0) MUST draw
    //    the depth clear quad because stencil_live forces ForceLoad=ENABLED (loading old depth too!).
    {
        SimSurface s;
        s.keep.keep = true;
        s.keep.keep_confirmed = true;
        s.draw_depth(0.9f);
        s.stencil_push(7);
        s.end();
        expect(s.keep.depth_live && s.keep.stencil_live, "both depth and stencil are live");

        s.clear(true, 0.0f, false, 0);
        expect(s.scene_loads, "kept surface with live stencil starts with ForceLoad=ENABLED");
        expect(s.clear_depth_quads == 1 && s.on_chip_depth == 0.0f && s.on_chip_stencil == 7,
               "depth=0 clear quad runs when ForceLoad=ENABLED while preserving loaded stencil");
        s.end();
    }

    // 3. Outside-scene non-zero depth clear (z=1.0f) still draws its clear quad.
    {
        SimSurface s;
        s.draw_depth(0.4f);
        s.end();
        s.clear(true, 1.0f, false, 0);
        expect(s.clear_depth_quads == 1 && s.on_chip_depth == 1.0f && s.keep.depth_live,
               "outside-scene clear to non-zero depth=1.0f still draws clear quad");
        s.end();
    }
}

}  // namespace

RADICAL_TEST_MAIN() {
    test_lazy_stencil_clear_dropped_at_scene_end();
    test_lazy_stencil_clear_drawn_before_use();
    test_lazy_clear_outside_scene();
    test_lazy_clear_drawn_when_other_part_loads();
    test_lazy_clear_nonzero_drawn();
    test_stencil_push_forced_split_masked_draw();
    test_discard_while_active_then_reuse_and_clear_zero();
    test_cross_frame_discard_avoids_force_load();
    test_speculative_stencil_demotes_after_discard_no_resplit();
    test_speculative_stencil_demotes_after_persistent_clear();
    test_scene_split_reload_confirms_keep_across_frames();
    test_late_split_after_demotion_recovers_via_lost_check();
    test_depth_live_before_first_stencil_then_no_split_demotes();
    test_live_and_nonzero_clears_never_skipped();
    test_retain_depth_unlatches_on_discard();
    test_retain_depth_with_stencil_interaction();
    test_outside_scene_background_clear_skips_redundant_quad();
    if (g_failures > 0) {
        std::fprintf(stderr, "gxm_surface_keep_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("gxm_surface_keep_test: all passed\n");
    return 0;
}
