# Engine A/B and cache switches

Environment variables for measuring a cache/fast path or isolating rendering/physics differences. Unless noted, each optimization defaults to **on** and the row describes turning it off. For harness/diagnostic flags, see [run-harness.md](run-harness.md).

`env_switch` / `env_switch_value` (`runtime/core/env_switch.h`): unset/empty → default; `0`/`off`/`false`/`no` (any case) → off; any other nonempty value → on. **Read** = `once` (cached on first call), `each call`, or `on open`.

## Rendering

| Variable | Read | Behavior (when off, or default if opt-in) | Reader |
|---|---|---|---|
| `RADICAL_BATCHING` | once | Disables frame/material batching, tilemap bucketing, and canvas overlay compositing. | `runtime/render/batching.cpp` |
| `RADICAL_GPU_SKIN` | once | Default **on** for reflected Vita palette programs. `0` forces CPU deformation. See [GXM shader buffers](#gxm-shader-buffers). | `runtime/render/skinning.cpp` |
| `RADICAL_GPU_SKIN_SCALED` | once | `0` rejects differing uniform bone scales within a shared influence group when normals require correction (falls back to CPU skinning; equal uniform scales stay on GPU). | `runtime/render/sprite.cpp` |
| `RADICAL_PARALLEL_SKIN` | once (test hook) | Disables worker dispatch for CPU skinning. The main thread uses the same packed runs and ring writes. | `runtime/render/skinning.cpp` |
| `RADICAL_GPU_INSTANCING` | once | Disables [GPU instancing](#gpu-instancing) of adjacent opaque meshes and mesh particles on GXM and D3D11. CPU batching and particle VB caching remain available. | `runtime/render/instancing.h` |
| `RADICAL_DYNAMIC_BATCHING_3D` | once (test hook) | Disables Unity-style 3D dynamic mesh batching for contiguous small non-skinned `MeshRenderer` draws (`<= 300` verts, `<= 900` attributes; also off when `RADICAL_BATCHING=0`). | `runtime/render/batching.cpp` |
| `RADICAL_DYNAMIC_MESH_GROUP` | once | Default **off** on Vita, **on** on PC. Controls dynamic mesh grouping across adjacent `MeshRenderer` draws. | `runtime/render/sprite.cpp` |
| `RADICAL_TBDR_OPAQUE_SORT` | once | Default **on** on Vita, **off** on PC. Sorts opaque non-cutout drawables (`queue <= 2400`) by `(queue, shader_id, material_id, mesh_id, dist)` to reduce GXM state churn. | `runtime/render/scene_collect.cpp` |
| `RADICAL_OPAQUE_FWDADD_BATCH` | once | Default **off**. `1` batches deferred opaque `ForwardAdd` light passes across contiguous opaque mesh runs on depth-attached render targets. | `runtime/render/pass_binding.cpp` |
| `RADICAL_CAMERA_DEPTH_OPAQUES` | once | Disables rendering opaque shadow casters into a sampleable D32F `_CameraDepthTexture` (keeps the 1×1 far-plane fallback). | `runtime/render/renderer.cpp` |
| `RADICAL_FORWARD_SPOT_SHADOWS` | once | Non-Vita. Disables forward-pass spotlight shadow rendering. | `runtime/render/legacy_shadow.cpp` |
| `RADICAL_FORWARD_POINT_SHADOWS` | once | Non-Vita. Disables forward-pass point-light shadow rendering. | `runtime/render/legacy_shadow.cpp` |
| `RADICAL_DRAW_PLAN` | once | Disables per-material pass draw plans (`execute_pass_draw_plan`); falls back to `draw_pass_resolved`. | `runtime/render/pass_binding.cpp` |
| `RADICAL_FRUSTUM_CULL` | once | Disables camera frustum culling (`Frustum{}`); collects all visible-layer renderers. | `runtime/render/scene_collect.cpp`, `runtime/particles/render.cpp` |
| `RADICAL_LIGHT_SCISSOR` | once | ForwardAdd point/spot passes stop clipping to projected screen-space scissor rects. | `runtime/render/lighting.cpp` |
| `RADICAL_DEFER_SPOT_COOKIE` | once | Default **off**. `1` delays uploading the built-in spotlight cookie until a pass samples it (checked via GXM sampler reflection). | `runtime/render/lighting.cpp` |
| `RADICAL_SPRITE_ONEPASS_LIGHTS` | once (test hook) | Default **on** on Vita, **off** on PC. Evaluates up to 4 vertex lights in `ForwardBase` (`VERTEXLIGHT_ON` reading `unity_4LightPosX0`), folding overflow into SH and enabling dynamic batching of lit `Sprites/Diffuse` sprites. | `runtime/render/lighting.cpp` |
| `RADICAL_SPRITE_SPOT_SCISSOR` | once (test hook) | Default **off** (Vita). `1` (requires `RADICAL_LIGHT_SCISSOR`) clips additive RGB on large unbatched planar `Sprites/Diffuse` sprites (>= 16,384 px) to the spotlight rect, replaying alpha if needed (`RADICAL_SPRITE_SPOT_OPAQUE=1`, read at `GxmDevice::init`, skips alpha replay on opaque-cleared backbuffers when saving >= 8,192 px). | `runtime/render/lighting.cpp`, `runtime/gfx/gxm/device_gxm.cpp` |
| `RADICAL_SPRITE_LIGHT_GRID` | device init | Default **off** (Vita). `16` or `24` (screen px spacing; requires `RADICAL_LIGHT_SCISSOR`, `RADICAL_SPRITE_SPOT_SCISSOR`, `RADICAL_SPRITE_SPOT_OPAQUE`) evaluates 3–32 additive point/spot lights at CPU grid nodes for eligible plain ortho sprites. Modifiers (default **off**, read once): `RADICAL_GRID_NEON=1` (4-wide NEON), `RADICAL_GRID_COMPLEX=1` (up to 1,024 verts vs 128), `RADICAL_GRID_TWO=1` (2 lights if >= 1/8 viewport), `RADICAL_GRID_SPOT=1` (1 spot if >= 1/8 viewport). `RADICAL_GRID_FUSED` (default **on**, `pass_binding.cpp`) fuses `ForwardBase` + grid into one pass (`0` splits them). | `runtime/gfx/gxm/device_gxm.cpp`, `runtime/render/pass_binding.cpp` |
| `RADICAL_CULL_CACHE` | once | Disables per-layer active-renderer indices, culling-mask early-outs, static sprite batch cache, and scan prefetching. | `runtime/render/sprite.cpp` |
| `RADICAL_CULL_PREFETCH` | once | Disables prefetching of upcoming renderers during cull and batching scans. | `runtime/render/scene_collect.cpp` |
| `RADICAL_SPRITE_RECT_MESH_OVER` | once | Default `0` (off). Integer `N` in `[4..65536]` builds a render-only 4-vert bounding quad (`Sprite::simplify_tight_mesh`) for eligible planar affine-UV tight sprite meshes with `> N` vertices (`Sprite.vertices`/`SpriteMask` keep original mesh). | `runtime/render/sprite.cpp` |
| `RADICAL_SPRITE_BATCH_EXTENDED` | once (test hook) | Restricts CPU-transform sprite batching to axis-aligned non-`_Flip` shaders (with it on, `_Flip` and affine/rotated transforms batch too). | `runtime/render/sprite.cpp` |
| `RADICAL_SPRITE_BATCH_MVP_SNAP` | once | Default **off**. `1` allows CPU-transform batching on canonical `glstate_matrix_mvp` shaders reading `_ScreenParams` (`PIXELSNAP_ON`; may shift half-pixel boundaries by 1 px). | `runtime/render/batching.cpp` |
| `RADICAL_SPRITE_STATIC_BATCH` | once (test hook) | Disables 1 MiB `StaticSpriteBatchCache` GPU buffer reuse for unchanged sprite runs. | `runtime/render/sprite.cpp` |
| `RADICAL_SPRITE_ZERO_ALPHA_CULL` | once | Disables skipping provably no-op `SpriteRenderer` draws with exact `color.a == 0`. | `runtime/render/sprite.cpp` |
| `RADICAL_MESH_PRELOAD` | each mesh load | Default **off**. Decode serialized mesh data with the header. Costs CPU heap for meshes that have yet to draw. GPU uploads remain on demand. | `runtime/render/mesh.cpp` |
| `RADICAL_MESH_STATIC_COALESCE` | once | Disables coalescing matching opaque non-stencil static-batched `MeshRenderer` draws across contiguous `(deferred_group, queue)` segments. | `runtime/render/sprite.cpp` |
| `RADICAL_SHAPE_CACHE` | once | Disables cached GPU vertex/index buffers on `SpriteShapeRenderer::Prepare()`. | `runtime/render/sprite.cpp` |
| `RADICAL_TILEMAP_ANIM_CACHE` | once (test hook) | Disables per-frame animated tilemap chunk snapshot caching (6 MiB GPU budget). | `runtime/render/tilemap.cpp` |
| `RADICAL_CANVAS_CACHE` | once | Disables `CanvasDrawCache` geometry retention and overlay canvas compositing. | `runtime/render/ui.cpp` |
| `RADICAL_PARTICLE_MULTICAM_CACHE` | once (test hook) | Disables same-frame cross-camera particle transient buffer reuse (`ParticleGeomCache`). | `runtime/particles/render.cpp` |
| `RADICAL_PARTICLE_VB_CACHE` | once (test hook) | Disables persistent particle vertex buffer caching across frames. | `runtime/particles/render.cpp` |
| `RADICAL_PARTICLE_FRUSTUM_CULL` | once (test hook) | Disables per-particle frustum culling in `append_quads_impl` (also off if `RADICAL_FRUSTUM_CULL=0`). | `runtime/particles/render.cpp` |
| `RADICAL_PARTICLES_CULL` | once (test hook) | Disables `ParticleSystem.cullingMode` frustum culling in `particles::update()`. | `runtime/particles/simulate.cpp` |
| `RADICAL_PARTICLES_PARALLEL` | once (test hook) | Disables `FrameWorkers` parallel stepping for pure particle systems in `particles::update()`. | `runtime/particles/simulate.cpp` |
| `RADICAL_SCENE_PREWARM` | each call | Disables load-time texture prewarming (`prewarm_objects_textures`, `prewarm_scene_textures`). | `runtime/render/scene_prewarm.cpp` |
| `RADICAL_PREWARM_ACTIVE_ONLY` | each call | Default **off**. `1` restricts load-time texture prewarming to active GameObjects (explicit speculative first-use roots still enqueue). | `runtime/render/scene_prewarm.cpp` |
| `RADICAL_CDRAM_LRU_EVICT` | each call | Disables cold-LRU CDRAM eviction fallback (`reclaim_cold_textures`) under memory pressure. | `runtime/render/scene_prewarm.cpp` |
| `RADICAL_TEXTURE_SUBST_REUSE_HEADER` | on open | Default **on** for bound packs (`radical-textures.required`). `0` disables reusing validated non-readable texture headers across uploads. | `runtime/render/texture_subst.cpp` |
| `RADICAL_TEXTURE_SUBST_VERIFY` | on open | Overrides per-texture stored-byte SHA-256 checks (default **off** for bound packs, **on** for unbound packs). | `runtime/render/texture_subst.cpp` |
| `RADICAL_SHADER_PREWARM_POSTFX` | once | Skips post-process shader warm-up, temporary RT preallocation, and Vita lazy shader layout. | `runtime/render/shader.cpp` |
| `RADICAL_GXM_READBACK_SYNC` | device init | Default **auto** (probed at `GxmDevice::init` via two 32×32 CDRAM clears: **off** on real PS Vita hardware, **on** on Vita3K). Overrides whether `GxmDevice::read_pixels` runs Vita3K's page-touch + empty-scene + 40 ms delay workaround (`0`/`off` forces direct CDRAM readback; `1`/`on` forces Vita3K sync). | `runtime/gfx/gxm/device_gxm.cpp` |

On Vita, `RADICAL_SHADER_CACHE=<path|none>` overrides the precompiled GXP cache path (`hosts/vita/game_main.cpp`, not a boolean switch).

## Physics2D

| Variable | Read | Behavior | Reader |
|---|---|---|---|
| `RADICAL_PHYSICS2D_SUBSTEP_CACHE` | once (test hook) | Disables cross-frame/substep pose, joint, and incremental trigger/overlap caches. | `runtime/physics2d/world.cpp` |
| `RADICAL_PHYSICS2D_EVENT_HASH` | once | Default **off**. `1` logs active-pair/event hashes on event steps; `2` logs every step; both log final summary. | `runtime/physics2d/world.cpp` |

## Assets and audio

| Variable | Read | Behavior | Reader |
|---|---|---|---|
| `RADICAL_FIRST_USE_RESERVE_BLOCK` | scene load | Default **off**. `1` lets GXM pre-reserve the last shared 16 MiB CDRAM block during load when first-use uploads need it (keeping >= 8 MiB free). | `runtime/player/first_use.cpp` |
| `RADICAL_UNLOAD_UNUSED_ASSETS` | each call | Skips freeing unused assets in `Resources.UnloadUnusedAssets` / scene unloads (still runs transition GC). | `runtime/player/player.cpp` |
| `RADICAL_SKIP_TRIVIAL_SCENE_UNLOAD` | each call | Default **off**. `1` defers full `UnloadUnusedAssets` across trivial splash/loading-screen `LoadSceneMode.Single` chains. | `runtime/player/player.cpp` |
| `RADICAL_UNLOAD_SLOT_MARKS` | once | Uses pointer hash sets instead of slot-indexed arrays for unload reachability marks. | `runtime/player/player.cpp` |
| `RADICAL_UNLOAD_BATCH_FORGET` | once | Retires assets one-by-one instead of batched subsystem sweeps (`RenderForgetBatch`, `AnimationForgetBatch`, `ClipForgetBatch`). | `runtime/player/player.cpp` |
| `RADICAL_UNLOAD_FAST_REF_SCAN` | once (test hook) | Disables precomputed `RefScanPlan` offset tables and batched ptr resolution in `for_each_managed_object_ref`. | `runtime/assets/managed_fields.cpp` |
| `RADICAL_UNLOAD_SINGLE_GC` | once | Runs two full GCs instead of one during incremental-GC wrapper probing. | `runtime/scripting/managed.cpp` |
| `RADICAL_AUDIO_ASYNC_FSB5` | each call | Reads non-streaming `CreateFsb5Clip` subsounds synchronously on the main thread (always sync in frame-driven runs). | `runtime/audio/audio.cpp` |
| `RADICAL_AUDIO_ASYNC_LAZY` | each call | Loads lazy non-streaming `AudioClip`s synchronously on first `Play`/`PlayOneShot`. | `runtime/audio/audio.cpp` |
| `RADICAL_AUDIO_VORBIS_SHARED` | once | Unpacks Vorbis setup codebooks per decoder instead of sharing by setup header. | `runtime/audio/decoder.cpp` |
| `RADICAL_AUDIO_PRELOAD` | each call | `0` disables eager `m_PreloadAudioData` loading at scene load (clips load lazily on first play). | `runtime/audio/audio.cpp` |
| `RADICAL_AUDIO_KEEP_COMPRESSED` | each call | Default **off**. `1` keeps `DecompressOnLoad` clips compressed in memory (`RADICAL_AUDIO_DECODE_CACHE=0` also disables decode-once PCM caching). | `runtime/audio/audio.cpp` |

## Animation

| Variable | Read | Behavior | Reader |
|---|---|---|---|
| `RADICAL_ANIM_PRELOAD_CURVES` | each clip load | Default **off**. Decode non-legacy clip bindings and curves with the asset, trading load time and heap for fewer reads and decodes on first playback. | `runtime/animation/load.cpp` |
| `RADICAL_ANIM_SKIP_UNCHANGED` | once (test hook) | Disables skipping unchanged Animator writes (including O(1) held-clip skips) in supported property domains. | `runtime/animation/animator.cpp` |
| `RADICAL_PARALLEL_ANIM` | once (test hook) | Disables parallel Animator evaluation across worker threads. | `runtime/animation/animator.cpp` |

## Adding or retiring a switch

- New switches default **on**, read via `env_switch`, log once when disabled, and are documented here in the same PR.
- Verify equivalence under `RADICAL_FIXED_DT` + `RADICAL_STATE_HASH=1` + screenshots via `tools/state_diff.py` ([run-harness.md](run-harness.md#state-hash)).
- Retire a switch in its own PR with `python -I tools/test.py` results and performance evidence. Flag the removal for ports that use it.

## GXM shader buffers

GXM reflects `BUFFER[0]` through `BUFFER[13]` independently of Unity constant-buffer slots.
A draw may supply a linked list of `gfx::UniformBufferBinding` records in `DrawCall::uniform_buffers`.
Each record specifies a stage, slot, pointer and byte size. The bytes must cover every shader read
and remain valid until submission returns. Explicit bindings take precedence over automatic bindings.
Missing required buffers reject the draw. Existing shaders using only the default buffer are unchanged.

### Vertex skinning

Declare these inputs on the vertex entry point and the array at global scope. The example uses
64 bones. Each bone consumes three consecutive float4 rows (48 bytes). Capacity is the smaller of
the reflected byte and element limits, capped at 256 bones.

```cg
uniform float4 u_SkinBones[192] : BUFFER[0];

void deform(inout float3 p, inout float3 n, float4 indices, float4 weights) {
    float4 w = weights / dot(weights, float4(1,1,1,1));
    float4 a = 0, b = 0, c = 0;
    for (int k = 0; k < 4; ++k) {
        int j = 3 * (int)indices[k];
        a += w[k] * u_SkinBones[j];
        b += w[k] * u_SkinBones[j+1];
        c += w[k] * u_SkinBones[j+2];
    }
    float4 v = float4(p, 1);
    p = float3(dot(a,v), dot(b,v), dot(c,v));
    n = float3(dot(a.xyz,n), dot(b.xyz,n), dot(c.xyz,n));
    if (dot(n,n) > 0) n = normalize(n);
}
// main inputs include float4 indices : BLENDINDICES, float4 weights : BLENDWEIGHT
```

Call `deform` before the usual object-to-world transform. Transform tangent xyz like the normal
and preserve tangent w. Rows represent `inverse(root_world) * bone_world * bind_pose`.
The immutable 12-byte stream uses four U8 indices and four F16 weights. Renormalize in float as
shown to account for half rounding. CPU arithmetic can differ slightly. Keep all four input lanes.

Each pass uses its selected vertex program. Without a `NORMAL` input, the palette accepts any
finite affine bone transform. With `NORMAL`, each used bone must have uniform scale and no shear,
and bones linked through shared vertices must share the same uniform scale within tolerance so
blended normals match CPU inverse-transpose skinning. Disjoint groups can use independent scales.

Passes outside these limits or without the shader contract use CPU deformation, as do invalid
or unbound vertices, missing required joints and excessive bone counts.
Rigid and already-deformed draws using the palette shader receive identity bone zero
and weights (1,0,0,0). BakeMesh and the standard depth and shadow programs retain their CPU paths.

### Camera globals

Opt in by reflection on either stage. Use the same struct in both stages to share identical bytes.
Choose members from that stage's Unity reflection, using the original names and matrix ordering.

```cg
struct CameraGlobals {
    float4 unity_MatrixVP[4];
    float4 _WorldSpaceCameraPos;
    float4 _Time;
};
uniform CameraGlobals u_PerCamera : BUFFER[1];
```

Access members as `u_PerCamera._Time`, etc. Remove their separate default uniform declarations.
The automatic packer accepts float scalars, float vectors, and float4 arrays. It uses the existing
pass bindings, so light, spherical harmonic, and custom global fields work the same way. Unmapped
members and padding are zero. Keep draw-dependent data in the default buffer. The device uploads
the block once while its layout and field bytes remain unchanged, even if object matrices elsewhere
in the source constants change. Updated lights, camera state, or overrides refresh the block, as
does a new frame or transient ring wrap. No camera environment switch is required.

## GPU instancing

`RADICAL_GPU_INSTANCING` defaults to on. A port can guard the following Cg vertex inputs with
`#ifdef RADICAL_INSTANCED`. The port defines the macro when building its shader. The runtime
uses reflection of the compiled inputs, so the shader must actually read them.

```c
float4 row0 : TEXCOORD4,
float4 row1 : TEXCOORD5,
float4 row2 : TEXCOORD6,
// Mesh particles also require
float4 tint : TEXCOORD7
```

The three float4 rows occupy bytes 0, 16 and 32 of a 48-byte affine object-to-world transform.
Mesh particles add RGBA UNorm8 at byte 48 for a 52-byte stride. Each instance advances this
stream once. The other streams hold the original local-space vertices. The engine binds identity
for the object matrix. Reserve these semantics across every participating pass, including both
legacy prepasses. A mesh with existing UV4 through UV7 data stays on the ordinary path.

The same program must support single draws, CPU-expanded particles and CPU batching. Missing
rows read as zero. Test the linear part before transforming a vertex. For example, with local
position `p` and normal `n` a positive-determinant rigid mesh shader can use

```c
float3 a = float3(row0.x, row1.x, row2.x);
float3 b = float3(row0.y, row1.y, row2.y);
float3 c = float3(row0.z, row1.z, row2.z);
if (dot(a,a) + dot(b,b) + dot(c,c) > 0) {
    float4 v = float4(p, 1);
    p = float3(dot(row0,v), dot(row1,v), dot(row2,v));
    n = normalize(cross(b,c)*n.x + cross(c,a)*n.y + cross(a,b)*n.z);
}
```

Then run the ordinary object-to-world path. For mesh particles, select `tint` inside that branch
and use `COLOR0` otherwise. For particle normals, use the scaled orthogonal columns divided by
their respective squared lengths (zero for a zero-length axis), then normalize. This also handles
reflections. Disabling `ParticleSystemRenderer.enableGPUInstancing`, animated sheet UVs, UV
flips and HDR colors each select CPU expansion.

Only adjacent opaque rigid renderers with matching mesh, submesh materials, lighting, layer and
shadow state can share a draw. Property blocks, static batches, mirrored or singular transforms,
lightmaps, overlapping local lights on Forward-lit meshes, GrabPass and DisableBatching prevent
grouping. Each submesh keeps its own index buffer range. The portable limit is 65,535 instances
and the total index count must fit in 32 bits. Mesh vertex counts are independent of the CPU
dynamic batching budget.
