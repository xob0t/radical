#pragma once
// Depth/stencil retention and discard state machine for tile-based sceGxm surfaces.
// Header-only (zero Vita SDK dependencies) so host unit tests can verify scene-split
// stencil retention, active-scene discard ordering, and no-op background clear skipping.

#include <cstdint>

namespace radical::gfx::gxm {

struct SurfaceKeep {
    bool keep = false;             // its scenes store depth and stencil across splits
    bool keep_confirmed = false;   // a cross-scene load or lost test proved this surface needs cross-scene retention
    bool stencil_probed = false;   // first stencil use already ran a one-time speculative keep probe
    bool stored_unloaded = false;  // an unconfirmed storing scene ended; demotes if never loaded before discard/clear
    bool depth_live = false;       // its depth may hold values other than the background, 0.0f
    bool stencil_live = false;     // its stencil may hold values other than 0
    bool depth_lost = false;       // a scene ended with live depth and didn't store it: surface holds 0.0f
    bool stencil_lost = false;     // the same for stencil
    bool reported = false;         // a draw that tested what a split dropped was logged
    // A clear to the background (depth 0.0f, stencil 0) deferred in the open scene: the surface reads as the background
    // (depth_live/stencil_live are false), but the chip may still hold the values from before the clear. The first draw
    // that tests or writes them draws the clear first; a scene that ends with it pending needs nothing more, since the
    // next scene doesn't load what isn't live and starts from the background.
    bool depth_pending = false;
    bool stencil_pending = false;
};

struct SceneKeepModes {
    bool stores = false;
    bool loads = false;
};

inline SceneKeepModes begin_scene_modes(const SurfaceKeep* k) {
    SceneKeepModes m;
    if (!k || !k->keep) return m;
    const bool live = k->depth_live || k->stencil_live;
    // If a one-time speculative stencil probe stored a scene whose depth/stencil were never loaded before
    // being cleared, discarded, or dropped, stop ForceStore on subsequent scenes instead of latching forever.
    if (!k->keep_confirmed && k->stored_unloaded && !live) return m;
    m.stores = true;
    m.loads = live;
    return m;
}

// Commits surface-keep state once a scene with `m` actually begins:
// - a load proves this surface preserves depth/stencil across splits (`keep_confirmed = true`);
// - a non-storing scene after an unconfirmed store completes demotion of the speculative probe.
inline void on_begin_scene(SurfaceKeep* k, SceneKeepModes m) {
    if (!k) return;
    if (m.loads) {
        k->keep_confirmed = true;
        k->stored_unloaded = false;
    } else if (!m.stores && k->keep && !k->keep_confirmed && k->stored_unloaded) {
        k->keep = false;
        k->stored_unloaded = false;
    }
}

// Updates live/lost flags when a scene ends on `k`. Returns true when live depth or stencil was dropped.
inline bool end_scene_keep(SurfaceKeep* k, bool scene_stores) {
    if (!k) return false;
    if (scene_stores) {
        if (!k->keep_confirmed) k->stored_unloaded = true;
        return false;
    }
    if (!k->depth_live && !k->stencil_live) return false;
    if (k->depth_live) k->depth_lost = true;
    if (k->stencil_live) k->stencil_lost = true;
    k->depth_live = false;
    k->stencil_live = false;
    return true;
}

// Speculatively retains stencil once on a surface's first stencil write so an immediate mid-frame
// scene split (target switch, readback, or upload-triggered finish) never loses stencil on the
// first frame. If no subsequent scene reloads the stored stencil before discard/clear, the probe
// demotes `keep` back to false (and `stencil_probed` prevents re-latching every frame); any later
// real split is still caught and confirmed by `check_lost_keep`. Returns true when an already-open
// non-storing scene should be split before the stencil draw so the stencil scene starts with
// ForceStore enabled (only when depth isn't already live in that scene).
inline bool keep_on_stencil_use(SurfaceKeep* k, bool has_stencil, bool in_scene) {
    if (!k || !has_stencil || k->keep || k->stencil_probed) return false;
    k->keep = true;
    k->stencil_probed = true;
    return in_scene && !k->depth_live;
}

// Marks depth/stencil contents dead (called only when the renderer knows no later pass reads
// them, e.g. at present() or release_temporary()). Returns true if an active scene is still
// open on this surface and MUST be ended before resetting live tracking, so a subsequent reuse
// + clear(depth=0) starts a fresh scene with hardware background 0 instead of reusing stale
// on-chip tile depth.
inline bool discard_needs_end_scene(bool active_in_scene) { return active_in_scene; }

inline void reset_discarded_keep(SurfaceKeep* k) {
    if (!k) return;
    k->depth_pending = false;
    k->stencil_pending = false;
    k->depth_live = false;
    k->stencil_live = false;
    k->depth_lost = false;
    k->stencil_lost = false;
    if (k->stored_unloaded && !k->keep_confirmed) {
        k->keep = false;
        k->stored_unloaded = false;
    }
}

// Returns true if a clear to `z` must execute (false when depth already equals hardware
// background 0.0f and the clear value is 0.0f). Clears depth_lost on no-op clear to 0.
inline bool clear_depth_needed(SurfaceKeep* k, bool has_depth, bool req_depth, float z) {
    if (!req_depth || !has_depth || !k) return false;
    if (!k->depth_live && z == 0.0f) {
        k->depth_lost = false;
        return false;
    }
    return true;
}

// Same for stencil clear to `s` against hardware background 0.
inline bool clear_stencil_needed(SurfaceKeep* k, bool has_stencil, bool req_stencil, uint8_t s) {
    if (!req_stencil || !has_stencil || !k) return false;
    if (!k->stencil_live && s == 0) {
        k->stencil_lost = false;
        return false;
    }
    return true;
}

// A depth/stencil clear to the background (0.0f, 0), already found needed by clear_*_needed, that doesn't ride on a
// full-target colour clear's triangle, needs no triangle of its own (RADICAL_GXM_LAZY_CLEARS):
// - outside a scene, the next scene on the surface starts from the background, because it doesn't load what isn't live;
// - inside one, the clear is pending until a draw tests or writes what it clears (pending_clear_needed), and dropped
//   if the scene ends first (end_scene_pending).
// Marks what it took (live and lost reset, pending inside a scene) and returns it; a non-background value is never
// taken.
struct DeferredClear {
    bool depth = false;
    bool stencil = false;
};

inline DeferredClear defer_background_clear(SurfaceKeep* k, bool in_scene, bool depth, float z, bool stencil,
                                            uint8_t s) {
    DeferredClear d;
    if (!k) return d;
    if (depth && z == 0.0f) {
        k->depth_live = k->depth_lost = false;
        if (in_scene) k->depth_pending = true;
        d.depth = true;
    }
    if (stencil && s == 0) {
        k->stencil_live = k->stencil_lost = false;
        if (in_scene) k->stencil_pending = true;
        d.stencil = true;
    }
    return d;
}

// Whether a draw that tests or writes depth (`uses_depth`) or uses stencil must have the pending clear drawn first.
inline bool pending_clear_needed(const SurfaceKeep* k, bool uses_depth, bool uses_stencil) {
    return k && ((k->depth_pending && uses_depth) || (k->stencil_pending && uses_stencil));
}

// Whether a scene ending on `k` must draw its pending clear first: it stores, and the part not pending is live, so a
// later scene loads both (begin_scene_modes) and would get back the values the pending clear replaced.
inline bool pending_clear_at_end(const SurfaceKeep* k, bool scene_stores) {
    return k && scene_stores && (k->depth_pending || k->stencil_pending) && (k->depth_live || k->stencil_live);
}

// The scene on `k` ends: a clear still pending has happened, as far as anything after can see.
inline void end_scene_pending(SurfaceKeep* k) {
    if (!k) return;
    k->depth_pending = false;
    k->stencil_pending = false;
}

struct LostCheck {
    bool lost_depth = false;
    bool lost_stencil = false;
    bool first_report = false;
};

inline LostCheck check_lost_keep(SurfaceKeep* k, bool tests_depth, bool tests_stencil) {
    LostCheck r;
    if (!k) return r;
    r.lost_depth = tests_depth && k->depth_lost;
    r.lost_stencil = tests_stencil && k->stencil_lost;
    if (!r.lost_depth && !r.lost_stencil) return r;
    k->keep = true;
    k->keep_confirmed = true;
    k->stored_unloaded = false;
    if (!k->reported) {
        k->reported = true;
        r.first_report = true;
    }
    return r;
}

}  // namespace radical::gfx::gxm
