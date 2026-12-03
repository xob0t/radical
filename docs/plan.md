# Radical: plan

Radical is an open Unity-compatible runtime for the PS Vita, and for PC so most testing happens there. It loads a game's shipped Unity data files directly, from any Unity version, and runs the game's own managed code. The engine side is ours: GXM on the Vita, D3D11 on PC. Today every Vita port of a PC Unity game is downgraded to Unity 2018.2.19f1, the last Unity with a Vita module, and built with Unity's closed Vita engine and Sony's leaked SDK. The existing ports are in `C:\Users\admin\.t3\projects\*-vita`.

First game: Terminator 2D: NO FATE (T2D). It is Unity 6000.0.60f1, ships only as IL2CPP and draws everything itself through meshes, render textures and GL. Then Huntdown (Unity 2019.4.13f1, Mono), for GameObjects, sprites, animation and 2D physics.

Milestones:
1. Plan (this file).
2. PC title screen, logging every icall we haven't implemented.
3. T2D playable on PC.
4. T2D on the Vita.
5. Huntdown on PC, then on the Vita.

Kill or rethink if milestone 2 needs far more engine than the census shows, or heavy native behaviour we can't reproduce.

## Measured facts

- **The shipped code can be hosted directly.** T2D's shipped `GameAssembly.dll` exports 253 `il2cpp_*` functions, including `il2cpp_init`, `il2cpp_add_internal_call` and `il2cpp_runtime_invoke`. It depends only on `baselib.dll`, which ships in the game folder. The exe imports one function, `UnityMain2`, from `UnityPlayer.dll`. So a replacement player can run the game's real compiled code.
- **The icall set is small.** `GameAssembly.dll` holds 548 icall signature strings, the ones UnityLinker kept. That is a measurement, not a proven bound: reflection can still resolve an icall by name at run time, and only running the game shows what it really calls. With Unity 6's own engine assemblies plus the game's recovered IL and InControl, the census reaches 195 of 9,772 icalls. The 2018.2 count was 147. The calls sit in Camera, RenderTexture, AudioSource, Application, PlayerPrefs, Input, Screen, GameObject, Mesh, Material, GL, Transform, Object, Graphics, MaterialPropertyBlock and Time.
- **The data is small.** It holds 4 Shader objects: 3 of the game's own, each one pass of `vs_4_0`/`ps_4_0` DXBC, plus Skybox/Procedural. level0 has 3 GameObjects, 3 cameras and 1 MonoBehaviour (`UnityMain`). The game has no coroutines and runs its main loop in FixedUpdate. It loads all 930 sound clips in its first frame and decodes twelve 4096² PNG atlases (768 MB as RGBA32) at start.
- **The sources are already extracted.** Unity 6000.0.60f1's libil2cpp source ships with the editor and is in the T2D port's `tools/external`, with Posix, Android, Generic and Emscripten OS layers. Baselib ships as headers only; its function bodies are prebuilt.
- **Unity 6's own player doesn't fit on the Vita.** rubinite-vita tried running Unity 6's Android player on the Vita through an .so loader (`docs/android-loader.md` there). It needed about 200 MB of heap before the title screen even with no textures, plus about 76 MB of code, and was judged no-go for memory. Those figures are for that game, and its tiny-texture run still used 15 MB of textures. They aren't a general Unity 6 footprint.
- **Unity 6's libil2cpp and Boehm run under vitasdk (Vita gate 1, on Vita3K).** A stripped test program (exceptions, interop, threads, finalizers, forced and automatic GCs under load) passes all its checks. The build uses our Baselib and OS layer, no Unity file is patched, and the GC stops threads with the kernel's VM suspend calls. libil2cpp is 0.26 MB of code after dead-code removal; the generated code dominates. A full GC costs about 3 ms per MB live on the emulator. Not yet run on a console. Details, numbers and risks: [vita-il2cpp.md](vita-il2cpp.md).
- **Radical's engine builds with the open vitasdk and draws through sceGxm (on Vita3K).** The probe VPK reads T2D's data with our loader, compiles Cg ports of the game's shaders to GXP at run time with the console's own SceShaccCg (cached after the first launch), and renders a batched T2D-like frame into a 398x224 render texture and onto the 960x544 screen at 60 fps; read-back, sceAudioOut and sceCtrl work. A console needs `libshacccg.suprx` in `ur0:data`. Not yet run on a console. Details: [vita-engine.md](vita-engine.md).

- **A game's recovered code runs on the Vita (on Vita3K).** `build.py --arch armv7` links and converts a game pack's repaired IL for 32-bit ARM as gate 1 does, compiles it with vitasdk against the libil2cpp port and links it with the engine into a VPK. T2D's code ran from `Main.main()` to its title menu at 56–60 fps on Vita3K, with every icall it called implemented. With its port's texture pack staged and opened by the host (budget from free CDRAM), it draws textured through its title, menus and level 1, driven by an input script on the Vita's pad, at 60 fps with at most 31 MiB of pages. Details: [vita-game.md](vita-game.md).

## Managed code

- **PC, milestone 2.** `radical.exe` loads the user's `GameAssembly.dll` and `baselib.dll` from their game install, starts IL2CPP, registers our icalls with `il2cpp_add_internal_call`, and drives the game. The code is exact (no recovery gaps), and the runtime is the same libil2cpp 6000.0.60f1 the Vita uses, with the same ABI and object model. This path runs the shipped binary as-is (for a Steam build, pass `--steam-appid <id>` if needed), so it serves as the reference. Mono was rejected because T2D ships no Mono build. CoreCLR was rejected because it has no InternalCall outside CoreLib and diverges from both shipping runtimes.
- **Vita.** The game's IL is compiled by Unity 6000.0.60f1's IL2CPP and built with vitasdk GCC against our port of libil2cpp: our Baselib on sceKernel, plus Boehm GC with a thread-stop strategy (the Vita has no signals). For T2D the IL is Rewind-recovered from the x64 binary, using the T2D port's Rewind fork and repair engine. Huntdown ships real IL.
- **Store APIs.** Radical is store-agnostic: it does not require, check or emulate Steam or any other store. Store APIs are handled in each game's port (for T2D, a platform pass in xob0t/t2d-radical takes Steamworks out in the repair stage, so recovered builds start without Steam on every target). Before reading a game, the recovered-IL pipeline checks build identity instead: the install's binary and metadata must match one of the builds the pack lists, by SHA-256 (a pack can list builds from Steam, GOG or any other store).
- **Verification.** The recovered IL is also built for Windows (x64, and x86 for the 32-bit layout) and run under Radical ([recovered.md](recovered.md); each game's rules, passes and results come from its game pack, [game-pack.md](game-pack.md)). Recorded runs are then compared against the shipped binary through icall traces and frame hashes, so recovery bugs show up on PC.
- **Backends.** A scripting interface sits in front of the backend, the way Unity's `scripting_*` layer does. Mono (Huntdown ships `mono-2.0-bdwgc.dll`) comes later. Backend object references stay opaque behind that interface: Mono's and IL2CPP's object, string and array layouts are implementation details and must not be assumed to match. x64 and the Vita's 32-bit ARM also differ in ABI and layout, even with the same IL2CPP release.

## Engine

- **Serialized files.** Versions 15 to 22 plus UnityFS bundles. Players strip type trees, so a setup tool writes per-version schemas from UnityPy's TPK. Each class we support is a C++ struct plus a table of field paths; at load the type tree compiles into a small read program, so unknown or renamed fields are skipped or defaulted. MonoBehaviour fields come from scripting metadata and Unity's serialization rules. Objects load lazily by PPtr. `Destroy` clears `m_CachedPtr`, which gives Unity's fake-null.
- **Icalls.** Generated stubs for every icall of the version log their first call with a stack and count later ones. Hand-written implementations are thin adapters over the engine core, and their signatures are checked against metadata. Engine-to-managed messages (Awake, Start, FixedUpdate, Update, LateUpdate, OnPreRender, OnRenderImage and others) are found once per class and called through method pointers.
- **Player loop.** Unity's default order, cut down. Time follows Unity's rules for fixedDeltaTime, the catch-up loop, maximumDeltaTime and timeScale. `targetFrameRate` and `vSyncCount` drive pacing. `dspTime` comes from the mixer's sample clock.
- **Renderer.** A device interface with a D3D11 backend on PC and raw sceGxm on the Vita. Above it sits Unity's behaviour: cameras in depth order, transparent back-to-front sorting, a per-camera DrawMesh queue, DrawMeshNow, GL immediate mode, Blit, RenderTexture.active, MaterialPropertyBlock and keyword variants. Order-preserving batching of small DrawMesh calls is an engine feature (T2D paid 14 to 41 µs per sprite on Unity's Vita engine).
- **Shaders.** PC runs the game's own DXBC using the binding data Unity serializes in each program. On the Vita, each pass runs Cg that the console's own SceShaccCg (`libshacccg.suprx`) compiles at run time, with a cache. A registry picks the Cg by shader name, pass and keywords ([vita-shaders.md](vita-shaders.md)). Unity's built-in shaders (Sprites/Default, UI/Default, TMP SDF, the legacy particles, BlitCopy, Internal-Colored, and others) are written once in our own source. A game's own shaders come from its port, through the game pack. For the long tail of a game's own shaders, a clean-room DXBC-to-Cg emitter is planned (not USCSandbox, which is GPL).
- **Audio.** Our own FSB5 parser for PCM and Vorbis, the two codecs T2D uses (835 PCM16 and 95 Vorbis clips). FSB5 Vorbis streams carry only a CRC of their setup header; libvorbis's own encoder reproduces it (T2D's is its stereo 44.1 kHz VBR setup at quality 0.9 to 1.0), so the headers are rebuilt at run time with no table taken from FMOD or vgmstream. A float mixer at the output rate with AudioSource semantics and a sample clock for dspTime, output through WASAPI on PC and sceAudioOut on the Vita. A Vita pack step re-encodes clips.
- **Input.** The legacy Input manager, with axes from InputManager. SDL3 on PC; on the Vita, sceCtrl in the PSP2 layout plus touch. For T2D's recovered build, InControl is replaced by an InControl over Unity's Input, under InControl's own names and save format, which T2D's game pack builds (xob0t/t2d-radical, docs/recovered.md there). Rewind's InControl has too many gaps, and its native plugin doesn't exist on the Vita. The shipped build on PC runs its own InControl and native plugin.
- **Saves.** `persistentDataPath` follows Unity's rule, but on PC it points into a sandbox by default. On the Vita it is `ux0:data/radical/<product>`. PlayerPrefs is a file.
- **Licence.** MIT for our code. AssetRipper (GPL-3.0) is a reference only. Unity's libil2cpp, Baselib and IL2CPP stay out of the repo and are fetched from Unity's installers at setup. No game files go in the repo.

## Known risks

- libil2cpp and Boehm on vitasdk: works on Vita3K (gate 1); console run and GC heap budget still open.
- T2D's memory on the Vita: the 768 MB of atlases need a residency rule, and the 930 clips load at start. The engine's side is texture substitution ([texture-pack.md](texture-pack.md)); T2D's repack is in t2d-radical.
- DXBC-to-Cg translation fidelity.
- The recovered IL's x64 artifacts on 32-bit ARM.
- Behaving exactly like Unity, especially Animator, ParticleSystem and Physics2D for Huntdown.

## Review notes

Codex reviewed this plan on 2026-11-29. Points adopted:
- Prove the two Vita gates early, alongside the PC work. The first is a stripped ARM test build on hardware that covers exceptions, interop, allocations and forced GCs, measuring code size, heap and pause time. The second is a busy level's draw and audio load replayed on the Vita with repacked assets, measuring peak memory and frame time.
- Memory first. Every T2D scene draws from all twelve atlases, so reuse the old port's frame-level repack. Count decode and upload peaks, mesh copies, GC growth and audio buffers in the same budget.
- For T2D's three shaders, hand-port them to Cg from the old port's work before writing a general DXBC translator.
- Stubs that return zero can corrupt out-parameters, so read unimplemented-icall reports in first-call order. Native code needs strong GC handles for wrappers it owns and write barriers for managed references it stores. Any thread that enters managed code must be attached.
- Compare state and normalized draw commands between runs, not raw frame hashes, which depend on clocks, input and rasterization.

## Status (2026-11-29)

Milestone 2 has started. One agent is building the PC host spike: it hosts the shipped `GameAssembly.dll`, binds icalls, runs `UnityMain` and reports the icalls it hits. Another is building the C++ serialized-file loader and a dump tool, checked against UnityPy.
