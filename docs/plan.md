# Radical: plan

Radical is an open Unity-compatible runtime for the PS Vita, and for PC so most development and verification happens there. It loads a game's shipped Unity data files directly, across Unity versions, and runs the game's own compiled managed code. The engine is ours: raw `sceGxm` on the Vita, D3D11 on PC, and a clean-room `dn2cpp` AOT backend that replaces Unity's `libil2cpp` and `il2cpp.exe` on the Vita. Today, most Vita ports of PC Unity games downgrade to Unity 2018.2.19f1 — the last Unity with a Vita module — and build against Unity's closed Vita engine and Sony's SDK. Radical replaces that stack with open code we can read and change.

## Games proving the engine

Radical stays generic; all game-specific rules, compat replacements, shaders, input scripts, and packaging live in each game's port repo.

1. **Terminator 2D: NO FATE (T2D)** — Unity 6000.0.60f1, IL2CPP (recovered IL). Draws through custom meshes, render textures, and immediate/batched quads (`xob0t/t2d-radical`). Its full 19-level run was on the retired IL2CPP track; with `dn2cpp`, Title through Level 1 and the pause menu are verified at 60 fps on the console (.139) and in Vita3K.
2. **Rubinite** — Unity 6000.3, Mono (direct-Mono assemblies, no Rewind recovery). Uses standard Unity 2D scenes, uGUI, TextMeshPro, `SpriteRenderer`, `Animator`, `PlayableDirector`, `UniTask`, and third-party middleware stubbed/replaced in the port (`rubinite-radical/recovered/compat/`). The full game boots `level0` → `TitleMenu` on PC (on Vita3K in open PRs). On the console (.139), the `RubBench` benchmark entry has booted with packed relocations; it loads no scenes.
3. **A third smaller 2D game** (e.g., Huntdown, Unity 2019.4 Mono) — planned later to validate generality across older Unity versions and classic 2D gameplay.

## Current focus and next milestones

1. **Universal, reusable Unity 2D engine pillars:**
   - **Physics2D** (Box2D integration: `Rigidbody2D`, 2D colliders, raycasts/overlaps, triggers and collision callbacks).
   - **Animator** (state machine graphs, transitions, parameters, blend trees, and animation events beyond initial clip/curve playback).
   - **ParticleSystem** (core 2D emission, simulation, and rendering).
   - **uGUI / TextMeshPro** completeness (layout, raycasting/navigation, TMP SDF edge cases, and GXM stencil support).
   - **One clean whole-texture Vita substitution hook** for games with standard serialized `Texture2D` assets, avoiding per-game custom texture-pack loaders.
2. **Rubinite end-to-end gameplay:** advance from TitleMenu through full PC gameplay, then verify a playable boss fight on real PS Vita hardware (frame time, memory, audio).
3. **Third-game validation:** bring up a third smaller 2D game (such as Huntdown) on PC and Vita to prove engine generality without game-specific shortcuts.

## Managed code

- **Vita AOT backend (`dn2cpp`).** `dn2cpp` ([aot-runtime.md](aot-runtime.md)) is the PS Vita's only AOT backend. It transpiles a game's managed assemblies (either recovered IL for IL2CPP games or direct `Managed/*.dll` for Mono games) to C++17 and links against Radical's C ABI bridge and upstream MIT Boehm GC (`bdwgc 8.2.8`) under `vitasdk`, producing extended-memory safe VPKs with zero Unity `libil2cpp` and zero `global-metadata.dat`. `tools/vita/relpack` packs the resulting ARMv7 relocation tables so large games load on real Vita hardware. The earlier Unity 6 `libil2cpp` + `vitasdk` track is retired; the GC's Vita platform layer it pioneered lives on under `runtime/dn2cpp/gc/` ([vita-gc.md](vita-gc.md)).
- **PC execution and verification.** On PC, Radical can run either a `dn2cpp`-compiled `GameAssembly.dll` (the same AOT backend used on Vita) or, for IL2CPP games, the user's shipped `GameAssembly.dll` + `baselib.dll` as a call-by-call reference oracle ([recovered.md](recovered.md)). Recorded runs compare normalized icall traces and rendered frames so recovery or transpilation bugs are caught on PC before touching Vita hardware.
- **Game packs and port-level replacements.** Both recovered-IL and direct-Mono builds are driven by a game pack ([game-pack.md](game-pack.md)) that pins build identity by SHA-256 independent of store. Third-party middleware, store APIs, and heavy legacy libraries (FMOD Studio, `BinaryFormatter`, `Newtonsoft.Json`, `VideoPlayer`, Post-Processing, Steamworks) are stubbed or replaced at the game-port level first before adding engine support (see [AGENTS.md](../AGENTS.md), "Architecture & Scope Discipline").
- **Scripting boundary.** A C ABI scripting interface sits behind `runtime/scripting/` so engine code never assumes backend-specific object, string, or array layouts (x64 vs. 32-bit ARMv7, Unity IL2CPP vs. `dn2cpp`).

## Engine

- **Serialized files.** Versions 15 to 22 plus UnityFS bundles, tested on Unity 6000.0 and 6000.3 (including `app.info` fallback for `PlayerSettings` and `TagManager` sorting layers). Players strip type trees, so `tools/typetrees/gen_schema.py` writes per-version schemas from UnityPy's TPK into `work/typetrees/`. Each supported engine class compiles its type tree into a read program so unknown or renamed fields are skipped or defaulted. `MonoBehaviour` fields come from scripting metadata and Unity's serialization rules. Objects load lazily by PPtr, and `Destroy` / `DestroyImmediate` retire objects into a graveyard freed at safe points while clearing `m_CachedPtr` for Unity's fake-null semantics.
- **Icalls and lifecycle.** Generated stubs log their first call with a managed stack and count later calls; hand-written icalls are thin adapters checked against metadata. Standard Unity APIs are preferred over custom `Radical.*` hooks. Engine-to-managed messages (`Awake`, `OnEnable`, `Start`, `FixedUpdate`, `Update`, `LateUpdate`, `OnDisable`, `OnDestroy`, `OnPreRender`, `OnRenderImage`, coroutines) are cached per class. Multi-scene `LoadSceneAsync` / `UnloadSceneAsync`, `Instantiate`, `AddComponent` (including `[RequireComponent]`), and `PlayableDirector` / `Animator` lifecycles run through the shared player core.
- **Player loop.** Unity's default order, with `fixedDeltaTime`, catch-up steps, `maximumDeltaTime`, `timeScale`, `targetFrameRate`, `vSyncCount`, and `dspTime` driven from the mixer's sample clock. `UnityEngine.LowLevel.PlayerLoop` exposes Unity 6's default system tree so libraries such as `UniTask` can insert custom runners ([player_loop.h](../runtime/player/player_loop.h)). `[RuntimeInitializeOnLoadMethod]` callbacks run from `RuntimeInitializeOnLoads.json` in Unity's load-type order ([runtime_init.h](../runtime/player/runtime_init.h)).
- **Renderer.** A `gfx::Device` interface with a D3D11 backend on PC and raw `sceGxm` on the Vita ([vita-engine.md](vita-engine.md)). Above it sits Unity's rendering model: depth-ordered cameras, sorting layers and transparent sorting, `SpriteRenderer`, `SpriteMask`, `MeshRenderer`, uGUI (`Canvas`, `RectTransform`, `CanvasRenderer`, `UI.Mask`), `Graphics.DrawMesh`, `DrawMeshNow`, `GL` immediate mode, `Blit`, `RenderTexture`, `MaterialPropertyBlock`, keyword variants, Crunch v2 / Alpha8 texture decoding, and order-preserving batching.
- **Shaders.** PC runs the game's own DXBC using Unity's serialized reflection data. On the Vita, every pass runs Cg compiled to GXP at run time by `SceShaccCg` (`libshacccg.suprx`), cached on `ux0:`. A registry picks the Cg by shader name, pass, and keywords ([vita-shaders.md](vita-shaders.md)): Unity's built-in shaders (`Sprites/Default`, `Sprites/Mask`, `UI/Default`, TMP SDF, legacy/mobile particles, `BlitCopy`, `Internal-Colored`, `Unlit/*`) are built into Radical, while a game's custom shaders come from its port via `vita.cg_programs`. A clean-room DXBC-to-Cg emitter remains planned for the long tail of custom shaders (not USCSandbox, which is GPL).
- **Audio.** Clean-room multi-subsound RIFF/FSB5 parser for PCM and Vorbis (rebuilding Vorbis setup headers at run time with `libvorbis`, with no tables from FMOD or vgmstream), float mixer with `AudioSource` pitch/scheduling and `dspTime`, async background loading/streaming and `preloadAudioData` priming, outputting through WASAPI on PC and `sceAudioOut` on the Vita.
- **Input.** Legacy `Input` manager with `InputManager` axes, SDL3 on PC and `sceCtrl` + `sceTouch` (with mouse simulation) on the Vita, plus deterministic input scripts for automated runs.
- **Saves.** `persistentDataPath` follows Unity's rule, defaulting to a sandbox under `work/sandbox/` on PC and `ux0:data/radical/<product>` on the Vita. `PlayerPrefs` is file-backed.
- **Licence.** MIT for our code. AssetRipper (GPL-3.0) is reference-only. No game files, shader blobs, or Unity/Sony proprietary files live in this repository.

## Known risks

- **Unity 2D subsystem fidelity:** Matching Unity's exact behaviour in Physics2D (Box2D), Animator state machines, ParticleSystem, and uGUI layout/masking across multiple games without overfitting to one game.
- **Vita memory and VRAM budgets:** Fitting full 2D games (code, GC heap, C heap, CDRAM textures/render targets, audio) inside the Vita's extended-memory limits, especially for games with large `dn2cpp` code/metadata footprints or uncompressed atlases.
- **GXM feature gaps:** Stencil support (needed for uGUI `Mask` / `SpriteMask` parity on Vita), mip chains, and depth retention across scene splits.
- **DXBC-to-Cg long tail:** Maintaining hand-ported Cg shaders per port does not scale indefinitely for games with many custom shaders.
- **Scope creep:** Reimplementing third-party middleware or adding game-specific hooks inside Radical instead of solving them in ports or through standard Unity APIs.

## Status

- **PC and Vita foundation (complete):** Serialized loader (Unity 6000.0 & 6000.3), D3D11 + `sceGxm` renderers, FSB5 PCM/Vorbis audio mixer, input/saves, `dn2cpp` clean-room AOT backend, ARMv7 relocation packer (`relpack`), Cg shader registry with Unity built-ins + TMP SDF, core scene/lifecycle/uGUI/`SpriteRenderer`/`PlayerLoop`/`RuntimeInitializeOnLoadMethod`.
- **Measured so far:** T2D played all 19 levels on the retired IL2CPP track. With `dn2cpp` (zero Unity `libil2cpp`), Title through Level 1 and the pause menu run at 60 fps on the console (.139) and in Vita3K. Rubinite (direct-Mono, Unity 6000.3) boots `level0` → `TitleMenu` on PC (on Vita3K in open PRs); on the console only the `RubBench` benchmark entry has booted, loading no scenes.
- **Active next:** Universal 2D pillars (Physics2D, Animator, ParticleSystem, uGUI/TMP + GXM stencil, clean whole-texture Vita substitution), Rubinite PC gameplay → Vita boss fight, then a third smaller 2D game.
