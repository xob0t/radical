# Radical

Radical is an open runtime for Unity games, for the PS Vita and for PC. It loads a game's shipped Unity data files directly, runs the game's own compiled code, and implements the engine itself: loading, rendering, audio, input, timing and saves. Today a Vita port of a PC Unity game means downgrading it to Unity 2018.2, the last version with a Vita module, and building it with Unity's closed Vita engine and Sony's SDK. Radical replaces that engine — and, via its `dn2cpp` AOT backend, Unity's IL2CPP runtime — with open code we can read and change.

The first game is Terminator 2D: NO FATE (Unity 6000.0.60f1, IL2CPP). Its port — everything about it that applies to it alone — is [xob0t/t2d-radical](https://github.com/xob0t/t2d-radical), which includes a **[live Browser VPK Builder](https://xob0t.github.io/t2d-radical/)** that packages a self-contained PS Vita VPK locally in Chrome/Chromium from your own PC copy. Radical itself stays generic: a port fills in its hooks, such as the recovered-IL pipeline's game pack ([docs/game-pack.md](docs/game-pack.md)). [docs/plan.md](docs/plan.md) has the original architecture plan and milestones.

There are no game files in this repository. You bring your own copy, and Radical only reads it.

## Where it stands

- **PC:** Radical runs both recovered-IL builds (Unity 6000.0 IL2CPP, plus the game's shipped `GameAssembly.dll` as a call-by-call reference oracle) and direct-Mono builds (Unity 6000.3 `Managed/*.dll`, transpiled via `dn2cpp`) under its own D3D11/WASAPI/SDL3 player ([docs/recovered.md](docs/recovered.md), [docs/aot-runtime.md](docs/aot-runtime.md), [docs/game-pack.md](docs/game-pack.md)).
  - Core 2D engine pillars implemented across PC and Vita: `Physics2D` (Box2D), `Animator` (clips, state machines, blend trees, events, Timeline `AnimationTrack`s), `ParticleSystem`, `Tilemap`, `SpriteRenderer`/`SpriteMask`/`SpriteShapeRenderer`/`LineRenderer`/`TrailRenderer`, `MeshRenderer`, uGUI/TextMeshPro, HDR cameras, `GrabPass`, `PlayerLoop`, and `RuntimeInitializeOnLoadMethod`.
  - T2D plays all 19 levels on the shipped binary and on the recovered IL2CPP build (t2d-radical's `docs/coverage.md`, `docs/recovered.md`; frame CPU ~0.3 ms on shipped, [docs/performance.md](docs/performance.md)), and runs through splash, title, Level 1 gameplay, and pause on `dn2cpp` (~0.17 ms p50 CPU work, 0 stub icalls hit).
- **PS Vita:**
  - **Engine on Vita3K and real PS Vita hardware:** Radical's `sceGxm` renderer (with stencil, depth/stencil retention across scene splits, and CPU BC1–BC7 fallback decoding), `sceAudioOut` mixer (FSB5 PCM/Vorbis streaming with primed SFX), `sceCtrl`/`sceTouch` input, and runtime `SceShaccCg` (`libshacccg.suprx`) shader compilation with cache build with the open `vitasdk` and run T2D textured on both Vita3K and real PS Vita hardware through the title screen, menus, opening cutscene, Level 1 (Desert Town) gameplay, pause, and saves ([docs/vita-engine.md](docs/vita-engine.md), [docs/vita-game.md](docs/vita-game.md), [docs/vita-console.md](docs/vita-console.md)).
  - **Clean-room zero-Unity AOT backend (`dn2cpp`):** Radical includes an open-source MIT IL-to-C++17 backend built on `dn2cpp` and upstream MIT Boehm GC (`bdwgc 8.2.8`, incremental mode over write barriers) ([docs/aot-runtime.md](docs/aot-runtime.md)). It is the PS Vita's only AOT backend (the default for `--arch armv7`; the libil2cpp Vita track is retired): it compiles game IL (recovered IL or direct-Mono) into full safe extended-memory PS Vita VPKs containing **zero Unity `libil2cpp`, zero `il2cpp.exe` output, and zero `global-metadata.dat`**. The earlier Unity 6 `libil2cpp` + `vitasdk` track is retired; its GC platform layer and console findings live on in dn2cpp's Vita build ([docs/vita-gc.md](docs/vita-gc.md)). On PC the game's own shipped `GameAssembly.dll` stays the reference Radical runs.
  - **Texture substitution:** Whole-texture substitution packs (`texture_subst` API 2, [docs/texture-subst.md](docs/texture-subst.md)) replace serialized `Texture2D` assets with device-ready DXT/RGBA4444/RGBA8/A8/R8 texels with zero game-code changes. Format 8 texture packs ([docs/texture-pack.md](docs/texture-pack.md)) and `Radical.QuadBatch` remain supported for T2D (frozen to bug fixes).
  - **Browser VPK builder:** Generic Vita web-base export and streaming ZIP/Pyodide helpers (`tools/web-builder/`, `web_builder` API 4, frozen) power [t2d-radical's browser VPK builder](https://xob0t.github.io/t2d-radical/), so players can build a self-contained Vita VPK locally in a Chromium browser without installing a toolchain.
- **Store APIs:** Radical is store-agnostic: it does not require, check or emulate Steam or any other store. Store APIs (such as Steamworks) are each game port's work. A platform pass in the game's pack stubs them in the recovered build's repair stage, and the pipeline can verify that the written IL names no forbidden store assembly or P/Invoke ([docs/recovered.md](docs/recovered.md), "Build identity"; [docs/game-pack.md](docs/game-pack.md), "Forbidden assemblies"). Running an un-stubbed Steam binary on PC can pass `--steam-appid <id>` if its `steam_api64.dll` needs `steam_appid.txt`.

## Building on Windows

You need MinGW-w64 GCC 15, CMake, Ninja, Python 3, and your own copy of the game.

```sh
cmake -G Ninja -B build && cmake --build build
python -I tools/typetrees/gen_schema.py 6000.0.60f1 6000.0.51f1   # type-tree schemas, into work/typetrees
```

The schemas come from UnityPy's type-tree package, whose source data has no licence, so they are generated on your machine and never committed.

## Running

```sh
build/radical.exe --game "<path to game folder>"
# e.g. an un-stubbed Steam install:
# build/radical.exe --game "C:\Program Files (x86)\Steam\steamapps\common\<Game>" --steam-appid <id>
```

Logs and the icall report go to `work/run/`, and saves go to a sandbox in `work/sandbox/`, never your real save folder. `radical.exe --help` lists the options and exit codes. For automated runs, use `RADICAL_WINDOW=hidden`, `RADICAL_AUDIO=null` and an explicit `--frames N`; [AGENTS.md](AGENTS.md) covers the other `RADICAL_*` variables tests use.

## Working on it

[AGENTS.md](AGENTS.md) holds the rules every contributor and coding agent follows: no game files, store-agnostic engine (store APIs belong in each port), hidden and silent test runs, one topic per pull request.

## Licence

MIT ([LICENSE](LICENSE)). The libraries fetched at build time are listed in [THIRD_PARTY_NOTICES](THIRD_PARTY_NOTICES). PS Vita VPKs built with `--backend dn2cpp` use open-source components only (`vitasdk`, `dn2cpp`, upstream MIT `bdwgc`); Unity's `libil2cpp`, Baselib and IL2CPP tools are only read from your own Unity installation if you opt into the legacy `il2cpp` backend, and are never part of this repository.
