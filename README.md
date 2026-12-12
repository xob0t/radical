# Radical

Radical is an open, Unity-compatible runtime for PS Vita and PC. It reads the Unity data that ships with a game and runs the game's own code. **Terminator 2D: NO FATE** and **Rubinite** both run on real PS Vita hardware and Windows. On Linux, Radical runs without a visible window for automated tests.

There are no game files in this repository. You bring your own copy, and Radical only reads it.

## What runs today

Each game needs a [port](#game-ports). The table shows what we've tested on Windows, PS Vita and the Vita3K emulator.

| Game | Windows (x64) | PS Vita and Vita3K |
| --- | --- | --- |
| **Terminator 2D: NO FATE** (Unity 6000.0.60f1) | All 19 levels in the shipped and rebuilt versions compiled with Unity's IL2CPP. Splash screen through Level 1 and pause with Radical's compiler (`dn2cpp`). | Title screen, menus, opening cutscene, Level 1, pause and saves. The [v0.4.0 console build](https://github.com/xob0t/t2d-radical#performance) ran Level 1 at 60 fps. |
| **Rubinite** (Unity 6000.3.23f1) | Story, tutorial and all 14 boss fights. | Title menu, tutorial, church hub and all 14 boss fights. |

Both games build on [Linux (x86-64)](docs/linux.md). In [automated tests](docs/gate.md#why-linux-and-windows-play-the-same), all 14 Rubinite boss fights played out the same way on Linux and Windows. Linux can render offscreen or skip drawing entirely. A desktop window is planned.

### Rubinite on a retail PS Vita

[Bench #6](https://github.com/xob0t/rubinite-radical/blob/main/docs/vita.md#vita-60-fps-scoreboard) ran each scene twice with the port's shipped Vita defaults. It used Radical `a4586f6` and rubinite-radical `cfebfc3` with [the benchmark fix in #157](https://github.com/xob0t/rubinite-radical/pull/157).

The title menu (`TitleMenu`), map, tutorial and church hub held 60 frames per second (fps). The boss fights varied by scene.

| Boss fights | Frame rate | Dropped frames per minute |
| --- | ---: | ---: |
| 12 of the 14 fights | 58.8–60 fps | At most 66 each. Eight dropped at most 12. |
| `GuardianLevel2` | 58 fps | 100 |
| PlagueRoot | 56 fps | 245 |

## Game ports

A port tells Radical which game builds it supports and how to prepare them. Each port handles its own store integrations, library replacements, custom shaders, input scripts and packaging. Radical itself doesn't require or emulate a store.

- **[Terminator 2D: NO FATE](https://github.com/xob0t/t2d-radical)** — The [browser builder](https://xob0t.github.io/t2d-radical/) creates a self-contained PS Vita package (VPK) locally from your PC copy in Chrome or Chromium. No toolchain is required.
- **[Rubinite](https://github.com/xob0t/rubinite-radical)** — See the port's [Vita build instructions](https://github.com/xob0t/rubinite-radical/blob/main/docs/vita.md) and [boss fight tests](https://github.com/xob0t/rubinite-radical/blob/main/docs/fights.md).

## How it works

Unity 2018.2 was the last version with Vita support. Radical replaces Unity's player, so these games can keep their Unity 6 data.

1. **Build the game code.** Rubinite ships its .NET code in DLLs (Mono). Terminator 2D ships native code (IL2CPP), so the build tools first recover the .NET instructions. In both cases, `dn2cpp` can translate the instructions to C++17 for PC or Vita. All Vita builds use `dn2cpp`.
2. **Read the game data.** Radical loads Unity data files (formats 15–22) and UnityFS asset bundles directly. A schema describes how each Unity version stores objects.
3. **Run the game.** Radical implements the Unity functions the game calls. It handles input, runs game scripts, updates physics and animation, draws the scene and mixes audio. Its stereo limiter caps audio peaks at 0 dBFS, the maximum digital level.

## Getting started on Windows

### Build the engine

Use Git, MinGW-w64 GCC 15, CMake 3.20 or newer, Ninja and Python 3 with UnityPy and `tpk_ar`. Run these commands in PowerShell from the Radical checkout.

```powershell
cmake -G Ninja -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

With [build caches](docs/build.md) and a similar build already on the same PC, a fresh checkout can build in a minute or two.

### Generate the schemas

The first two versions cover Terminator 2D and its built-in resources. The last covers Rubinite. The generator writes to `work/typetrees/`.

```powershell
python -I tools/typetrees/gen_schema.py 6000.0.60f1 6000.0.51f1 6000.3.23f1
```

The schemas come from UnityPy's type-tree package, whose source data has no licence, so they are generated on your machine and never committed.

### Run a game

Build the game code in its port repository first. For example, follow the [Terminator 2D source build instructions](https://github.com/xob0t/t2d-radical#building-from-source) to make the recovered Windows build. Then return to Radical and replace both placeholders below. Use the port's DLL for tests because the shipped DLL can start Steam.

```powershell
$package = "<port checkout>/work/recovered-build/x64"
$env:RADICAL_WINDOW = "hidden"
$env:RADICAL_AUDIO = "null"
./build/radical.exe --game "<game folder>" --frames 300 `
    --game-assembly "$package/GameAssembly.dll" `
    --il2cpp-data "$package/Data/il2cpp_data"
```

This hidden, silent run stops after 300 frames. For a `dn2cpp` build, point `--game-assembly` at its DLL and omit `--il2cpp-data`. Keep `radical-manifest.txt` beside the DLL.

Check `work/run/radical.log` for the run log and `work/run/icall-report.txt` for the Unity functions the game called. Saves go to `work/sandbox/` by default. Run `./build/radical.exe --help` for all options.

## Documentation

| Topic | Guides |
| --- | --- |
| Engine | [Architecture and roadmap](docs/plan.md) · [Game packs](docs/game-pack.md) · [Recovering game code](docs/recovered.md) · [How dn2cpp works](docs/aot-runtime.md) |
| Platforms | [Linux builds and tests](docs/linux.md) · [Vita engine](docs/vita-engine.md) · [Building a Vita game](docs/vita-game.md) · [Running on a console](docs/vita-console.md) |
| Vita graphics and memory | [Shaders](docs/vita-shaders.md) · [Texture substitution](docs/texture-subst.md) · [Texture packs](docs/texture-pack.md) · [Garbage collection](docs/vita-gc.md) |
| Testing and performance | [Scripted runs](docs/run-harness.md) · [PC performance](docs/performance.md) · [Loading assets ahead of time](docs/first-use.md) · [Engine settings](docs/engine-switches.md) |

## Contributing

Read [AGENTS.md](AGENTS.md) before you start. Keep game-specific changes in the port and shared engine changes here. Open one pull request per topic and follow the [testing policy](docs/gate.md#pr-policy). When fixing a difference from Unity, add a test to the [conformance suite](docs/conformance.md).

## Acknowledgements

Thanks to the people behind these projects.

- **[dn2cpp](https://github.com/takuma-komatsu/dn2cpp)**, the .NET-to-C++ ahead-of-time compiler that turns a game's managed code into native code for the PS Vita and PC, and **[bdwgc](https://github.com/ivmai/bdwgc)** (Boehm–Demers–Weiser GC), its garbage collector.
- **[VitaSDK](https://vitasdk.org)**, the open PS Vita toolchain and libraries every Vita build uses, and **[Vita3K](https://vita3k.org)**, the emulator that runs our Vita tests without a console.
- **[Box2D](https://github.com/erincatto/box2d)**, which runs Physics2D.
- **[DXVK](https://github.com/doitsujin/dxvk)** and Mesa's **lavapipe**, which run the D3D11 renderer headless on Linux for our tests.
- **[stb](https://github.com/nothings/stb)**, **[Wuffs](https://github.com/google/wuffs)**, **[bcdec](https://github.com/iOrange/bcdec)**, **[LZ4](https://github.com/lz4/lz4)**, **[xxHash](https://github.com/Cyan4973/xxHash)**, **[libogg and libvorbis](https://xiph.org)**, for image, texture, compression, hashing and audio decoding.
- **[Mono.Cecil](https://github.com/jbevain/cecil)**, **[UnityPy](https://github.com/K0lb3/UnityPy)** and **[AssetRipper](https://github.com/AssetRipper/AssetRipper)**, which our build and data tools use to read game assemblies and Unity data, and **[vgmstream](https://github.com/vgmstream/vgmstream)**, the reference we check our audio decoders against.

Licences and exact versions of everything compiled into a build are in [THIRD_PARTY_NOTICES](THIRD_PARTY_NOTICES).

## Licence

MIT ([LICENSE](LICENSE)). The libraries fetched at build time are listed in [THIRD_PARTY_NOTICES](THIRD_PARTY_NOTICES). PS Vita VPKs built with `--backend dn2cpp` use open-source components only (`vitasdk`, `dn2cpp`, upstream MIT `bdwgc`); Unity's `libil2cpp`, Baselib and IL2CPP tools are only read from your own Unity installation if you opt into the PC-only legacy `--backend il2cpp` backend, and are never part of this repository.
