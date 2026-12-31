// Host tests for the GXM per-frame backbuffer initialization state machine.
#include <cstdio>
#include <limits>

#include "gfx/gxm/gxm_backbuffer_clear.h"
#include "test_runner.h"

using namespace radical::gfx::gxm;

RADICAL_TEST_MAIN() {
    int failures = 0;
    auto expect = [&](bool ok, const char* msg) {
        if (!ok) {
            std::fprintf(stderr, "FAIL: %s\n", msg);
            ++failures;
        }
    };

    BackbufferClear bc;
    expect(bc.pending(), "backbuffer clear: starts pending on fresh frame");
    expect(bc.needs_present_scene(false) && bc.needs_present_scene(true),
           "pending clear requires present scene even if back_drawn stayed true");

    // Offscreen render targets never trigger backbuffer initialization.
    expect(!bc.needs_full_clear_for_clear(false, true, false), "offscreen partial clear does not trigger");
    expect(!bc.needs_full_clear_for_clear(false, false, false), "offscreen depth-only clear does not trigger");
    expect(!bc.needs_full_clear_for_draw(false), "offscreen draw does not trigger");
    expect(bc.pending(), "offscreen ops leave backbuffer clear pending");

    // Full-viewport colour clear satisfies initialization only once submitted.
    expect(!bc.needs_full_clear_for_clear(true, true, true), "full-viewport backbuffer color clear needs no extra clear");
    expect(bc.pending(), "before submission succeeds, lazy/full clear leaves pending set");
    bc.mark_cleared();
    expect(!bc.pending(), "mark_cleared clears pending state");
    expect(!bc.needs_present_scene(true), "initialized backbuffer with back_drawn=true needs no extra present scene");
    expect(bc.needs_present_scene(false), "back_drawn=false still needs a present scene");
    expect(!bc.needs_full_clear_for_clear(true, true, false), "later partial clear after full clear needs no extra clear");
    expect(!bc.needs_full_clear_for_draw(true), "later draw after full clear needs no extra clear");

    // present() advances (or fails and reuses the buffer) and re-arms initialization.
    bc.on_present();
    expect(bc.pending(), "on_present re-arms backbuffer clear");
    expect(bc.needs_present_scene(true), "failed present (back_drawn still true) re-arms present scene");

    // Failed submission leaves pending armed so a subsequent clear/draw/present retries.
    expect(bc.needs_full_clear_for_clear(true, true, false), "partial-viewport color clear needs initial full clear");
    expect(bc.pending(), "without mark_cleared (failed quad submission), pending stays armed");
    expect(bc.needs_full_clear_for_draw(true), "subsequent draw still sees pending after failed clear submission");
    bc.mark_cleared();
    expect(!bc.needs_full_clear_for_clear(true, true, false), "second partial clear in same frame needs no extra clear");

    // Depth/stencil-only clear requires initial full clear first.
    bc.on_present();
    expect(bc.needs_full_clear_for_clear(true, false, true), "full-viewport depth-only clear needs initial full clear");
    expect(bc.needs_full_clear_for_clear(true, false, false), "partial-viewport depth-only clear needs initial full clear");
    bc.mark_cleared();
    expect(!bc.needs_full_clear_for_draw(true), "subsequent draws in same frame need no extra clear");

    // Combined clear depth validation rejects out-of-range / NaN / Inf depth when depth clear is active.
    constexpr float nan = std::numeric_limits<float>::quiet_NaN();
    constexpr float inf = std::numeric_limits<float>::infinity();
    expect(BackbufferClear::valid_clear_depth(true, 0.0f), "depth 0.0 is valid");
    expect(BackbufferClear::valid_clear_depth(true, 0.5f), "depth 0.5 is valid");
    expect(BackbufferClear::valid_clear_depth(true, 1.0f), "depth 1.0 is valid");
    expect(!BackbufferClear::valid_clear_depth(true, -0.01f), "negative depth rejected for combined clear");
    expect(!BackbufferClear::valid_clear_depth(true, 1.01f), "depth > 1 rejected for combined clear");
    expect(!BackbufferClear::valid_clear_depth(true, nan), "NaN depth rejected for combined clear");
    expect(!BackbufferClear::valid_clear_depth(true, inf), "+Inf depth rejected for combined clear");
    expect(!BackbufferClear::valid_clear_depth(true, -inf), "-Inf depth rejected for combined clear");
    expect(BackbufferClear::valid_clear_depth(false, nan), "stencil-only clear ignores invalid z");

    return failures ? 1 : 0;
}
