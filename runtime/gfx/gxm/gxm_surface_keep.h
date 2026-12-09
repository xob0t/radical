#pragma once
// Depth/stencil retention and discard state machine for tile-based sceGxm surfaces.
// Header-only (zero Vita SDK dependencies) so host unit tests can verify scene-split
// stencil retention, active-scene discard ordering, and no-op background clear skipping.

#include <cstdint>

namespace radical::gfx::gxm {

struct SurfaceKeep {
    bool keep = false;          // its scenes store depth and stencil across splits
    bool depth_live = false;    // its depth may hold values other than the background, 0.0f
    bool stencil_live = false;  // its stencil may hold values other than 0
    bool depth_lost = false;    // a scene ended with live depth and didn't store it: surface holds 0.0f
    bool stencil_lost = false;  // the same for stencil
    bool reported = false;      // a draw that tested what a split dropped was logged
};

struct SceneKeepModes {
    bool stores = false;
    bool loads = false;
};

inline SceneKeepModes begin_scene_modes(const SurfaceKeep* k) {
    SceneKeepModes m;
    m.stores = k && k->keep;
    m.loads = m.stores && (k->depth_live || k->stencil_live);
    return m;
}

// Updates live/lost flags when a scene ends on `k`. Returns true when live depth or stencil was dropped.
inline bool end_scene_keep(SurfaceKeep* k, bool scene_stores) {
    if (!k || scene_stores || (!k->depth_live && !k->stencil_live)) return false;
    if (k->depth_live) k->depth_lost = true;
    if (k->stencil_live) k->stencil_lost = true;
    k->depth_live = false;
    k->stencil_live = false;
    return true;
}

// Retains stencil from its first use so a subsequent scene split (target switch, readback,
// or upload-triggered finish) never loses stencil on the first frame. Returns true when an
// already-open non-storing scene should be split before the stencil draw so the stencil scene
// starts with ForceStore enabled (only when depth isn't already live in that scene).
inline bool keep_on_stencil_use(SurfaceKeep* k, bool has_stencil, bool in_scene) {
    if (!k || !has_stencil || k->keep) return false;
    k->keep = true;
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
    k->depth_live = false;
    k->stencil_live = false;
    k->depth_lost = false;
    k->stencil_lost = false;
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
    if (!k->reported) {
        k->reported = true;
        r.first_report = true;
    }
    return r;
}

}  // namespace radical::gfx::gxm
