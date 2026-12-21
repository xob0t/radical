# Engine A/B and cache switches

Use these environment variables to measure a cache or fast path, or to isolate a rendering or physics difference. Unless a row says otherwise, the optimization defaults to on and the table describes what happens when you turn it off. For input scripts, screenshots, traces and state hashes, see [run-harness.md](run-harness.md).

`env_switch` and `env_switch_value` in `runtime/core/env_switch.h` interpret boolean values as follows.

- An unset or empty variable uses the switch's default.
- `0`, `off`, `false` or `no` in any case turns the switch off.
- Any other nonempty value turns the switch on.

"Read" says when the engine reads the variable. **Once** means the first time the path runs. The reader keeps that value for the rest of the process. **Each call** means every time the operation runs.

Some switches also have a test hook (`set_..._for_test`) that overrides the environment in unit tests.

## Default spotlight cookie

`RADICAL_DEFER_SPOT_COOKIE=1` delays uploading the scene’s built-in spotlight texture until a pass samples it. The switch defaults to off. `add_block` in `runtime/render/lighting.cpp` reads it once when building the first additive spotlight.

GXM checks the compiled program’s sampler bindings. Analytic lighting and light grids can leave the texture unused for the entire scene. A later pass that reads the slot still gets the texture. Backends without sampler reflection assume every declared slot is read. Custom scene cookies and textures assigned directly to a light keep their usual upload timing.

## Sprite spotlights on Vita

On Vita, set `RADICAL_SPRITE_SPOT_SCISSOR=1` to clip additive RGB to the spotlight on large, planar, unbatched `Sprites/Diffuse` sprites. This requires `RADICAL_LIGHT_SCISSOR`. The switch defaults to off. `sprite_spot_scissor_enabled` in `runtime/render/lighting.cpp` reads it once and provides a test hook.

The renderer measures the visible sprite rectangle inside the light's original scissor. It leaves footprints below 16,384 pixels alone. Passes that write alpha still add tinted texture alpha across the original footprint, even if the spotlight misses the visible part of the sprite. Only the RGB draw uses the narrower intersection with the spotlight.

When the precompiled alpha fragment patches successfully, the renderer clips RGB if the intersection covers less than 60% of the visible rectangle. If the fragment is missing, invalid or fails to patch, the renderer replays the base fragment below 50% and draws the original pass otherwise. It never compiles the optional fragment at runtime. RGB-only passes skip the alpha replay and normally use the 50% limit.

With `RADICAL_SPRITE_SPOT_OPAQUE=1`, GXM can skip the alpha replay when the destination alpha is already one. This switch defaults to off. `GxmDevice::init` in `runtime/gfx/gxm/device_gxm.cpp` reads it at device creation. Enable both scissor switches above to use it.

Tracking starts with a successful opaque colour clear of the backbuffer viewport. Draws that mask alpha or preserve it with additive or premultiplied source-over blending keep the viewport opaque. The renderer checks that the scene and viewport still qualify for each light. It can omit a missed cone or submit one clipped draw with the original write mask if the estimated saving is at least 8,192 pixels before tile rounding. This threshold also applies to RGB-only passes on a confirmed opaque viewport. Render textures and scenes without a matching opaque clear use the usual replay rules.

### Approximate sprite lighting on Vita

`RADICAL_SPRITE_LIGHT_GRID` accepts `16` or `24` for the distance in screen pixels between lighting samples. Other values, including `0` and unset, disable the grid. GXM reads this at device creation. It requires `RADICAL_LIGHT_SCISSOR=1`, `RADICAL_SPRITE_SPOT_SCISSOR=1` and `RADICAL_SPRITE_SPOT_OPAQUE=1`.

`RADICAL_GRID_NEON=1` evaluates four grid samples at a time on Vita. Default off, read on the first supported grid. The spacing, eligible sprites and shader stay the same. Reciprocal and inverse square root estimates can change rounding of the 8-bit light samples.

`RADICAL_GRID_FUSED` (default on, read once in `draw_light_grid`, `runtime/render/pass_binding.cpp`) fuses `ForwardBase` and the additive light grid into one pass (`sprite_grid_base_program`) for eligible non-overlapping quad sprites when `RADICAL_SPRITE_LIGHT_GRID` is enabled. Set `RADICAL_GRID_FUSED=0` to draw `ForwardBase` separately and apply the grid in a second additive pass.

On an opaque backbuffer, eligible plain orthographic sprites with three to 32 additive point or ordinary spot lights can draw one additive pass. The CPU evaluates those lights at grid nodes and the GPU interpolates their sum. Sprite texture, tint, silhouette and base pass retain their original resolution. By default the grid accepts pixel snapping and up to 128 vertices. Custom cookies, render textures, unsupported state, a busy upload buffer or a missing precompiled grid fragment keep the ordinary lighting path.

`RADICAL_GRID_COMPLEX=1` allows the grid to check up to 1,024 sprite vertices. Ordinary spotlight scissoring keeps its 32-vertex limit. `RADICAL_GRID_TWO=1` allows two additive lights on eligible sprites when the sprite's clipped, padded bounding rectangle covers at least one eighth of the viewport. `RADICAL_GRID_SPOT=1` also allows a single ordinary spotlight on eligible sprites when both the sprite's clipped rectangle and the spotlight's illuminated footprint cover at least one eighth of the viewport (smaller cones stay on the scissored per-pixel pass). All three switches default off and are read on the first grid attempt. Larger meshes take longer to check, and building a grid for one or two lights can add CPU work on CPU-bound scenes.

Use `16` for finer highlights or `24` to reduce CPU work. Both can soften narrow lights, change rounding or cause small changes as the camera moves. The sum saturates at four per channel before tinting. Rebuild the offline shader cache to include the optional fragment. GXM never compiles it during play.

## Rendering

| Variable | Read | Behavior | Reader |
|---|---|---|---|
| `RADICAL_BATCHING` | once | Disables frame and material batching, tilemap bucketing and canvas overlay compositing. | `runtime/render/batching.cpp` (`batching_enabled`) |
| `RADICAL_DRAW_PLAN` | once | Material draws without overridden properties stop using the per-material pass draw plan (`execute_pass_draw_plan`). They bind every pass through the general path (`draw_pass_resolved`). | `runtime/render/pass_binding.cpp` (`draw_plan_enabled`) |
| `RADICAL_FRUSTUM_CULL` | once | Cameras stop culling renderers against their frustum (`Frustum{}`), and every renderer on a visible layer is collected. | `runtime/particles/render.cpp` (`particle_frustum_cull_enabled`), `runtime/render/scene_collect.cpp` (`frustum_culling_enabled`) |
| `RADICAL_LIGHT_SCISSOR` | once (test hook) | ForwardAdd point and spot light passes stop clipping to the light's projected screen-space scissor rect and draw across the full viewport. | `runtime/render/lighting.cpp` (`light_scissor_enabled`) |
| `RADICAL_SPRITE_ONEPASS_LIGHTS` | once (test hook) | Enabled by default on PS Vita and disabled by default on PC. For any ForwardBase material whose `VERTEXLIGHT_ON` vertex variant reads `unity_4LightPosX0`, evaluates up to 4 vertex lights in ForwardBase — non-cookie point and cone-weighted spot lights on small renderers, plus wide room-spanning point lights whose renderers fit well inside range — folding overflow into SH and enabling dynamic batching of consecutive `Sprites/Diffuse` sprites sharing the same light set, while keeping localized lights on large quads and custom-cookie lights in scissored ForwardAdd. Turning it off falls back to standard multi-pass ForwardAdd draws. | `runtime/render/lighting.cpp` (`sprite_onepass_lights_enabled`) |
| `RADICAL_CULL_CACHE` | once | The scene collector and the mask pass stop using the per-layer active-renderer indices and their culling-mask early-outs (`use_fast`). They collect from the class-wide renderer lists, refreshed every frame. This also turns off the static sprite batch cache and scan prefetching, which only run on the cached path. | `runtime/render/sprite.cpp` (`cull_cache_enabled`) |
| `RADICAL_CULL_PREFETCH` | once | The cull and batching scans stop prefetching the next renderers' data. | `runtime/render/scene_collect.cpp` (`scan_prefetch_enabled`) |
| `RADICAL_SPRITE_RECT_MESH_OVER` | once | Default `0` (off). When set to an integer `N` in `[4..65536]`, builds a render-only 4-vertex, 2-triangle bounding quad (`Sprite::simplify_tight_mesh`) for `SpriteRenderer` rendering and sprite light-plane/grid checks on textured, non-polygon, unpacked or rectangle-packed, unrotated, exact `Z == 0` planar, dominant-winding (<= 0.1% opposite-sign corner slivers), non-degenerate affine-UV tight sprite meshes with more than `N` vertices whose UVs stay inside the sprite's owned texture rectangle (`rect` when unpacked, `texture_rect` when rect-packed). Canonical `Sprite.vertices`/`triangles`/`uv` bindings and `SpriteMask` rendering keep the original mesh, and retiring a sprite's texture or split-alpha texture invalidates the simplified quad. Avoids thousands of micro-triangles on perforated tight-mesh sprites (e.g. fences/foliage) and keeps them eligible for spotlight scissoring and light grids. Untextured sprites, polygon sprites, tight-packed atlas entries, rotated sprites, non-planar meshes, mixed-winding meshes, and out-of-rect or non-affine UVs are left unchanged. | `runtime/render/sprite.cpp` (`load_sprite`, `Sprite::simplify_tight_mesh`) |
| `RADICAL_SPRITE_BATCH_EXTENDED` | once (test hook) | `SpriteRenderer` CPU-transform batching goes back to axis-aligned sprites with non-`_Flip` shaders only. With it on, `_Flip` shaders such as `Sprites/Default` and general affine or rotated transforms batch too. | `runtime/render/sprite.cpp` (`sprite_extended_batch_enabled`) |
| `RADICAL_SPRITE_BATCH_MVP_SNAP` | once | Defaults to off. Set to `1` to allow CPU-transform sprite batching on canonical column-major `glstate_matrix_mvp` shaders that also read `_ScreenParams` (such as `PIXELSNAP_ON` sprite variants). Reassociating `(VP * M) * p` into `VP * (M * p)` can shift a vertex near a half-pixel boundary by 1 px. | `runtime/render/batching.cpp` (`programs_cpu_transform_flags`) |
| `RADICAL_SPRITE_STATIC_BATCH` | once (test hook) | Stops keeping consecutive unchanged sprite runs in GPU buffers (`StaticSpriteBatchCache`, 1 MiB budget). They're rebuilt as transient batches every frame. | `runtime/render/sprite.cpp` (`sprite_static_batch_enabled`) |
| `RADICAL_SPRITE_ZERO_ALPHA_CULL` | once | Stops skipping provably no-op `SpriteRenderer` draws with exact `color.a == 0` (bounded finite RGB, no `MaterialPropertyBlock` overrides, non-floating-point texture, no split-alpha or secondary textures, non-stencil-writing state, and a material whose blend/shader leaves the target bit-identical for zero RGBA). | `runtime/render/sprite.cpp` (`sprite_zero_alpha_cull_enabled`) |
| `RADICAL_MESH_STATIC_COALESCE` | once | Stops grouping matching opaque non-stencil static-batched `MeshRenderer` draws across each contiguous `(deferred_group, queue)` segment — including equivalent cloned materials (`materials_draw_equivalent`) and non-adjacent matching draws within that segment — that share mesh, lightmap, layer, rendering-layer mask, receiver flag, and world transform into coalesced multi-submesh runs (`group_opaque_static_meshes`). Each static-batched submesh submits individually. | `runtime/render/sprite.cpp` (`mesh_static_coalesce_enabled`) |
| `RADICAL_SHAPE_CACHE` | once | A `SpriteShapeRenderer` whose geometry was committed with `Prepare()` stops drawing from its cached vertex and index buffers. Its geometry is validated and staged every frame. | `runtime/render/sprite.cpp` (`sprite_shape_cache_enabled`) |
| `RADICAL_TILEMAP_ANIM_CACHE` | once (test hook) | Animated tilemap chunks stop keeping per-frame geometry snapshots (6 MiB GPU budget across all tilemaps) and rebuild when the animation frame changes. | `runtime/render/tilemap.cpp` (`tilemap_anim_cache_enabled`) |
| `RADICAL_CANVAS_CACHE` | once | uGUI canvases stop keeping their batched geometry between frames (`CanvasDrawCache`) and rebuild it every frame. This also stops overlay canvases being composited together. | `runtime/render/ui.cpp` (`canvas_cache_enabled`) |
| `RADICAL_PARTICLE_MULTICAM_CACHE` | once (test hook) | Stops reusing same-frame particle vertex/index transient buffer spans across cameras (`ParticleGeomCache`) and rebuilds/uploads particle vertices on every camera pass. | `runtime/particles/render.cpp` (`multicam_cache_enabled`) |
| `RADICAL_PARTICLE_FRUSTUM_CULL` | once (test hook) | Stops culling individual off-screen particles against the active camera's frustum in `append_quads_impl` before sorting and vertex generation. Also turned off when `RADICAL_FRUSTUM_CULL=0`. | `runtime/particles/render.cpp` (`particle_frustum_cull_enabled`) |
| `RADICAL_SCENE_PREWARM` | each call | Scene loads (and the first-use preload) stop uploading the textures that renderers reference ahead of time (`prewarm_objects_textures`, `prewarm_scene_textures`). Textures then upload on their first draw. | `runtime/render/scene_prewarm.cpp` (`prewarm_enabled`) |
| `RADICAL_CDRAM_LRU_EVICT` | each call | Disables the cold-LRU CDRAM eviction fallback (`reclaim_cold_textures`) under device-memory pressure while keeping never-drawn prewarm reclaim and temporary RT pool reclaim intact. Drawn idle reloadable textures then stay resident in CDRAM and new allocations spill to slower memory (LPDDR on Vita). | `runtime/render/scene_prewarm.cpp` (`cold_lru_evict_enabled`) |
| `RADICAL_TEXTURE_SUBST_REUSE_HEADER` | on open | Defaults to off. Set to `1` to reuse validated headers for non-readable textures when the data requires the open pack. Upload still checks the stored bytes according to `RADICAL_TEXTURE_SUBST_VERIFY`. The run summary counts validations and skipped header reads. | `runtime/render/texture_subst.cpp` (`open_for_data`) |
| `RADICAL_TEXTURE_SUBST_VERIFY` | on open | Overrides per-texture stored-byte SHA-256 verification when loading from a texture substitution pack (`open_for_data`). Default is off for bound packs (staged data carrying `radical-textures.required`, whose manifest SHA-256 and container sizes are verified at open) and on for unbound packs. Set to `1` to force per-texture stored-byte SHA-256 checks on bound packs, or `0` to skip them on unbound packs. | `runtime/render/texture_subst.cpp` (`open_for_data`) |
| `RADICAL_SHADER_PREWARM_POSTFX` | once | Skips post-process shader discovery and warm-up during scene loading. The renderer stops preallocating post-effect render textures and releases temporary targets after more than 15 idle frames (`trim_temporary_pool`). On Vita it also disables lazy shader program layout. | `runtime/render/shader.cpp` (`shader_prewarm_postfx_enabled`) |

On the Vita host, `RADICAL_SHADER_CACHE=<path>` names the precompiled GXP cache to use instead of the host config's `shader_cache` or the VPK's `app0:shader-cache.bin`, and `RADICAL_SHADER_CACHE=none` uses no precompiled cache, so programs compile at run time. The Vita host reads the path at startup in `hosts/vita/game_main.cpp` (`run_game`). Boolean switch values do not apply.

## Physics2D

| Variable | Read | What it does | Reader |
|---|---|---|---|
| `RADICAL_PHYSICS2D_SUBSTEP_CACHE` | once (test hook) | Disables caching across frames and substeps for pose and joint synchronization, incremental trigger processing and overlap tests. Each step then rebuilds that state from scratch, and the pose sync checks every collider on every step, so it also remakes fixtures for the few 1e-5 units a body's Transform trails it after the step's write, which the cached sync leaves alone. | `runtime/physics2d/world.cpp` (`substep_cache_enabled`) |
| `RADICAL_PHYSICS2D_EVENT_HASH=1` or `=2` | once | This diagnostic defaults to off. Logs a hash of the active contact pairs and of the delivered events. A value starting with `2` logs every step, any other value that turns it on logs only steps that have events, and either logs a final summary (`physics2d-hash`, `physics2d-delivered`). | `runtime/physics2d/world.cpp` (`event_hash_mode`) |

## Assets and audio

| Variable | Read | Behavior | Reader |
|---|---|---|---|
| `RADICAL_FIRST_USE_RESERVE_BLOCK` | scene load | Default off. Set to `1` to let GXM reserve the last shared 16 MiB CDRAM block during loading when outstanding first-use texture uploads are likely to need it. Keeps at least 8 MiB free in the kernel. An unused block is reclaimable on pressure or the next load. This moves allocation work into the load and can waste it if the route changes. | `runtime/player/first_use.cpp` (`start_read_ahead`, `scene_load_begin`) |
| `RADICAL_UNLOAD_UNUSED_ASSETS` | each call | `Resources.UnloadUnusedAssets` and the engine's own scene-transition unloads free nothing. They only run the transition GC (`gc::collect_at_transition`). | `runtime/player/player.cpp` (`unload_unused_assets`) |
| `RADICAL_UNLOAD_SLOT_MARKS` | once | The unload's reachability marks go back to hash sets of object pointers instead of an array indexed by the objects' registry slots. Same result, slower. | `runtime/player/player.cpp` (`unload_unused_assets`) |
| `RADICAL_UNLOAD_BATCH_FORGET` | once | Each Texture, Material, Mesh, Sprite, AnimationClip, RuntimeAnimatorController, and AudioClip the unload retires is forgotten by its own sweep over every Material, Camera, PropertyBlock, CanvasRenderer, UI cache, Sprite, Renderer, MeshFilter, Tilemap, static sprite batch, Animator, AnimatorController, and AudioSource, instead of one sweep per subsystem after the retire loop (`render::RenderForgetBatch`, `AnimationForgetBatch`, `audio::ClipForgetBatch`). | `runtime/player/player.cpp` (`unload_unused_assets`) |
| `RADICAL_UNLOAD_FAST_REF_SCAN` | once (test hook) | Managed field reachability scanning (`assets::for_each_managed_object_ref` / `ManagedRefScanSession`) stops using per-class precomputed `RefScanPlan` offset tables, effectively-sealed zero-ref pruning, acyclic chain fast paths, and batched `resolve_live_object_ptrs`, and walks every `FieldPlan` with a per-instance `std::unordered_set` instead. | `runtime/assets/managed_fields.cpp` (`fast_ref_scan_enabled`) |
| `RADICAL_UNLOAD_SINGLE_GC` | once | With an incremental GC, the unload's wrapper probe runs a full collection before it demotes the wrappers to weak handles, as well as the one after. The extra collection finishes any cycle in progress, work that Boehm's `GC_gcollect` already performs before marking the heap again. | `runtime/scripting/managed.cpp` (`probe_wrappers_for_unload`) |
| `RADICAL_AUDIO_ASYNC_FSB5` | each call | A non-streaming `CreateFsb5Clip` reads its subsound on the main thread instead of the mixer's loader thread. The bank-path lookup cache is skipped too. Frame-driven runs (`RADICAL_AUDIO=wav:`, a deterministic null mixer) load synchronously whatever this is set to. | `runtime/audio/audio.cpp` (`async_fsb5_enabled`) |
| `RADICAL_AUDIO_ASYNC_LAZY` | each call | Lazy non-streaming `AudioClip`s (`RADICAL_AUDIO_PRELOAD=0` or `preloadAudioData=false`) read synchronously on the main thread at first `Play`/`PlayOneShot` instead of queuing onto the mixer's loader thread. Frame-driven runs (`RADICAL_AUDIO=wav:`, `RADICAL_AUDIO_CLOCK=frames`, or a deterministic null mixer) always load synchronously. | `runtime/audio/audio.cpp` (`async_lazy_enabled`) |
| `RADICAL_AUDIO_VORBIS_SHARED` | once | Each Vorbis decoder unpacks its setup header's codebooks and builds their decode tables itself, instead of sharing one copy per setup header. | `runtime/audio/decoder.cpp` (`vorbis_shared_enabled`) |
| `RADICAL_AUDIO_PRELOAD` | each call | Turning it off (`0`) disables eager `AudioClip` `m_PreloadAudioData` loading at scene load so clips load lazily on first `Play`, reducing boot/scene-load C-heap spikes on constrained targets. | `runtime/audio/audio.cpp` (`preload_audio_enabled`) |
| `RADICAL_AUDIO_KEEP_COMPRESSED` | each call | Off by default. Turning it on (`1`) keeps `DecompressOnLoad` `AudioClip`s in their compressed format (`CompressedInMemory`) instead of expanding them to PCM16 on load, cutting C-heap audio memory on constrained targets. Keeps the decode-once PCM cache (`#589`) active unless `RADICAL_AUDIO_DECODE_CACHE=0` is also set. | `runtime/audio/audio.cpp` (`keep_compressed_audio`) |

## Animation

| Variable | Read | Behavior | Reader |
|---|---|---|---|
| `RADICAL_ANIM_SKIP_UNCHANGED` | once (test hook) | Stops skipping unchanged Animator writes (`Kind::Active`, `Transform` pose — excluding `RectTransform` position, `Behaviour::enabled`, `Renderer::enabled`, `Kind::FloatField`, `SpriteRenderer::sprite`, `Collider2D` properties, and audited `Renderer`/`SpriteRenderer`/`CanvasGroup`/`TrailRenderer` registered properties) when no external or shared-Animator write and no bound-object retirement occurred in that domain since this Animator's last clean write pass, including the whole-Animator O(1) skip on held single-clip frames. Every slot then resolves its target and runs `write_slot` every frame. | `runtime/animation/animator.cpp` (`skip_unchanged_enabled`) |

## Other switches

`RADICAL_ANIM_TRACE` defaults to off. Both `runtime/animation/animator_binding.cpp` (`bind`) and `runtime/animation/animator_timeline.cpp` (`apply_timeline`) read it once. See [run-harness.md](run-harness.md).

Not every `RADICAL_*` variable follows the rule. Many take a number, a path or a list, and some older diagnostics turn on only for the exact value `1` (`RADICAL_PROFILE`, `RADICAL_LOG_FIELDS`). Check the reader before setting a variable that isn't on this page to `0`.

## Adding or retiring a switch

- A new switch keeps the new path on by default, reads its value with `env_switch` (`runtime/core/env_switch.h`) and logs once when it is turned off, as `RADICAL_BATCHING` does. Add it to this page in the same PR.
- To check that a cache changes nothing, run the same route with and without the switch under `RADICAL_FIXED_DT` with `RADICAL_STATE_HASH=1` and screenshots, and compare the runs with `tools/state_diff.py` ([run-harness.md](run-harness.md#state-hash)). The [gate](gate.md) compares builds. Use separate runs to compare switch values.
- Retire a switch only after deciding that its fallback path has no use left. Remove one path per PR, with a full gate and performance evidence for the path that stays. A port or a bench may still set the variable, so search the ports' scripts and docs too.
