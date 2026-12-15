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

    // Called when present() advances to the next display buffer.
    void on_present() { pending_ = true; }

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

    // Mark the current frame's backbuffer initialized after a full-target colour clear succeeds
    // (or is queued as a full-target pending colour clear).
    void mark_cleared() { pending_ = false; }

private:
    bool pending_ = true;
};

}  // namespace radical::gfx::gxm
