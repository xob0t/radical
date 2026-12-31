// Unit tests for first_use complement read-ahead filtering (runtime/player/first_use.h).
#include <cstdio>
#include <memory>
#include <string>

#include "gfx/device.h"
#include "player/first_use.h"
#include "render/objects.h"
#include "test_runner.h"

namespace {

int g_passed = 0, g_failed = 0;

void expect(bool ok, const std::string& what) {
    if (ok) {
        g_passed++;
    } else {
        g_failed++;
        std::printf("FAILED: %s\n", what.c_str());
    }
}

}  // namespace

RADICAL_TEST_MAIN() {
    using radical::first_use::keep_complement_texture;
    using radical::render::Texture2D;

    // 1. P (`in_load == true`) texture whose Texture2D asset was NEVER loaded during the scene load
    //    (e.g. another route): dropped from post-load read-ahead.
    expect(!keep_complement_texture(/*in_load=*/true, nullptr),
           "in_load texture not loaded by this scene is skipped (other route)");

    // 2. P (`in_load == true`) texture loaded in memory during scene load, NOT uploaded yet, AND NOT
    //    flagged as prewarm_deferred (e.g. referenced by an inactive boss/prefab GameObject or
    //    MonoBehaviour that scene_prewarm skipped): MUST stay in post-load read-ahead so its first
    //    draw avoids a synchronous storage read.
    {
        Texture2D tex;
        tex.source_loaded = false;
        tex.deferred_prewarm_scene = 0;
        expect(keep_complement_texture(/*in_load=*/true, &tex),
               "in_load texture loaded but unuploaded (inactive prefab/MonoBehaviour) stays in read-ahead");
    }

    // 3. P (`in_load == true`) texture loaded in memory and deferred by scene_prewarm due to budget:
    //    stays in post-load read-ahead.
    {
        Texture2D tex;
        tex.source_loaded = false;
        tex.deferred_prewarm_scene = 7;
        expect(keep_complement_texture(/*in_load=*/true, &tex),
               "in_load texture deferred by scene_prewarm stays in read-ahead");
    }

    // 4. P (`in_load == true`) texture already uploaded (`source_loaded == true`) or with a live
    //    GPU texture or texture-pack stand-in: skipped.
    {
        Texture2D uploaded;
        uploaded.source_loaded = true;
        expect(!keep_complement_texture(/*in_load=*/true, &uploaded),
               "in_load texture already source_loaded is skipped");

        Texture2D mutated;
        mutated.source_loaded = false;
        mutated.revoke_prewarm_eviction(/*content_mutated=*/true);
        expect(!keep_complement_texture(/*in_load=*/true, &mutated),
               "in_load texture mutated by script (revoke_prewarm_eviction) is skipped");

        Texture2D with_gpu;
        with_gpu.source_loaded = false;
        with_gpu.tex = std::make_unique<radical::gfx::Texture>();
        expect(!keep_complement_texture(/*in_load=*/true, &with_gpu),
               "in_load texture already resident on GPU is skipped");

        Texture2D pack_backed;
        pack_backed.source_loaded = false;
        pack_backed.pack_source = 3;
        expect(!keep_complement_texture(/*in_load=*/true, &pack_backed),
               "in_load texture backed by texture_pack is skipped");

        Texture2D destroyed;
        destroyed.source_loaded = false;
        destroyed.destroyed = true;
        expect(!keep_complement_texture(/*in_load=*/true, &destroyed),
               "in_load destroyed texture is skipped");
        expect(!keep_complement_texture(/*in_load=*/false, &destroyed),
               "non-P destroyed texture is skipped");
    }

    // 5. Non-P (`in_load == false`) first-use texture: kept when not yet loaded or loaded-but-unuploaded,
    //    skipped once uploaded / GPU-resident / pack-backed.
    {
        expect(keep_complement_texture(/*in_load=*/false, nullptr),
               "non-P texture not yet loaded stays in read-ahead");

        Texture2D unloaded;
        unloaded.source_loaded = false;
        expect(keep_complement_texture(/*in_load=*/false, &unloaded),
               "non-P texture loaded but unuploaded stays in read-ahead");

        Texture2D uploaded;
        uploaded.source_loaded = true;
        expect(!keep_complement_texture(/*in_load=*/false, &uploaded),
               "non-P texture already source_loaded is skipped");
    }

    std::printf("first_use: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
