# Radical: plan

Radical is an open Unity-compatible runtime for the PS Vita, and for PC (Windows and headless Linux x86-64) so most development and verification happens there. It loads a game's shipped Unity data files directly, across Unity versions, and runs the game's own compiled managed code. The engine is ours: raw `sceGxm` on the Vita, D3D11 on Windows and Linux (via DXVK-native, with a null device fallback; [linux.md](linux.md)), and a clean-room `dn2cpp` AOT backend that replaces Unity's `libil2cpp` and `il2cpp.exe` on the Vita. Today, most Vita ports of PC Unity games downgrade to Unity 2018.2.19f1 — the last Unity with a Vita module — and build against Unity's closed Vita engine and Sony's SDK. Radical replaces that stack with open code we can read and change.

## Games proving the engine

Radical stays generic; all game-specific rules, compat replacements, shaders, input scripts, and packaging live in each game's port repo.

1. **Mother Russia Bleeds** (`xob0t/mrb-radical`) — Full game playable end to end on PS Vita (all 34 story levels, Level 8-6, 10 Survival arenas, saves, native controls, LiveArea and 34 trophies) at 60 fps across all 46 playable scenes (59.9–60.0 fps median; only Level 7-3's heaviest boss wave briefly dips to ~50 fps).
2. **Terminator 2D: NO FATE (T2D)** (`xob0t/t2d-radical`) — Unity 6000.0.60f1, IL2CPP (recovered IL). Draws through custom meshes, render textures, and immediate/batched quads. Fully playable end to end (all 19 levels, saves, native controls, LiveArea and 33 trophies) at 60 fps on PS Vita with `dn2cpp`.
3. **Rubinite** (`xob0t/rubinite-radical`) — Unity 6000.3, Mono (direct-Mono assemblies, no Rewind recovery). Uses standard Unity 2D scenes, uGUI, TextMeshPro, `SpriteRenderer`, `Animator`, `PlayableDirector`, `UniTask`, and third-party middleware stubbed/replaced in the port (`rubinite-radical/recovered/compat/`). Fully playable on PS Vita (story, tutorial, church hub, all 14 boss fights, native controls, LiveArea and 33 trophies) at ~60 fps in most scenes (~2.2× Unity 2018.2's Vita player), with a few fights dipping fps briefly in certain moments.
4. **SUPERHOT** (`xob0t/superhot-radical`) — Unity 2020.3, first 3D port in progress: running on Windows and PS Vita (3D physics, navigation, legacy deferred lighting/shadows, skinned meshes, cubemaps, precompiled single-pass FP16 shaders, `1.34 GiB` compacted data, QEM static mesh decimation; 60 fps menus and ~30 fps gameplay with occasional dips verified on real PS Vita hardware across early levels and heavy scenes; full story playthrough and Vita polish in progress).

## Current focus and next milestones

1. **3D gameplay & SUPERHOT Vita polish:** complete SUPERHOT's full story playthrough and PS Vita frame-time / memory polish across 3D physics (`Physics3D`), Detour navigation (`NavMesh`), legacy deferred lighting and shadows, skinned meshes, and cubemaps.
2. **Universal 2D/3D engine pillars and Vita budgets:**
   - Core **Physics2D**, **Physics3D** (PhysX 4.1.2), **NavMesh** (Detour), **Animator**, **ParticleSystem**, **Tilemap**, **SkinnedMeshRenderer**, **legacy deferred lighting & shadows** (PC D3D11 and Vita GXM), **GXM stencil, cubemaps, and depth/stencil retention across scene splits**, **ahead-of-time GXP shader precompilation**, **per-bus audio DSP and output peak limiter**, and **whole-texture Vita substitution** ([texture-subst.md](texture-subst.md)) are implemented (detailed under Engine below).
   - Active and planned work: Vita frame-time and memory optimization on real hardware; uGUI/TextMeshPro layout, navigation, and TMP SDF edge cases; Physics2D joints / composite colliders; ParticleSystem collisions / trails; and clean-room DXBC-to-Cg shader translation.
3. **Shipped 2D ports maintenance:** keep Mother Russia Bleeds, T2D, and Rubinite green under automated gates while refining remaining Rubinite boss-fight dips.
4. **Native Linux host:** headless engine, POSIX platform, SysV x64 icall thunks, and DXVK-native offscreen D3D11 rendering have landed ([linux.md](linux.md)), and so has the `dn2cpp` `GameAssembly.so` build pipeline (`tools/recovered/build.py --arch linux-x64`, [linux.md](linux.md#4-gameassembly-on-linux-dn2cpp-so)). A windowed desktop / Steam Deck host is planned.

## Managed code

- **Vita AOT backend (`dn2cpp`).** `dn2cpp` ([aot-runtime.md](aot-runtime.md)) is the PS Vita's only AOT backend. It transpiles a game's managed assemblies (either recovered IL for IL2CPP games or direct `Managed/*.dll` for Mono games) to C++17 and links against Radical's C ABI bridge and upstream MIT Boehm GC (`bdwgc 8.2.8`) under `vitasdk`, producing extended-memory safe VPKs with zero Unity `libil2cpp` and zero `global-metadata.dat`. `tools/vita/relpack` packs the resulting ARMv7 relocation tables so large games load on real Vita hardware. The earlier Unity 6 `libil2cpp` + `vitasdk` track is retired; the GC's Vita platform layer it pioneered lives on under `runtime/dn2cpp/gc/` ([vita-gc.md](vita-gc.md)).
- **PC execution and verification.** On PC, Radical can run either a `dn2cpp`-compiled `GameAssembly.dll` (the same AOT backend used on Vita) or, for IL2CPP games, the user's shipped `GameAssembly.dll` + `baselib.dll` as a call-by-call reference oracle ([recovered.md](recovered.md)). Recorded runs compare normalized icall traces and rendered frames so recovery or transpilation bugs are caught on PC before touching Vita hardware.
- **Game packs and port-level replacements.** Both recovered-IL and direct-Mono builds are driven by a game pack ([game-pack.md](game-pack.md)) that pins build identity by SHA-256 independent of store. Third-party middleware, store APIs, and heavy legacy libraries (FMOD Studio, `BinaryFormatter`, `Newtonsoft.Json`, `VideoPlayer`, Post-Processing, Steamworks) are stubbed or replaced at the game-port level first before adding engine support (see [AGENTS.md](../AGENTS.md), "Architecture & Scope Discipline").
- **Scripting boundary.** A C ABI scripting interface sits behind `runtime/scripting/` so engine code never assumes backend-specific object, string, or array layouts (x64 vs. 32-bit ARMv7, Unity IL2CPP vs. `dn2cpp`).

## Engine

- **Static navigation (PC and PS Vita).** Configure with `-DRADICAL_NAVMESH=ON` (or enable `vita.navmesh` / `--vita-navmesh` for PS Vita VPKs; [game-pack.md](game-pack.md)) to load Unity 2020 baked VAND v16 tiles through
  the scene's NavMeshSettings. [Navigation](../runtime/navigation/navmesh.h) uses Detour v1.6.0 for SamplePosition,
  CalculatePath and corners. Each loaded scene has its own surface. Queries can filter by agent type and area mask.
  CalculateTriangulation returns world-space triangles from all active surfaces, including carved geometry,
  with a separate vertex range per ground polygon and one area index per triangle.
  [NavMeshAgent](../runtime/navigation/agent.h) follows path corners on upright surfaces at PreUpdate.AIUpdate
  and synchronizes script changes to Transforms at PreLateUpdate.AIUpdatePostScript. During a pause, scene
  agents, Transform edits and Warp expose projected nextPosition while the Transform keeps its requested
  position until the first advancing tick. AddComponent places active agents immediately. Movement carries velocity
  between ticks and turns with limited acceleration as the next path segment becomes visible. On approaches
  to bends, [static wall avoidance](../runtime/navigation/avoidance.cpp) samples velocities against nearby
  connected boundaries. The ranking approximates Unity's single-agent steering. Unity 2020 scripts can set
  destinations, assign paths, warp and override velocity. The [query backend](../runtime/navigation/carve.cpp)
  accepts stationary world-space boxes through `set_carve_boxes`. It uses yaw relative to the surface, expands
  each footprint by the baked radius and cuts where the baked agent's height overlaps the box. Changing the
  list rebuilds affected surfaces from the original bake and invalidates agent paths. Clearing it restores
  the original tiles. At AIUpdate, active [NavMeshObstacle](../runtime/navigation/obstacle.cpp) components
  submit their authored carving boxes before agents replan. Transform changes respect the movement threshold
  and the stationary delay. Capsule obstacles, scripted obstacle properties, runtime baking, off-mesh links
  and crowd avoidance remain unsupported. The default PC build supports empty-world queries, NavMeshPath
  lifetime and serialized agent and obstacle settings without fetching Detour.
- **Physics3D (PC and PS Vita).** Configure with `-DRADICAL_PHYSICS3D=ON` (or enable `vita.physics3d` / `--vita-physics3d` for PS Vita VPKs; [game-pack.md](game-pack.md)) to build the single-threaded PhysX 4.1.2 backend and player integration ([physics3d.md](physics3d.md)). Supports `CharacterController`, `Box`/`Sphere`/`Capsule`/`Mesh` colliders, `Rigidbody`, `ConstantForce`, `CharacterJoint`, `PhysicMaterial`, triggers, solid collisions, `autoSyncTransforms`, and scene queries (raycasts, sphere casts, overlaps).
- **Serialized files.** Versions 15 to 22 plus UnityFS bundles, tested on Unity 2020.3, 6000.0, and 6000.3 (including `app.info` fallback for `PlayerSettings` and `TagManager` sorting layers). Players strip type trees, so `tools/typetrees/gen_schema.py` writes per-version schemas from UnityPy's TPK into `work/typetrees/`. Each supported engine class compiles its type tree into a read program so unknown or renamed fields are skipped or defaulted. `MonoBehaviour` fields come from scripting metadata and Unity's serialization rules. Objects load lazily by PPtr, and `Destroy` / `DestroyImmediate` retire objects into a graveyard freed at safe points while clearing `m_CachedPtr` for Unity's fake-null semantics. The `bundle_and_typetree` test covers bundles with synthetic files. To run a game's own files through the bundle reader by hand, `tools/typetrees/make_test_bundle.py` packs them into a small LZ4 UnityFS bundle with small blocks, so members straddle block boundaries. Its output comes from game files, so it goes under `work/`.
- **Icalls and lifecycle.** Generated stubs log their first call with a managed stack and count later calls; hand-written icalls are thin adapters checked against metadata. Standard Unity APIs are preferred over custom `Radical.*` hooks. Engine-to-managed messages (`Awake`, `OnEnable`, `Start`, `FixedUpdate`, `Update`, `LateUpdate`, `OnDisable`, `OnDestroy`, `OnPreRender`, `OnRenderImage`, coroutines) are cached per class. Multi-scene `LoadSceneAsync` / `UnloadSceneAsync`, `Instantiate`, `AddComponent` (including `[RequireComponent]`), and `PlayableDirector` / `Animator` lifecycles run through the shared player core.
- **Player loop.** Unity's default order, with `fixedDeltaTime`, catch-up steps, `maximumDeltaTime`, `timeScale`, `targetFrameRate`, `vSyncCount`, and `dspTime` driven from the mixer's sample clock. `UnityEngine.LowLevel.PlayerLoop` exposes Unity 6's default system tree so libraries such as `UniTask` can insert custom runners ([player_loop.h](../runtime/player/player_loop.h)). `[RuntimeInitializeOnLoadMethod]` callbacks run from `RuntimeInitializeOnLoads.json` in Unity's load-type order ([runtime_init.h](../runtime/player/runtime_init.h)).
- **Renderer.** A `gfx::Device` interface with a D3D11 backend on Windows and Linux (headless offscreen via DXVK-native, with a null device when absent; [linux.md](linux.md)) and raw `sceGxm` on the Vita (native `R8` and `RGBX8` HDR targets, cubemaps via `sceGxmTextureInitCube`, stencil, and depth/stencil retention across scene splits; [vita-engine.md](vita-engine.md)). Above it sits Unity's rendering model: depth-ordered cameras, HDR cameras, `GrabPass`, sorting layers and transparent sorting, frustum culling, `SpriteRenderer`, `SpriteMask`, `SpriteShapeRenderer`, `LineRenderer`, `TrailRenderer`, `Tilemap`/`TilemapRenderer` (serialized cells, animated tiles included, built into cached per-chunk GPU buffers; [tilemap.h](../runtime/render/tilemap.h)), `MeshRenderer`, `SkinnedMeshRenderer` (CPU skinning with pose-change caching; [skinning.h](../runtime/render/skinning.h)), cubemaps (`Cubemap`), uGUI (`Canvas`, `RectTransform`, `CanvasRenderer`, `UI.Mask`), `Graphics.DrawMesh`, `DrawMeshNow`, `GL` immediate mode, `Blit`, `RenderTexture`, `MaterialPropertyBlock`, keyword variants, Crunch v2 / BC1–BC7 CPU fallback / Alpha8 texture decoding, whole-texture substitution ([texture-subst.md](texture-subst.md)), static sprite/canvas geometry caching, and order-preserving batching.
- **Shaders.** PC runs the game's own DXBC using Unity's serialized reflection data. On the Vita, every pass runs Cg compiled to GXP by `SceShaccCg` — precompiled ahead of time on Vita3K into a resident `app0:shader-cache.bin` pack inside the VPK, with the compiler loaded only on a cache miss from `ur0:data/libshacccg.suprx` or `ur0:data/external/libshacccg.suprx` ([vita-engine.md](vita-engine.md), [vita-shaders.md](vita-shaders.md)). A registry picks the Cg by shader name, pass, and keywords: Unity's built-in shaders (`Sprites/Default`, `Sprites/Mask`, `UI/Default`, TMP SDF, legacy/mobile particles, `BlitCopy`, `Internal-Colored`, `Unlit/*`) are built into Radical, while a game's custom shaders come from its port via `vita.cg_programs`. A clean-room DXBC-to-Cg emitter remains planned for the long tail of custom shaders (not USCSandbox, which is GPL).
- **Animator.** `runtime/animation/` loads `AnimationClip`s in Unity's runtime form (streamed Hermite, dense and constant curves bound by `m_ClipBindingConstant`, `pptrCurveMapping`, events) and `AnimatorController`/`AnimatorOverrideController` state machines (layers, sub-state machine selectors, transitions with parameter conditions, exit time, fixed or normalized duration, offset, interruption sources, Any State; 1D, 2D and direct blend trees). Animators run after Update (AnimatePhysics ones in FixedUpdate) and write Transforms, GameObject active, enabled flags, sprites, colors, material properties (through the renderer's property block), CanvasGroup and RectTransform fields and script fields; write-defaults, layer weights, animation events (SendMessage), generic root motion and `OnAnimatorMove`, update and culling modes. Other modules add properties with `anim::register_float_property` (Physics2D's collider shapes).
- **Legacy Animation.** The Animation component plays default and named clips at `PreLateUpdate.LegacyAnimationUpdate`. Uncompressed position, rotation, scale, Euler and float curves use the shared clip sampler. AnimationState supports scaled time, wrap modes, layers, weights, and additive blending. Events run after sampling, including callbacks on the last key. Compressed rotations, weighted tangents, mixing transforms, queues, crossfades, and fixed-step playback remain unsupported.
- **Physics2D.** Unity's classic 2D physics over Box2D v2.4.2 (MIT, fetched at a pinned commit) in `runtime/physics2d/` ([physics2d.h](../runtime/physics2d/physics2d.h)): `Physics2DSettings` (gravity, iterations, layer matrix, query and callback switches, `autoSyncTransforms`), `Rigidbody2D` (body types, mass, damping, gravity scale, constraints, interpolation, `MovePosition`/`MoveRotation`, forces, sleeping, `simulated`), `Box`/`Circle`/`Capsule`/`Polygon`/`Edge` colliders (polygon paths split into convex pieces, holes and self-crossing outlines included), `PhysicsMaterial2D` combine modes, `PlatformEffector2D` (one-way, side friction/bounce), `SpringJoint2D` (Box2D 2.3's soft distance joint: auto-configured anchors and distance, `enableCollision`, breaking), stepped at `Physics2DFixedUpdate` with Transform sync before each step and write-back after; triggers tested by Radical (Unity's kinematic/static rules) and collisions from Box2D, sent as `OnTrigger*2D`/`OnCollision*2D` after the step; raycasts, linecasts, circle/box/capsule casts, overlaps, `Collider2D.Cast`/`Raycast`/`OverlapPoint`/`IsTouching`/`bounds`, `ContactFilter2D` and layer masks. Not yet: the other joint types, area/buoyancy/point/surface effectors, `CompositeCollider2D` merging, `CustomCollider2D`, sub-stepping, local physics scenes, `useFullKinematicContacts`.
- **ParticleSystem.** [CPU simulation](../runtime/particles/simulate.cpp) runs at `PreLateUpdate.ParticleSystemBeginUpdateAll`, using TimeManager's maximum particle timestep to choose up to eight substeps per frame. Each system reuses a particle pool that grows up to `maxParticles`. [Automatic seeds](run-harness.md#running-radicalexe-from-a-script) combine a fixed run seed, a cached hierarchy hash and a play count shared by systems with that hash. With `useAutoRandomSeed` off, fresh playback uses `randomSeed`.
  - [Modules](../runtime/particles/particles.h) cover main settings, emission by time, distance and bursts, primitive shapes and sprite rectangles, velocity and force over lifetime, velocity limits, initial velocity inheritance, colour/size/rotation over lifetime and by speed, value noise, texture sheets and birth/death sub-emitters. Mesh emission shapes start at the shape origin without sampling the mesh. Collision, triggers, external forces, lights, trails, custom data and custom vertex streams remain unsupported.
  - [`ParticleSystemRenderer`](../runtime/particles/render.cpp) builds regular, stretched, horizontal and vertical billboards or meshes in world space. Systems sort with scene renderers. [Consecutive billboard renderers can batch](../runtime/render/sprite.cpp) if they share a batchable material, texture override, mask interaction and stencil state. A nonempty property block prevents batching. Mesh mode draws each renderer separately. Both paths can cull individual particles and reuse compatible geometry across cameras in the same frame.
  - **Mesh mode** repeats submesh 0 of the renderer's mesh for each particle. It needs CPU data for positions and triangle or quad indices. Quads split into triangles. UV0 maps into the texture sheet frame and the particle supplies the colour. The [loader](../runtime/particles/load.cpp) reads `m_Mesh` only for renderers saved in Mesh mode.
  - **`BakeMesh`** uses the camera for the view and skips frustum culling. It writes billboards or meshes as one triangle list even when the renderer is disabled. `None` and Mesh mode without a usable mesh draw nothing and bake an empty mesh. Drawing and baking consider only the first particles that fit within 65,532 vertices per renderer (16,383 billboards), before sorting or culling. See the [particle tests](../tests/particles/particles_test.cpp).
- **Audio.** Clean-room multi-subsound RIFF/FSB5 parser for PCM, Vorbis and IMA ADPCM (rebuilding Vorbis setup headers at run time with `libvorbis`, with no tables from FMOD or vgmstream), float mixer with `AudioSource` pitch/scheduling and Play On Awake (scene and prefab `AudioSource`s load with their settings), `dspTime`, per-bus routing and dynamics DSP (compressor, limiter, sidechain), Unity's `AudioMixer` (groups' volume, pitch and mute as buses, snapshots and their transitions, exposed parameters through `SetFloat`/`GetFloat`/`ClearFloat`, mixers playing into another's group and SFX Reverb on PC, [audio_mixer.h](../runtime/audio/audio_mixer.h)), and a 0 dBFS stereo-linked output peak limiter, async background loading/streaming and `preloadAudioData` priming, outputting through WASAPI on Windows, `sceAudioOut` on the Vita, and null/WAV on headless Linux.
  `AudioLowPassFilter` and `AudioHighPassFilter` on an `AudioSource`'s GameObject process playback and one-shots
  before bus routing unless the source sets `bypassEffects`. The filter uses the first key of a serialized
  low-pass distance curve. Listener filters and runtime custom cutoff curves are unsupported.
  [AudioDistortionFilter](audio-distortion.md) shapes the sum of an AudioSource's playback and one-shots
  before bus routing. The order of the filter components determines which side of distortion they run on.
  Spatial sources use the active listener for logarithmic, linear or custom distance rolloff, Doppler and
  stereo panning. On regular playback and one-shots, spatial blend mixes the authored 2D balance with the
  listener-relative channel gains. Spread separates the input directions using a scalar or serialized curve.
  Pure 2D playback keeps Radical's existing mono gain. Runtime custom curve setters remain unsupported.
  On PC [AudioReverbZone](audio-zones.md) adds a shared return based on listener distance.
  Each source controls its send with `reverbZoneMix` and `bypassReverbZones`.
  Serialized [SFX Reverb](audio-reverb.md) uses the group bus on PC. Other serialized effects and sends remain unsupported.
- **Input.** Legacy `Input` manager with `InputManager` axes, Win32 + XInput on Windows, headless/scripted input on Linux (`input_headless.cpp`), and `sceCtrl` + `sceTouch` (with mouse simulation) on the Vita, plus deterministic input scripts for automated runs.
- **First-use loads.** A port records what its routes load for the first time on a game frame (`RADICAL_FIRST_USE_TRACE`), merges the traces into a list with `tools/first_use.py`, and ships it with its data. Radical then reads those objects and texels ahead, loads the ones whose loads run no game code, makes the shader variants and opens the audio banks during the scene's own load ([first-use.md](first-use.md); the recording cycle is in [run-harness.md](run-harness.md#first-use-lists)).
- **Saves.** `persistentDataPath` follows Unity's rule, defaulting to a sandbox under `work/sandbox/` on PC and `ux0:data/radical/<product>` on the Vita. `PlayerPrefs` is file-backed.
- **Licence.** MIT for our code. AssetRipper (GPL-3.0) is reference-only. No game files, shader blobs, or Unity/Sony proprietary files live in this repository.

### Legacy deferred lighting

Perspective cameras explicitly set to `RenderingPath.DeferredLighting` can draw opaque meshes whose active
subshader provides the legacy camera passes. On both PC D3D11 and PS Vita `sceGxm`
([legacy_prepass.cpp](../runtime/render/legacy_prepass.cpp), [legacy_shadow.cpp](../runtime/render/legacy_shadow.cpp)),
`MeshRenderer`, `SkinnedMeshRenderer`, and `Graphics.DrawMesh` draw
`PrePassBase` into a normals and shininess texture with the camera's depth buffer. Adjacent compatible meshes
share a screen-space lighting pass. Point lights, spotlights and shadowed directional lights reconstruct world
positions from a depth copy. Spotlights use point-light range attenuation and a radial approximation of
Unity 2020's default projected cookie. The authored `PrePassFinal` samples diffuse RGB and specular alpha in linear HDR
or logarithmic LDR according to its selected variant. Lightmaps stay bound alongside direct light.
Final passes can sample `_CameraNormalsTexture` even when no realtime lights reach the mesh.

For the same camera and material passes, mesh and billboard particles in queues up to 2500 use the
camera depth buffer. Mesh normals follow particle rotation and nonuniform size. Billboard normals
follow the emitted quad and bend toward its corners according to Normal Direction. Each deferred
particle renderer resolves separately before the transient geometry can be reused. Forward particle
draws keep their compact vertex layouts and batching.

The brightest eligible directional light, the brightest eligible spotlight, and up to eight eligible point
lights set to Hard or Soft use reversed-Z depth maps sized from each light's `shadowCustomResolution` or
`shadowResolution`, active `QualitySettings` shadow resolution, and platform limits (on PS Vita, default
shadow atlas dimensions cap at 1024 and can be overridden via `RADICAL_VITA_SHADOW_MAX_SIZE` or per-light
`shadowCustomResolution`). The spot map uses perspective projection from the light, with
the authored cone angle, shadow near plane and range. Additional spotlights contribute unshadowed light.
Hard compares one depth sample. Soft bilinearly filters four comparisons (2×2 PCF).
Casters use the scene mesh geometry, including static batch ranges. For a `TransparentCutout` render type or
`_ALPHATEST_ON` keyword, shadow maps sample `_MainTex` at transformed UV0 and compare its alpha times
`_Color.a` with `_Cutoff`. Other opaque materials cast solid silhouettes. The light and camera layer masks,
rendering layers, shadow casting mode and receiver flags control participation. Strength attenuates only that
light's diffuse and specular terms. Bias scales with the map's world-space texel size, with normal bias applied
at the receiver. Without a shadow map or camera depth copy, direct directional lighting stays unshadowed.

On PC, `QualitySettings.anisotropicFiltering` selects the active profile's sampling policy. Disable uses
isotropic filtering, Enable respects each texture's level and ForceEnable raises positive levels below 9
to 9. Point filtering and an explicit texture level of zero opt out. Changing profiles preserves each
profile's overrides and leaves `Texture.anisoLevel` intact.

New render textures clamp at the edges. Assets can override the sampling settings. Each
`RenderTexture.GetTemporary` checkout restores bilinear filtering, clamp on both axes and
anisotropy level zero, even when the pool returns the same object.

`QualitySettings.shadowDistance` starts at the active profile's serialized value (150 if missing). Each profile
retains script changes across switches. Zero disables all three shadow types (directional, spot, and point).
The single directional map fits receivers within the camera's shadow range into a square target sized by
light/quality resolution and platform limits (2048 by default when `FromQualitySettings`, within the cap).
Off-camera casters can shadow visible receivers. Single-map shadows fade over the last 10% of the radial
distance, capped by the camera far plane.

With two or four directional cascades, the active profile's split ratios divide the range from the near plane.
CloseFit uses view depth and fits each slice to the receivers. StableFit uses overlapping bounding spheres
with texel-snapped projections. Per-light `shadowCustomResolution`, or the camera's longer dimension and
effective shadow resolution, determine the width of the atlas, up to 4096 pixels (or the platform cap). Two
tiles share one row and four use two rows. The shader selects the nearest containing tile before applying
normal bias and filters within that tile. Cascaded shadows fade over the final 20% of the distance along the
view axis or from the StableFit centre. The projection fit, fade and soft filter approximate Unity's built-in
shadows. Quality-level shadow mode and custom shadow caster programs remain unsupported.

Without matching lights, camera depth, lighting scratch textures or the required internal shaders (HLSL on PC or precompiled Cg on Vita), the pair still
draws with zero direct light. An incomplete pair falls back to forward passes. Spotlights with custom cookies
are skipped. A public camera normals texture and project-wide deferred path selection remain unsupported on this path.

### Baked lighting on PC

Mesh renderers select baked variants for forward and legacy final passes when their lightmap index resolves to
a live colour texture. The shader samples UV1 with the renderer's scale and offset. Static batches already store
atlas coordinates in UV1, so their transform is identity. The renderer binds the RGBM or full HDR decode parameters,
the direction texture for combined directional maps and the shadow mask when present. Mixed-light occlusion channel
assignment and realtime GI remain unsupported.

## Known risks

- **Unity 2D subsystem fidelity:** Matching Unity's exact behaviour in Physics2D (Box2D), Animator state machines, ParticleSystem, and uGUI layout/masking across multiple games without overfitting to one game.
- **Vita memory and VRAM budgets:** Fitting full 2D games (code, GC heap, C heap, CDRAM textures/render targets, audio) inside the Vita's extended-memory limits, especially for games with large `dn2cpp` code/metadata footprints or uncompressed atlases.
- **GXM feature gaps:** Runtime `GenerateMips` and linear mip layout (swizzled power-of-two textures already support supplied mip chains), MSAA, 3D textures, non-square BC swizzle validation, and hardware instancing.
- **DXBC-to-Cg long tail:** Maintaining hand-ported Cg shaders per port does not scale indefinitely for games with many custom shaders.
- **Scope creep:** Reimplementing third-party middleware or adding game-specific hooks inside Radical instead of solving them in ports or through standard Unity APIs.

## Status

- **PC, Linux (headless), and Vita foundation (complete):** Serialized loader (Unity 2020.3, 6000.0 & 6000.3, compiled FieldTables, lazy file opening, scene object-table release), D3D11 (Windows + Linux DXVK-native offscreen) + null + `sceGxm` renderers (native `R8` and `RGBX8` HDR targets, cubemaps, GXM stencil and depth/stencil retention across scene splits, legacy deferred lighting & shadows, `SkinnedMeshRenderer` CPU skinning, frustum culling, static sprite/canvas/tilemap geometry caching), ahead-of-time GXP shader precompilation (`app0:shader-cache.bin`) with Cg registry + built-ins + TMP SDF, FSB5 PCM/Vorbis/IMA ADPCM audio mixer with per-bus dynamics DSP and 0 dBFS output limiter, input/saves, `dn2cpp` clean-room AOT backend with low-pause incremental Boehm GC and phycont-first Vita arena, ARMv7 relocation packer (`relpack`), whole-texture substitution (`texture-subst`), core scene/lifecycle/uGUI/`SpriteRenderer`/`SpriteMask`/`Tilemap`/`LineRenderer`/`TrailRenderer`/`SpriteShapeRenderer`/`PlayerLoop`/`RuntimeInitializeOnLoadMethod`, `Physics2D` (Box2D), `Physics3D` (PhysX 4.1.2, PC & Vita), `NavMesh` (Detour, PC & Vita), `Animator`, and `ParticleSystem`.
- **Verified on real games:** Mother Russia Bleeds (all 46 playable scenes at 60 fps), T2D (all 19 levels at 60 fps), and Rubinite (story, tutorial, church hub and all 14 boss fights at ~60 fps in most scenes, ~2.2× Unity 2018.2's Vita player) are fully playable on real PS Vita hardware with `dn2cpp`. SUPERHOT (Unity 2020.3) is the first 3D port running on Windows and real PS Vita hardware (60 fps menus and ~30 fps gameplay across early levels and heavy scenes).
- **Active next:** SUPERHOT full story playthrough and 3D Vita polish, Vita frame-time and memory optimization, 2D/3D parity hardening (uGUI/TMP edge cases, remaining Physics2D/Physics3D/Animator/ParticleSystem features), and a windowed Linux desktop host later.
