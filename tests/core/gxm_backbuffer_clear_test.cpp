// Host tests for the GXM per-frame backbuffer initialization state machine.
#include <cstdio>

#include "gfx/gxm/gxm_backbuffer_clear.h"

using namespace radical::gfx::gxm;

int main() {
    int failures = 0;
    auto expect = [&](bool ok, const char* msg) {
        if (!ok) {
            std::fprintf(stderr, "FAIL: %s\n", msg);
            ++failures;
        }
    };

    BackbufferClear bc;
    expect(bc.pending(), "backbuffer clear: starts pending on fresh frame");

    // Offscreen render targets never trigger backbuffer initialization.
    expect(!bc.needs_full_clear_for_clear(false, true, false), "offscreen partial clear does not trigger");
    expect(!bc.needs_full_clear_for_clear(false, false, false), "offscreen depth-only clear does not trigger");
    expect(!bc.needs_full_clear_for_draw(false), "offscreen draw does not trigger");
    expect(bc.pending(), "offscreen ops leave backbuffer clear pending");

    // Full-viewport colour clear satisfies initialization with no extra clear.
    expect(!bc.needs_full_clear_for_clear(true, true, true), "full-viewport backbuffer color clear needs no extra clear");
    bc.mark_cleared();
    expect(!bc.pending(), "mark_cleared clears pending state");
    expect(!bc.needs_full_clear_for_clear(true, true, false), "later partial clear after full clear needs no extra clear");
    expect(!bc.needs_full_clear_for_draw(true), "later draw after full clear needs no extra clear");

    // present() advances to the next ring buffer and re-arms initialization.
    bc.on_present();
    expect(bc.pending(), "on_present re-arms backbuffer clear");

    // Letterboxed/pillarboxed colour clear requires an initial full-target clear first.
    expect(bc.needs_full_clear_for_clear(true, true, false), "partial-viewport color clear needs initial full clear");
    // Depth/stencil-only clear also requires an initial full-target clear first.
    expect(bc.needs_full_clear_for_clear(true, false, true), "full-viewport depth-only clear needs initial full clear");
    expect(bc.needs_full_clear_for_clear(true, false, false), "partial-viewport depth-only clear needs initial full clear");
    bc.mark_cleared();
    expect(!bc.needs_full_clear_for_clear(true, true, false), "second partial clear in same frame needs no extra clear");

    // A draw on the backbuffer without a prior clear (e.g. post-process blit into a letterboxed rect) requires init.
    bc.on_present();
    expect(bc.needs_full_clear_for_draw(true), "first draw on backbuffer needs initial full clear");
    bc.mark_cleared();
    expect(!bc.needs_full_clear_for_draw(true), "subsequent draws in same frame need no extra clear");

    return failures ? 1 : 0;
}
