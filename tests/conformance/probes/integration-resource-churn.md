Runs five waves of spawning and destroying hierarchies plus runtime Texture2D, Sprite, Material,
and Mesh assets (mixing deferred Destroy and DestroyImmediate), checking live component counts
and stale references after each wave, then verifies Resources.UnloadUnusedAssets preserves a
referenced sentinel while completing cleanly.
