#pragma once

namespace radical::gfx::gxm {

// Tracks whether the current frame's backbuffer still needs an initial full-target transparent-black clear
// before a partial-viewport clear, draw, or empty present, matching D3D11Device::start_backbuffer_frame().
// On Vita GXM the display ring buffers keep their prior contents across frames and sceGxmSetRegionClip
// clips at 32x32 tile granularity, so borders outside a letterboxed/pillarboxed camera viewport (such as
// 16:9 960x540 inside Vita's 960x544 display) otherwise retain stale pixels from earlier frames.
class BackbufferClear {
public:
    bool pending() const { return pending_; }

    // Called at the end of present() whether queue submission succeeded (advancing to the next ring
    // buffer) or failed (reusing the same buffer for the next logical frame).
    void on_present() { pending_ = true; }

    // True when a combined colour + depth/stencil clear quad can write colour without being depth-clipped.
    static bool valid_clear_depth(bool clear_depth, float z) {
        return !clear_depth || (z >= 0.0f && z <= 1.0f);
    }

    // True when a clear on the backbuffer needs a full-target {0,0,0,0} colour clear first.
    // A full-viewport colour clear already overwrites every pixel and satisfies initialization itself.
    bool needs_full_clear_for_clear(bool is_backbuffer, bool color, bool full_viewport) const {
        if (!pending_ || !is_backbuffer) return false;
        return !(color && full_viewport);
    }

    // True when a draw or empty present on the backbuffer needs a full-target {0,0,0,0} colour clear first.
    // Never infer full-screen coverage from a draw.
    bool needs_full_clear_for_draw(bool is_backbuffer) const {
        return pending_ && is_backbuffer;
    }

    // True when present() must open a backbuffer scene (either nothing drew into the backbuffer yet,
    // or initialization is still pending, e.g., after a failed prior present reused the same buffer).
    bool needs_present_scene(bool back_drawn) const {
        return !back_drawn || pending_;
    }

    // Mark the current frame's backbuffer initialized only after a full-target colour clear succeeds.
    void mark_cleared() { pending_ = false; }

private:
    bool pending_ = true;
};

}  // namespace radical::gfx::gxm
