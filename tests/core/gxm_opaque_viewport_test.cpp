// Host tests for the alpha of the GXM backbuffer during one scene.
#include <cstdio>
#include <limits>

#include "gfx/gxm/gxm_opaque_viewport.h"
#include "test_runner.h"

using namespace radical;

RADICAL_TEST_MAIN() {
    int failures = 0;
    auto expect = [&](bool ok, const char* msg) {
        if (!ok) {
            std::fprintf(stderr, "FAIL: %s\n", msg);
            ++failures;
        }
    };
    gfx::gxm::OpaqueViewport proof;
    const gfx::Viewport v{0, 2, 960, 540};
    auto clear = [&]() { proof.clear(v, 960, 544, 0, 1); };
    expect(!proof.covers(v, v), "opaque viewport: new scene starts unknown");
    clear();
    expect(proof.covers(v, v) && !proof.covers({0, 0, 960, 540}, v) &&
               !proof.covers(v, {0, 0, 960, 540}) && !proof.covers(v, {0, 2, 959, 540}) &&
               !proof.covers(v, {1, 2, 960, 540}) && !proof.covers(v, {0, 2, 960, 541}),
           "opaque viewport: exact match including letterbox offset");
    proof.reset();
    expect(!proof.covers(v, v), "opaque viewport: scene split or failed clear forgets the prior proof");
    proof.clear({0, 0, 960, 544}, 960, 544, 1, 1);
    expect(proof.covers({0, 0, 960, 544}, {0, 0, 960, 544}), "opaque viewport: inclusive far and near depth bounds");
    expect(proof.covers(v, v) && !proof.covers({0, 0, 960, 544}, v) && !proof.covers(v, {0, 0, 960, 544}) &&
               !proof.covers({0, 2, 960, 543}, {0, 2, 960, 543}) &&
               !proof.covers({-1, 2, 960, 540}, {-1, 2, 960, 540}) &&
               !proof.covers({0, 2, 0, 540}, {0, 2, 0, 540}),
           "opaque viewport: full-target clear covers matching sub-viewports within cleared area");
    constexpr float nan = std::numeric_limits<float>::quiet_NaN();
    constexpr float inf = std::numeric_limits<float>::infinity();
    bool rejected = true;
    for (float z : {-inf, -0.01f, 1.01f, inf, nan}) {
        clear();
        proof.clear(v, 960, 544, z, 1);
        rejected &= !proof.covers(v, v);
    }
    for (float a : {-inf, 0.0f, 0.9999f, 1.01f, inf, nan}) {
        clear();
        proof.clear(v, 960, 544, 0, a);
        rejected &= !proof.covers(v, v);
    }
    expect(rejected, "opaque viewport: invalid vertex depth or alpha invalidates the clear");
    constexpr int mx = std::numeric_limits<int>::max();
    const gfx::Viewport invalid[] = {{-1, 0, 960, 544}, {0, -1, 960, 544}, {0, 0, 0, 544}, {0, 0, 960, -1},
                                     {1, 0, 960, 544}, {0, 5, 960, 540}, {mx, 0, 2, 1}, {0, mx, 1, 2},
                                     {1, 0, mx, 1}, {0, 1, 1, mx}};
    rejected = true;
    for (const auto& bad : invalid) {
        clear();
        proof.clear(bad, 960, 544, 0, 1);
        rejected &= !proof.covers(bad, bad) && !proof.covers(v, v);
    }
    expect(rejected, "opaque viewport: reject empty, overflowing and clipped viewports");

    // Every legal blend factor, operation and colour mask. Surviving writes must keep alpha saturated.
    bool ok = true;
    for (int src = 0; src <= 10; ++src)
        for (int dst = 0; dst <= 10; ++dst)
            for (int op = 0; op <= 4; ++op)
                for (int mask = 0; mask < 16; ++mask) {
                    gfx::BlendState b;
                    b.src_alpha = src;
                    b.dst_alpha = dst;
                    b.op_alpha = op;
                    b.write_mask = mask;
                    clear();
                    proof.draw(b);
                    const bool keep = !(mask & 1) || (op == 0 && src == 1 && (dst == 1 || dst == 10));
                    ok &= keep == proof.covers(v, v);
                    proof.draw({});
                    proof.draw(b);
                    ok &= !proof.covers(v, v);
                }
    expect(ok, "opaque viewport: only preserving blends retain the proof and no draw establishes it");
    gfx::Program ps;
    ps.blend_override = true;
    ps.blend.dst_alpha = 10;
    gfx::BlendState draw;
    clear();
    proof.draw(gfx::draw_blend(&ps, draw));
    expect(proof.covers(v, v), "opaque viewport: program can override replacement with source-over");
    ps.blend.dst_alpha = 0;
    draw.dst_alpha = 1;
    draw.write_mask = 14;
    proof.draw(gfx::draw_blend(&ps, draw));
    expect(proof.covers(v, v), "opaque viewport: draw write mask overrides program write mask");
    draw.write_mask = 15;
    proof.draw(gfx::draw_blend(&ps, draw));
    expect(!proof.covers(v, v), "opaque viewport: replacement override invalidates additive draw");
    return failures ? 1 : 0;
}
