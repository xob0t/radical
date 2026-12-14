# Engine A/B and cache switches

Use these environment variables to measure a cache or fast path, or to isolate a rendering or physics difference. Unless a row says otherwise, the optimization defaults to on and the table describes what happens when you turn it off. For input scripts, screenshots, traces and state hashes, see [run-harness.md](run-harness.md).

`env_switch` and `env_switch_value` in `runtime/core/env_switch.h` interpret boolean values as follows.

- An unset or empty variable uses the switch's default.
- `0`, `off`, `false` or `no` in any case turns the switch off.
- Any other nonempty value turns the switch on.

"Read" says when the engine reads the variable. **Once** means the first time the path runs. The reader keeps that value for the rest of the process. **Each call** means every time the operation runs.

Some switches also have a test hook (`set_..._for_test`) that overrides the environment in unit tests.

## Sprite spotlights on Vita

On Vita, set `RADICAL_SPRITE_SPOT_SCISSOR=1` to clip additive RGB to the spotlight on large, planar, unbatched `Sprites/Diffuse` sprites. This requires `RADICAL_LIGHT_SCISSOR`. The switch defaults to off. `sprite_spot_scissor_enabled` in `runtime/render/lighting.cpp` reads it once and provides a test hook.

The renderer measures the visible sprite rectangle inside the light's original scissor. It leaves footprints below 16,384 pixels alone. Passes that write alpha still add tinted texture alpha across the original footprint, even if the spotlight misses the visible part of the sprite. Only the RGB draw uses the narrower intersection with the spotlight.

When the precompiled alpha fragment patches successfully, the renderer clips RGB if the intersection covers less than 60% of the visible rectangle. If the fragment is missing, invalid or fails to patch, the renderer replays the base fragment below 50% and draws the original pass otherwise. It never compiles the optional fragment at runtime. RGB-only passes keep the 50% limit and skip the alpha replay.

## Rendering

| Variable | Read | What turning it off does | Reader |
|---|---|---|---|
| `RADICAL_BATCHING` | once | Draws stop being merged into batches: the frame's batching (`batching.cpp:576`), material batching eligibility (`pass_binding.cpp:1535`, `:1550`), tilemap bucketing (`draw_batching_enabled`, `tilemap.cpp:1277`) and canvas overlay compositing (`ui.cpp:4223`). | `runtime/render/batching.cpp:62` |
| `RADICAL_DRAW_PLAN` | once | Material draws without overridden properties stop using the per-material pass draw plan (`execute_pass_draw_plan`). They bind every pass through the general path (`draw_pass_resolved`). | `runtime/render/pass_binding.cpp:1922` |
| `RADICAL_FRUSTUM_CULL` | once | Cameras stop culling renderers against their frustum (`Frustum{}`), and every renderer on a visible layer is collected. | `runtime/render/scene_collect.cpp:45` |
| `RADICAL_LIGHT_SCISSOR` | once (test hook) | ForwardAdd point and spot light passes stop clipping to the light's projected screen-space scissor rect and draw across the full viewport. | `runtime/render/lighting.cpp` (`light_scissor_enabled`) |
| `RADICAL_SPRITE_ONEPASS_LIGHTS` | once (test hook) | Default on on PS Vita, off on PC. For any ForwardBase material whose `VERTEXLIGHT_ON` vertex variant reads `unity_4LightPosX0`, evaluates up to 4 vertex lights in ForwardBase — non-cookie point and cone-weighted spot lights on small renderers, plus wide room-spanning point lights whose renderers fit well inside range — folding overflow into SH and enabling dynamic batching of consecutive `Sprites/Diffuse` sprites sharing the same light set, while keeping localized lights on large quads and custom-cookie lights in scissored ForwardAdd. Turning it off falls back to standard multi-pass ForwardAdd draws. | `runtime/render/lighting.cpp` (`sprite_onepass_lights_enabled`) |
| `RADICAL_CULL_CACHE` | once | The scene collector and the mask pass stop using the per-layer active-renderer indices and their culling-mask early-outs (`use_fast`). They collect from the class-wide renderer lists, refreshed every frame. This also turns off the static sprite batch cache and scan prefetching, which only run on the cached path. | `runtime/render/sprite.cpp:508` |
| `RADICAL_CULL_PREFETCH` | once | The cull and batching scans stop prefetching the next renderers' data. | `runtime/render/scene_collect.cpp:803` |
| `RADICAL_SPRITE_BATCH_EXTENDED` | once (test hook) | `SpriteRenderer` CPU-transform batching goes back to axis-aligned sprites with non-`_Flip` shaders only. With it on, `_Flip` shaders such as `Sprites/Default` and general affine or rotated transforms batch too. | `runtime/render/sprite.cpp:1378` |
| `RADICAL_SPRITE_STATIC_BATCH` | once (test hook) | Stops keeping consecutive unchanged sprite runs in GPU buffers (`StaticSpriteBatchCache`, 1 MiB budget). They're rebuilt as transient batches every frame. | `runtime/render/sprite.cpp:1390` |
| `RADICAL_SHAPE_CACHE` | once | A `SpriteShapeRenderer` whose geometry was committed with `Prepare()` stops drawing from its cached vertex and index buffers. Its geometry is validated and staged every frame. | `runtime/render/sprite.cpp:2051` |
| `RADICAL_TILEMAP_ANIM_CACHE` | once (test hook) | Animated tilemap chunks stop keeping per-frame geometry snapshots (6 MiB GPU budget across all tilemaps) and rebuild when the animation frame changes. | `runtime/render/tilemap.cpp:62` |
| `RADICAL_CANVAS_CACHE` | once | uGUI canvases stop keeping their batched geometry between frames (`CanvasDrawCache`) and rebuild it every frame. This also stops overlay canvases being composited together. | `runtime/render/ui.cpp:569` |
| `RADICAL_PARTICLE_MULTICAM_CACHE` | once (test hook) | Stops reusing same-frame particle vertex/index transient buffer spans across cameras (`ParticleGeomCache`) and rebuilds/uploads particle vertices on every camera pass. | `runtime/particles/render.cpp` |
| `RADICAL_PARTICLE_FRUSTUM_CULL` | once (test hook) | Stops culling individual off-screen particles against the active camera's frustum in `append_quads_impl` before sorting and vertex generation. Also turned off when `RADICAL_FRUSTUM_CULL=0`. | `runtime/particles/render.cpp` |
| `RADICAL_SCENE_PREWARM` | each call | Scene loads (and the first-use preload) stop uploading the textures that renderers reference ahead of time (`prewarm_objects_textures`, `prewarm_scene_textures`). Textures then upload on their first draw. | `runtime/render/scene_prewarm.cpp` |
| `RADICAL_CDRAM_LRU_EVICT` | each call | Disables the cold-LRU CDRAM eviction fallback (`reclaim_cold_textures`) under device-memory pressure while keeping never-drawn prewarm reclaim and temporary RT pool reclaim intact. Drawn idle reloadable textures then stay resident in CDRAM and new allocations spill to slower memory (LPDDR on Vita). | `runtime/render/scene_prewarm.cpp` |
| `RADICAL_TEXTURE_SUBST_VERIFY` | on open | Overrides per-texture stored-byte SHA-256 verification when loading from a texture substitution pack (`open_for_data`). Default is off for bound packs (staged data carrying `radical-textures.required`, whose manifest SHA-256 and container sizes are verified at open) and on for unbound packs. Set to `1` to force per-texture stored-byte SHA-256 checks on bound packs, or `0` to skip them on unbound packs. | `runtime/render/texture_subst.cpp` |
| `RADICAL_SHADER_PREWARM_POSTFX` | once | Turns off post-process shader discovery during scene loads (shaders that a `PostProcessLayer` or `PostProcessResources` names, `runtime/assets/scene.cpp:441`) and their warm-up. It also stops the pre-creation of post-effect temporary render textures and the idle byte budget of the temporary pool: an idle temporary is then released after 15 frames (`renderer.cpp:232`). On the Vita it also turns off the lazy program layout of shaders that are loaded (`shader.cpp:2315`). | `runtime/render/shader.cpp:670` |

On the Vita host, `RADICAL_SHADER_CACHE=<path>` names the precompiled GXP cache to use instead of the host config's `shader_cache` or the VPK's `app0:shader-cache.bin`, and `RADICAL_SHADER_CACHE=none` uses no precompiled cache, so programs compile at run time. It's read at start-up (`hosts/vita/game_main.cpp:1467`). It is a path, not a switch, so the rule above doesn't apply to it.

## Physics2D

| Variable | Read | What it does | Reader |
|---|---|---|---|
| `RADICAL_PHYSICS2D_SUBSTEP_CACHE` | once (test hook) | Turning it off drops the dirty-tracking caches across frames and sub-steps: the pose and joint sync by physics-transform/layer/shape/joint generation (`physics_transform_change_generation`, live-joint fast path), the incremental trigger pass and the cached overlap tests. Each step then rebuilds that state from scratch, and the pose sync checks every collider on every step, so it also remakes fixtures for the few 1e-5 units a body's Transform trails it after the step's write, which the cached sync leaves alone. | `runtime/physics2d/world.cpp:147` |
| `RADICAL_PHYSICS2D_EVENT_HASH=1` or `=2` | once | Diagnostic, not a cache, and off by default; any value the rule reads as off leaves it off. Logs a hash of the active contact pairs and of the delivered events. A value starting with `2` logs every step, any other value that turns it on logs only steps that have events, and either logs a final summary (`physics2d-hash`, `physics2d-delivered`). | `runtime/physics2d/world.cpp:3018` |

## Assets and audio

| Variable | Read | What turning it off does | Reader |
|---|---|---|---|
| `RADICAL_UNLOAD_UNUSED_ASSETS` | each call | `Resources.UnloadUnusedAssets` and the engine's own scene-transition unloads free nothing. They only run the transition GC (`gc::collect_at_transition`). | `runtime/player/player.cpp:4847` |
| `RADICAL_UNLOAD_SLOT_MARKS` | once | The unload's reachability marks go back to hash sets of object pointers instead of an array indexed by the objects' registry slots. Same result, slower. | `runtime/player/player.cpp` (`unload_unused_assets`) |
| `RADICAL_UNLOAD_BATCH_FORGET` | once | Each Texture, Material, Mesh, Sprite, AnimationClip, RuntimeAnimatorController, and AudioClip the unload retires is forgotten by its own sweep over every Material, Camera, PropertyBlock, CanvasRenderer, UI cache, Sprite, Renderer, MeshFilter, Tilemap, static sprite batch, Animator, AnimatorController, and AudioSource, instead of one sweep per subsystem after the retire loop (`render::RenderForgetBatch`, `AnimationForgetBatch`, `audio::ClipForgetBatch`). | `runtime/player/player.cpp` (`unload_unused_assets`) |
| `RADICAL_UNLOAD_FAST_REF_SCAN` | once (test hook) | Managed field reachability scanning (`assets::for_each_managed_object_ref` / `ManagedRefScanSession`) stops using per-class precomputed `RefScanPlan` offset tables, effectively-sealed zero-ref pruning, acyclic chain fast paths, and batched `resolve_live_object_ptrs`, and walks every `FieldPlan` with a per-instance `std::unordered_set` instead. | `runtime/assets/managed_fields.cpp` (`fast_ref_scan_enabled`) |
| `RADICAL_UNLOAD_SINGLE_GC` | once | With an incremental GC, the unload's wrapper probe runs a full collection before it demotes the wrappers to weak handles, as well as the one after. The first only finished the cycle in progress, which the second (Boehm's `GC_gcollect`) does itself before it clears the marks and marks the whole heap again. | `runtime/scripting/managed.cpp` (`probe_wrappers_for_unload`) |
| `RADICAL_AUDIO_ASYNC_FSB5` | each call | A non-streaming `CreateFsb5Clip` reads its subsound on the main thread instead of the mixer's loader thread. The bank-path lookup cache is skipped too. Frame-driven runs (`RADICAL_AUDIO=wav:`, a deterministic null mixer) load synchronously whatever this is set to. | `runtime/audio/audio.cpp:181` |
| `RADICAL_AUDIO_ASYNC_LAZY` | each call | Lazy non-streaming `AudioClip`s (`RADICAL_AUDIO_PRELOAD=0` or `preloadAudioData=false`) read synchronously on the main thread at first `Play`/`PlayOneShot` instead of queuing onto the mixer's loader thread. Frame-driven runs (`RADICAL_AUDIO=wav:`, `RADICAL_AUDIO_CLOCK=frames`, or a deterministic null mixer) always load synchronously. | `runtime/audio/audio.cpp:186` |
| `RADICAL_AUDIO_VORBIS_SHARED` | once | Each Vorbis decoder unpacks its setup header's codebooks and builds their decode tables itself, instead of sharing one copy per setup header. | `runtime/audio/decoder.cpp:408` |
| `RADICAL_AUDIO_PRELOAD` | each call | Turning it off (`0`) disables eager `AudioClip` `m_PreloadAudioData` loading at scene load so clips load lazily on first `Play`, reducing boot/scene-load C-heap spikes on constrained targets. | `runtime/audio/audio.cpp:171` |
| `RADICAL_AUDIO_KEEP_COMPRESSED` | each call | Default off; turning it on (`1`) keeps `DecompressOnLoad` `AudioClip`s in their compressed format (`CompressedInMemory`) instead of expanding them to PCM16 on load, cutting C-heap audio memory on constrained targets. Keeps the decode-once PCM cache (`#589`) active unless `RADICAL_AUDIO_DECODE_CACHE=0` is also set. | `runtime/audio/audio.cpp:177` |

## Animation

| Variable | Read | What turning it off does | Reader |
|---|---|---|---|
| `RADICAL_ANIM_SKIP_UNCHANGED` | once (test hook) | Stops skipping unchanged Animator writes (`Kind::Active`, `Transform` pose — excluding `RectTransform` position, `Behaviour::enabled`, `Renderer::enabled`, `Kind::FloatField`, `SpriteRenderer::sprite`, `Collider2D` properties, and audited `Renderer`/`SpriteRenderer`/`CanvasGroup`/`TrailRenderer` registered properties) when no external or shared-Animator write and no bound-object retirement occurred in that domain since this Animator's last clean write pass, including the whole-Animator O(1) skip on held single-clip frames. Every slot then resolves its target and runs `write_slot` every frame. | `runtime/animation/animator.cpp` (`skip_unchanged_enabled`) |

## Other switches

`RADICAL_ANIM_TRACE` (`runtime/animation/animator_binding.cpp:1139`, `runtime/animation/animator_timeline.cpp:72`, [run-harness.md](run-harness.md)) uses the same rule with a default of off, so `RADICAL_ANIM_TRACE=0` leaves tracing off.

Not every `RADICAL_*` variable follows the rule. Many take a number, a path or a list, and some older diagnostics turn on only for the exact value `1` (`RADICAL_PROFILE`, `RADICAL_LOG_FIELDS`). Check the reader before setting a variable that isn't on this page to `0`.

## Adding or retiring a switch

- A new switch keeps the new path on by default, reads its value with `env_switch` (`runtime/core/env_switch.h`) and logs once when it is turned off, as `RADICAL_BATCHING` does. Add it to this page in the same PR.
- To check that a cache changes nothing, run the same route with and without the switch under `RADICAL_FIXED_DT` with `RADICAL_STATE_HASH=1` and screenshots, and compare the runs with `tools/state_diff.py` ([run-harness.md](run-harness.md#state-hash)). The gate ([gate.md](gate.md)) A/Bs builds, not switches.
- Retire a switch only after deciding that its fallback path has no use left. Remove one path per PR, with a full gate and performance evidence for the path that stays. A port or a bench may still set the variable, so search the ports' scripts and docs too.
