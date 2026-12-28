# Radical: plan

Radical is an open-source, Unity-compatible runtime for PS Vita and PC (Windows and headless Linux x86-64). It loads shipped Unity data files directly across Unity versions and executes the game's compiled managed code using raw `sceGxm` on Vita, D3D11 on Windows and Linux (via DXVK-native, with a null fallback; [linux.md](linux.md)), and the clean-room `dn2cpp` AOT backend ([aot-runtime.md](aot-runtime.md)).

## Games proving the engine

Radical stays generic; game-specific rules, compat replacements, shaders, input scripts, and packaging live in each port repo.

1. **Mother Russia Bleeds** (`xob0t/mrb-radical`) — End-to-end playable on PS Vita (all 34 story levels, Level 8-6, 10 Survival arenas, saves, controls, LiveArea, 34 trophies) at 60 fps across all 46 playable scenes.
2. **Terminator 2D: NO FATE (T2D)** (`xob0t/t2d-radical`) — Unity 6000.0.60f1 IL2CPP (recovered IL). Fully playable end-to-end (all 19 levels, saves, controls, LiveArea, 33 trophies) at 60 fps on PS Vita with `dn2cpp`.
3. **Rubinite** (`xob0t/rubinite-radical`) — Unity 6000.3 direct-Mono. Fully playable on PS Vita (story, tutorial, church hub, all 14 boss fights, LiveArea, 39 trophies) at ~60 fps in most scenes (~2.2× Unity 2018.2's Vita player).
4. **SUPERHOT** (`xob0t/superhot-radical`) — Unity 2020.3 direct-Mono, first 3D port. Fully playable end to end on PS Vita (campaign, challenges, Endless arenas, saves, controls, LiveArea, 25 trophies; 3D physics, Detour navigation, skinned meshes, cubemaps, QEM static mesh decimation, static-batch consolidation) at native `960×544` (60 fps menus, 30 fps across levels, with dips during the heaviest fights in `CORE`).

## Current focus

1. **3D parity & Vita budgets:** continue expanding 3D subsystem parity and frame-time / memory budgets across Physics3D, NavMesh, legacy deferred lighting/shadows, skinned meshes, and cubemaps.
2. **2D/3D parity & Vita budgets:** Vita frame-time and memory optimization; uGUI/TMP layout and SDF edge cases; Physics2D joints / composite colliders; ParticleSystem collisions / trails; clean-room DXBC-to-Cg shader translation.
3. **Shipped ports:** keep MRB, T2D, Rubinite, and SUPERHOT green under automated gates while polishing remaining Rubinite and SUPERHOT `CORE` dips.
4. **Linux host:** headless engine, DXVK-native offscreen D3D11, and `--arch linux-x64` `GameAssembly.so` builds are landed ([linux.md](linux.md)); windowed desktop / Steam Deck host planned.

## Managed code

- **Vita AOT backend (`dn2cpp`):** The Vita's only AOT backend ([aot-runtime.md](aot-runtime.md)). Transpiles recovered IL or direct `Managed/*.dll` to C++17 against Radical's C ABI bridge and upstream MIT `bdwgc 8.2.8` ([vita-gc.md](vita-gc.md)), with `tools/vita/relpack` packing ARMv7 relocations.
- **PC execution:** Runs either a `dn2cpp` `GameAssembly.dll` or, for IL2CPP games, the shipped `GameAssembly.dll` + `baselib.dll` as a call-by-call reference oracle.
- **Game packs & port replacements:** Driven by a SHA-256-pinned game pack ([game-pack.md](game-pack.md)). Third-party middleware and store APIs (FMOD Studio, `BinaryFormatter`, `Newtonsoft.Json`, `VideoPlayer`, Post-Processing, Steamworks) are replaced or stubbed at the port level first ([AGENTS.md](../AGENTS.md)).
- **Scripting boundary:** C ABI behind `runtime/scripting/` hides backend and pointer-width differences (x64 vs ARMv7, IL2CPP vs `dn2cpp`).

## Engine subsystems

- **Serialized files & assets:** Versions 15–22 and UnityFS bundles (Unity 2020.3, 6000.0, 6000.3; `app.info` fallback for `PlayerSettings`, `TagManager` sorting layers). Compiled per-version type-tree schemas (`tools/typetrees/gen_schema.py`), lazy PPtr loading, graveyard retirement with fake-null `m_CachedPtr` clearing, and optional `tools/shader_catalog.py` / `tools/serialized_order.py` data prep.
- **Lifecycle & player loop:** Generated logging stubs + hand-written icalls, cached managed messages (`Awake`..`OnDestroy`, `OnPreRender`, `OnRenderImage`, coroutines), multi-scene `LoadSceneAsync`/`UnloadSceneAsync`, `Instantiate`, `AddComponent` (`[RequireComponent]`), Unity default loop with `fixedDeltaTime`/`timeScale`/`dspTime`, `UnityEngine.LowLevel.PlayerLoop` (`UniTask`), and `[RuntimeInitializeOnLoadMethod]`.
- **Renderer (`gfx::Device`):** D3D11 (Windows + headless Linux DXVK-native), null, and raw `sceGxm` on Vita (native `R8`/`RGBX8`, cubemaps, stencil, depth/stencil retention across scene splits; [vita-engine.md](vita-engine.md)). Supports depth-ordered/HDR cameras, `GrabPass`, frustum culling, `SpriteRenderer`/`SpriteMask`/`SpriteShapeRenderer`, `LineRenderer`/`TrailRenderer`, `Tilemap`, `MeshRenderer`, `SkinnedMeshRenderer` (CPU skinning + pose caching), `Canvas`/`RectTransform`/`CanvasRenderer`/`UI.Mask`, `Graphics.DrawMesh`/`DrawMeshNow`/`GL`/`Blit`/`RenderTexture`/`MaterialPropertyBlock`, Crunch v2 / BC1–BC7 CPU fallback, whole-texture substitution ([texture-subst.md](texture-subst.md)), static geometry caching, and order-preserving batching.
- **Legacy deferred lighting & shadows:** Perspective `RenderingPath.DeferredLighting` cameras run `PrePassBase` → screen-space lighting → `PrePassFinal` on PC D3D11 and Vita `sceGxm` ([legacy_prepass.cpp](../runtime/render/legacy_prepass.cpp), [legacy_shadow.cpp](../runtime/render/legacy_shadow.cpp)) for meshes, skinned meshes, `DrawMesh`, and opaque particles. Reversed-Z hard/soft (2×2 PCF) shadow maps support 1 directional (single or 2/4 CloseFit/StableFit cascades), 1 spotlight, and up to 8 point lights, with `TransparentCutout`/`_ALPHATEST_ON` alpha testing and `QualitySettings.shadowDistance`. Baked lightmaps (UV1, RGBM/HDR decode, directional, shadowmask) are supported on forward and legacy final passes.
- **Shaders:** PC executes shipped DXBC via serialized reflection. Vita executes Cg compiled to GXP by `SceShaccCg` — prepared on first launch (`--first-launch-shaders`), precompiled offline (`app0:shader-cache.bin`), or compiled on demand from `ur0:data/libshacccg.suprx` ([vita-shaders.md](vita-shaders.md)). Built-in shaders live in `runtime/render/builtin_cg.cpp`; custom shaders come from ports via `vita.cg_programs`. Clean-room DXBC-to-Cg remains planned.
- **Animation:** `runtime/animation/` supports runtime `AnimationClip` (streamed Hermite, dense, constant, PPtr curves, events), `AnimatorController`/`AnimatorOverrideController` (layers, sub-state machines, transitions, 1D/2D/direct blend trees, write-defaults, root motion, `OnAnimatorMove`), plus legacy `Animation` (`PreLateUpdate.LegacyAnimationUpdate`, uncompressed curves, layers, weights, additive blending, events).
- **Physics2D (`runtime/physics2d/`):** Box2D v2.4.2 with `Physics2DSettings`, `Rigidbody2D`, `Box`/`Circle`/`Capsule`/`Polygon`/`Edge` colliders, `PhysicsMaterial2D`, `PlatformEffector2D`, `SpringJoint2D`, trigger/collision callbacks, and layer-pruned queries (`Raycast`, casts, overlaps, `ContactFilter2D`). Not yet: other joints/effectors, `CompositeCollider2D`, `CustomCollider2D`, sub-stepping.
- **Physics3D (`runtime/physics3d/`):** Opt-in (`-DRADICAL_PHYSICS3D=ON` / `vita.physics3d`) single-threaded PhysX 4.1.2 backend supporting `CharacterController`, `Box`/`Sphere`/`Capsule`/`Mesh` colliders, `Rigidbody`, `ConstantForce`, `CharacterJoint`, `PhysicMaterial`, triggers, solid collisions, `autoSyncTransforms`, and scene queries ([physics3d.md](physics3d.md)).
- **NavMesh (`runtime/navigation/`):** Opt-in (`-DRADICAL_NAVMESH=ON` / `vita.navmesh`) Detour v1.6.0 backend for Unity 2020 baked VAND v16 tiles: `SamplePosition`, `CalculatePath`, `CalculateTriangulation`, `Raycast`, `NavMeshAgent` (steering, static wall avoidance, pause/warp), and `NavMeshObstacle` box carving. Not yet: capsule obstacles, runtime baking, off-mesh links, crowd avoidance.
- **ParticleSystem (`runtime/particles/`):** CPU simulation (up to 8 substeps, deterministic hierarchy-hashed auto seeds), main/emission/burst/shape/velocity/force/color/size/rotation/noise/texture-sheet/sub-emitter modules, billboard & mesh rendering, billboard batching, per-particle frustum culling, multi-cam geometry reuse, and `BakeMesh` (up to 65,532 vertices per renderer). Not yet: collisions, triggers, external forces, lights, trails, custom vertex streams.
- **Audio (`runtime/audio/`):** Clean-room RIFF/FSB5 parser (PCM, Vorbis with runtime `libvorbis` setup rebuild, IMA ADPCM), float mixer with pitch/scheduling/`PlayOnAwake`/`dspTime`, per-bus routing + compressor/limiter/sidechain/SFX Reverb (PC), `AudioMixer` (groups, snapshots, exposed params), 0 dBFS stereo output limiter, per-source low-pass/high-pass/distortion filters, spatial rolloff/Doppler/pan/spread, `AudioReverbZone` (PC), async streaming & `preloadAudioData` priming, WASAPI (Windows) / `sceAudioOut` (Vita) / null & WAV output.
- **Input, first-use & saves:** Legacy `Input` (`InputManager` axes, Win32+XInput, headless script, Vita `sceCtrl`+`sceTouch`), deterministic `RADICAL_INPUT_SCRIPT`, first-use preload lists ([run-harness.md](run-harness.md#first-use-lists)), sandboxed `persistentDataPath` (`work/sandbox/` on PC, `ux0:data/radical/<product>` on Vita), and file-backed `PlayerPrefs`.

## Known risks

- **Unity fidelity:** Matching exact Physics2D/3D, Animator, ParticleSystem, and uGUI/TMP semantics across multiple games without game-specific hacks.
- **Vita memory & VRAM budgets:** Fitting code, GC/C heaps, CDRAM textures/RTs, and audio inside extended-memory limits.
- **GXM gaps:** Linear mip chains, runtime `GenerateMips`, MSAA, 3D textures, non-square BC swizzle validation.
- **DXBC-to-Cg long tail:** Hand-porting custom Cg shaders per port does not scale to shader-heavy games.
- **Licence:** Radical code is MIT; no game files, shader blobs, or Unity/Sony proprietary files live in this repository.
