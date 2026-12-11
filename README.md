# Radical

Radical is an open runtime for Unity games, for the PS Vita and for PC. It loads a game's shipped Unity data files directly, runs the game's own compiled code, and implements the engine itself: loading, rendering, audio, input, timing and saves. Today a Vita port of a PC Unity game means downgrading it to Unity 2018.2, the last version with a Vita module, and building it with Unity's closed Vita engine and Sony's SDK. Radical replaces that engine — and, via its `dn2cpp` AOT backend, Unity's IL2CPP runtime — with open code we can read and change.

The first game is Terminator 2D: NO FATE (Unity 6000.0.60f1, IL2CPP). Its port — everything about it that applies to it alone — is [xob0t/t2d-radical](https://github.com/xob0t/t2d-radical), which includes a **[live Browser VPK Builder](https://xob0t.github.io/t2d-radical/)** that packages a self-contained PS Vita VPK locally in Chrome/Chromium from your own PC copy. The second is Rubinite (Unity 6000.3, Mono), whose port is [xob0t/rubinite-radical](https://github.com/xob0t/rubinite-radical). Radical itself stays generic: a port fills in its hooks, such as the recovered-IL pipeline's game pack ([docs/game-pack.md](docs/game-pack.md)). [docs/plan.md](docs/plan.md) has the original architecture plan and milestones.

There are no game files in this repository. You bring your own copy, and Radical only reads it.

## How Radical reimplements Unity

Radical replaces Unity's closed player and IL2CPP runtime in five layers:

- **The game's own code:** On PC, Radical runs either a game's shipped IL2CPP `GameAssembly.dll` or C++17 output from `dn2cpp`, Radical's clean-room C#-to-C++ AOT compiler ([docs/aot-runtime.md](docs/aot-runtime.md), [docs/recovered.md](docs/recovered.md)). On PS Vita, `dn2cpp` is the only AOT backend and links directly into the VPK with zero Unity `libil2cpp`.
- **Unity engine calls (icalls):** Radical implements Unity's `[InternalCall]` methods in C++ (`runtime/bindings/`, `runtime/scripting/icalls.cpp`) behind an ABI bridge (`runtime/scripting/`) with architecture-specific thunks for Win64, SysV x86-64, and ARMv7. Unimplemented icalls bind to stubs that log their first call.
- **Shipped game data:** Serialized files (versions 15–22) and UnityFS asset bundles load directly with per-version type-tree schemas (`runtime/serialize/`, `runtime/assets/`). `MonoBehaviour` fields deserialize from scripting metadata.
- **Player loop, renderer, and subsystems:** Radical runs its own Unity-compatible player loop (`runtime/player/`), renderer (D3D11 on Windows and on Linux via DXVK-native, `sceGxm` on PS Vita), shaders (the game's DXBC on PC; Cg precompiled to GXP at build time on Vita, [docs/vita-shaders.md](docs/vita-shaders.md)), FSB5 PCM/Vorbis/IMA ADPCM audio mixer with per-bus dynamics DSP, Unity's `AudioMixer` (groups, snapshots, exposed parameters) and output limiter, Box2D `Physics2D`, `Animator`, `ParticleSystem`, `Tilemap`, uGUI/TextMeshPro, and input.
- **Game-specific port layer:** Middleware and store replacements (such as FMOD Studio or Steamworks), Cecil IL patches, custom Cg shaders, texture substitution rules, and Vita cuts live in each game's port repo via its game pack ([docs/game-pack.md](docs/game-pack.md)).

## Where it stands

- **Windows (x64):** Radical runs both recovered-IL builds (Unity 6000.0 IL2CPP, plus the game's shipped `GameAssembly.dll` as a call-by-call reference oracle) and direct-Mono builds (Unity 6000.3 `Managed/*.dll`, transpiled via `dn2cpp`) under its own D3D11, WASAPI, and Win32/XInput player ([docs/recovered.md](docs/recovered.md), [docs/aot-runtime.md](docs/aot-runtime.md), [docs/game-pack.md](docs/game-pack.md)).
  - Core 2D engine subsystems implemented across PC and Vita: `Physics2D` (Box2D), `Animator` (clips, state machines, blend trees, events, Timeline `AnimationTrack`s), `ParticleSystem`, `Tilemap`, `SpriteRenderer`/`SpriteMask`/`SpriteShapeRenderer`/`LineRenderer`/`TrailRenderer`, `MeshRenderer`, uGUI/TextMeshPro, HDR cameras, `GrabPass`, `PlayerLoop`, `RuntimeInitializeOnLoadMethod`, and FSB5 PCM/Vorbis audio with per-bus dynamics DSP and a 0 dBFS stereo-linked output peak limiter.
  - T2D (Unity 6000.0, recovered IL) runs through all 19 levels on the shipped and recovered IL2CPP builds and through splash, title, Level 1 gameplay, and pause on `dn2cpp`; Rubinite (Unity 6000.3, direct-Mono) runs through gameplay and all boss fights on `dn2cpp`. Per-game figures and verification routes live in each port's `docs/`; [docs/performance.md](docs/performance.md) describes how PC metrics are measured.
- **Linux (x86-64, headless):** Radical builds natively on Linux x86-64 (`hosts/linux/`, `hosts/common/`, `runtime/core/platform_posix.cpp`, SysV x64 icall thunks) with offscreen D3D11 rendering via DXVK-native and Vulkan / Mesa lavapipe (or a null renderer when DXVK-native is absent), `RADICAL_INPUT_SCRIPT`, and null/WAV audio ([docs/linux.md](docs/linux.md)). `tools/recovered/build.py --arch linux-x64` builds and packages a game's `GameAssembly.so` with `dn2cpp` ([docs/linux.md](docs/linux.md#4-gameassembly-on-linux-dn2cpp-so)). A windowed desktop host is planned ([docs/plan.md](docs/plan.md)).
- **PS Vita:**
  - **Engine on Vita3K and real PS Vita hardware:** Radical's `sceGxm` renderer (native `R8` and `RGBX8` HDR targets, stencil, depth/stencil retention across scene splits, L1-tiled swizzled BC1–BC5, and CPU BC1–BC7 fallback decoding), `sceAudioOut` mixer (FSB5 PCM/Vorbis streaming, primed SFX, per-bus DSP, and output peak limiter), `sceCtrl`/`sceTouch` input, and ahead-of-time precompiled GXP shader packs (`app0:shader-cache.bin`, with lazy `SceShaccCg` / `libshacccg.suprx` runtime fallback on cache misses) build with the open `vitasdk`. T2D runs on both Vita3K and real PS Vita hardware through the title screen, menus, opening cutscene, Level 1 gameplay, pause, and saves; Rubinite runs on Vita3K and real PS Vita hardware from `TitleMenu` through the tutorial, the hub and all fourteen boss fights. On a retail PS Vita (radical `a4586f6`, rubinite-radical `cfebfc3` with its bench fix rubinite-radical#157, the port's shipped Vita defaults, two runs per scene), `TitleMenu`, the map, the tutorial and the church hub hold 60 fps, twelve of the fourteen fights run at 58.8–60 fps, GuardianLevel2 runs at 58 fps and PlagueRoot at 56 fps. PlagueRoot drops 245 frames a minute and GuardianLevel2 100; the other twelve fights drop at most 66, and eight of them at most 12. The per-scene table and how it's measured are in the port's [docs/vita.md](https://github.com/xob0t/rubinite-radical/blob/main/docs/vita.md) ([docs/vita-engine.md](docs/vita-engine.md), [docs/vita-game.md](docs/vita-game.md), [docs/vita-console.md](docs/vita-console.md)).
  - **Clean-room zero-Unity AOT backend (`dn2cpp`):** Radical includes an open-source MIT IL-to-C++17 backend built on `dn2cpp`, upstream MIT Boehm GC (`bdwgc 8.2.8`, incremental mode over write barriers with a phycont-first Vita arena), and ARMv7 relocation packing (`tools/vita/relpack`) ([docs/aot-runtime.md](docs/aot-runtime.md)). It is the PS Vita's only AOT backend (`--arch armv7` refuses `--backend il2cpp`): it compiles game IL (recovered IL or direct-Mono) into safe extended-memory PS Vita VPKs containing **zero Unity `libil2cpp`, zero `il2cpp.exe` output, and zero `global-metadata.dat`**. The earlier Unity 6 `libil2cpp` + `vitasdk` track is retired; its GC platform layer and console findings live on in `dn2cpp`'s Vita build ([docs/vita-gc.md](docs/vita-gc.md)).
  - **Texture substitution:** Whole-texture substitution packs (`texture_subst` API 2, [docs/texture-subst.md](docs/texture-subst.md)) replace serialized `Texture2D` assets with device-ready DXT/RGBA4444/RGBA8/A8/R8 texels with zero game-code changes. Format 8 texture packs ([docs/texture-pack.md](docs/texture-pack.md)) and `Radical.QuadBatch` remain supported for T2D (frozen to bug fixes).
  - **Browser VPK builder:** Generic Vita web-base export and streaming ZIP/Pyodide helpers (`tools/web-builder/`, `web_builder` API 4, frozen) power [t2d-radical's browser VPK builder](https://xob0t.github.io/t2d-radical/), so players can build a self-contained Vita VPK locally in a Chromium browser without installing a toolchain.
- **Store APIs:** Radical is store-agnostic: it does not require, check or emulate Steam or any other store. Store APIs (such as Steamworks) are each game port's work. A platform pass in the game's pack stubs them in the recovered build's repair stage, and the pipeline can verify that the written IL names no forbidden store assembly or P/Invoke ([docs/recovered.md](docs/recovered.md), "Build identity"; [docs/game-pack.md](docs/game-pack.md), "Forbidden assemblies"). Running an un-stubbed Steam binary on PC can pass `--steam-appid <id>` if its `steam_api64.dll` needs `steam_appid.txt`.

## Building

On Windows (x64), you need MinGW-w64 GCC 15, CMake, Ninja, Python 3, and your own copy of the game:

```sh
cmake -G Ninja -B build && cmake --build build
ctest --test-dir build
python -I tools/typetrees/gen_schema.py 6000.0.60f1 6000.0.51f1   # type-tree schemas, into work/typetrees
```

The schemas come from UnityPy's type-tree package, whose source data has no licence, so they are generated on your machine and never committed.

When `ccache` is on the path or beside the compiler (WinLibs ships it), the build uses it, and the fetched libraries are kept once per PC, so a new checkout builds what another one already built in a minute or two. [docs/build.md](docs/build.md) has the settings and the build-time log.

For native Linux x86-64 builds (null renderer or DXVK-native offscreen D3D11), see [docs/linux.md](docs/linux.md). For PS Vita builds (`vitasdk`), see [docs/vita-engine.md](docs/vita-engine.md) and [docs/vita-game.md](docs/vita-game.md).

## Running

```sh
build/radical.exe --game "<path to game folder>"
# e.g. an un-stubbed Steam install:
# build/radical.exe --game "C:\Program Files (x86)\Steam\steamapps\common\<Game>" --steam-appid <id>
```

Logs and the icall report go to `work/run/`, and saves go to a sandbox in `work/sandbox/`, never your real save folder. `radical.exe --help` lists the options and exit codes. For automated runs, use `RADICAL_WINDOW=hidden`, `RADICAL_AUDIO=null` and an explicit `--frames N`; [AGENTS.md](AGENTS.md) and [docs/run-harness.md](docs/run-harness.md) cover the `RADICAL_*` variables tests use.

## Working on it

[AGENTS.md](AGENTS.md) holds the rules every contributor and coding agent follows: no game files, store-agnostic engine (store APIs belong in each port), hidden and silent test runs, one topic per pull request. The scripts that land PRs and run a port's visual surveys are in `tools/orch/` ([docs/orchestration.md](docs/orchestration.md)).

## Acknowledgements

Radical stands on a lot of open-source work. Thank you to the people behind:

- **[dn2cpp](https://github.com/takuma-komatsu/dn2cpp)**, the .NET-to-C++ ahead-of-time compiler that turns a game's managed code into native code for the PS Vita and PC, and **[bdwgc](https://github.com/ivmai/bdwgc)** (Boehm–Demers–Weiser GC), its garbage collector.
- **[VitaSDK](https://vitasdk.org)**, the open PS Vita toolchain and libraries every Vita build uses, and **[Vita3K](https://vita3k.org)**, the emulator that runs our Vita tests without a console.
- **[Box2D](https://github.com/erincatto/box2d)**, which runs Physics2D.
- **[DXVK](https://github.com/doitsujin/dxvk)** and Mesa's **lavapipe**, which run the D3D11 renderer headless on Linux for our tests.
- **[stb](https://github.com/nothings/stb)**, **[Wuffs](https://github.com/google/wuffs)**, **[bcdec](https://github.com/iOrange/bcdec)**, **[LZ4](https://github.com/lz4/lz4)**, **[xxHash](https://github.com/Cyan4973/xxHash)**, **[libogg and libvorbis](https://xiph.org)**, for image, texture, compression, hashing and audio decoding.
- **[Mono.Cecil](https://github.com/jbevain/cecil)**, **[UnityPy](https://github.com/K0lb3/UnityPy)** and **[AssetRipper](https://github.com/AssetRipper/AssetRipper)**, which our build and data tools use to read game assemblies and Unity data, and **[vgmstream](https://github.com/vgmstream/vgmstream)**, the reference we check our audio decoders against.

Licences and exact versions of everything compiled into a build are in [THIRD_PARTY_NOTICES](THIRD_PARTY_NOTICES).

## Licence

MIT ([LICENSE](LICENSE)). The libraries fetched at build time are listed in [THIRD_PARTY_NOTICES](THIRD_PARTY_NOTICES). PS Vita VPKs built with `--backend dn2cpp` use open-source components only (`vitasdk`, `dn2cpp`, upstream MIT `bdwgc`); Unity's `libil2cpp`, Baselib and IL2CPP tools are only read from your own Unity installation if you opt into the PC-only legacy `--backend il2cpp` backend, and are never part of this repository.
